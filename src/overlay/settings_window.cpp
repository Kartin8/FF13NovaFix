#include "overlay/settings_window.h"

#include "compat/compatibility.h"
#include "game/core/game_profile.h"
#include "overlay/input/overlay_gamepad.h"
#include "overlay/panels/diagnostics_panel.h"
#include "overlay/panels/graphics_panel.h"
#include "overlay/panels/input_panel.h"
#include "overlay/panels/other_panel.h"
#include "overlay/panels/performance_panel.h"
#include "overlay/panels/plugin_panel.h"
#include "overlay/ui_state.h"
#include "patch/registry.h"
#include "runtime/restart.h"

#include "imgui.h"

#include <algorithm>
#include <limits>

namespace novafix::ui {
namespace {

bool g_restarting = false;
ULONGLONG g_restartFailedUntil{};
void (*g_currentPanel)(){};
unsigned g_selectedTab{};
unsigned g_visibleTab{};
bool g_restoreTabPending{};
bool g_tabClickedThisFrame{};
bool g_scrollResetPending{};
bool g_focusContentPending{};

void DrawCompatibilityBanner() {
    const compat::compatibility::Report report =
        compat::compatibility::CurrentReport();
    if (report.blocked.empty() && report.active.empty()) return;

    ImGui::PushStyleColor(ImGuiCol_Text, ImVec4(1.0f, 0.72f, 0.28f, 1.0f));
    if (!report.active.empty()) {
        ImGui::TextWrapped(
            "FF13Fix or FF13Fix PLUS is already running. "
            "Conflicting fixes were disabled");
    } else {
        ImGui::TextWrapped(
            "FF13Fix or FF13Fix PLUS was blocked before conflicting fixes could load");
    }
    ImGui::PopStyleColor();
    ImGui::Separator();
}

void DrawPatchSafetyBanner() {
    const patch::registry::Summary summary = patch::registry::CurrentSummary();
    if (!summary.conflicts && !summary.integrityLost) return;

    ImGui::PushStyleColor(ImGuiCol_Text, ImVec4(1.0f, 0.48f, 0.30f, 1.0f));
    if (summary.integrityLost) {
        ImGui::TextWrapped(
            "Another mod changed this fix after it was installed. No further changes were made");
    } else {
        ImGui::TextWrapped(
            "Another mod already changed the same part of the game. No changes were made");
    }
    ImGui::PopStyleColor();
    ImGui::Separator();
}

void DrawTab(const char* name, unsigned index, void (*draw)()) {
    const ImGuiTabItemFlags flags =
        g_restoreTabPending && index == g_selectedTab
            ? ImGuiTabItemFlags_SetSelected : 0;
    ImGui::PushItemFlag(ImGuiItemFlags_NoNav, true);
    const bool visible = ImGui::BeginTabItem(name, nullptr, flags);
    ImGui::PopItemFlag();
    if (ImGui::IsItemClicked() && index != g_selectedTab) {
        g_selectedTab = index;
        g_tabClickedThisFrame = true;
        state::SaveSelectedTab(index);
    }
    if (!visible) return;
    g_visibleTab = index;
    if (g_currentPanel != draw) {
        FinishSettingsEdits();
        g_currentPanel = draw;
    }
    draw();
    ImGui::EndTabItem();
}

void DrawTabs() {
    const bool showGraphics = game::CurrentProfile().title !=
                              game::Title::LightningReturns;
    if (g_selectedTab > 5u || (!showGraphics && g_selectedTab == 1u)) {
        g_selectedTab = 0u;
    }

    const bool anyPopupOpen = ImGui::IsPopupOpen(
        nullptr, ImGuiPopupFlags_AnyPopupId | ImGuiPopupFlags_AnyPopupLevel);
    if (!anyPopupOpen && !ImGui::IsAnyItemActive()) {
        int step = 0;
        if (ImGui::IsKeyPressed(ImGuiKey_GamepadL1, false)) step = -1;
        if (ImGui::IsKeyPressed(ImGuiKey_GamepadR1, false)) step = 1;
        if (step != 0) {
            unsigned order[6]{0u, 1u, 2u, 3u, 4u, 5u};
            unsigned count = 6u;
            if (!showGraphics) {
                order[1] = 2u;
                order[2] = 3u;
                order[3] = 4u;
                order[4] = 5u;
                count = 5u;
            }
            unsigned currentPos = 0u;
            for (unsigned i = 0u; i < count; ++i) {
                if (order[i] == g_selectedTab) {
                    currentPos = i;
                    break;
                }
            }
            const unsigned nextPos =
                (currentPos + count + static_cast<unsigned>(step)) % count;
            g_selectedTab = order[nextPos];
            g_restoreTabPending = true;
            g_scrollResetPending = true;
            g_focusContentPending = true;
            state::SaveSelectedTab(g_selectedTab);
        }
    }

    if (!ImGui::BeginTabBar("##NovaFixTabs")) return;
    g_visibleTab = std::numeric_limits<unsigned>::max();
    g_tabClickedThisFrame = false;
    DrawTab("General", 0u, &DrawOtherPanel);
    if (showGraphics) DrawTab("Graphics", 1u, &DrawGraphicsPanel);
    DrawTab("Performance", 2u, &DrawPerformancePanel);
    DrawTab("Input", 3u, &DrawInputPanel);
    DrawTab("Diagnostics", 4u, &DrawDiagnosticsPanel);
    DrawTab("Add-ons", 5u, &DrawPluginPanel);
    ImGui::EndTabBar();
    if (g_restoreTabPending) {
        g_restoreTabPending = false;
    } else if (!g_tabClickedThisFrame &&
               g_visibleTab != std::numeric_limits<unsigned>::max() &&
               g_visibleTab != g_selectedTab) {
        g_selectedTab = g_visibleTab;
        state::SaveSelectedTab(g_selectedTab);
    }
}

void DrawRestart(HWND gameWindow) {
    ImGui::Separator();
    const float uiScale = std::max(1.0f, ImGui::GetFontSize() / 15.0f);
    const float width = 100.0f * uiScale;
    const float rowStart = ImGui::GetCursorPosX();
    const float rightEdge = rowStart + ImGui::GetContentRegionAvail().x;

    bool leftContent = false;
    if (GetTickCount64() < g_restartFailedUntil) {
        ImGui::TextColored(
            ImVec4(1.0f, 0.42f, 0.32f, 1.0f), "Restart failed");
        leftContent = true;
    } else if (g_currentPanel == &DrawPluginPanel) {
        ImGui::AlignTextToFramePadding();
        ImGui::TextDisabled(
            "Prefix filenames with 00_, 01_, etc. to control add-on load order");
        leftContent = true;
    } else if ((ImGui::GetIO().BackendFlags &
                ImGuiBackendFlags_HasGamepad) != 0) {
        ImGui::AlignTextToFramePadding();
        ImGui::TextDisabled("Y - Close");
        leftContent = true;
    }

    if (leftContent) ImGui::SameLine();
    ImGui::SetCursorPosX(std::max(rowStart, rightEdge - width));
    ImGui::BeginDisabled(g_restarting);
    if (ImGui::Button("Restart", ImVec2(width, 0.0f))) {
        FinishSettingsEdits();
        g_restarting = restart::ScheduleCurrentProcessRestart(gameWindow);
        if (!g_restarting) g_restartFailedUntil = GetTickCount64() + 3500;
    }
    ImGui::EndDisabled();
}

} // namespace

void RestoreSettingsWindowState() {
    g_selectedTab = state::SelectedTab();
    g_restoreTabPending = true;
    g_currentPanel = nullptr;
}

void FinishSettingsEdits() {
    FinishGraphicsEdit();
    FinishPerformanceEdit();
    FinishInputEdit();
    g_currentPanel = nullptr;
}

void DrawSettingsWindow(HWND gameWindow) {
    const float uiScale = std::max(1.0f, ImGui::GetFontSize() / 15.0f);
    if (g_focusContentPending) {
        ImGui::SetNextWindowFocus();
        g_focusContentPending = false;
    }
    ImGui::BeginChild(
        "##NovaFixContent", ImVec2(0.0f, -38.0f * uiScale),
        ImGuiChildFlags_AlwaysUseWindowPadding |
            ImGuiChildFlags_NavFlattened,
        ImGuiWindowFlags_AlwaysVerticalScrollbar);
    if (g_scrollResetPending) {
        ImGui::SetScrollY(0.0f);
        g_scrollResetPending = false;
    }
    const bool anyPopupOpen = ImGui::IsPopupOpen(
        nullptr, ImGuiPopupFlags_AnyPopupId | ImGuiPopupFlags_AnyPopupLevel);
    if (!anyPopupOpen) {
        const float scrollInput = input::overlay_gamepad::RightStickScrollY();
        if (scrollInput != 0.0f) {
            const float dt = std::clamp(ImGui::GetIO().DeltaTime, 0.0f, 0.1f);
            const float maxScroll = ImGui::GetScrollMaxY();
            if (maxScroll > 0.0f) {
                const float nextY = std::clamp(
                    ImGui::GetScrollY() + scrollInput * 540.0f * uiScale * dt,
                    0.0f, maxScroll);
                ImGui::SetScrollY(nextY);
            }
        }
    }
    DrawCompatibilityBanner();
    DrawPatchSafetyBanner();
    DrawTabs();
    ImGui::EndChild();
    DrawRestart(gameWindow);
}

} // namespace novafix::ui
