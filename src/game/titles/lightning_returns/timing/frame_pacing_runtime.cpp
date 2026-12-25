#include "game/titles/lightning_returns/timing/frame_pacing_runtime.h"

#include "diagnostics/log.h"
#include "game/core/game_profile.h"
#include "game/core/image_view.h"
#include "game/shared/timing/frame_pacing.h"
#include "game/titles/lightning_returns/ui/native_menu_bridge.h"
#include "patch/detour32.h"
#include "patch/transaction.h"
#include "settings/performance_settings.h"

#include <windows.h>

#include <math.h>
#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <span>

namespace novafix::game::lr_frame_pacing {
namespace {

constexpr uint32_t kFrameDeltaRva = 0x006C33B0u;
constexpr uint32_t kSetCutReferenceRateRva = 0x00619860u;
constexpr uint32_t kHidRepeatAddRva = 0x003443B9u;
constexpr uint32_t kPacerObjectGlobalRva = 0x04D1555Cu;
constexpr uint32_t kPacerSubThresholdRva = 0x04D15560u;
constexpr uint32_t kPacerTicksPerFrameRva = 0x04D15570u;
constexpr uint32_t kPacerInitFlagsRva = 0x04D15578u;

constexpr uint32_t kEngineTicksPerSecond = 300000u;
constexpr uint32_t kMaxSimDeltaTicks = 40040u;

constexpr std::array<std::byte, 8> kExpectedFrameDeltaPrefix{
    std::byte{0x55}, std::byte{0x8B}, std::byte{0xEC}, std::byte{0x83},
    std::byte{0xEC}, std::byte{0x08}, std::byte{0xF6}, std::byte{0x05},
};

constexpr BYTE kSetCutReferenceRatePrefix[8]{
    0x55, 0x8B, 0xEC, 0xF3, 0x0F, 0x10, 0x45, 0x08,
};

constexpr std::array<std::byte, 8> kExpectedHidRepeatBytes{
    std::byte{0x81}, std::byte{0xC1}, std::byte{0x1A}, std::byte{0x27},
    std::byte{0x00}, std::byte{0x00}, // add ecx, 271Ah
    std::byte{0x33}, std::byte{0xD2}, // xor edx, edx
};

constexpr std::array<std::byte, 6> kPatchedHidRepeatBytes{
    std::byte{0x8B}, std::byte{0x53}, std::byte{0x08}, // mov edx, [ebx+8]
    std::byte{0x03}, std::byte{0x0A},                  // add ecx, [edx]
    std::byte{0x90},                                   // nop
};

using FrameDeltaFn = uint32_t*(__thiscall*)(BYTE* self, uint32_t* outTicks);
using SetCutReferenceRateFn = int (__cdecl*)(float rate);

INIT_ONCE g_initOnce = INIT_ONCE_STATIC_INIT;
patch::Detour32 g_frameDeltaDetour;
FrameDeltaFn g_origFrameDelta = nullptr;
patch::Detour32 g_setCutReferenceRateDetour;
SetCutReferenceRateFn g_origSetCutReferenceRate = nullptr;

uint64_t g_qpcFreq = 0ull;
const uint32_t* g_pacerInitFlags = nullptr;
const BYTE* const* g_pacerObjectGlobal = nullptr;
volatile LONGLONG* g_pacerTicksPerFrame = nullptr;
volatile LONGLONG* g_pacerSubThreshold = nullptr;

std::atomic_bool g_initialized{false};
std::atomic_bool g_standaloneActive{false};

bool g_hasPrevQpc = false;
uint64_t g_prevQpc = 0ull;
uint64_t g_tickRemainder = 0ull;

bool g_externalMenuSynced = false;
unsigned g_lastExternalSyncLimit = 0xFFFFFFFFu;
ULONGLONG g_nextExternalMenuCheckMs = 0ull;

uint32_t* __fastcall FrameDeltaHook(BYTE* self, void*, uint32_t* outTicks) {
    uint32_t* const result = g_origFrameDelta(self, outTicks);
    if (!self || !outTicks || g_qpcFreq == 0ull) return result;

    const uint64_t curQpc = *reinterpret_cast<const uint64_t*>(self + 0x30u);
    if (g_hasPrevQpc && curQpc > g_prevQpc) {
        const uint64_t elapsed = curQpc - g_prevQpc;
        const uint64_t numer =
            elapsed * static_cast<uint64_t>(kEngineTicksPerSecond) +
            g_tickRemainder;
        uint64_t ticks = numer / g_qpcFreq;
        g_tickRemainder = numer % g_qpcFreq;
        if (ticks == 0ull) ticks = 1ull;
        if (ticks > kMaxSimDeltaTicks) {
            ticks = kMaxSimDeltaTicks;
            g_tickRemainder = 0ull;
        }
        *outTicks = static_cast<uint32_t>(ticks);
    }
    g_prevQpc = curQpc;
    g_hasPrevQpc = true;
    return result;
}

// ActionScheduler (0xAB76E0) writes dword_2328980 = 300000 / FrameSource->rate.
// At 59.94/60 Hz that halves the tick step to 5005/5000 and doubles MotionAction
// SetBlendCurve startTime relative to MotionController's 30 Hz clock.
int __cdecl SetCutReferenceRateHook(float rate) {
    if (isfinite(rate) && rate > 50.0f) {
        rate *= 0.5f;
    }
    return g_origSetCutReferenceRate(rate);
}

void InstallCutReferenceRateFix(const ImageView& image) {
    const auto slice = image.At(
        kSetCutReferenceRateRva, sizeof(kSetCutReferenceRatePrefix));
    if (!slice ||
        memcmp(slice->data(), kSetCutReferenceRatePrefix,
               sizeof(kSetCutReferenceRatePrefix)) != 0) {
        return;
    }
    g_setCutReferenceRateDetour.Install(
        "lr-console-cut-reference-rate",
        const_cast<std::byte*>(slice->data()),
        reinterpret_cast<void*>(&SetCutReferenceRateHook),
        {reinterpret_cast<const std::byte*>(kSetCutReferenceRatePrefix),
         sizeof(kSetCutReferenceRatePrefix)},
        reinterpret_cast<void**>(&g_origSetCutReferenceRate));
}

void InstallHidRepeatFix(const ImageView& image) {
    const auto slice = image.At(kHidRepeatAddRva, kExpectedHidRepeatBytes.size());
    if (!slice) return;
    if (std::memcmp(slice->data(), kExpectedHidRepeatBytes.data(),
                    kExpectedHidRepeatBytes.size()) != 0) {
        return;
    }

    patch::Transaction tx(
        "lr-hid-repeat-timing",
        {const_cast<std::byte*>(slice->data()), kPatchedHidRepeatBytes.size()});
    if (tx.Add(0u,
               std::span<const std::byte>(kExpectedHidRepeatBytes.data(),
                                          kPatchedHidRepeatBytes.size()),
               kPatchedHidRepeatBytes)) {
        (void)tx.Apply();
    }
}

void MaintainStandaloneEngineUnlock() {
    if (!g_pacerInitFlags || !g_pacerObjectGlobal ||
        !g_pacerTicksPerFrame || !g_pacerSubThreshold ||
        g_qpcFreq == 0ull) {
        return;
    }

    const uint32_t initFlags = *g_pacerInitFlags;
    if ((initFlags & 1u) == 0u) return;

    // Keep the engine pacer at 1 ms so PaceFrame owns the cap without double-sleeping.
    uint64_t ticks = g_qpcFreq / 1000ull;
    if (ticks < 1ull) ticks = 1ull;
    const BYTE* const pacer = *g_pacerObjectGlobal;
    if (pacer) {
        const float num = *reinterpret_cast<const float*>(pacer + 0u);
        const float den = *reinterpret_cast<const float*>(pacer + 4u);
        if (num > 0.0f && den > 0.0f) {
            const int ratio = static_cast<int>(num / den + 0.5f);
            if (ratio >= 2) {
                ticks /= static_cast<uint64_t>(ratio);
                if (ticks < 1ull) ticks = 1ull;
            }
        }
    }

    const LONGLONG desiredTicks = static_cast<LONGLONG>(ticks);
    if (InterlockedCompareExchange64(g_pacerTicksPerFrame, 0ll, 0ll) !=
        desiredTicks) {
        InterlockedExchange64(g_pacerTicksPerFrame, desiredTicks);
        if ((initFlags & 2u) != 0u) {
            InterlockedExchange64(
                g_pacerSubThreshold, static_cast<LONGLONG>(ticks / 10ull));
        }
    }
}

BOOL CALLBACK InitializeOnce(PINIT_ONCE, PVOID, PVOID*) {
    if (CurrentProfile().title != Title::LightningReturns ||
        !Supports(Capability::FramePacing)) {
        return TRUE;
    }

    const auto image = ImageView::FromModule(GetModuleHandleW(nullptr));
    if (!image) return TRUE;

    LARGE_INTEGER freq{};
    if (!QueryPerformanceFrequency(&freq) || freq.QuadPart <= 0) {
        return TRUE;
    }
    g_qpcFreq = static_cast<uint64_t>(freq.QuadPart);

    InstallHidRepeatFix(*image);
    InstallCutReferenceRateFix(*image);

    const unsigned limit = settings::ActivePerformance().frameRateLimit;
    const auto frameDeltaSlice =
        image->At(kFrameDeltaRva, kExpectedFrameDeltaPrefix.size());
    if (!frameDeltaSlice) return TRUE;

    if (std::memcmp(frameDeltaSlice->data(), kExpectedFrameDeltaPrefix.data(),
                    kExpectedFrameDeltaPrefix.size()) != 0) {
        Log("LR frame pacing: external frame-delta hook at RVA 0x%08X; pacing on Present",
            kFrameDeltaRva);
        game::frame_pacing::state::ownershipActive.store(
            true, std::memory_order_release);
        game::frame_pacing::state::highRefreshPresentationActive.store(
            limit == 0u || limit > 60u, std::memory_order_release);
        g_initialized.store(true, std::memory_order_release);
        return TRUE;
    }

    const auto pacerObj = image->At(kPacerObjectGlobalRva, sizeof(BYTE*));
    const auto subThresh = image->At(kPacerSubThresholdRva, sizeof(LONGLONG));
    const auto ticksPerFrame = image->At(kPacerTicksPerFrameRva, sizeof(LONGLONG));
    const auto initFlags = image->At(kPacerInitFlagsRva, sizeof(uint32_t));
    if (!pacerObj || !subThresh || !ticksPerFrame || !initFlags) {
        return TRUE;
    }

    if (!g_frameDeltaDetour.Install(
            "lr-frame-delta",
            const_cast<std::byte*>(frameDeltaSlice->data()),
            reinterpret_cast<void*>(&FrameDeltaHook),
            kExpectedFrameDeltaPrefix,
            reinterpret_cast<void**>(&g_origFrameDelta))) {
        return TRUE;
    }

    g_pacerObjectGlobal =
        reinterpret_cast<const BYTE* const*>(pacerObj->data());
    g_pacerSubThreshold = reinterpret_cast<volatile LONGLONG*>(
        const_cast<std::byte*>(subThresh->data()));
    g_pacerTicksPerFrame = reinterpret_cast<volatile LONGLONG*>(
        const_cast<std::byte*>(ticksPerFrame->data()));
    g_pacerInitFlags = reinterpret_cast<const uint32_t*>(initFlags->data());

    g_standaloneActive.store(true, std::memory_order_release);
    game::frame_pacing::state::ownershipActive.store(
        true, std::memory_order_release);
    game::frame_pacing::state::highRefreshPresentationActive.store(
        limit == 0u || limit > 60u, std::memory_order_release);
    g_initialized.store(true, std::memory_order_release);
    return TRUE;
}

} // namespace

bool Initialize() {
    InitOnceExecuteOnce(&g_initOnce, &InitializeOnce, nullptr, nullptr);
    return g_initialized.load(std::memory_order_acquire);
}

void Pump() {
    if (!g_initialized.load(std::memory_order_acquire)) return;

    const unsigned limit = settings::ActivePerformance().frameRateLimit;
    game::frame_pacing::state::highRefreshPresentationActive.store(
        limit == 0u || limit > 60u, std::memory_order_release);

    if (g_standaloneActive.load(std::memory_order_acquire)) {
        if (g_frameDeltaDetour.IsInstalled()) {
            MaintainStandaloneEngineUnlock();
        }
        return;
    }

    const bool limitChanged = (limit != g_lastExternalSyncLimit);
    if (limitChanged) {
        g_lastExternalSyncLimit = limit;
        g_externalMenuSynced = false;
    }
    if (g_externalMenuSynced) return;

    const ULONGLONG now = GetTickCount64();
    if (limitChanged || now >= g_nextExternalMenuCheckMs) {
        g_nextExternalMenuCheckMs = now + 1500ull;
        g_externalMenuSynced =
            lr_native_menu_bridge::EnsureExternalFrameRateUnlimited();
    }
}

} // namespace novafix::game::lr_frame_pacing
