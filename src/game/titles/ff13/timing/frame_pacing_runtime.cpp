#include "game/titles/ff13/timing/frame_pacing_runtime.h"

#include "game/core/game_profile.h"
#include "game/core/image_view.h"
#include "game/shared/timing/frame_pacing.h"
#include "patch/detour32.h"
#include "patch/transaction.h"

#include <windows.h>

#include <math.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>

namespace novafix::game::ff13_frame_pacing_runtime {
namespace {

constexpr float kDisabledGamePacer = 250000.0f;
constexpr float kSteamFrameRate = 59.94006f;
constexpr float kConsoleFrameRate = 29.97003f;
constexpr float kRateTolerance = 0.001f;

constexpr uint32_t kStatePointerRva = 0x243E34Cu;
constexpr uint32_t kSetterRva = 0x00A8D65Fu;
constexpr uint32_t kFrameSourceGlobalRva = 0x243A1DCu;
constexpr uint32_t kFrameSourceVtableRva = 0x2223548u;
constexpr uint32_t kFrameSourceSetRateRva = 0x00A9B350u;

constexpr BYTE kSetterBytes[5]{0xF3, 0x0F, 0x11, 0x40, 0x04};
constexpr BYTE kNops[5]{0x90, 0x90, 0x90, 0x90, 0x90};
constexpr BYTE kFrameSourceSetRatePrefix[10]{
    0x55, 0x8B, 0xEC, 0x51, 0x89, 0x4D, 0xFC, 0x8B, 0x45, 0xFC,
};

struct FrameSource {
    void* vtable;
    float frameRate;
};

static_assert(sizeof(void*) == 4u);
static_assert(sizeof(float) == sizeof(LONG));
static_assert(offsetof(FrameSource, vtable) == 0x00u);
static_assert(offsetof(FrameSource, frameRate) == 0x04u);

using SetFrameRateFn = FrameSource* (__thiscall*)(FrameSource* self, float frameRate);

INIT_ONCE g_initializeOnce = INIT_ONCE_STATIC_INIT;
volatile LONG g_supported = 0;
volatile LONG g_setterPatched = 0;
float** g_frameStatePointer = nullptr;
std::byte* g_setterSite = nullptr;
FrameSource** g_frameSourceGlobal = nullptr;
void* g_frameSourceVtable = nullptr;
patch::Detour32 g_setFrameRateDetour;
SetFrameRateFn g_originalSetFrameRate = nullptr;

uint32_t FloatBits(float value) {
    uint32_t bits = 0;
    memcpy(&bits, &value, sizeof(bits));
    return bits;
}

void WriteFloat(float* address, float value) {
    LONG bits = 0;
    memcpy(&bits, &value, sizeof(bits));
    InterlockedExchange(reinterpret_cast<volatile LONG*>(address), bits);
}

bool SameFloat(float left, float right) {
    return FloatBits(left) == FloatBits(right);
}

bool IsSteamFrameRate(float rate) {
    return isfinite(rate) && fabsf(rate - kSteamFrameRate) <= kRateTolerance;
}

// Keep FrameSource at console 29.97 Hz while SwapManager stays uncapped.
// ActionScheduler (0xFFA1D0) writes dword_286DDBC = 300000 / FrameSource->frameRate;
// at 59.94 Hz that halves the tick step to 5005 and doubles MotionAction SetBlendCurve
// startTime relative to MotionController's 30 Hz clock, snapping native blends.
FrameSource* __fastcall SetFrameRateHook(FrameSource* self, void*, float frameRate) {
    if (self && self->vtable == g_frameSourceVtable && IsSteamFrameRate(frameRate)) {
        frameRate = kConsoleFrameRate;
    }
    return g_originalSetFrameRate(self, frameRate);
}

void EnforceConsoleFrameSourceRate() {
    FrameSource* const source = g_frameSourceGlobal ? *g_frameSourceGlobal : nullptr;
    if (source && source->vtable == g_frameSourceVtable &&
        IsSteamFrameRate(source->frameRate)) {
        WriteFloat(&source->frameRate, kConsoleFrameRate);
    }
}

BOOL CALLBACK InitializeImpl(PINIT_ONCE, PVOID, PVOID*) {
    const auto image = ImageView::FromModule(GetModuleHandleW(nullptr));
    if (CurrentProfile().title != Title::FinalFantasyXIII || !image ||
        !Supports(Capability::FramePacing)) {
        return TRUE;
    }

    const auto setterRange = image->At(kSetterRva, sizeof(kSetterBytes));
    const auto statePointerRange = image->At(kStatePointerRva, sizeof(float*));
    if (!setterRange || !statePointerRange ||
        memcmp(setterRange->data(), kSetterBytes, sizeof(kSetterBytes)) != 0) {
        return TRUE;
    }

    g_setterSite = const_cast<std::byte*>(setterRange->data());
    g_frameStatePointer = reinterpret_cast<float**>(
        const_cast<std::byte*>(statePointerRange->data()));

    const auto sourceGlobal = image->At(kFrameSourceGlobalRva, sizeof(FrameSource*));
    const auto sourceVtable = image->At(kFrameSourceVtableRva, sizeof(void*));
    const auto setRateRange = image->At(
        kFrameSourceSetRateRva, sizeof(kFrameSourceSetRatePrefix));
    if (sourceGlobal && sourceVtable && setRateRange &&
        memcmp(setRateRange->data(), kFrameSourceSetRatePrefix,
               sizeof(kFrameSourceSetRatePrefix)) == 0) {
        g_frameSourceGlobal = reinterpret_cast<FrameSource**>(
            const_cast<std::byte*>(sourceGlobal->data()));
        g_frameSourceVtable = const_cast<std::byte*>(sourceVtable->data());
        g_setFrameRateDetour.Install(
            "ff13-console-frame-source-rate",
            const_cast<std::byte*>(setRateRange->data()),
            reinterpret_cast<void*>(&SetFrameRateHook),
            {reinterpret_cast<const std::byte*>(kFrameSourceSetRatePrefix),
             sizeof(kFrameSourceSetRatePrefix)},
            reinterpret_cast<void**>(&g_originalSetFrameRate));
        EnforceConsoleFrameSourceRate();
    }

    InterlockedExchange(&g_supported, 1);
    return TRUE;
}

bool Activate() {
    if (!InterlockedCompareExchange(&g_supported, 0, 0) || !g_frameStatePointer) {
        return false;
    }
    float* const state = *g_frameStatePointer;
    if (!state) return false;

    if (!InterlockedCompareExchange(&g_setterPatched, 0, 0)) {
        patch::Transaction tx(
            "disable-game-frame-pacer",
            {g_setterSite, sizeof(kSetterBytes)});
        if (!tx.Add(0u,
                    {reinterpret_cast<const std::byte*>(kSetterBytes), sizeof(kSetterBytes)},
                    {reinterpret_cast<const std::byte*>(kNops), sizeof(kNops)})) {
            InterlockedExchange(&g_supported, 0);
            return false;
        }
        const patch::ApplyStatus status = tx.Apply();
        if (status != patch::ApplyStatus::Applied &&
            status != patch::ApplyStatus::AlreadyApplied) {
            InterlockedExchange(&g_supported, 0);
            return false;
        }
        InterlockedExchange(&g_setterPatched, 1);
    }

    WriteFloat(state, kDisabledGamePacer);
    WriteFloat(state + 1, kDisabledGamePacer);
    EnforceConsoleFrameSourceRate();
    frame_pacing::state::ownershipActive.store(true, std::memory_order_release);
    return true;
}

} // namespace

bool Initialize() {
    InitOnceExecuteOnce(&g_initializeOnce, &InitializeImpl, nullptr, nullptr);
    return InterlockedCompareExchange(&g_supported, 0, 0) != 0;
}

void Pump() {
    if (!InterlockedCompareExchange(&g_supported, 0, 0)) return;

    EnforceConsoleFrameSourceRate();

    if (!frame_pacing::state::ownershipActive.load(std::memory_order_acquire)) {
        Activate();
        return;
    }

    float* const state = g_frameStatePointer ? *g_frameStatePointer : nullptr;
    if (!state) {
        frame_pacing::state::ownershipActive.store(false, std::memory_order_release);
        return;
    }

    if (!SameFloat(state[0], kDisabledGamePacer)) {
        WriteFloat(state, kDisabledGamePacer);
    }
    if (!SameFloat(state[1], kDisabledGamePacer)) {
        WriteFloat(state + 1, kDisabledGamePacer);
    }
}

} // namespace novafix::game::ff13_frame_pacing_runtime
