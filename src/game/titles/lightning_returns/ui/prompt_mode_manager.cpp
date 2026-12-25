#include "game/titles/lightning_returns/ui/prompt_mode_manager.h"

#include "compat/addons/native_notifications.h"
#include "diagnostics/hook_profiler.h"
#include "game/core/game_profile.h"
#include "game/core/image_view.h"
#include "game/titles/lightning_returns/ui/button_guides/registry.h"
#include "game/titles/lightning_returns/ui/text_editor/editor.h"
#include "input/activity.h"
#include "overlay/overlay.h"
#include "patch/detour32.h"
#include "patch/iat_hook.h"
#include "settings/input_settings.h"

#include <windows.h>
#include <xinput.h>

#include <stddef.h>
#include <stdint.h>
#include <string.h>

namespace novafix::game::lr_prompts {
namespace {

constexpr uint32_t kPromptRefreshRva = 0x00086AD0u;
constexpr uint32_t kPlatformQueryRva = 0x005243A0u;
constexpr uint32_t kNativeConfirmLayoutRva = 0x020D9519u;
constexpr uint32_t kPlatformStateGlobalRva = 0x04CF69B0u;
constexpr int kPcPromptCapability = 26;
constexpr WORD kXInputGetStateOrdinal = 2;

constexpr BYTE kPromptRefreshPrefixTemplate[9] = {
    0x80, 0x79, 0x68, 0x00, 0xA0, 0x00, 0x00, 0x00, 0x00,
};
constexpr BYTE kPlatformQueryPrefixTemplate[12] = {
    0x55, 0x8B, 0xEC, 0x8B, 0x45, 0x08, 0x8B, 0x0D, 0x00, 0x00, 0x00, 0x00,
};

struct PromptRefreshState {
    BYTE pad_00[0x68];
    BYTE initialized;   // +0x68 (104)
    BYTE confirmLayout; // +0x69 (105)
};
static_assert(offsetof(PromptRefreshState, initialized) == 0x68u);
static_assert(offsetof(PromptRefreshState, confirmLayout) == 0x69u);

using NativeMode = input::NativePromptMode;
using PromptRefreshFn = char (__thiscall*)(PromptRefreshState*);
using PlatformQueryFn = int (__cdecl*)(int);
using XInputGetStateFn = DWORD (WINAPI*)(DWORD, XINPUT_STATE*);

struct XInputSample {
    XINPUT_STATE state;
    bool initialized;
};

INIT_ONCE g_initializeOnce = INIT_ONCE_STATIC_INIT;
patch::Detour32 g_promptRefreshDetour;
patch::Detour32 g_platformQueryDetour;
PromptRefreshFn g_originalPromptRefresh = nullptr;
PlatformQueryFn g_originalPlatformQuery = nullptr;
XInputGetStateFn g_originalXInputGetState = nullptr;
const BYTE* g_nativeConfirmLayout = nullptr;

volatile LONG g_overrideActive = 0;
volatile LONG g_selectedMode = static_cast<LONG>(NativeMode::Unknown);
uint32_t g_refreshGeneration = 0u;
uint32_t g_pendingGuideRefreshGeneration = 0u;
SRWLOCK g_xinputLock = SRWLOCK_INIT;
XInputSample g_xinputSamples[XUSER_MAX_COUNT] = {};

int AbsInt(int v) {
    return v < 0 ? -v : v;
}

bool StickMoved(SHORT now, SHORT before, int deadzone) {
    constexpr int kStickStep = 1024;
    return AbsInt(static_cast<int>(now) - static_cast<int>(before)) >=
               kStickStep &&
           (AbsInt(static_cast<int>(now)) > deadzone ||
            AbsInt(static_cast<int>(before)) > deadzone);
}

bool TriggerMoved(BYTE now, BYTE before) {
    constexpr int kTriggerStep = 4;
    return AbsInt(static_cast<int>(now) - static_cast<int>(before)) >=
               kTriggerStep &&
           (now > XINPUT_GAMEPAD_TRIGGER_THRESHOLD ||
            before > XINPUT_GAMEPAD_TRIGGER_THRESHOLD);
}

bool HasXInputActivity(const XINPUT_GAMEPAD& current,
                       const XINPUT_GAMEPAD& previous) {
    if ((current.wButtons & ~previous.wButtons) != 0u) return true;

    if (StickMoved(current.sThumbLX, previous.sThumbLX,
                   XINPUT_GAMEPAD_LEFT_THUMB_DEADZONE) ||
        StickMoved(current.sThumbLY, previous.sThumbLY,
                   XINPUT_GAMEPAD_LEFT_THUMB_DEADZONE) ||
        StickMoved(current.sThumbRX, previous.sThumbRX,
                   XINPUT_GAMEPAD_RIGHT_THUMB_DEADZONE) ||
        StickMoved(current.sThumbRY, previous.sThumbRY,
                   XINPUT_GAMEPAD_RIGHT_THUMB_DEADZONE)) {
        return true;
    }

    return TriggerMoved(current.bLeftTrigger, previous.bLeftTrigger) ||
           TriggerMoved(current.bRightTrigger, previous.bRightTrigger);
}

int __cdecl PlatformQueryHook(int capability) {
    thread_local uint32_t totalSampleCounter = 0u;
    hook_profiler::Scope totalTiming(
        hook_profiler::Point::LrPlatformQueryOwn,
        (totalSampleCounter++ & 63u) == 0u, 64u);
    if (capability == kPcPromptCapability &&
        InterlockedCompareExchange(&g_overrideActive, 0, 0) != 0) {
        return static_cast<NativeMode>(
                   InterlockedCompareExchange(&g_selectedMode, 0, 0)) ==
                       NativeMode::Keyboard
                   ? 1
                   : 0;
    }

    const PlatformQueryFn original = g_originalPlatformQuery;
    if (!original) return 0;
    thread_local uint32_t originalSampleCounter = 0u;
    hook_profiler::Scope originalTiming(
        hook_profiler::Point::LrPlatformQueryOriginal,
        (originalSampleCounter++ & 63u) == 0u, 64u);
    return original(capability);
}

DWORD WINAPI XInputGetStateHook(DWORD userIndex, XINPUT_STATE* state) {
    hook_profiler::Scope totalTiming(hook_profiler::Point::LrXInputOwn);
    const XInputGetStateFn original = g_originalXInputGetState;
    if (!original) return ERROR_DEVICE_NOT_CONNECTED;

    DWORD result = ERROR_DEVICE_NOT_CONNECTED;
    {
        hook_profiler::Scope originalTiming(
            hook_profiler::Point::LrXInputOriginal);
        result = original(userIndex, state);
    }
    if (userIndex >= XUSER_MAX_COUNT) return result;

    bool active = false;
    bool stateChanged = false;
    AcquireSRWLockExclusive(&g_xinputLock);
    XInputSample& sample = g_xinputSamples[userIndex];
    if (result != ERROR_SUCCESS || !state) {
        stateChanged = sample.initialized;
        sample = {};
    } else if (!sample.initialized) {
        sample.state = *state;
        sample.initialized = true;
        stateChanged = true;
    } else if (sample.state.dwPacketNumber != state->dwPacketNumber) {
        active = HasXInputActivity(state->Gamepad, sample.state.Gamepad);
        sample.state = *state;
        stateChanged = true;
    }
    ReleaseSRWLockExclusive(&g_xinputLock);

    if (stateChanged) {
        lr_text_editor::ObserveControllerState(
            userIndex, result == ERROR_SUCCESS && state,
            (result == ERROR_SUCCESS && state)
                ? state->Gamepad.wButtons : 0u);
    }

    if (active && !overlay::CapturesControllerInput()) {
        input::NotifyActivity(input::InputSource::Controller);
    }
    if (result == ERROR_SUCCESS && state &&
        compat::native_notifications::BlocksGameplayInput()) {
        state->Gamepad = {};
    } else if (result == ERROR_SUCCESS && state &&
               (overlay::CapturesControllerInput() ||
                lr_text_editor::CapturesInput())) {
        state->Gamepad = {};
    } else if (result == ERROR_SUCCESS && state &&
               compat::native_notifications::BlocksGameplayMovement()) {
        state->Gamepad.wButtons &= static_cast<WORD>(
            ~(XINPUT_GAMEPAD_DPAD_UP | XINPUT_GAMEPAD_DPAD_DOWN |
              XINPUT_GAMEPAD_DPAD_LEFT | XINPUT_GAMEPAD_DPAD_RIGHT));
        state->Gamepad.bLeftTrigger = 0u;
        state->Gamepad.bRightTrigger = 0u;
        state->Gamepad.sThumbLX = 0;
        state->Gamepad.sThumbLY = 0;
        state->Gamepad.sThumbRX = 0;
        state->Gamepad.sThumbRY = 0;
    }
    return result;
}

char __fastcall PromptRefreshHook(PromptRefreshState* state, void*) {
    hook_profiler::Scope totalTiming(
        hook_profiler::Point::LrPromptRefreshOwn);
    const PromptRefreshFn original = g_originalPromptRefresh;
    if (!original) return 0;

    const NativeMode desired = input::ResolvePromptMode(
        settings::ActiveInput().promptMode, input::LatestActivity());
    const auto previous = static_cast<NativeMode>(
        InterlockedCompareExchange(&g_selectedMode, 0, 0));
    const bool switchRequested =
        desired != NativeMode::Unknown && desired != previous &&
        state != nullptr;
    bool switched = false;
    uint32_t refreshGeneration = 0u;

    // Wait one frame so the native GUI consumes the swapped button atlas first.
    if (g_pendingGuideRefreshGeneration != 0u) {
        const uint32_t pending = g_pendingGuideRefreshGeneration;
        g_pendingGuideRefreshGeneration = 0u;
        if (!switchRequested) {
            (void)lr_prompt_guides::RebuildMissing(pending);
        }
    }

    if (switchRequested) {
        InterlockedExchange(&g_selectedMode, static_cast<LONG>(desired));
        InterlockedExchange(&g_overrideActive, 1);
        state->initialized = 0u;
        if (++g_refreshGeneration == 0u) g_refreshGeneration = 1u;
        refreshGeneration = g_refreshGeneration;
        lr_prompt_guides::BeginRefresh(refreshGeneration);
        switched = true;
    }

    char result = 0;
    {
        hook_profiler::Scope originalTiming(
            hook_profiler::Point::LrPromptRefreshOriginal);
        result = original(state);
    }
    compat::native_notifications::Pump();
    if (switched) {
        lr_text_editor::RefreshPromptGlyphs();
        g_pendingGuideRefreshGeneration = refreshGeneration;
    }
    return result;
}

BOOL CALLBACK InitializeFeature(PINIT_ONCE, PVOID, PVOID*) {
    if (CurrentProfile().title != Title::LightningReturns ||
        !Supports(Capability::DynamicPrompts)) {
        return TRUE;
    }

    const auto image = ImageView::FromModule(GetModuleHandleW(nullptr));
    if (!image) return TRUE;

    const auto promptRefreshRange =
        image->At(kPromptRefreshRva, sizeof(kPromptRefreshPrefixTemplate));
    const auto platformQueryRange =
        image->At(kPlatformQueryRva, sizeof(kPlatformQueryPrefixTemplate));
    const auto nativeConfirmLayout =
        image->Address32(kNativeConfirmLayoutRva, sizeof(BYTE));
    const auto platformStateGlobal =
        image->Address32(kPlatformStateGlobalRva, sizeof(void*));
    if (!promptRefreshRange || !platformQueryRange ||
        !nativeConfirmLayout || !platformStateGlobal) {
        return TRUE;
    }

    std::byte* const promptRefresh =
        const_cast<std::byte*>(promptRefreshRange->data());
    std::byte* const platformQuery =
        const_cast<std::byte*>(platformQueryRange->data());

    BYTE promptRefreshPrefix[sizeof(kPromptRefreshPrefixTemplate)];
    BYTE platformQueryPrefix[sizeof(kPlatformQueryPrefixTemplate)];
    memcpy(promptRefreshPrefix, kPromptRefreshPrefixTemplate,
           sizeof(promptRefreshPrefix));
    memcpy(platformQueryPrefix, kPlatformQueryPrefixTemplate,
           sizeof(platformQueryPrefix));
    memcpy(promptRefreshPrefix + 5u, &*nativeConfirmLayout,
           sizeof(*nativeConfirmLayout));
    memcpy(platformQueryPrefix + 8u, &*platformStateGlobal,
           sizeof(*platformStateGlobal));
    if (memcmp(promptRefresh, promptRefreshPrefix,
               sizeof(promptRefreshPrefix)) != 0 ||
        memcmp(platformQuery, platformQueryPrefix,
               sizeof(platformQueryPrefix)) != 0) {
        return TRUE;
    }

    g_nativeConfirmLayout = reinterpret_cast<const BYTE*>(
        static_cast<uintptr_t>(*nativeConfirmLayout));

    if (!lr_prompt_guides::Install(*image)) return TRUE;

    if (!g_platformQueryDetour.Install(
            "lr-prompt-platform-selector", platformQuery,
            reinterpret_cast<void*>(&PlatformQueryHook),
            {reinterpret_cast<const std::byte*>(platformQueryPrefix),
             sizeof(platformQueryPrefix)},
            reinterpret_cast<void**>(&g_originalPlatformQuery))) {
        lr_prompt_guides::Revert();
        return TRUE;
    }

    if (!g_promptRefreshDetour.Install(
            "lr-prompt-native-refresh", promptRefresh,
            reinterpret_cast<void*>(&PromptRefreshHook),
            {reinterpret_cast<const std::byte*>(promptRefreshPrefix),
             sizeof(promptRefreshPrefix)},
            reinterpret_cast<void**>(&g_originalPromptRefresh))) {
        (void)g_platformQueryDetour.RevertAndClear(g_originalPlatformQuery);
        lr_prompt_guides::Revert();
        return TRUE;
    }

    compat::native_notifications::SetDedicatedPumpActive(true);
    (void)PatchExecutableImportOrdinal(
        "XINPUT1_3.dll", kXInputGetStateOrdinal,
        reinterpret_cast<void*>(&XInputGetStateHook),
        reinterpret_cast<void**>(&g_originalXInputGetState));
    return TRUE;
}

} // namespace

bool Initialize() {
    InitOnceExecuteOnce(
        &g_initializeOnce, &InitializeFeature, nullptr, nullptr);
    return g_promptRefreshDetour.IsInstalled();
}

input::NativePromptMode CurrentMode() {
    const auto selected = static_cast<NativeMode>(
        InterlockedCompareExchange(&g_selectedMode, 0, 0));
    if (selected != NativeMode::Unknown) return selected;
    return input::ResolvePromptMode(
        settings::ActiveInput().promptMode, input::LatestActivity());
}

bool UsesOppositeConfirmLayout() {
    return g_nativeConfirmLayout && *g_nativeConfirmLayout != 0u;
}

} // namespace novafix::game::lr_prompts
