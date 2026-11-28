#pragma once

#include <array>
#include <cwchar>
#include <string>
#include <string_view>

namespace novafix::compat {

inline constexpr std::wstring_view kPrimaryAddonDirectoryName = L"addons";
inline constexpr std::array<std::wstring_view, 5> kAddonDirectoryNames{
    kPrimaryAddonDirectoryName,
    L"extra",
    L"extras",
    L"mods",
    L"dll",
};

inline bool HasLoadableModuleExtension(std::wstring_view filePath) {
    const std::size_t dot = filePath.find_last_of(L'.');
    if (dot == std::wstring_view::npos) return false;
    const std::wstring extension(filePath.substr(dot));
    return _wcsicmp(extension.c_str(), L".dll") == 0 ||
           _wcsicmp(extension.c_str(), L".asi") == 0;
}

namespace addon_loader {

// Reuse the first existing add-on directory instead of creating "addons"
// If none exists, "addons" is created. Set before Initialize()
void SetReuseExistingDirectoryPolicy(bool enabled);

// Call after DllMain; loaded modules remain until process exit
void Initialize();

unsigned LoadedCount();

} // namespace addon_loader
} // namespace novafix::compat
