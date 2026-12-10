#include "settings/input_settings.h"

#include "common/module_path.h"
#include "settings/ini_value.h"
#include "settings/named_values.h"
#include "settings/settings_store.h"

#include <algorithm>
#include <array>
#include <string>

namespace novafix::settings {
namespace {

SettingsStore<InputSettings> g_store;
std::wstring g_configPath;

void Normalize(InputSettings& value) {
    value.promptMode = static_cast<PromptMode>(
        std::clamp(static_cast<unsigned>(value.promptMode), 0u, 2u));
    value.vibrationStrengthPercent =
        std::clamp(value.vibrationStrengthPercent, 10u, 200u);
    value.overlayHotkey = static_cast<OverlayHotkey>(
        std::clamp(static_cast<unsigned>(value.overlayHotkey), 0u,
                   static_cast<unsigned>(OverlayHotkey::Home)));
    value.alternateOverlayHotkey = static_cast<OverlayHotkey>(
        std::clamp(static_cast<unsigned>(value.alternateOverlayHotkey), 0u,
                   static_cast<unsigned>(OverlayHotkey::Home)));
    value.overlayGamepadHotkey = static_cast<OverlayGamepadHotkey>(
        std::clamp(static_cast<unsigned>(value.overlayGamepadHotkey), 0u,
                   static_cast<unsigned>(OverlayGamepadHotkey::Both)));
    if (value.overlayGamepadHotkey == OverlayGamepadHotkey::StickClicks ||
        value.overlayGamepadHotkey == OverlayGamepadHotkey::ViewMenu) {
        value.overlayGamepadHotkey = OverlayGamepadHotkey::Both;
    }
    if (value.overlayHotkey == OverlayHotkey::Disabled &&
        value.alternateOverlayHotkey == OverlayHotkey::Disabled) {
        value.overlayHotkey = OverlayHotkey::F10;
    }
}

InputSettings Load() {
    g_configPath = storage::ConfigFile();

    InputSettings loaded{};
    if (!g_configPath.empty()) {
        loaded.promptMode = static_cast<PromptMode>(
            ini::ReadChoice(
                g_configPath, L"Input", L"PromptMode",
                names::kPromptMode,
                static_cast<unsigned>(PromptMode::Auto)));
        loaded.controllerVibration = ini::ReadBoolean(
            g_configPath, L"Input", L"ControllerVibration", true);
        loaded.vibrationStrengthPercent = ini::ReadUnsigned(
            g_configPath, L"Input", L"VibrationStrengthPercent", 100);
        loaded.overlayHotkey = static_cast<OverlayHotkey>(
            ini::ReadChoice(
                g_configPath, L"Input", L"OverlayHotkey",
                names::kOverlayHotkey,
                static_cast<unsigned>(OverlayHotkey::F10)));
        loaded.alternateOverlayHotkey = static_cast<OverlayHotkey>(
            ini::ReadChoice(
                g_configPath, L"Input", L"AlternateOverlayHotkey",
                names::kOverlayHotkey,
                static_cast<unsigned>(OverlayHotkey::Grave)));
        loaded.overlayGamepadHotkey = static_cast<OverlayGamepadHotkey>(
            ini::ReadChoice(
                g_configPath, L"Input", L"OverlayGamepadHotkey",
                names::kOverlayGamepadHotkey,
                static_cast<unsigned>(
                    OverlayGamepadHotkey::Both)));
        loaded.centerOverlayOnOpen = ini::ReadBoolean(
            g_configPath, L"Input", L"CenterOverlayOnOpen",
            loaded.centerOverlayOnOpen);
        loaded.rememberOverlayState = ini::ReadBoolean(
            g_configPath, L"Input", L"RememberOverlayState",
            loaded.rememberOverlayState);
        loaded.classicOverlayStyle = ini::ReadBoolean(
            g_configPath, L"Input", L"ClassicOverlayStyle",
            loaded.classicOverlayStyle);
    }
    Normalize(loaded);
    return loaded;
}

void ApplyAll(InputSettings& target, const InputSettings& source) {
    target = source;
}

} // namespace

InputSettings ActiveInput() {
    return g_store.Active(&Load);
}

InputSettings StoredInput() {
    return g_store.Stored(&Load);
}

void PreviewInput(const InputSettings& requested) {
    InputSettings value = requested;
    Normalize(value);
    g_store.Preview(&Load, value, &ApplyAll);
}

bool SaveInput(const InputSettings& requested) {
    g_store.EnsureLoaded(&Load);
    InputSettings value = requested;
    Normalize(value);
    if (g_configPath.empty()) return false;
    const std::array<ini::Entry, 9> entries{{
        {L"PromptMode", ini::FormatChoice(
             static_cast<unsigned>(value.promptMode), names::kPromptMode)},
        {L"ControllerVibration",
         ini::FormatBoolean(value.controllerVibration)},
        {L"VibrationStrengthPercent",
         std::to_wstring(value.vibrationStrengthPercent)},
        {L"OverlayHotkey", ini::FormatChoice(
             static_cast<unsigned>(value.overlayHotkey),
             names::kOverlayHotkey)},
        {L"AlternateOverlayHotkey", ini::FormatChoice(
             static_cast<unsigned>(value.alternateOverlayHotkey),
             names::kOverlayHotkey)},
        {L"OverlayGamepadHotkey", ini::FormatChoice(
             static_cast<unsigned>(value.overlayGamepadHotkey),
             names::kOverlayGamepadHotkey)},
        {L"CenterOverlayOnOpen",
         ini::FormatBoolean(value.centerOverlayOnOpen)},
        {L"RememberOverlayState",
         ini::FormatBoolean(value.rememberOverlayState)},
        {L"ClassicOverlayStyle",
         ini::FormatBoolean(value.classicOverlayStyle)},
    }};
    const bool saved = ini::WriteValues(g_configPath, L"Input", entries);
    if (saved) g_store.CommitSaved(&Load, value, &ApplyAll);
    return saved;
}

} // namespace novafix::settings
