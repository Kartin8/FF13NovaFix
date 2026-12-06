#include "overlay/input/overlay_gamepad.h"

#include "input/xinput_backend.h"

#include <windows.h>
#include <xinput.h>

#include <algorithm>
#include <atomic>
#include <cstdint>

#include "imgui.h"

namespace novafix::input::overlay_gamepad {
namespace {

struct HotkeyState {
    settings::OverlayGamepadHotkey binding{
        settings::OverlayGamepadHotkey::Disabled};
    xinput::GamepadState state{};
    ULONGLONG nextPoll{};
    unsigned activeSlot{};
    std::uint8_t connectedMask{};
    bool connected{};
    bool wasDown{};
};

HotkeyState g_hotkey;
std::atomic_bool g_releasePending{false};
std::atomic_bool g_topologyDirty{true};

bool IsToggleChordDown(std::uint16_t buttons) {
    constexpr std::uint16_t stickClicks =
        XINPUT_GAMEPAD_LEFT_THUMB | XINPUT_GAMEPAD_RIGHT_THUMB;
    constexpr std::uint16_t viewMenu =
        XINPUT_GAMEPAD_BACK | XINPUT_GAMEPAD_START;
    return ((buttons & stickClicks) == stickClicks) ||
           ((buttons & viewMenu) == viewMenu);
}

} // namespace

bool PollToggle(settings::OverlayGamepadHotkey binding, bool menuOpen) {
    const bool enabled = binding !=
        settings::OverlayGamepadHotkey::Disabled;
    const bool shouldPoll = enabled || menuOpen || CapturesInput();
    if (!shouldPoll) {
        g_hotkey = {};
        g_hotkey.binding = binding;
        return false;
    }

    const ULONGLONG now = GetTickCount64();
    const bool topologyChanged = g_topologyDirty.exchange(false, std::memory_order_acq_rel);
    if (!topologyChanged && now < g_hotkey.nextPoll) return false;

    // Only scan all 4 slots after a device-topology event or when none are connected;
    // avoid polling 3 disconnected slots at 125 Hz on the Present thread.
    const std::uint8_t pollMask = (topologyChanged || g_hotkey.connectedMask == 0u)
        ? 0x0Fu : g_hotkey.connectedMask;
    std::uint8_t nextConnectedMask = 0u;
    bool anyConnected = false;
    bool anyDown = false;
    bool anyButtonsHeld = false;
    bool activeConnected = false;
    xinput::GamepadState activeState{};
    unsigned chosenSlot = g_hotkey.activeSlot;

    for (unsigned slot = 0u; slot < 4u; ++slot) {
        if ((pollMask & (1u << slot)) == 0u) continue;
        xinput::GamepadState candidate{};
        if (!xinput::GetState(slot, candidate)) continue;
        nextConnectedMask |= static_cast<std::uint8_t>(1u << slot);
        if (!anyConnected) {
            anyConnected = true;
            if (!activeConnected) {
                activeState = candidate;
                chosenSlot = slot;
            }
        }
        if (slot == g_hotkey.activeSlot) {
            activeConnected = true;
            activeState = candidate;
            chosenSlot = slot;
        }
        if (candidate.buttons != 0u) anyButtonsHeld = true;
        if (enabled && IsToggleChordDown(candidate.buttons)) {
            anyDown = true;
            activeConnected = true;
            activeState = candidate;
            chosenSlot = slot;
        }
    }

    g_hotkey.connectedMask = nextConnectedMask;
    g_hotkey.connected = anyConnected;
    g_hotkey.activeSlot = chosenSlot;
    g_hotkey.state = anyConnected ? activeState : xinput::GamepadState{};
    g_hotkey.nextPoll = now + (g_hotkey.connected ? 8u : 1000u);
    if (CapturesInput() && (!g_hotkey.connected || !anyButtonsHeld)) {
        g_releasePending.store(false, std::memory_order_release);
    }

    const bool down = enabled && anyDown;
    if (g_hotkey.binding != binding) {
        g_hotkey.binding = binding;
        g_hotkey.wasDown = down;
        return false;
    }

    const bool pressed = down && !g_hotkey.wasDown;
    g_hotkey.wasDown = down;
    if (pressed) HoldUntilReleased();
    return pressed;
}

void FeedNavigation() {
    ImGuiIO& io = ImGui::GetIO();
    if (!g_hotkey.connected) {
        io.BackendFlags &= ~ImGuiBackendFlags_HasGamepad;
    } else {
        io.BackendFlags |= ImGuiBackendFlags_HasGamepad;
    }

    const xinput::GamepadState& state = g_hotkey.state;
    const auto button = [&](ImGuiKey key, std::uint16_t mask) {
        io.AddKeyEvent(key, g_hotkey.connected &&
            (state.buttons & mask) != 0u);
    };
    const auto analog = [&](ImGuiKey key, float value,
                            float minimum, float maximum) {
        const float normalized = std::clamp(
            (value - minimum) / (maximum - minimum), 0.0f, 1.0f);
        io.AddKeyAnalogEvent(
            key, g_hotkey.connected && normalized > 0.10f,
            g_hotkey.connected ? normalized : 0.0f);
    };

    button(ImGuiKey_GamepadStart, XINPUT_GAMEPAD_START);
    button(ImGuiKey_GamepadBack, XINPUT_GAMEPAD_BACK);
    // Intentionally omit GamepadFaceLeft (X): Dear ImGui binds X to its
    // window-move/resize/windowing chord, which hijacks normal gamepad nav.
    button(ImGuiKey_GamepadFaceRight, XINPUT_GAMEPAD_B);
    button(ImGuiKey_GamepadFaceUp, XINPUT_GAMEPAD_Y);
    button(ImGuiKey_GamepadFaceDown, XINPUT_GAMEPAD_A);
    button(ImGuiKey_GamepadDpadLeft, XINPUT_GAMEPAD_DPAD_LEFT);
    button(ImGuiKey_GamepadDpadRight, XINPUT_GAMEPAD_DPAD_RIGHT);
    button(ImGuiKey_GamepadDpadUp, XINPUT_GAMEPAD_DPAD_UP);
    button(ImGuiKey_GamepadDpadDown, XINPUT_GAMEPAD_DPAD_DOWN);
    button(ImGuiKey_GamepadL1, XINPUT_GAMEPAD_LEFT_SHOULDER);
    button(ImGuiKey_GamepadR1, XINPUT_GAMEPAD_RIGHT_SHOULDER);
    button(ImGuiKey_GamepadL3, XINPUT_GAMEPAD_LEFT_THUMB);
    button(ImGuiKey_GamepadR3, XINPUT_GAMEPAD_RIGHT_THUMB);
    analog(ImGuiKey_GamepadL2, state.leftTrigger,
           XINPUT_GAMEPAD_TRIGGER_THRESHOLD, 255.0f);
    analog(ImGuiKey_GamepadR2, state.rightTrigger,
           XINPUT_GAMEPAD_TRIGGER_THRESHOLD, 255.0f);
    analog(ImGuiKey_GamepadLStickLeft, state.leftX,
           -XINPUT_GAMEPAD_LEFT_THUMB_DEADZONE, -32768.0f);
    analog(ImGuiKey_GamepadLStickRight, state.leftX,
           XINPUT_GAMEPAD_LEFT_THUMB_DEADZONE, 32767.0f);
    analog(ImGuiKey_GamepadLStickUp, state.leftY,
           XINPUT_GAMEPAD_LEFT_THUMB_DEADZONE, 32767.0f);
    analog(ImGuiKey_GamepadLStickDown, state.leftY,
           -XINPUT_GAMEPAD_LEFT_THUMB_DEADZONE, -32768.0f);
}

float RightStickScrollY() {
    if (!g_hotkey.connected) return 0.0f;
    const float raw = static_cast<float>(g_hotkey.state.rightY);
    constexpr float deadzone =
        static_cast<float>(XINPUT_GAMEPAD_RIGHT_THUMB_DEADZONE);
    if (raw > deadzone) {
        return -std::clamp((raw - deadzone) / (32767.0f - deadzone), 0.0f, 1.0f);
    }
    if (raw < -deadzone) {
        return std::clamp((-raw - deadzone) / (32768.0f - deadzone), 0.0f, 1.0f);
    }
    return 0.0f;
}

void HoldUntilReleased() {
    g_releasePending.store(true, std::memory_order_release);
}

bool CapturesInput() {
    return g_releasePending.load(std::memory_order_acquire);
}

void ClearCapture() {
    g_releasePending.store(false, std::memory_order_release);
}

void NotifyDeviceTopologyChanged() {
    g_topologyDirty.store(true, std::memory_order_release);
}

} // namespace novafix::input::overlay_gamepad
