#include "overlay/settings_window.h"

#include "common/module_path.h"
#include "compat/compatibility.h"
#include "game/core/game_profile.h"
#include "game/titles/lightning_returns/ui/native_menu_bridge.h"
#include "overlay/input/overlay_gamepad.h"
#include "overlay/overlay.h"
#include "overlay/overlay_style.h"
#include "overlay/panels/diagnostics_panel.h"
#include "overlay/panels/graphics_panel.h"
#include "overlay/panels/input_panel.h"
#include "overlay/panels/other_panel.h"
#include "overlay/panels/performance_panel.h"
#include "overlay/panels/plugin_panel.h"
#include "overlay/ui_state.h"
#include "patch/registry.h"
#include "runtime/restart.h"
#include "settings/input_settings.h"

#include "imgui.h"

#include <algorithm>
#include <cmath>

namespace novafix::ui {
namespace {

using PanelDrawFn = void (*)();

bool g_restarting = false;
ULONGLONG g_restartFailedUntil{};
PanelDrawFn g_currentPanel{};
unsigned g_selectedTab{};
bool g_restoreTabPending{};
bool g_scrollResetPending{};
bool g_focusContentPending{};

std::string DetectionFileName(const std::vector<compat::compatibility::Detection>& items) {
    if (items.empty() || items[0].path.empty()) return {};
    const std::wstring& full = items[0].path;
    const std::size_t slash = full.find_last_of(L"\\/");
    const std::wstring base = (slash != std::wstring::npos) ? full.substr(slash + 1) : full;
    return path::WideToUtf8(base);
}

void DrawCompatibilityBanner() {
    const compat::compatibility::Report report =
        compat::compatibility::CurrentReport();
    if (report.blocked.empty() && report.active.empty()) return;

    ImGui::PushStyleColor(ImGuiCol_Text, ImVec4(1.0f, 0.72f, 0.28f, 1.0f));
    if (!report.active.empty()) {
        const std::string file = DetectionFileName(report.active);
        if (!file.empty()) {
            ImGui::TextWrapped("Conflicting mod detected: %s", file.c_str());
        } else {
            ImGui::TextWrapped("Conflicting mod detected.");
        }
        ImGui::TextWrapped(
            "NovaFix patches were disabled - remove this file from the game folder and restart.");
    } else {
        const std::string file = DetectionFileName(report.blocked);
        if (!file.empty()) {
            ImGui::TextWrapped("Blocked conflicting mod: %s", file.c_str());
        } else {
            ImGui::TextWrapped("Blocked conflicting mod.");
        }
        ImGui::TextWrapped(
            "You can safely remove this file from the game folder.");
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

void DrawBuildSupportBanner() {
    const auto& profile = game::CurrentProfile();
    if (profile.support == game::BuildSupport::ExactBuild ||
        profile.support == game::BuildSupport::CompatibleLayout) return;

    ImGui::TextWrapped(
        "This game build is not supported. Settings that require game-specific fixes are unavailable.");
    ImGui::Separator();
}

struct TabEntry {
    const char* name;
    unsigned index;
    PanelDrawFn draw;
};

PanelDrawFn DrawTabBar() {
    const bool showGraphics =
        game::CurrentProfile().title != game::Title::LightningReturns ||
        game::lr_native_menu_bridge::Available() ||
        game::Supports(game::Capability::FieldOfView);
    if (g_selectedTab > 5u || (!showGraphics && g_selectedTab == 1u)) {
        g_selectedTab = 0u;
    }

    TabEntry tabs[6]{};
    unsigned count = 0u;
    tabs[count++] = {"General", 0u, &DrawOtherPanel};
    if (showGraphics) tabs[count++] = {"Graphics", 1u, &DrawGraphicsPanel};
    tabs[count++] = {"Performance", 2u, &DrawPerformancePanel};
    tabs[count++] = {"Input", 3u, &DrawInputPanel};
    tabs[count++] = {"Diagnostics", 4u, &DrawDiagnosticsPanel};
    tabs[count++] = {"Add-ons", 5u, &DrawPluginPanel};

    const bool anyPopupOpen = ImGui::IsPopupOpen(
        nullptr, ImGuiPopupFlags_AnyPopupId | ImGuiPopupFlags_AnyPopupLevel);
    if (!anyPopupOpen && !ImGui::IsAnyItemActive()) {
        int step = 0;
        if (ImGui::IsKeyPressed(ImGuiKey_GamepadL1, true)) step = -1;
        if (ImGui::IsKeyPressed(ImGuiKey_GamepadR1, true)) step = 1;
        if (step != 0) {
            unsigned currentPos = 0u;
            for (unsigned i = 0u; i < count; ++i) {
                if (tabs[i].index == g_selectedTab) {
                    currentPos = i;
                    break;
                }
            }
            const unsigned nextPos =
                (currentPos + count + static_cast<unsigned>(step)) % count;
            g_selectedTab = tabs[nextPos].index;
            g_restoreTabPending = true;
            g_scrollResetPending = true;
            g_focusContentPending = true;
            state::SaveSelectedTab(g_selectedTab);
        }
    }

    const bool classic = settings::ActiveInput().classicOverlayStyle;
    if (classic) {
        PanelDrawFn activeDraw = tabs[0].draw;
        if (ImGui::BeginTabBar("##NovaFixClassicTabs")) {
            for (unsigned i = 0u; i < count; ++i) {
                const ImGuiTabItemFlags flags =
                    (tabs[i].index == g_selectedTab && g_restoreTabPending)
                        ? ImGuiTabItemFlags_SetSelected : 0;
                ImGui::PushItemFlag(ImGuiItemFlags_NoNav, true);
                const bool visible = ImGui::BeginTabItem(tabs[i].name, nullptr, flags);
                ImGui::PopItemFlag();
                if (ImGui::IsItemClicked() && tabs[i].index != g_selectedTab) {
                    g_selectedTab = tabs[i].index;
                    g_scrollResetPending = true;
                    state::SaveSelectedTab(g_selectedTab);
                }
                if (visible) {
                    if (!g_restoreTabPending && tabs[i].index != g_selectedTab) {
                        g_selectedTab = tabs[i].index;
                        state::SaveSelectedTab(g_selectedTab);
                    }
                    activeDraw = tabs[i].draw;
                    ImGui::EndTabItem();
                }
            }
            ImGui::EndTabBar();
        }
        g_restoreTabPending = false;
        return activeDraw;
    }

    const float uiScale = overlay::style::CurrentUiScale();
    const float availW = ImGui::GetContentRegionAvail().x;
    const float fontSize = ImGui::GetFontSize();
    const float tabH = std::max(30.0f * uiScale, fontSize + 14.0f * uiScale);
    const float pad = 2.0f * uiScale;
    const float innerW = availW - pad * 2.0f;
    const float innerH = tabH - pad * 2.0f;
    const float tabW = innerW / static_cast<float>(count);
    const ImVec2 barOrigin = ImGui::GetCursorScreenPos();
    ImDrawList* const dl = ImGui::GetWindowDrawList();
    ImFont* const font = ImGui::GetFont();

    const ImVec2 trackMin = barOrigin;
    const ImVec2 trackMax(barOrigin.x + availW, barOrigin.y + tabH);
    dl->AddRectFilled(trackMin, trackMax, IM_COL32(12, 18, 28, 235), 4.0f * uiScale);
    dl->AddRect(trackMin, trackMax, IM_COL32(38, 54, 78, 185), 4.0f * uiScale);

    PanelDrawFn activeDraw = tabs[0].draw;
    ImGui::PushItemFlag(ImGuiItemFlags_NoNav, true);
    for (unsigned i = 0u; i < count; ++i) {
        const float x0 = std::floor(barOrigin.x + pad + tabW * static_cast<float>(i));
        const float x1 = (i + 1u == count)
            ? (barOrigin.x + availW - pad)
            : std::floor(barOrigin.x + pad + tabW * static_cast<float>(i + 1u));
        const ImVec2 pMin(x0, barOrigin.y + pad);
        const ImVec2 pMax(x1, barOrigin.y + pad + innerH);

        ImGui::SetCursorScreenPos(pMin);
        ImGui::PushID(static_cast<int>(tabs[i].index));
        const bool clicked = ImGui::InvisibleButton("##Tab", ImVec2(x1 - x0, innerH));
        const bool hovered = ImGui::IsItemHovered();
        ImGui::PopID();

        if (clicked && tabs[i].index != g_selectedTab) {
            g_selectedTab = tabs[i].index;
            g_scrollResetPending = true;
            state::SaveSelectedTab(g_selectedTab);
        }

        const bool selected = (tabs[i].index == g_selectedTab);
        if (selected) activeDraw = tabs[i].draw;

        ImU32 textCol = IM_COL32(162, 174, 192, 255);
        if (selected) {
            dl->AddRectFilled(pMin, pMax, IM_COL32(30, 66, 110, 255), 3.0f);
            textCol = IM_COL32(248, 250, 255, 255);
        } else if (hovered) {
            dl->AddRectFilled(pMin, pMax, IM_COL32(22, 38, 62, 210), 3.0f);
            textCol = IM_COL32(224, 232, 244, 255);
        }

        const ImVec2 textSz = font->CalcTextSizeA(fontSize, FLT_MAX, 0.0f, tabs[i].name);
        const ImVec2 textPos(
            std::floor(pMin.x + ((x1 - x0) - textSz.x) * 0.5f),
            std::floor(pMin.y + (innerH - textSz.y) * 0.5f));
        dl->AddText(font, fontSize, textPos, textCol, tabs[i].name);
    }
    ImGui::PopItemFlag();

    ImGui::SetCursorScreenPos(ImVec2(barOrigin.x, barOrigin.y + tabH + 8.0f));

    g_restoreTabPending = false;
    return activeDraw;
}

bool DrawOverlayScrollbar(const ImVec2& childPos, const ImVec2& childSize,
                          float scrollY, float maxScroll, float& outScrollY) {
    static float s_dragGrabOffset = 0.0f;
    if (maxScroll <= 1.0f) return false;

    const float uiScale = overlay::style::CurrentUiScale();
    const float gutterW = std::max(8.0f * uiScale, ImGui::GetStyle().WindowPadding.x);
    const float trackTop = childPos.y + 4.0f * uiScale;
    const float trackBottom = childPos.y + childSize.y - 4.0f * uiScale;
    const float trackH = trackBottom - trackTop;
    if (trackH <= 16.0f * uiScale) return false;

    const float thumbH = std::clamp(
        trackH * (childSize.y / (childSize.y + maxScroll)),
        24.0f * uiScale, trackH);
    const float travel = std::max(1.0f, trackH - thumbH);
    const float thumbY = trackTop + (scrollY / maxScroll) * travel;

    const ImVec2 savedCursor = ImGui::GetCursorScreenPos();
    const ImVec2 hitMin(childPos.x + childSize.x, trackTop);
    const ImVec2 hitSize(gutterW, trackH);
    ImGui::SetCursorScreenPos(hitMin);
    ImGui::PushItemFlag(ImGuiItemFlags_NoNav, true);
    ImGui::InvisibleButton("##NovaFixOverlayScrollbar", hitSize);
    ImGui::PopItemFlag();
    const bool hovered = ImGui::IsItemHovered();
    const bool active = ImGui::IsItemActive();
    const bool clicked = ImGui::IsItemActivated();
    ImGui::SetCursorScreenPos(savedCursor);

    const ImVec2 mouse = ImGui::GetIO().MousePos;
    if (clicked) {
        s_dragGrabOffset = (mouse.y >= thumbY && mouse.y <= thumbY + thumbH)
            ? (mouse.y - thumbY)
            : (thumbH * 0.5f);
    }

    bool changed = false;
    float displayScrollY = scrollY;
    if (active) {
        const float targetTop =
            std::clamp(mouse.y - s_dragGrabOffset, trackTop, trackTop + travel);
        displayScrollY = ((targetTop - trackTop) / travel) * maxScroll;
        outScrollY = displayScrollY;
        changed = true;
    }

    const float activeThumbY = trackTop + (displayScrollY / maxScroll) * travel;
    const float barW = (hovered || active) ? (7.5f * uiScale) : (6.0f * uiScale);
    const float centerX = childPos.x + childSize.x + gutterW * 0.5f;
    const float x0 = std::floor(centerX - barW * 0.5f);
    const float x1 = x0 + barW;

    ImU32 color = IM_COL32(105, 148, 205, 130);
    if (active) {
        color = IM_COL32(140, 195, 255, 235);
    } else if (hovered) {
        color = IM_COL32(125, 175, 235, 200);
    }

    ImDrawList* const dl = ImGui::GetWindowDrawList();
    dl->AddRectFilled(ImVec2(x0, activeThumbY), ImVec2(x1, activeThumbY + thumbH),
                      color, barW * 0.5f);
    return changed;
}

void DrawRestart(HWND gameWindow) {
    ImGui::Separator();
    const float uiScale = overlay::style::CurrentUiScale();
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
    } else if (overlay::OpenedByGamepad()) {
        ImGui::AlignTextToFramePadding();
        ImGui::TextDisabled("Y / Triangle - Close");
        leftContent = true;
    }

    if (leftContent) ImGui::SameLine();
    ImGui::SetCursorPosX(std::max(rowStart, rightEdge - width));
    const auto support = game::CurrentProfile().support;
    const bool unsupportedBuild =
        support != game::BuildSupport::ExactBuild &&
        support != game::BuildSupport::CompatibleLayout;
    ImGui::BeginDisabled(g_restarting || unsupportedBuild);
    if (ImGui::Button("Restart", ImVec2(width, 0.0f))) {
        FinishSettingsEdits();
        g_restarting = restart::ScheduleCurrentProcessRestart(gameWindow);
        if (!g_restarting) g_restartFailedUntil = GetTickCount64() + 3500;
    }
    ImGui::EndDisabled();
    if (unsupportedBuild && ImGui::IsItemHovered(ImGuiHoveredFlags_AllowWhenDisabled)) {
        ImGui::SetTooltip("This game build is not supported.");
    }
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
    static bool s_applyScrollbarScroll = false;
    static float s_pendingScrollY = 0.0f;

    const float uiScale = overlay::style::CurrentUiScale();
    const float footerHeight =
        ImGui::GetFrameHeightWithSpacing() + ImGui::GetStyle().ItemSpacing.y * 2.0f;
    if (g_focusContentPending) {
        ImGui::SetNextWindowFocus();
        g_focusContentPending = false;
    }
    const bool classic = settings::ActiveInput().classicOverlayStyle;
    const PanelDrawFn activePanel = DrawTabBar();
    ImGui::PushStyleVar(
        ImGuiStyleVar_WindowPadding,
        classic ? ImGui::GetStyle().WindowPadding : ImVec2(0.0f, 4.0f * uiScale));
    const ImGuiWindowFlags childFlags =
        classic ? ImGuiWindowFlags_None : ImGuiWindowFlags_NoScrollbar;
    ImGui::BeginChild(
        "##NovaFixContent", ImVec2(0.0f, -footerHeight),
        ImGuiChildFlags_AlwaysUseWindowPadding |
            ImGuiChildFlags_NavFlattened,
        childFlags);
    ImGui::PopStyleVar();
    if (g_scrollResetPending) {
        ImGui::SetScrollY(0.0f);
        g_scrollResetPending = false;
        s_applyScrollbarScroll = false;
    } else if (s_applyScrollbarScroll) {
        ImGui::SetScrollY(s_pendingScrollY);
        s_applyScrollbarScroll = false;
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
    DrawBuildSupportBanner();
    if (g_currentPanel != activePanel) {
        FinishSettingsEdits();
        g_currentPanel = activePanel;
    }
    if (activePanel) activePanel();
    const ImVec2 childPos = ImGui::GetWindowPos();
    const ImVec2 childSize = ImGui::GetWindowSize();
    const float childScrollY = ImGui::GetScrollY();
    const float childMaxScroll = ImGui::GetScrollMaxY();
    ImGui::EndChild();
    if (!classic && DrawOverlayScrollbar(
                        childPos, childSize, childScrollY, childMaxScroll,
                        s_pendingScrollY)) {
        s_applyScrollbarScroll = true;
    }
    DrawRestart(gameWindow);
}

} // namespace novafix::ui
