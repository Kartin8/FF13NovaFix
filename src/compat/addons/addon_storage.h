#pragma once

#include <windows.h>

#include <string_view>

namespace novafix::compat::addon_storage {

// Routing is limited to each add-on's import table; no process-wide hooks
void Configure(std::wstring_view gameDirectory);
void Register(HMODULE module, std::wstring_view addonPath);

} // namespace novafix::compat::addon_storage
