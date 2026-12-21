#include "overlay/panels/input_panel.h"

#include "game/core/game_profile.h"
#include "game/titles/lightning_returns/ui/native_menu_bridge.h"
#include "overlay/input/overlay_hotkey.h"
#include "settings/input_settings.h"
#include "overlay/panels/settings_widgets.h"
#include "settings/performance_settings.h"

#include "imgui.h"

#include <iterator>

namespace novafix::ui {
namespace {

settings::InputSettings g_settings{};
bool g_editPending = false;

constexpr const char* kPromptModes[]{
    "Auto",
    "Controller",
    "Keyboard",
};

constexpr settings::OverlayHotkey kOverlayHotkeys[]{
    settings::OverlayHotkey::F8,
    settings::OverlayHotkey::F9,
    settings::OverlayHotkey::F10,
    settings::OverlayHotkey::F11,
    settings::OverlayHotkey::F12,
    settings::OverlayHotkey::Grave,
    settings::OverlayHotkey::Insert,
    settings::OverlayHotkey::Home,
};

constexpr settings::OverlayHotkey kAlternateOverlayHotkeys[]{
    settings::OverlayHotkey::Disabled,
    settings::OverlayHotkey::F8,
    settings::OverlayHotkey::F9,
    settings::OverlayHotkey::F10,
    settings::OverlayHotkey::F11,
    settings::OverlayHotkey::F12,
    settings::OverlayHotkey::Grave,
    settings::OverlayHotkey::Insert,
    settings::OverlayHotkey::Home,
};

void EnsureSettings() {
    if (!g_editPending) g_settings = settings::StoredInput();
}

void SaveSettings() {
    g_editPending = false;
    if (settings::SaveInput(g_settings)) return;
    g_settings = settings::StoredInput();
    settings::PreviewInput(g_settings);
}

bool DrawOverlayHotkey(const char* id, settings::OverlayHotkey& value,
                       bool allowDisabled) {
    bool changed = false;
    const settings::OverlayHotkey* begin =
        allowDisabled ? kAlternateOverlayHotkeys : kOverlayHotkeys;
    const std::size_t count = allowDisabled
        ? std::size(kAlternateOverlayHotkeys)
        : std::size(kOverlayHotkeys);
    if (ImGui::BeginCombo(id, input::OverlayHotkeyName(value))) {
        for (std::size_t i = 0; i < count; ++i) {
            const settings::OverlayHotkey candidate = begin[i];
            const bool selected = candidate == value;
            if (ImGui::Selectable(input::OverlayHotkeyName(candidate), selected)) {
                value = candidate;
                changed = true;
            }
            if (selected) ImGui::SetItemDefaultFocus();
        }
        ImGui::EndCombo();
    }
    return changed;
}

void DrawFastControllerReconnectSetting() {
    if (!game::Supports(game::Capability::ControllerHotplug)) return;
    settings::PerformanceSettings performance =
        settings::StoredPerformance();
    widgets::SettingRow(
        "Fast controller reconnect",
        "Updates the controller list when devices connect or disconnect instead of scanning continuously");
    if (ImGui::Checkbox(
            "##SmartControllerHotplug",
            &performance.smartControllerHotplug)) {
        settings::SavePerformance(performance);
    }
}

} // namespace

void FinishInputEdit() {
    if (g_editPending) SaveSettings();
}

void DrawInputPanel() {
    EnsureSettings();
    const bool promptsAvailable = game::Supports(game::Capability::DynamicPrompts);
    const bool vibrationAvailable = game::Supports(game::Capability::ControllerVibration);
    if (widgets::BeginSettingsTable("##InputSettings")) {
        widgets::SettingRow("Menu hotkey");
        if (DrawOverlayHotkey("##OverlayHotkey", g_settings.overlayHotkey, false)) {
            SaveSettings();
        }

        widgets::SettingRow("Alternate menu hotkey");
        if (DrawOverlayHotkey(
                "##AlternateOverlayHotkey", g_settings.alternateOverlayHotkey, true)) {
            SaveSettings();
        }

        widgets::SettingRow(
            "Controller shortcut",
            "Press L3 + R3 or View + Menu on a controller to toggle the menu");
        bool gamepadShortcut =
            g_settings.overlayGamepadHotkey != settings::OverlayGamepadHotkey::Disabled;
        if (ImGui::Checkbox("##OverlayGamepadHotkey", &gamepadShortcut)) {
            g_settings.overlayGamepadHotkey = gamepadShortcut
                ? settings::OverlayGamepadHotkey::Both
                : settings::OverlayGamepadHotkey::Disabled;
            SaveSettings();
        }

        if (vibrationAvailable) {
            widgets::SettingRow("Vibration strength");
            ImGui::BeginDisabled(!g_settings.controllerVibration);
            int strength = static_cast<int>(
                g_settings.vibrationStrengthPercent);
            ImGui::SetNextItemWidth(-1.0f);
            if (ImGui::SliderInt("##VibrationStrength", &strength, 10, 200, "%d%%")) {
                g_settings.vibrationStrengthPercent =
                    static_cast<unsigned>(strength);
                g_editPending = true;
                settings::PreviewInput(g_settings);
            }
            if (ImGui::IsItemDeactivatedAfterEdit()) FinishInputEdit();
            ImGui::EndDisabled();
        }

        if (promptsAvailable) {
            widgets::SettingRow("Button prompts");
            int mode = static_cast<int>(g_settings.promptMode);
            if (ImGui::Combo("##ButtonPrompts", &mode, kPromptModes,
                             static_cast<int>(std::size(kPromptModes)))) {
                g_settings.promptMode = static_cast<settings::PromptMode>(mode);
                SaveSettings();
            }
        }

        if (game::CurrentProfile().title == game::Title::LightningReturns) {
            game::lr_native_menu_bridge::DrawInputSettings();
        }

        DrawFastControllerReconnectSetting();

        if (vibrationAvailable) {
            widgets::SettingRow("Controller vibration");
            if (ImGui::Checkbox(
                    "##ControllerVibration",
                    &g_settings.controllerVibration)) {
                SaveSettings();
            }
        }

        widgets::EndSettingsTable();
    }
}

} // namespace novafix::ui
