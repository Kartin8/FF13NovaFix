#include "game/titles/ff13_2/timing/frame_pacing_runtime.h"

#include "diagnostics/hook_profiler.h"
#include "game/core/game_profile.h"
#include "game/core/image_view.h"
#include "game/shared/timing/frame_pacing.h"
#include "overlay/overlay.h"
#include "patch/detour32.h"
#include "patch/relative_branch.h"
#include "patch/transaction.h"
#include "performance/frame_limiter.h"
#include "performance/frame_metrics.h"
#include "settings/performance_settings.h"

#include <windows.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <bit>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <limits>
#include <memory>
#include <optional>
#include <span>

namespace novafix::game::xiii2_frame_pacing_runtime {
namespace {

constexpr std::uint32_t kStatePointerRva = 0x4D67208u;
constexpr std::uint32_t kSetterRva = 0x802610u;
constexpr std::uint32_t kDeltaRva = 0x802660u;
constexpr std::uint32_t kFrameSignalRva = 0x6417E0u;
constexpr std::uint32_t kWaitSiteRva = 0x8027DAu;
constexpr std::uint32_t kWaitCallOffset = 3u;
constexpr std::uint32_t kWaitForSingleObjectIatRva = 0x9500E8u;
constexpr std::uint32_t kGameMainPointerRva = 0x1FABAA8u;
constexpr std::uint32_t kGameMainVtableRva = 0x9546F0u;
constexpr std::uint32_t kFrameSourceVtableRva = 0x1ED86E8u;
constexpr std::uint32_t kMovieOpenRva = 0x6204D0u;
constexpr std::uint32_t kVeffUpdateRva = 0x4DEAC0u;
constexpr std::uint32_t kScriptTickUpdateRva = 0x4FE9D0u;
constexpr std::uint32_t kSceneTickUpdateRva = 0x152360u;
constexpr std::uint32_t kSceneMasterClockRva = 0x1DA090u;

constexpr std::array<std::uint8_t, 14> kSetterPrefix{
    0xF3, 0x0F, 0x10, 0x44, 0x24, 0x04, 0xF3,
    0x0F, 0x11, 0x41, 0x04, 0xC2, 0x04, 0x00,
};
constexpr std::array<std::uint8_t, 9> kDeltaPrefix{
    0x8D, 0x51, 0x2C, 0x56, 0xB8, 0x01, 0x00, 0x00, 0x00,
};
constexpr std::array<std::uint8_t, 5> kFrameSignalPrefix{
    0xE9, 0x8B, 0xB4, 0x1D, 0x00,
};

// Redirect callers because C02660 retries into its own prologue.
constexpr std::array<patch::RelativeCallSite, 4> kDeltaCallSites{{
    {0x8043C2u, {0xE8, 0x99, 0xE2, 0xFF, 0xFF}},
    {0x804400u, {0xE8, 0x5B, 0xE2, 0xFF, 0xFF}},
    {0x804E8Au, {0xE8, 0xD1, 0xD7, 0xFF, 0xFF}},
    {0x8050EAu, {0xE8, 0x71, 0xD5, 0xFF, 0xFF}},
}};

// Wait between the render-ring drain and simulation-delta read.
constexpr std::array<patch::RelativeCallSite, 2> kFrameSignalCallSites{{
    {0x804E7Au, {0xE8, 0x61, 0xC9, 0xE3, 0xFF}},
    {0x8050DAu, {0xE8, 0x01, 0xC7, 0xE3, 0xFF}},
}};

// 6A FF (push INFINITE), 50 (push eax), FF 15 <WaitForSingleObject IAT>
constexpr std::array<std::uint8_t, 5> kWaitSitePrefix{
    0x6A, 0xFF, 0x50, 0xFF, 0x15,
};
constexpr std::size_t kWaitSiteSize = 9u;
constexpr std::size_t kWaitCallSize = 6u;
constexpr std::array<std::uint8_t, 8> kMovieOpenPrefix{
    0x83, 0xEC, 0x20, 0x53, 0x56, 0x8B, 0xF1, 0x57,
};
constexpr std::array<std::uint8_t, 7> kVeffUpdatePrefix{
    0xD9, 0x44, 0x24, 0x04, 0x83, 0xEC, 0x50,
};
constexpr std::array<std::uint8_t, 9> kScriptTickUpdatePrefix{
    0x8B, 0x4C, 0x24, 0x04, 0xB8, 0xB5, 0x81, 0x4E, 0x1B,
};
constexpr std::array<std::uint8_t, 9> kSceneTickUpdatePrefix{
    0x83, 0xEC, 0x10, 0x55, 0x8B, 0x6C, 0x24, 0x18, 0x56,
};
constexpr std::array<std::uint8_t, 9> kSceneMasterClockPrefix{
    0x83, 0xEC, 0x08, 0x53, 0x55, 0x8B, 0x6C, 0x24, 0x14,
};
constexpr char kMenuHighlightResource[] = "m_remenu_con";

using SetFrameRateFn = void (__thiscall*)(void* state, float frameRate);
using ReadDeltaFn = std::uint32_t* (__thiscall*)(void* state,
                                                 std::uint32_t* output);
using FrameSignalFn = void (__cdecl*)();
using MovieOpenFn = void (__thiscall*)(
    void* player, std::uint32_t source, std::uint32_t path,
    std::uint32_t pathSize, std::uint8_t memorySource, std::uint8_t loop,
    std::uint32_t audioTrack, std::uint32_t rangeStartLow,
    std::uint32_t rangeStartHigh, std::uint32_t rangeEndLow,
    std::uint32_t rangeEndHigh);
using VeffUpdateFn = int (__thiscall*)(void* effect,
                                      float deltaMilliseconds);
using ScriptTickUpdateFn = int (__cdecl*)(int ticks);
using SceneTickUpdateFn = int (__thiscall*)(void* self, int* deltaTicks);
using WaitForSingleObjectFn = DWORD (WINAPI*)(HANDLE, DWORD);

INIT_ONCE g_initializeOnce = INIT_ONCE_STATIC_INIT;
std::atomic_bool g_supported{};
float** g_frameStatePointer{};
float* g_frameState{};
void** g_gameMainPointer{};
void* g_gameMainVtable{};
void* g_frameSourceVtable{};
std::uintptr_t g_imageBegin{};
std::uintptr_t g_imageEnd{};
float* g_changedFrameSourceRate{};
float g_originalFrameSourceRate{};
float g_appliedFrameSourceRate{};
std::unique_ptr<patch::Transaction> g_waitPatch;
std::unique_ptr<patch::Transaction> g_deltaCallsPatch;
std::unique_ptr<patch::Transaction> g_frameSignalCallsPatch;
patch::Detour32 g_setterDetour;
patch::Detour32 g_movieOpenDetour;
patch::Detour32 g_veffUpdateDetour;
patch::Detour32 g_scriptTickUpdateDetour;
patch::Detour32 g_sceneTickUpdateDetour;
patch::Detour32 g_sceneMasterClockDetour;
SetFrameRateFn g_originalSetter{};
ReadDeltaFn g_originalReadDelta{};
FrameSignalFn g_originalFrameSignal{};
MovieOpenFn g_originalMovieOpen{};
VeffUpdateFn g_originalVeffUpdate{};
ScriptTickUpdateFn g_originalScriptTickUpdate{};
SceneTickUpdateFn g_originalSceneTickUpdate{};
SceneTickUpdateFn g_originalSceneMasterClock{};
WaitForSingleObjectFn const* g_waitIatSlot{};
std::atomic_bool g_movieOpenPending{};
std::atomic<void*> g_pendingMoviePlayer{};
std::atomic_bool g_movieOpenInFlight{false};
std::atomic_uint32_t g_deltaGeneration{1u};
thread_local std::uint32_t g_seenDeltaGeneration{};
thread_local LARGE_INTEGER g_lastPresentationCounter{};
thread_local double g_tickRemainder{};
struct SubMsCarry {
    int remainder{};
    std::uint32_t generation{};
};

thread_local SubMsCarry g_scriptTickCarry{};
thread_local SubMsCarry g_sceneTickCarry{};
thread_local SubMsCarry g_sceneMasterClockCarry{};
LARGE_INTEGER g_counterFrequency{};
SRWLOCK g_stateLock = SRWLOCK_INIT;

float AdjustedFrameSourceRate(float requestedRate, std::int32_t gameMode,
                              bool enabled, std::uint32_t configuredLimit) {
    constexpr float kSteamNormalRate = 59.94006f;
    constexpr float kXboxNormalRate = 29.97003f;
    constexpr float kRateTolerance = 0.001f;
    const bool supportedProfile = configuredLimit == 0u || configuredLimit >= 30u;
    if (!enabled || !supportedProfile || gameMode != 1 ||
        !std::isfinite(requestedRate) ||
        std::fabs(requestedRate - kSteamNormalRate) > kRateTolerance) {
        return requestedRate;
    }
    return kXboxNormalRate;
}

bool CanDecouplePresentation(std::int32_t gameMode) {
    return gameMode >= 0 && gameMode <= 2;
}

std::uint32_t WallDeltaTicks(std::uint64_t elapsedCounter,
                             std::uint64_t counterFrequency,
                             double& remainder) {
    constexpr double kEngineTicksPerSecond = 300000.0;
    if (!counterFrequency) return 1u;
    const double total =
        static_cast<double>(elapsedCounter) * kEngineTicksPerSecond /
        static_cast<double>(counterFrequency) + remainder;
    const double rounded = std::round(total);
    const double bounded = std::clamp(
        rounded, 1.0,
        static_cast<double>((std::numeric_limits<std::uint32_t>::max)()));
    remainder = (rounded == bounded) ? (total - rounded) : 0.0;
    return static_cast<std::uint32_t>(bounded);
}

void WriteFloat(float* address, float value) {
    const LONG bits = std::bit_cast<LONG>(value);
    InterlockedExchange(reinterpret_cast<volatile LONG*>(address), bits);
}

bool SameFloat(float left, float right) {
    return std::bit_cast<std::uint32_t>(left) ==
        std::bit_cast<std::uint32_t>(right);
}

struct FrameSourceView {
    void* object{};
    float* rate{};
    std::int32_t mode{};
};

struct FrameSourceCache {
    void* gameMain{};
    void* source{};
    float* rate{};
    std::int32_t* mode{};
    bool valid{};
};

thread_local FrameSourceCache g_frameSourceCache{};

std::optional<FrameSourceView> CurrentFrameSource() {
    if (!g_gameMainPointer || !g_gameMainVtable || !g_frameSourceVtable) {
        return std::nullopt;
    }
    void* gameMain = *g_gameMainPointer;
    FrameSourceCache& cache = g_frameSourceCache;
    if (cache.gameMain != gameMain || !cache.valid) {
        cache = {};
        cache.gameMain = gameMain;
        if (!gameMain) return std::nullopt;

        auto* bytes = static_cast<std::byte*>(gameMain);
        void* source = bytes + 8u;
        auto* rate = reinterpret_cast<float*>(bytes + 12u);
        auto* mode = reinterpret_cast<std::int32_t*>(bytes + 748u);
        if (*reinterpret_cast<void**>(gameMain) != g_gameMainVtable ||
            *reinterpret_cast<void**>(source) != g_frameSourceVtable) {
            return std::nullopt;
        }
        cache.source = source;
        cache.rate = rate;
        cache.mode = mode;
        cache.valid = true;
    }
    return FrameSourceView{cache.source, cache.rate, *cache.mode};
}

void RememberFrameSourceChange(float* rate, float original) {
    if (g_changedFrameSourceRate != rate) {
        g_changedFrameSourceRate = rate;
        g_originalFrameSourceRate = original;
    }
}

void ForgetFrameSourceChange() {
    g_changedFrameSourceRate = nullptr;
    g_originalFrameSourceRate = 0.0f;
    g_appliedFrameSourceRate = 0.0f;
}

void RestoreFrameSource() {
    float* rate = g_changedFrameSourceRate;
    if (rate && SameFloat(*rate, g_appliedFrameSourceRate)) {
        WriteFloat(rate, g_originalFrameSourceRate);
    }
    ForgetFrameSourceChange();
}

void ClearMovieOpenPending() {
    g_movieOpenPending.store(false, std::memory_order_release);
    g_pendingMoviePlayer.store(nullptr, std::memory_order_release);
}

bool IsMovieOpenPending() {
    if (g_movieOpenInFlight.load(std::memory_order_acquire)) return true;
    if (!g_movieOpenPending.load(std::memory_order_acquire)) return false;
    const auto* player = static_cast<const std::byte*>(
        g_pendingMoviePlayer.load(std::memory_order_acquire));
    constexpr std::size_t kOpenAcceptedOffset = 205u;
    constexpr std::size_t kFirstFrameReadyOffset = 206u;
    if (!player) {
        ClearMovieOpenPending();
        return false;
    }
    const auto* state =
        reinterpret_cast<const volatile std::uint8_t*>(player);
    if (!state[kOpenAcceptedOffset] || state[kFirstFrameReadyOffset]) {
        ClearMovieOpenPending();
        return false;
    }
    return true;
}

void ApplyFrameSourcePolicy(
    const settings::PerformanceSettings& settings,
    bool& presentationMode) {
    presentationMode = false;
    const auto source = CurrentFrameSource();
    if (!source) return;
    presentationMode = CanDecouplePresentation(source->mode);
    const bool ownsCurrentSource =
        g_changedFrameSourceRate == source->rate;
    const float original = ownsCurrentSource
        ? g_originalFrameSourceRate : *source->rate;
    const float adjusted = AdjustedFrameSourceRate(
        original, source->mode, settings.highFpsCorrectness,
        settings.frameRateLimit);
    if (ownsCurrentSource && SameFloat(adjusted, original)) {
        // Movie mode must keep its native rate.
        if (source->mode == 1) RestoreFrameSource();
        else ForgetFrameSourceChange();
        return;
    }
    if (!SameFloat(adjusted, *source->rate)) {
        RememberFrameSourceChange(source->rate, *source->rate);
        g_appliedFrameSourceRate = adjusted;
        WriteFloat(source->rate, adjusted);
    }
}

void __fastcall SetFrameRateHook(
    void* state, void*, float frameRate) {
    NOVAFIX_PROFILE_NAMED_SCOPE(
        hookTiming, "hook.ff13-2.frame-rate-setter-total");
    SetFrameRateFn original = g_originalSetter;
    if (!original) return;

    const settings::PerformanceSettings settings =
        settings::ActivePerformance();
    float forwardedRate = frameRate;
    AcquireSRWLockExclusive(&g_stateLock);
    const auto source = CurrentFrameSource();
    if (source && state == source->object) {
        const bool ownsCurrentSource =
            g_changedFrameSourceRate == source->rate;
        const float requested = ownsCurrentSource && source->mode == 1 &&
            SameFloat(frameRate, g_appliedFrameSourceRate)
            ? g_originalFrameSourceRate : frameRate;
        const float adjusted = AdjustedFrameSourceRate(
            requested, source->mode, settings.highFpsCorrectness,
            settings.frameRateLimit);
        if (!SameFloat(adjusted, requested)) {
            RememberFrameSourceChange(source->rate, requested);
            g_appliedFrameSourceRate = adjusted;
        } else if (ownsCurrentSource) {
            ForgetFrameSourceChange();
        }
        forwardedRate = adjusted;
    }
    ReleaseSRWLockExclusive(&g_stateLock);
    original(state, forwardedRate);
}

void __fastcall MovieOpenHook(
    void* player, void*, std::uint32_t source, std::uint32_t path,
    std::uint32_t pathSize, std::uint8_t memorySource, std::uint8_t loop,
    std::uint32_t audioTrack, std::uint32_t rangeStartLow,
    std::uint32_t rangeStartHigh, std::uint32_t rangeEndLow,
    std::uint32_t rangeEndHigh) {
    NOVAFIX_PROFILE_NAMED_SCOPE(
        hookTiming, "hook.ff13-2.movie-open-total");
    MovieOpenFn original = g_originalMovieOpen;
    if (!original) return;

    const auto* bytes = static_cast<const std::byte*>(player);
    constexpr std::size_t kPlayerActiveOffset = 204u;
    constexpr std::size_t kOpenAcceptedOffset = 205u;
    constexpr std::size_t kFirstFrameReadyOffset = 206u;
    const bool wasInactive = bytes &&
        !*reinterpret_cast<const std::uint8_t*>(bytes + kPlayerActiveOffset);
    if (wasInactive) {
        g_movieOpenInFlight.store(true, std::memory_order_release);
    }
    original(player, source, path, pathSize, memorySource, loop, audioTrack,
             rangeStartLow, rangeStartHigh, rangeEndLow, rangeEndHigh);
    if (wasInactive) {
        const auto* state =
            reinterpret_cast<const volatile std::uint8_t*>(bytes);
        if (state[kOpenAcceptedOffset] && !state[kFirstFrameReadyOffset]) {
            g_pendingMoviePlayer.store(player, std::memory_order_release);
            g_movieOpenPending.store(true, std::memory_order_release);
        } else {
            ClearMovieOpenPending();
        }
        g_movieOpenInFlight.store(false, std::memory_order_release);
    }
}

bool IsMenuHighlightEffect(const void* effect) {
    constexpr std::size_t kHandleOffset = 244u;
    constexpr std::size_t kResourceNameOffset = 252u;
    if (!effect) return false;
    const auto* bytes = static_cast<const std::byte*>(effect);
    // sub_8DE9A0 leaves +252 uninitialized until sub_8DEA60 binds +244.
    if (*reinterpret_cast<const std::int32_t*>(bytes + kHandleOffset) == -1) {
        return false;
    }
    const auto resourceAddr = reinterpret_cast<std::uintptr_t>(
        *reinterpret_cast<const char* const*>(bytes + kResourceNameOffset));
    if (resourceAddr < g_imageBegin || resourceAddr >= g_imageEnd ||
        g_imageEnd - resourceAddr < sizeof(kMenuHighlightResource)) {
        return false;
    }
    return std::memcmp(reinterpret_cast<const char*>(resourceAddr),
                       kMenuHighlightResource,
                       sizeof(kMenuHighlightResource)) == 0;
}

int __fastcall VeffUpdateHook(
    void* effect, void*, float deltaMilliseconds) {
    NOVAFIX_PROFILE_NAMED_SCOPE(
        hookTiming, "hook.ff13-2.veff-update-total");
    VeffUpdateFn original = g_originalVeffUpdate;
    if (!original) return 0;
    const std::uint32_t wallTicks =
        frame_pacing::state::appliedPresentationDeltaTicks.load(
            std::memory_order_acquire);
    const bool highRefreshActive =
        frame_pacing::state::highRefreshPresentationActive.load(
            std::memory_order_acquire);
    if (highRefreshActive && wallTicks != 0u &&
        IsMenuHighlightEffect(effect)) {
        constexpr float kEngineTicksPerMillisecond = 300.0f;
        deltaMilliseconds =
            static_cast<float>(wallTicks) / kEngineTicksPerMillisecond;
    }
    return original(effect, deltaMilliseconds);
}

// carries sub-ms (300-tick) remainder across frames so integer `ticks / 300`
// consumers don't lose time or stall at high fps.
int CarrySubMsTicks(int ticks, SubMsCarry& carry, int zeroFallback) {
    const std::uint32_t generation =
        g_deltaGeneration.load(std::memory_order_acquire);
    if (carry.generation != generation) {
        carry.generation = generation;
        carry.remainder = 0;
    }
    if (!frame_pacing::state::highRefreshPresentationActive.load(
            std::memory_order_acquire) || ticks <= 0) {
        carry.remainder = 0;
        return ticks;
    }
    constexpr int kTicksPerMs = 300;
    if (ticks > (std::numeric_limits<int>::max)() - kTicksPerMs) {
        carry.remainder = 0;
        return ticks;
    }
    const int total = ticks + carry.remainder;
    const int wholeMs = total / kTicksPerMs;
    carry.remainder = total % kTicksPerMs;
    return wholeMs > 0 ? (wholeMs * kTicksPerMs) : zeroFallback;
}

int __cdecl ScriptTickUpdateHook(int ticks) {
    ScriptTickUpdateFn original = g_originalScriptTickUpdate;
    if (!original) return 1;
    return original(CarrySubMsTicks(ticks, g_scriptTickCarry, 0));
}

int __fastcall SceneTickUpdateHook(void* self, void*, int* deltaTicks) {
    SceneTickUpdateFn original = g_originalSceneTickUpdate;
    if (!original) return 0;
    if (!deltaTicks) {
        g_sceneTickCarry.remainder = 0;
        return original(self, nullptr);
    }
    int quantized = CarrySubMsTicks(*deltaTicks, g_sceneTickCarry, 0);
    return original(self, &quantized);
}

int __fastcall SceneMasterClockHook(void* self, void*, int* deltaTicks) {
    SceneTickUpdateFn original = g_originalSceneMasterClock;
    if (!original) return 0;
    if (!deltaTicks) {
        g_sceneMasterClockCarry.remainder = 0;
        return original(self, nullptr);
    }
    // keep > 0 when input > 0 so sub_5DA090 stays on its active branch
    int quantized = CarrySubMsTicks(*deltaTicks, g_sceneMasterClockCarry, 1);
    return original(self, &quantized);
}

DWORD WINAPI RenderWaitHook(HANDLE handle, DWORD milliseconds) {
    // 0-ms poll consumes the 29.97 Hz event in high-refresh mode without
    // modifying .text at runtime or sleeping 1 ms per frame.
    const DWORD timeout =
        frame_pacing::state::highRefreshPresentationActive.load(
            std::memory_order_acquire)
            ? 0u : milliseconds;
    WaitForSingleObjectFn const wait =
        g_waitIatSlot ? *g_waitIatSlot : &WaitForSingleObject;
    return wait(handle, timeout);
}

void __cdecl FrameSignalWithPacingHook() {
    NOVAFIX_PROFILE_NAMED_SCOPE(
        hookTiming, "hook.ff13-2.game-boundary-pacing-total");
    if (frame_pacing::state::gameBoundaryPacingActive.load(
            std::memory_order_acquire)) {
        performance::PaceFrame(
            overlay::PresentationWindow(),
            performance::ObservedRefreshRate(),
            performance::FramePacingSite::Xiii2GameBoundary);
    }
    FrameSignalFn original = g_originalFrameSignal;
    if (original) original();
}

std::uint32_t* __fastcall ReadDeltaHook(
    void* state, void*, std::uint32_t* output) {
    NOVAFIX_PROFILE_NAMED_SCOPE(
        hookTiming, "hook.ff13-2.read-delta-total");
    ReadDeltaFn original = g_originalReadDelta;
    if (!original) return output;
    std::uint32_t* result = original(state, output);
    if (!result || result != output) return result;

    const std::uint32_t rawTicks = *result;
    std::uint32_t appliedTicks = rawTicks;
    if (frame_pacing::state::ownershipActive.load(
            std::memory_order_acquire)) {
        const std::uint32_t generation =
            g_deltaGeneration.load(std::memory_order_acquire);
        if (g_seenDeltaGeneration != generation) {
            g_lastPresentationCounter.QuadPart = 0;
            g_tickRemainder = 0.0;
            g_seenDeltaGeneration = generation;
        }
        if (frame_pacing::state::highRefreshPresentationActive.load(
                std::memory_order_acquire)) {
            LARGE_INTEGER now{};
            if (QueryPerformanceCounter(&now)) {
                if (g_lastPresentationCounter.QuadPart != 0 &&
                    now.QuadPart > g_lastPresentationCounter.QuadPart) {
                    appliedTicks = WallDeltaTicks(
                        static_cast<std::uint64_t>(
                            now.QuadPart -
                            g_lastPresentationCounter.QuadPart),
                        static_cast<std::uint64_t>(
                            g_counterFrequency.QuadPart),
                        g_tickRemainder);
                    *result = appliedTicks;
                }
                g_lastPresentationCounter = now;
            }
        } else {
            g_lastPresentationCounter.QuadPart = 0;
            g_tickRemainder = 0.0;
        }
    }
    frame_pacing::state::appliedPresentationDeltaTicks.store(
        appliedTicks, std::memory_order_release);
    return result;
}

std::unique_ptr<patch::Transaction> InstallCallRedirects(
    const ImageView& image, const char* name,
    std::span<const patch::RelativeCallSite> sites, const void* hook) {
    if (sites.empty()) return nullptr;
    const std::uint32_t firstRva = sites.front().rva;
    const std::uint32_t lastRva = sites.back().rva;
    const std::size_t regionSize =
        static_cast<std::size_t>(lastRva - firstRva) + 5u;
    const auto region = image.At(firstRva, regionSize);
    if (!region) return nullptr;
    std::byte* regionBase = const_cast<std::byte*>(region->data());

    auto transaction = std::make_unique<patch::Transaction>(
        name, std::span<std::byte>(regionBase, regionSize),
        patch::registry::Kind::Detour);
    for (const patch::RelativeCallSite& site : sites) {
        const auto callRange = image.At(site.rva, site.expected.size());
        if (!callRange ||
            std::memcmp(callRange->data(), site.expected.data(),
                        site.expected.size()) != 0) {
            return nullptr;
        }
        std::byte* call = const_cast<std::byte*>(callRange->data());
        const auto replacement = patch::EncodeRelativeCall32(
            reinterpret_cast<std::uintptr_t>(call),
            reinterpret_cast<std::uintptr_t>(hook));
        if (!replacement ||
            !transaction->Add(
                site.rva - firstRva,
                std::as_bytes(std::span{site.expected}), *replacement)) {
            return nullptr;
        }
    }
    if (transaction->Apply() != patch::ApplyStatus::Applied) return nullptr;
    return transaction;
}

void RollBackInstallation() {
    frame_pacing::state::gameBoundaryPacingActive.store(
        false, std::memory_order_release);
    g_sceneMasterClockDetour.RevertAndClear(g_originalSceneMasterClock);
    g_sceneTickUpdateDetour.RevertAndClear(g_originalSceneTickUpdate);
    g_scriptTickUpdateDetour.RevertAndClear(g_originalScriptTickUpdate);
    g_veffUpdateDetour.RevertAndClear(g_originalVeffUpdate);
    g_movieOpenDetour.RevertAndClear(g_originalMovieOpen);
    if (g_waitPatch) {
        g_waitPatch->Revert();
        g_waitPatch.reset();
        g_waitIatSlot = nullptr;
    }
    if (g_frameSignalCallsPatch) {
        g_frameSignalCallsPatch->Revert();
        g_frameSignalCallsPatch.reset();
        g_originalFrameSignal = nullptr;
    }
    if (g_deltaCallsPatch) {
        g_deltaCallsPatch->Revert();
        g_deltaCallsPatch.reset();
        g_originalReadDelta = nullptr;
    }
    g_setterDetour.RevertAndClear(g_originalSetter);
}

BOOL CALLBACK InitializeImpl(PINIT_ONCE, PVOID, PVOID*) {
    const auto image = ImageView::FromModule(GetModuleHandleW(nullptr));
    if (CurrentProfile().title != Title::FinalFantasyXIII2 || !image ||
        !Supports(Capability::FramePacing)) {
        return TRUE;
    }

    const auto imageBytes = image->Bytes();
    g_imageBegin = reinterpret_cast<std::uintptr_t>(imageBytes.data());
    g_imageEnd = g_imageBegin + imageBytes.size();

    const auto setter = image->At(kSetterRva, kSetterPrefix.size());
    const auto statePointer = image->At(kStatePointerRva, sizeof(float*));
    const auto delta = image->At(kDeltaRva, kDeltaPrefix.size());
    const auto frameSignal = image->At(
        kFrameSignalRva, kFrameSignalPrefix.size());
    const auto waitSite = image->At(kWaitSiteRva, kWaitSiteSize);
    const auto waitIatAddress = image->Address32(
        kWaitForSingleObjectIatRva, sizeof(void*));
    const auto gameMainPointer = image->At(
        kGameMainPointerRva, sizeof(void*));
    const auto gameMainVtable = image->At(
        kGameMainVtableRva, sizeof(void*));
    const auto frameSourceVtable = image->At(
        kFrameSourceVtableRva, sizeof(void*));
    const auto movieOpen = image->At(kMovieOpenRva, kMovieOpenPrefix.size());
    const auto veffUpdate = image->At(kVeffUpdateRva, kVeffUpdatePrefix.size());
    const auto scriptTickUpdate = image->At(
        kScriptTickUpdateRva, kScriptTickUpdatePrefix.size());
    const auto sceneTickUpdate = image->At(
        kSceneTickUpdateRva, kSceneTickUpdatePrefix.size());
    const auto sceneMasterClock = image->At(
        kSceneMasterClockRva, kSceneMasterClockPrefix.size());
    std::array<std::byte, kWaitSiteSize> expectedWaitSite{};
    if (waitIatAddress) {
        std::memcpy(expectedWaitSite.data(), kWaitSitePrefix.data(),
                    kWaitSitePrefix.size());
        std::memcpy(expectedWaitSite.data() + kWaitSitePrefix.size(),
                    &*waitIatAddress, sizeof(*waitIatAddress));
    }
    if (!setter || !statePointer || !delta || !frameSignal || !waitSite ||
        !waitIatAddress ||
        !gameMainPointer || !gameMainVtable || !frameSourceVtable ||
        !movieOpen || !veffUpdate || !scriptTickUpdate || !sceneTickUpdate ||
        !sceneMasterClock ||
        std::memcmp(setter->data(), kSetterPrefix.data(),
                    kSetterPrefix.size()) != 0 ||
        std::memcmp(delta->data(), kDeltaPrefix.data(),
                    kDeltaPrefix.size()) != 0 ||
        std::memcmp(frameSignal->data(), kFrameSignalPrefix.data(),
                    kFrameSignalPrefix.size()) != 0 ||
        std::memcmp(waitSite->data(), expectedWaitSite.data(),
                    expectedWaitSite.size()) != 0 ||
        std::memcmp(movieOpen->data(), kMovieOpenPrefix.data(),
                    kMovieOpenPrefix.size()) != 0 ||
        std::memcmp(veffUpdate->data(), kVeffUpdatePrefix.data(),
                    kVeffUpdatePrefix.size()) != 0 ||
        std::memcmp(scriptTickUpdate->data(), kScriptTickUpdatePrefix.data(),
                    kScriptTickUpdatePrefix.size()) != 0 ||
        std::memcmp(sceneTickUpdate->data(), kSceneTickUpdatePrefix.data(),
                    kSceneTickUpdatePrefix.size()) != 0 ||
        std::memcmp(sceneMasterClock->data(), kSceneMasterClockPrefix.data(),
                    kSceneMasterClockPrefix.size()) != 0) {
        return TRUE;
    }

    bool installed = g_setterDetour.Install(
        "ff13-2-frame-limit-policy",
        const_cast<std::byte*>(setter->data()),
        reinterpret_cast<void*>(&SetFrameRateHook),
        std::as_bytes(std::span{kSetterPrefix}),
        reinterpret_cast<void**>(&g_originalSetter));
    if (installed) {
        g_originalReadDelta = reinterpret_cast<ReadDeltaFn>(
            const_cast<std::byte*>(delta->data()));
        g_deltaCallsPatch = InstallCallRedirects(
            *image, "ff13-2-stable-delta-call-sites", kDeltaCallSites,
            reinterpret_cast<const void*>(&ReadDeltaHook));
        installed = g_deltaCallsPatch != nullptr;
        if (!installed) g_originalReadDelta = nullptr;
    }
    if (installed) {
        g_originalFrameSignal = reinterpret_cast<FrameSignalFn>(
            const_cast<std::byte*>(frameSignal->data()));
        g_frameSignalCallsPatch = InstallCallRedirects(
            *image, "ff13-2-store-style-game-boundary-pacing",
            kFrameSignalCallSites,
            reinterpret_cast<const void*>(&FrameSignalWithPacingHook));
        installed = g_frameSignalCallsPatch != nullptr;
        if (!installed) g_originalFrameSignal = nullptr;
    }
    if (installed) {
        std::byte* const waitCall =
            const_cast<std::byte*>(waitSite->data()) + kWaitCallOffset;
        const auto relCall = patch::EncodeRelativeCall32(
            reinterpret_cast<std::uintptr_t>(waitCall),
            reinterpret_cast<std::uintptr_t>(&RenderWaitHook));
        if (relCall) {
            std::array<std::byte, kWaitCallSize> replacement{};
            std::memcpy(replacement.data(), relCall->data(), relCall->size());
            replacement[5] = std::byte{0x90}; // nop
            g_waitIatSlot = reinterpret_cast<WaitForSingleObjectFn const*>(
                static_cast<std::uintptr_t>(*waitIatAddress));
            g_waitPatch = std::make_unique<patch::Transaction>(
                "ff13-2-high-refresh-render-wait",
                std::span<std::byte>(waitCall, kWaitCallSize),
                patch::registry::Kind::Detour);
            const std::span<const std::byte> expectedCall(
                expectedWaitSite.data() + kWaitCallOffset, kWaitCallSize);
            installed = g_waitPatch->Add(0u, expectedCall, replacement) &&
                g_waitPatch->Apply() == patch::ApplyStatus::Applied;
            if (!installed) {
                g_waitPatch.reset();
                g_waitIatSlot = nullptr;
            }
        } else {
            installed = false;
        }
    }
    if (installed) {
        installed = g_movieOpenDetour.Install(
            "ff13-2-movie-open-preparation",
            const_cast<std::byte*>(movieOpen->data()),
            reinterpret_cast<void*>(&MovieOpenHook),
            std::as_bytes(std::span{kMovieOpenPrefix}),
            reinterpret_cast<void**>(&g_originalMovieOpen));
    }
    if (installed) {
        installed = g_veffUpdateDetour.Install(
            "ff13-2-menu-highlight-timing",
            const_cast<std::byte*>(veffUpdate->data()),
            reinterpret_cast<void*>(&VeffUpdateHook),
            std::as_bytes(std::span{kVeffUpdatePrefix}),
            reinterpret_cast<void**>(&g_originalVeffUpdate));
    }
    if (installed) {
        installed = g_scriptTickUpdateDetour.Install(
            "ff13-2-script-tick-remainder",
            const_cast<std::byte*>(scriptTickUpdate->data()),
            reinterpret_cast<void*>(&ScriptTickUpdateHook),
            std::as_bytes(std::span{kScriptTickUpdatePrefix}),
            reinterpret_cast<void**>(&g_originalScriptTickUpdate));
    }
    if (installed) {
        installed = g_sceneTickUpdateDetour.Install(
            "ff13-2-scene-tick-remainder",
            const_cast<std::byte*>(sceneTickUpdate->data()),
            reinterpret_cast<void*>(&SceneTickUpdateHook),
            std::as_bytes(std::span{kSceneTickUpdatePrefix}),
            reinterpret_cast<void**>(&g_originalSceneTickUpdate));
    }
    if (installed) {
        installed = g_sceneMasterClockDetour.Install(
            "ff13-2-scene-master-clock-remainder",
            const_cast<std::byte*>(sceneMasterClock->data()),
            reinterpret_cast<void*>(&SceneMasterClockHook),
            std::as_bytes(std::span{kSceneMasterClockPrefix}),
            reinterpret_cast<void**>(&g_originalSceneMasterClock));
    }
    if (!installed) {
        RollBackInstallation();
        return TRUE;
    }

    g_frameStatePointer = reinterpret_cast<float**>(
        const_cast<std::byte*>(statePointer->data()));
    g_gameMainPointer = reinterpret_cast<void**>(
        const_cast<std::byte*>(gameMainPointer->data()));
    g_gameMainVtable = const_cast<std::byte*>(gameMainVtable->data());
    g_frameSourceVtable = const_cast<std::byte*>(
        frameSourceVtable->data());
    QueryPerformanceFrequency(&g_counterFrequency);
    g_supported.store(true, std::memory_order_release);
    return TRUE;
}

bool Activate() {
    if (!g_supported.load(std::memory_order_acquire) ||
        !g_frameStatePointer) {
        return false;
    }
    float* state = *g_frameStatePointer;
    if (!state) return false;

    g_frameState = state;
    frame_pacing::state::ownershipActive.store(
        true, std::memory_order_release);
    g_deltaGeneration.fetch_add(1u, std::memory_order_release);
    return true;
}

void SetGameBoundaryPacingActive(bool active) {
    frame_pacing::state::gameBoundaryPacingActive.store(
        active, std::memory_order_release);
}

} // namespace

bool Initialize() {
    InitOnceExecuteOnce(
        &g_initializeOnce, &InitializeImpl, nullptr, nullptr);
    return g_supported.load(std::memory_order_acquire);
}

void Pump() {
    if (!g_supported.load(std::memory_order_acquire)) return;

    const settings::PerformanceSettings settings =
        settings::ActivePerformance();
    AcquireSRWLockExclusive(&g_stateLock);
    bool highRefreshActive = false;
    // Frame-rate changes do not require reinstalling native hooks.
    const bool supportedProfile = settings.frameRateLimit == 0u ||
                                  settings.frameRateLimit >= 30u;
    if (settings.highFpsCorrectness && supportedProfile) {
        bool presentationMode = false;
        ApplyFrameSourcePolicy(settings, presentationMode);
        highRefreshActive = presentationMode &&
            (settings.frameRateLimit == 0u ||
             settings.frameRateLimit > 30u) &&
            !IsMovieOpenPending();
    } else {
        RestoreFrameSource();
    }

    const bool wasHighRefresh =
        frame_pacing::state::highRefreshPresentationActive.load(
            std::memory_order_relaxed);
    if (wasHighRefresh != highRefreshActive) {
        frame_pacing::state::highRefreshPresentationActive.store(
            highRefreshActive, std::memory_order_release);
        g_deltaGeneration.fetch_add(1u, std::memory_order_release);
        if (!highRefreshActive) {
            frame_pacing::state::appliedPresentationDeltaTicks.store(
                0u, std::memory_order_release);
        }
    }

    if (!frame_pacing::state::ownershipActive.load(
            std::memory_order_acquire)) {
        const bool activated = Activate();
        SetGameBoundaryPacingActive(
            activated && highRefreshActive &&
                settings.frameRateLimit != 0u);
        ReleaseSRWLockExclusive(&g_stateLock);
        return;
    }

    float* replacement = g_frameStatePointer
        ? *g_frameStatePointer : nullptr;
    if (replacement != g_frameState) {
        if (!replacement) {
            g_frameState = nullptr;
            frame_pacing::state::ownershipActive.store(
                false, std::memory_order_release);
            SetGameBoundaryPacingActive(false);
            ReleaseSRWLockExclusive(&g_stateLock);
            return;
        }
        g_frameState = replacement;
    }

    SetGameBoundaryPacingActive(
        highRefreshActive && settings.frameRateLimit != 0u);

    ReleaseSRWLockExclusive(&g_stateLock);
}

} // namespace novafix::game::xiii2_frame_pacing_runtime
