#pragma once

#include <windows.h>

#include <string>
#include <string_view>

namespace novafix::path {

HMODULE OwnModule();
HMODULE ModuleForAddress(const void* address);
std::wstring ModuleFile(HMODULE module);
std::wstring Directory(std::wstring_view file);
std::wstring FileName(std::wstring_view file);
std::wstring Join(std::wstring_view left, std::wstring_view right);
std::wstring SystemFile(std::wstring_view fileName);
bool Equivalent(std::wstring_view left, std::wstring_view right);
bool IsWithinDirectory(std::wstring_view file, std::wstring_view directory);
std::string WideToUtf8(std::wstring_view value);

} // namespace novafix::path

namespace novafix::settings::storage {

const std::wstring& ModuleDirectory();
const std::wstring& ConfigFile();

} // namespace novafix::settings::storage
