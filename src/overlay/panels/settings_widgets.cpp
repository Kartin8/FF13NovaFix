#include "overlay/panels/settings_widgets.h"

#include "overlay/overlay_style.h"

#include "imgui.h"

#include <algorithm>
#include <cstring>

namespace novafix::ui::widgets {

void HelpMarker(const char* text) {
    if (!text || !*text) return;
    ImGui::SameLine(0.0f, 5.0f);
    ImGui::TextDisabled("?");
    if (!ImGui::IsItemHovered()) return;
    ImGui::BeginTooltip();
    ImGui::PushTextWrapPos(ImGui::GetFontSize() * 30.0f);
    ImGui::TextUnformatted(text);
    ImGui::PopTextWrapPos();
    ImGui::EndTooltip();
}

bool BeginSettingsTable(const char* identifier, float labelWidth) {
    if (!ImGui::BeginTable(identifier, 2, ImGuiTableFlags_SizingStretchProp |
                                           ImGuiTableFlags_PadOuterX)) {
        return false;
    }
    const float scale = overlay::style::CurrentUiScale();
    const float availW = ImGui::GetContentRegionAvail().x;
    const float desired = std::max(labelWidth, 280.0f) * scale;
    const float resolvedWidth =
        (availW > 0.0f) ? std::min(desired, availW * 0.48f) : desired;
    ImGui::TableSetupColumn("Label", ImGuiTableColumnFlags_WidthFixed,
                            resolvedWidth);
    ImGui::TableSetupColumn("Value", ImGuiTableColumnFlags_WidthStretch);
    return true;
}

void EndSettingsTable() {
    ImGui::EndTable();
}

void DrawFittedText(const char* text, float maxWidth) {
    const char* const hash = std::strstr(text, "##");
    const char* const textEnd = hash ? hash : (text + std::strlen(text));
    const ImVec2 size = ImGui::CalcTextSize(text, textEnd);
    if (size.x <= maxWidth || maxWidth <= 1.0f) {
        ImGui::TextUnformatted(text, textEnd);
        return;
    }

    const float scaleX = std::clamp(maxWidth / size.x, 0.60f, 1.0f);
    const float padY = ImGui::GetStyle().FramePadding.y;
    const ImVec2 origin = ImGui::GetCursorScreenPos();
    const ImVec2 textPos(origin.x, origin.y + padY);
    ImDrawList* const dl = ImGui::GetWindowDrawList();
    const int vtxStart = dl->VtxBuffer.Size;
    dl->AddText(textPos, ImGui::GetColorU32(ImGuiCol_Text), text, textEnd);
    const int vtxEnd = dl->VtxBuffer.Size;
    for (int i = vtxStart; i < vtxEnd; ++i) {
        dl->VtxBuffer[i].pos.x =
            origin.x + (dl->VtxBuffer[i].pos.x - origin.x) * scaleX;
    }
    ImGui::Dummy(ImVec2(size.x * scaleX, size.y + padY * 2.0f));
}

void SettingRow(const char* label, const char* help, const char* note) {
    ImGui::TableNextRow();
    ImGui::TableSetColumnIndex(0);
    ImGui::AlignTextToFramePadding();

    const bool hasNote = (note && *note);
    const bool hasHelp = (help && *help);
    float trailingWidth = 0.0f;
    if (hasNote) trailingWidth += 6.0f + ImGui::CalcTextSize(note).x;
    if (hasHelp) trailingWidth += 5.0f + ImGui::CalcTextSize("?").x;

    const float availWidth = ImGui::GetContentRegionAvail().x;
    const float maxLabelWidth = std::max(40.0f, availWidth - trailingWidth);
    DrawFittedText(label, maxLabelWidth);
    if (hasNote) {
        ImGui::SameLine(0.0f, 6.0f);
        ImGui::TextDisabled("%s", note);
    }
    HelpMarker(help);

    ImGui::TableSetColumnIndex(1);
    ImGui::SetNextItemWidth(-1.0f);
}

} // namespace novafix::ui::widgets
