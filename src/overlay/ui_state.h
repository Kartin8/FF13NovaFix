#pragma once

#include "imgui.h"

namespace novafix::ui::state {

// Returns a stable UTF-8 path in the user's local application data directory.
// A null result leaves Dear ImGui's disk persistence disabled.
const char* ImGuiIniPath();

unsigned SelectedTab();
void SaveSelectedTab(unsigned tab);
bool CollapsingHeader(const char* label, const wchar_t* key,
                      ImGuiTreeNodeFlags flags = 0);

} // namespace novafix::ui::state
