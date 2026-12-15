#include "overlay/panels/performance_panel.h"

#include "d3d9/backend.h"
#include "game/core/game_profile.h"
#include "settings/graphics_settings.h"
#include "settings/performance_settings.h"
#include "overlay/panels/settings_widgets.h"
#include "overlay/ui_state.h"

#include "imgui.h"

#include <algorithm>
#include <iterator>

namespace novafix::ui {
namespace {

struct FrameRatePreset {
    unsigned rate;
    const char* label;
};

constexpr FrameRatePreset kFrameRates[]{
    {30, "30 FPS"},
    {60, "60 FPS"},
    {90, "90 FPS"},
    {120, "120 FPS"},
    {144, "144 FPS"},
    {0, "Unlimited"},
};
constexpr const char* kVSyncLabels[]{"Game default", "Off", "On"};
constexpr const char* kTripleBufferingLabels[]{"Game default", "Off", "On"};
constexpr const char* kD3D9BackendLabels[]{
    "Automatic",
    "System Direct3D 9",
    "Local DXVK",
};
settings::PerformanceSettings g_settings{};
bool g_ready = false;
bool g_customRate = false;
bool g_editPending = false;
int g_editFrameRate = 60;

int FrameRateIndex(unsigned rate) {
    for (int i = 0; i < static_cast<int>(std::size(kFrameRates)); ++i) {
        if (kFrameRates[i].rate == rate) return i;
    }
    return -1;
}

void SyncRateInput() {
    g_editFrameRate = static_cast<int>(
        g_settings.frameRateLimit == 0 ? 60 : g_settings.frameRateLimit);
}

void EnsureSettings() {
    if (g_editPending) return;
    g_settings = settings::StoredPerformance();
    SyncRateInput();
    if (!g_ready) {
        g_customRate = FrameRateIndex(g_settings.frameRateLimit) < 0;
        g_ready = true;
    }
}

void PreviewSettings() {
    settings::PreviewPerformance(g_settings);
}

void SaveSettings() {
    if (g_editPending) {
        g_settings.frameRateLimit =
            static_cast<unsigned>(std::clamp(g_editFrameRate, 15, 1000));
    }
    g_editPending = false;
    if (settings::SavePerformance(g_settings)) {
        SyncRateInput();
        return;
    }
    g_settings = settings::StoredPerformance();
    SyncRateInput();
    PreviewSettings();
    g_customRate = FrameRateIndex(g_settings.frameRateLimit) < 0;
}

void DrawFrameRate() {
    int selected = FrameRateIndex(g_settings.frameRateLimit);
    const char* preview = g_customRate || selected < 0 ? "Custom" : kFrameRates[selected].label;
    if (ImGui::BeginCombo("##FrameRateLimit", preview)) {
        for (int i = 0; i < static_cast<int>(std::size(kFrameRates)); ++i) {
            const bool itemSelected = !g_customRate && selected == i;
            if (ImGui::Selectable(kFrameRates[i].label, itemSelected)) {
                g_settings.frameRateLimit = kFrameRates[i].rate;
                g_customRate = false;
                selected = i;
                SaveSettings();
            }
            if (itemSelected) ImGui::SetItemDefaultFocus();
        }
        ImGui::Separator();
        if (ImGui::Selectable("Custom", g_customRate)) g_customRate = true;
        if (g_customRate) ImGui::SetItemDefaultFocus();
        ImGui::EndCombo();
    }
}

void DrawCustomFrameRate() {
    if (ImGui::InputInt("##CustomFrameRate", &g_editFrameRate, 1, 10)) {
        g_editPending = true;
        if (g_editFrameRate >= 15 && g_editFrameRate <= 1000) {
            g_settings.frameRateLimit = static_cast<unsigned>(g_editFrameRate);
            PreviewSettings();
        }
    }
    if (ImGui::IsItemDeactivatedAfterEdit()) FinishPerformanceEdit();
}

} // namespace

void FinishPerformanceEdit() {
    if (g_editPending) SaveSettings();
}

d3d9::backend::LocalDxvkStatus CachedLocalDxvkStatus() {
    static d3d9::backend::LocalDxvkStatus cached = d3d9::backend::LocalDxvkStatus::Missing;
    static ULONGLONG lastCheckMs = 0;
    const ULONGLONG now = GetTickCount64();
    if (lastCheckMs == 0 || now - lastCheckMs >= 1000u) {
        lastCheckMs = now;
        cached = d3d9::backend::InspectLocalDxvk();
    }
    return cached;
}

const char* LocalDxvkLabel(d3d9::backend::LocalDxvkStatus status) {
    switch (status) {
    case d3d9::backend::LocalDxvkStatus::Ready:
        return "Local DXVK";
    case d3d9::backend::LocalDxvkStatus::Missing:
        return "Local DXVK (dxvk.dll missing)";
    case d3d9::backend::LocalDxvkStatus::WrongArch64:
        return "Local DXVK (64-bit, need 32-bit)";
    case d3d9::backend::LocalDxvkStatus::Invalid:
        return "Local DXVK (invalid dxvk.dll)";
    }
    return "Local DXVK";
}

void DrawPerformancePanel() {
    EnsureSettings();
    const game::Title title = game::CurrentProfile().title;
    const bool lr = title == game::Title::LightningReturns;
    const bool xiii2 = title == game::Title::FinalFantasyXIII2;
    if (widgets::BeginSettingsTable("##PerformanceSettings")) {
        if (!lr) {
            widgets::SettingRow("Frame rate");
            DrawFrameRate();
            if (g_customRate) {
                widgets::SettingRow("Custom limit");
                DrawCustomFrameRate();
            }

            widgets::SettingRow("VSync");
            int vsync = static_cast<int>(g_settings.vsyncMode);
            if (ImGui::Combo("##VSync", &vsync, kVSyncLabels, static_cast<int>(std::size(kVSyncLabels)))) {
                g_settings.vsyncMode = static_cast<settings::VSyncMode>(vsync);
                SaveSettings();
            }
        }

        const bool hasHighFpsCorrectness =
            game::Supports(game::Capability::HighFpsFacialTiming);
        if (hasHighFpsCorrectness && !lr &&
            (g_settings.frameRateLimit == 0 ||
             g_settings.frameRateLimit > 30)) {
            widgets::SettingRow(
                "High-FPS timing fixes",
                xiii2
                    ? "Keeps 29.97 Hz simulation timing independent of presentation rate"
                    : "Corrects facial transition timing above 30 FPS");
            if (ImGui::Checkbox(
                    "##HighFpsCorrectness",
                    &g_settings.highFpsCorrectness)) {
                SaveSettings();
            }
        }
        widgets::EndSettingsTable();
    }

    ImGui::Spacing();
    if (!lr &&
        !state::CollapsingHeader(
            "Advanced", L"PerformanceAdvanced")) {
        return;
    }
    if (widgets::BeginSettingsTable("##AdvancedPerformanceSettings")) {
        const auto dxvkStatus = CachedLocalDxvkStatus();
        if (dxvkStatus == d3d9::backend::LocalDxvkStatus::Missing &&
            g_settings.d3d9Backend == settings::D3D9Backend::LocalDXVK) {
            g_settings.d3d9Backend = settings::D3D9Backend::Automatic;
            SaveSettings();
        }

        widgets::SettingRow(
            "Renderer",
            "Automatic tries d3d9_chain.dll or ReShade\\d3d9.dll first, then the system-provided D3D9 backend. "
            "Local DXVK uses dxvk.dll next to NovaFix, through ReShade\\d3d9.dll when present. "
            "NovaFix configures ReShade's proxy setting and keeps a backup of its INI. Takes effect after restart");
        const int backend = static_cast<int>(g_settings.d3d9Backend);
        const char* const previewLabel =
            (g_settings.d3d9Backend == settings::D3D9Backend::LocalDXVK)
                ? LocalDxvkLabel(dxvkStatus)
                : kD3D9BackendLabels[backend];
        if (ImGui::BeginCombo("##D3D9Backend", previewLabel)) {
            for (int i = 0; i < static_cast<int>(std::size(kD3D9BackendLabels)); ++i) {
                const bool isLocalDxvk =
                    (static_cast<settings::D3D9Backend>(i) == settings::D3D9Backend::LocalDXVK);
                const bool disabled =
                    isLocalDxvk && dxvkStatus != d3d9::backend::LocalDxvkStatus::Ready;
                const char* const itemLabel =
                    isLocalDxvk ? LocalDxvkLabel(dxvkStatus) : kD3D9BackendLabels[i];
                const bool selected = (i == backend);
                ImGui::BeginDisabled(disabled);
                if (ImGui::Selectable(itemLabel, selected) && !disabled) {
                    g_settings.d3d9Backend = static_cast<settings::D3D9Backend>(i);
                    SaveSettings();
                }
                ImGui::EndDisabled();
                if (selected) ImGui::SetItemDefaultFocus();
            }
            ImGui::EndCombo();
        }

        if (!lr) {
            widgets::SettingRow("Triple buffering",
                                "On uses two back buffers. Takes effect after restart");
            int triple = static_cast<int>(g_settings.tripleBuffering);
            if (ImGui::Combo("##TripleBuffering", &triple, kTripleBufferingLabels,
                             static_cast<int>(std::size(kTripleBufferingLabels)))) {
                g_settings.tripleBuffering =
                    static_cast<settings::TripleBufferingMode>(triple);
                SaveSettings();
            }
        }

        if (xiii2 && game::Supports(game::Capability::ShaderCorrection)) {
            settings::GraphicsSettings graphics = settings::Stored();
            widgets::SettingRow(
                "Optimize shadow pipeline",
                "Uses fixed-function depth and renders shadow cascades directly into the final atlas. Takes effect after restart");
            if (ImGui::Checkbox(
                    "##XIII2OptimizeShadowPipeline",
                    &graphics.xiii2OptimizeShadowPipeline)) {
                settings::Save(graphics);
            }
        }

        if (title == game::Title::FinalFantasyXIII || xiii2) {
            widgets::SettingRow(
                "Optimize state submission",
                "Drops exact duplicate Direct3D 9 state calls from the original renderer. Takes effect after restart");
            if (ImGui::Checkbox(
                    "##XIII2OptimizeStateSubmission",
                    &g_settings.xiii2OptimizeStateSubmission)) {
                SaveSettings();
            }
        }

        widgets::SettingRow("Stable scheduling",
                            "Raises game and render-thread priority and disables Windows power throttling. Ignored on Wine/Proton. Takes effect after restart");
        if (ImGui::Checkbox(
                "##SchedulingStability", &g_settings.schedulingStability)) {
            SaveSettings();
        }

        if (lr && game::Supports(game::Capability::HighFpsFacialTiming)) {
            widgets::SettingRow(
                "Facial animation timing",
                "Keeps facial morphs and smoothing correct above 60 FPS");
            if (ImGui::Checkbox(
                    "##HighFpsCorrectness",
                    &g_settings.highFpsCorrectness)) {
                SaveSettings();
            }
        }
        widgets::EndSettingsTable();
    }
}

} // namespace novafix::ui
