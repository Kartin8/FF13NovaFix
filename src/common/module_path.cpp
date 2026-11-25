#include "common/module_path.h"

extern "C" IMAGE_DOS_HEADER __ImageBase;

namespace novafix::path {
namespace {

constexpr DWORD kInitialPathCapacity = 512;
constexpr DWORD kMaximumPathCapacity = 32768;

std::wstring SystemDirectory() {
    DWORD capacity = kInitialPathCapacity;
    while (capacity <= kMaximumPathCapacity) {
        std::wstring buffer(capacity, L'\0');
        const UINT length = GetSystemDirectoryW(buffer.data(), capacity);
        if (length == 0) return {};
        if (length < capacity) {
            buffer.resize(length);
            return buffer;
        }
        capacity = length < kMaximumPathCapacity ? length + 1 : kMaximumPathCapacity + 1;
    }
    return {};
}

bool SamePathSegment(std::wstring_view left, std::wstring_view right) {
    if (left.size() != right.size()) return false;
    if (left.empty()) return true;
    auto normalized = [](std::wstring_view s) {
        std::wstring copy(s);
        for (wchar_t& c : copy) {
            if (c == L'/') c = L'\\';
        }
        return copy;
    };
    const std::wstring a = normalized(left);
    const std::wstring b = normalized(right);
    return CompareStringOrdinal(
               a.data(), static_cast<int>(a.size()),
               b.data(), static_cast<int>(b.size()), TRUE) == CSTR_EQUAL;
}

} // namespace

HMODULE OwnModule() {
    return reinterpret_cast<HMODULE>(&__ImageBase);
}

HMODULE ModuleForAddress(const void* address) {
    HMODULE module = nullptr;
    if (!address) return nullptr;
    GetModuleHandleExW(
        GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS |
            GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
        reinterpret_cast<LPCWSTR>(address), &module);
    return module;
}

std::wstring ModuleFile(HMODULE module) {
    for (DWORD capacity = kInitialPathCapacity; capacity <= kMaximumPathCapacity; capacity *= 2) {
        if (capacity > kMaximumPathCapacity / 2) capacity = kMaximumPathCapacity;
        std::wstring buffer(capacity, L'\0');
        SetLastError(ERROR_SUCCESS);
        const DWORD length = GetModuleFileNameW(module, buffer.data(), capacity);
        if (length == 0) return {};
        if (length < capacity) {
            buffer.resize(length);
            return buffer;
        }
        if (capacity == kMaximumPathCapacity) break;
    }
    return {};
}

std::wstring Directory(std::wstring_view file) {
    while (!file.empty() && (file.back() == L'\\' || file.back() == L'/')) file.remove_suffix(1);
    const size_t separator = file.find_last_of(L"\\/");
    return separator == std::wstring_view::npos ? std::wstring{} : std::wstring(file.substr(0, separator));
}

std::wstring FileName(std::wstring_view file) {
    const size_t separator = file.find_last_of(L"\\/");
    return std::wstring(file.substr(
        separator == std::wstring_view::npos ? 0u : separator + 1u));
}

std::wstring Join(std::wstring_view left, std::wstring_view right) {
    if (left.empty()) return std::wstring(right);
    std::wstring result(left);
    if (result.back() != L'\\' && result.back() != L'/') result.push_back(L'\\');
    result.append(right);
    return result;
}

std::wstring SystemFile(std::wstring_view fileName) {
    const std::wstring directory = SystemDirectory();
    if (directory.empty() || fileName.empty()) return {};
    return Join(directory, fileName);
}

bool Equivalent(std::wstring_view left, std::wstring_view right) {
    while (!left.empty() && (left.back() == L'\\' || left.back() == L'/')) left.remove_suffix(1);
    while (!right.empty() && (right.back() == L'\\' || right.back() == L'/')) right.remove_suffix(1);
    return SamePathSegment(left, right);
}

bool IsWithinDirectory(std::wstring_view file, std::wstring_view directory) {
    while (!directory.empty() &&
           (directory.back() == L'\\' || directory.back() == L'/')) {
        directory.remove_suffix(1);
    }
    if (directory.empty() || file.size() <= directory.size()) return false;
    const wchar_t separator = file[directory.size()];
    if (separator != L'\\' && separator != L'/') return false;
    return SamePathSegment(file.substr(0, directory.size()), directory);
}

std::string WideToUtf8(std::wstring_view value) {
    if (value.empty()) return {};
    const int required = WideCharToMultiByte(
        CP_UTF8, 0, value.data(), static_cast<int>(value.size()),
        nullptr, 0, nullptr, nullptr);
    if (required <= 0) return {};
    std::string result(static_cast<std::size_t>(required), '\0');
    if (WideCharToMultiByte(
            CP_UTF8, 0, value.data(), static_cast<int>(value.size()),
            result.data(), required, nullptr, nullptr) != required) {
        return {};
    }
    return result;
}

} // namespace novafix::path

namespace novafix::settings::storage {
namespace {

INIT_ONCE g_storageOnce = INIT_ONCE_STATIC_INIT;
std::wstring g_moduleDirectory;
std::wstring g_configFile;

BOOL CALLBACK ResolveStoragePaths(PINIT_ONCE, PVOID, PVOID*) {
    const std::wstring modulePath = path::ModuleFile(path::OwnModule());
    if (modulePath.empty()) return TRUE;
    g_moduleDirectory = path::Directory(modulePath);
    if (!g_moduleDirectory.empty()) {
        g_configFile = g_moduleDirectory + L"\\NovaFix.ini";
    }
    return TRUE;
}

void EnsureStoragePaths() {
    InitOnceExecuteOnce(&g_storageOnce, &ResolveStoragePaths, nullptr, nullptr);
}

} // namespace

const std::wstring& ModuleDirectory() {
    EnsureStoragePaths();
    return g_moduleDirectory;
}

const std::wstring& ConfigFile() {
    EnsureStoragePaths();
    return g_configFile;
}

} // namespace novafix::settings::storage
