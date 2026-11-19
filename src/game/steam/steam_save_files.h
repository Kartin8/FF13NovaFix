#pragma once

#include <windows.h>

#include <cstdint>
#include <string>
#include <vector>

namespace novafix::game::steam_cloud::save_files {

constexpr std::int32_t kMaximumSaveBytes = 64 * 1024 * 1024;

bool IsSafeSaveName(const char* name);
std::wstring Root();
std::wstring PathFor(const char* name);
bool EnsureDirectory(const std::wstring& path);
bool AtomicWritePath(const std::wstring& path, const void* data,
                     std::int32_t size, bool makeSingleBackup = false);
bool ReadWholeFile(const std::wstring& path, std::vector<unsigned char>& bytes,
                   std::int32_t maximumBytes = kMaximumSaveBytes);
void SetFileUnixTimestamp(const std::wstring& path, std::int64_t unixSeconds);
std::int64_t FileTimeToUnixSeconds(const FILETIME& time);

} // namespace novafix::game::steam_cloud::save_files

namespace novafix::game::steam_cloud::pending_journals {

bool LoadAchievements(std::vector<std::string>& names);
bool StoreAchievements(const std::vector<std::string>& names);

} // namespace novafix::game::steam_cloud::pending_journals
