#include "game/steam/steam_save_files.h"

#include <algorithm>
#include <atomic>
#include <cctype>
#include <cstdio>
#include <cstring>
#include <iterator>
#include <limits>

namespace novafix::game::steam_cloud::save_files {
namespace {

constexpr wchar_t kRelativeRoot[] = L"SquareEnix\\FinalFantasyXIII-2\\save";
constexpr std::uint64_t kWindowsEpochTicks = 116444736000000000ULL;
std::atomic_uint32_t g_temporarySequence{};

bool WriteAll(HANDLE file, const void* data, std::int32_t size) {
    const auto* cursor = static_cast<const unsigned char*>(data);
    DWORD remaining = static_cast<DWORD>(size);
    while (remaining != 0u) {
        DWORD written{};
        if (!WriteFile(file, cursor, remaining, &written, nullptr) ||
            written == 0u) {
            return false;
        }
        cursor += written;
        remaining -= written;
    }
    return true;
}

} // namespace

bool IsSafeSaveName(const char* name) {
    if (!name || !*name) return false;
    const std::size_t length = std::strlen(name);
    if (length > 127u || std::strstr(name, "..")) return false;
    for (std::size_t i = 0u; i < length; ++i) {
        const unsigned char c = static_cast<unsigned char>(name[i]);
        if (!(std::isalnum(c) || c == '_' || c == '-' || c == '.')) {
            return false;
        }
    }
    const char* dot = std::strrchr(name, '.');
    return dot && _stricmp(dot, ".dat") == 0;
}

std::wstring Root() {
    const DWORD required = GetEnvironmentVariableW(L"LOCALAPPDATA", nullptr, 0u);
    if (!required) return {};
    std::wstring root(required, L'\0');
    const DWORD length = GetEnvironmentVariableW(L"LOCALAPPDATA", root.data(), required);
    if (!length || length >= required) return {};
    root.resize(length);
    root.push_back(L'\\');
    root.append(kRelativeRoot);
    return root;
}

std::wstring PathFor(const char* name) {
    if (!IsSafeSaveName(name)) return {};
    std::wstring path = Root();
    if (path.empty()) return {};
    path.push_back(L'\\');
    for (const char* p = name; *p; ++p) {
        path.push_back(static_cast<wchar_t>(static_cast<unsigned char>(*p)));
    }
    return path;
}

bool EnsureDirectory(const std::wstring& path) {
    if (path.empty()) return false;
    std::wstring current;
    current.reserve(path.size());
    for (const wchar_t character : path) {
        current.push_back(character);
        if (character != L'\\' && character != L'/') continue;
        if (current.size() <= 3u) continue;
        CreateDirectoryW(current.c_str(), nullptr);
    }
    return CreateDirectoryW(path.c_str(), nullptr) != FALSE ||
           GetLastError() == ERROR_ALREADY_EXISTS;
}

bool AtomicWritePath(const std::wstring& path, const void* data,
                     std::int32_t size, bool makeSingleBackup) {
    if (path.empty() || size < 0 || size > kMaximumSaveBytes ||
        (size != 0 && !data)) {
        return false;
    }

    wchar_t suffix[64]{};
    _snwprintf_s(
        suffix, std::size(suffix), _TRUNCATE, L".novafix.%08lX.%u.tmp",
        GetCurrentProcessId(), g_temporarySequence.fetch_add(1u));
    const std::wstring temporary = path + suffix;
    HANDLE file = CreateFileW(
        temporary.c_str(), GENERIC_WRITE, 0u, nullptr, CREATE_ALWAYS,
        FILE_ATTRIBUTE_NORMAL, nullptr);
    if (file == INVALID_HANDLE_VALUE) return false;
    const bool written = WriteAll(file, data, size);
    CloseHandle(file);
    if (!written) {
        DeleteFileW(temporary.c_str());
        return false;
    }

    if (makeSingleBackup &&
        GetFileAttributesW(path.c_str()) != INVALID_FILE_ATTRIBUTES) {
        const std::wstring backup = path + L".novafix.bak";
        if (ReplaceFileW(path.c_str(), temporary.c_str(), backup.c_str(),
                         0u, nullptr, nullptr) != FALSE) {
            return true;
        }
    }

    if (MoveFileExW(temporary.c_str(), path.c_str(),
                    MOVEFILE_REPLACE_EXISTING) != FALSE) {
        return true;
    }
    DeleteFileW(temporary.c_str());
    return false;
}

bool ReadWholeFile(const std::wstring& path, std::vector<unsigned char>& bytes,
                   std::int32_t maximumBytes) {
    bytes.clear();
    HANDLE file = CreateFileW(
        path.c_str(), GENERIC_READ,
        FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
        nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (file == INVALID_HANDLE_VALUE) return false;
    LARGE_INTEGER length{};
    if (!GetFileSizeEx(file, &length) || length.QuadPart < 0 ||
        length.QuadPart > maximumBytes) {
        CloseHandle(file);
        return false;
    }
    bytes.resize(static_cast<std::size_t>(length.QuadPart));
    std::size_t position{};
    bool ok = true;
    while (position < bytes.size()) {
        DWORD read{};
        const DWORD requested = static_cast<DWORD>((std::min<std::size_t>)(
            bytes.size() - position,
            std::numeric_limits<DWORD>::max()));
        if (!ReadFile(file, bytes.data() + position, requested, &read, nullptr) ||
            read == 0u) {
            ok = false;
            break;
        }
        position += read;
    }
    CloseHandle(file);
    if (!ok) bytes.clear();
    return ok;
}

void SetFileUnixTimestamp(const std::wstring& path, std::int64_t unixSeconds) {
    if (path.empty() || unixSeconds <= 0) return;
    HANDLE file = CreateFileW(
        path.c_str(), FILE_WRITE_ATTRIBUTES,
        FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
        nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (file == INVALID_HANDLE_VALUE) return;
    ULARGE_INTEGER value{};
    value.QuadPart = static_cast<std::uint64_t>(unixSeconds) * 10000000ULL +
                     kWindowsEpochTicks;
    const FILETIME ft{value.LowPart, value.HighPart};
    SetFileTime(file, nullptr, nullptr, &ft);
    CloseHandle(file);
}

std::int64_t FileTimeToUnixSeconds(const FILETIME& time) {
    ULARGE_INTEGER value{};
    value.LowPart = time.dwLowDateTime;
    value.HighPart = time.dwHighDateTime;
    return value.QuadPart > kWindowsEpochTicks
        ? static_cast<std::int64_t>(
              (value.QuadPart - kWindowsEpochTicks) / 10000000ULL)
        : 0;
}

} // namespace novafix::game::steam_cloud::save_files

namespace novafix::game::steam_cloud::pending_journals {
namespace {

constexpr wchar_t kAchievementFile[] = L"NovaFix.pending-achievements";
constexpr std::int32_t kMaximumMetadataBytes = 64 * 1024;

} // namespace

bool LoadAchievements(std::vector<std::string>& names) {
    names.clear();
    const std::wstring root = save_files::Root();
    if (root.empty()) return false;
    std::vector<unsigned char> bytes;
    if (!save_files::ReadWholeFile(
            root + L'\\' + kAchievementFile, bytes, kMaximumMetadataBytes)) {
        return true;
    }
    std::string current;
    for (const unsigned char c : bytes) {
        if (c == '\r') continue;
        if (c == '\n') {
            if (!current.empty() && current.size() <= 127u) {
                names.push_back(current);
            }
            current.clear();
        } else if (c >= 0x20u && c != '\\') {
            current.push_back(static_cast<char>(c));
        }
    }
    if (!current.empty() && current.size() <= 127u) names.push_back(current);
    std::sort(names.begin(), names.end());
    names.erase(std::unique(names.begin(), names.end()), names.end());
    return true;
}

bool StoreAchievements(const std::vector<std::string>& names) {
    const std::wstring root = save_files::Root();
    if (root.empty()) return false;
    const std::wstring path = root + L'\\' + kAchievementFile;
    if (names.empty()) {
        // Delete empty file so we do not leave 0-byte metadata clutter on disk.
        return DeleteFileW(path.c_str()) != FALSE ||
               GetLastError() == ERROR_FILE_NOT_FOUND ||
               GetLastError() == ERROR_PATH_NOT_FOUND;
    }
    if (!save_files::EnsureDirectory(root)) return false;
    std::string contents;
    for (const std::string& name : names) {
        if (name.empty() || name.size() > 127u ||
            name.find_first_of("\r\n\\") != std::string::npos) {
            continue;
        }
        contents.append(name);
        contents.push_back('\n');
    }
    if (contents.size() > static_cast<std::size_t>(kMaximumMetadataBytes)) {
        return false;
    }
    return save_files::AtomicWritePath(
        path, contents.data(), static_cast<std::int32_t>(contents.size()), false);
}

} // namespace novafix::game::steam_cloud::pending_journals
