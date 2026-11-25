#include "overlay/ui_state.h"

#include "common/module_path.h"
#include "game/core/game_profile.h"
#include "settings/ini_value.h"
#include "settings/input_settings.h"

#include <windows.h>
#include <shlobj.h>

#include <array>
#include <string>
#include <unordered_map>

namespace novafix::ui::state {
namespace {

INIT_ONCE g_pathOnce = INIT_ONCE_STATIC_INIT;
std::wstring g_statePath;
std::string g_imguiPath;
std::unordered_map<std::wstring, bool> g_openHeaders;

const wchar_t* TitleDirectory(game::Title title) {
    switch (title) {
    case game::Title::FinalFantasyXIII: return L"FFXIII";
    case game::Title::FinalFantasyXIII2: return L"FFXIII2";
    case game::Title::LightningReturns: return L"LightningReturns";
    case game::Title::Unknown: return L"Unknown";
    }
    return L"Unknown";
}

std::wstring LocalAppData() {
    for (const KNOWNFOLDERID* folder :
         {&FOLDERID_LocalAppData, &FOLDERID_RoamingAppData}) {
        PWSTR knownPath{};
        if (SUCCEEDED(SHGetKnownFolderPath(
                *folder, 0, nullptr, &knownPath)) && knownPath) {
            std::wstring path(knownPath);
            CoTaskMemFree(knownPath);
            return path;
        }
        if (knownPath) CoTaskMemFree(knownPath);
    }

    for (const wchar_t* variable : {L"LOCALAPPDATA", L"APPDATA"}) {
        const DWORD required = GetEnvironmentVariableW(variable, nullptr, 0u);
        if (!required) continue;
        std::wstring value(required, L'\0');
        const DWORD length = GetEnvironmentVariableW(
            variable, value.data(), required);
        if (length > 0u && length < required) {
            value.resize(length);
            return value;
        }
    }
    return {};
}

bool EnsureDirectory(const std::wstring& path) {
    if (CreateDirectoryW(path.c_str(), nullptr)) return true;
    if (GetLastError() != ERROR_ALREADY_EXISTS) return false;
    const DWORD attributes = GetFileAttributesW(path.c_str());
    return attributes != INVALID_FILE_ATTRIBUTES &&
        (attributes & FILE_ATTRIBUTE_DIRECTORY) != 0;
}

BOOL CALLBACK ResolvePaths(PINIT_ONCE, PVOID, PVOID*) {
    const std::wstring base = LocalAppData();
    if (base.empty()) return TRUE;
    const std::wstring appDirectory = base + L"\\NovaFix";
    const std::wstring gameDirectory = appDirectory + L"\\" +
        TitleDirectory(game::CurrentProfile().title);
    if (!EnsureDirectory(appDirectory) ||
        !EnsureDirectory(gameDirectory)) {
        return TRUE;
    }
    g_imguiPath = path::WideToUtf8(gameDirectory + L"\\imgui.ini");
    g_statePath = gameDirectory + L"\\state.ini";
    return TRUE;
}

void EnsurePaths() {
    InitOnceExecuteOnce(&g_pathOnce, &ResolvePaths, nullptr, nullptr);
}

} // namespace

const char* ImGuiIniPath() {
    if (!settings::ActiveInput().rememberOverlayState) return nullptr;
    EnsurePaths();
    return g_imguiPath.empty() ? nullptr : g_imguiPath.c_str();
}

unsigned SelectedTab() {
    if (!settings::ActiveInput().rememberOverlayState) return 0u;
    EnsurePaths();
    return settings::ini::ReadUnsigned(
        g_statePath, L"Overlay", L"SelectedTab", 0u);
}

void SaveSelectedTab(unsigned tab) {
    if (!settings::ActiveInput().rememberOverlayState) return;
    EnsurePaths();
    const std::array entries{
        settings::ini::Entry{L"SelectedTab", std::to_wstring(tab)},
    };
    settings::ini::WriteValues(g_statePath, L"Overlay", entries);
}

bool CollapsingHeader(const char* label, const wchar_t* key,
                      ImGuiTreeNodeFlags flags) {
    if (!settings::ActiveInput().rememberOverlayState) {
        return ImGui::CollapsingHeader(label, flags);
    }
    EnsurePaths();
    const std::wstring stateKey(key);
    auto [entry, inserted] = g_openHeaders.try_emplace(stateKey);
    if (inserted) {
        entry->second = settings::ini::ReadBoolean(
            g_statePath, L"Overlay", key,
            (flags & ImGuiTreeNodeFlags_DefaultOpen) != 0);
    }
    ImGui::SetNextItemOpen(entry->second, ImGuiCond_Once);
    const bool open = ImGui::CollapsingHeader(label, flags);
    if (ImGui::IsItemToggledOpen()) {
        entry->second = open;
        const std::array entries{
            settings::ini::Entry{key, settings::ini::FormatBoolean(open)},
        };
        settings::ini::WriteValues(g_statePath, L"Overlay", entries);
    }
    return open;
}

} // namespace novafix::ui::state
