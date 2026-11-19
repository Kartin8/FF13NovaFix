#include "game/steam/steam_remote_storage_proxy.h"

#include "common/guarded_call.h"
#include "diagnostics/log.h"
#include "game/steam/steam_remote_storage_interface.h"
#include "game/steam/steam_save_files.h"

#include <windows.h>

#include <algorithm>
#include <cstdint>
#include <cstring>
#include <string>
#include <vector>

namespace novafix::game::steam_cloud::remote_storage {
namespace {

constexpr std::int64_t kTimestampSlackSeconds = 2;
constexpr std::int32_t kMaxSaveBytes = save_files::kMaximumSaveBytes;

struct CatalogEntry {
    std::string name;
    std::int32_t size{};
    std::int64_t timestamp{};
};

struct WriteStream {
    UGCFileWriteStreamHandle handle{};
    std::string name;
    std::vector<unsigned char> bytes;
};

std::vector<CatalogEntry> ListLocalSaves() {
    std::vector<CatalogEntry> entries;
    const std::wstring root = save_files::Root();
    if (root.empty()) return entries;

    WIN32_FIND_DATAW data{};
    HANDLE search = FindFirstFileW((root + L"\\*.dat").c_str(), &data);
    if (search == INVALID_HANDLE_VALUE) return entries;
    do {
        if (data.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) continue;
        std::string ascii;
        bool validAscii = true;
        for (const wchar_t* p = data.cFileName; *p; ++p) {
            if (*p > 0x7Fu) {
                validAscii = false;
                break;
            }
            ascii.push_back(static_cast<char>(*p));
        }
        if (!validAscii || !save_files::IsSafeSaveName(ascii.c_str())) continue;

        ULARGE_INTEGER size{};
        size.LowPart = data.nFileSizeLow;
        size.HighPart = data.nFileSizeHigh;
        if (size.QuadPart == 0u ||
            size.QuadPart > static_cast<std::uint64_t>(kMaxSaveBytes)) {
            continue;
        }
        entries.push_back({
            std::move(ascii),
            static_cast<std::int32_t>(size.QuadPart),
            save_files::FileTimeToUnixSeconds(data.ftLastWriteTime),
        });
    } while (FindNextFileW(search, &data));
    FindClose(search);
    std::sort(entries.begin(), entries.end(),
              [](const CatalogEntry& a, const CatalogEntry& b) {
                  return _stricmp(a.name.c_str(), b.name.c_str()) < 0;
              });
    return entries;
}

const CatalogEntry* FindEntry(const std::vector<CatalogEntry>& entries,
                              const char* name) {
    for (const auto& entry : entries) {
        if (_stricmp(entry.name.c_str(), name) == 0) return &entry;
    }
    return nullptr;
}

bool ReadLocalMeta(const char* name, std::int32_t* outSize,
                   std::int64_t* outTimestamp) {
    const std::wstring path = save_files::PathFor(name);
    if (path.empty()) return false;
    WIN32_FILE_ATTRIBUTE_DATA data{};
    if (!GetFileAttributesExW(path.c_str(), GetFileExInfoStandard, &data) ||
        (data.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0u) {
        return false;
    }
    ULARGE_INTEGER size{};
    size.LowPart = data.nFileSizeLow;
    size.HighPart = data.nFileSizeHigh;
    if (size.QuadPart > static_cast<std::uint64_t>(kMaxSaveBytes)) return false;
    if (outSize) *outSize = static_cast<std::int32_t>(size.QuadPart);
    if (outTimestamp) {
        *outTimestamp = save_files::FileTimeToUnixSeconds(data.ftLastWriteTime);
    }
    return true;
}

// Synchronous, main-thread ISteamRemoteStorage proxy for FF13-2.
// Vanilla FF13-2 stores saves in %LOCALAPPDATA%\SquareEnix\FinalFantasyXIII-2\save
// when Steam Cloud is Off, and in Steam userdata\<id>\292140\remote when On,
// with zero sync between the two. Keeping local %LOCALAPPDATA% authoritative
// and mirroring writes synchronously to ISteamRemoteStorage ensures both modes
// always see the same saves without background threads or Steamworks races.
class Proxy final : public Interface {
public:
    void SetRemote(Interface* remote) {
        if (remote_ != remote) {
            remote_ = remote;
            initialSyncDone_ = false;
        }
    }

    bool FileWrite(const char* name, const void* data,
                   std::int32_t size) override {
        if (!save_files::IsSafeSaveName(name) || size < 0 ||
            size > kMaxSaveBytes || (size != 0 && !data)) {
            return false;
        }
        EnsureStartupSync();

        const std::wstring root = save_files::Root();
        const std::wstring path = save_files::PathFor(name);
        if (!save_files::EnsureDirectory(root) ||
            !save_files::AtomicWritePath(path, data, size, false)) {
            return false;
        }

        if (remote_ && IsCloudEnabled()) {
            const bool uploaded = guarded_call::ResultOr<bool>([&] {
                return remote_->FileWrite(name, data, size);
            }, false);
            if (!uploaded) {
                LogWarning("Steam Cloud write failed for %s (saved locally; will sync next launch)",
                           name);
            }
        }
        return true;
    }

    std::int32_t FileRead(const char* name, void* data,
                          std::int32_t size) override {
        if (!data || size <= 0 || !save_files::IsSafeSaveName(name)) return 0;
        EnsureStartupSync();

        std::vector<unsigned char> bytes;
        if (!save_files::ReadWholeFile(save_files::PathFor(name), bytes)) {
            return 0;
        }
        const std::int32_t count = static_cast<std::int32_t>(
            (std::min<std::size_t>)(bytes.size(), static_cast<std::size_t>(size)));
        if (count > 0) std::memcpy(data, bytes.data(), static_cast<std::size_t>(count));
        return count;
    }

    bool FileForget(const char* name) override {
        if (!remote_ || !name) return false;
        return guarded_call::ResultOr<bool>([&] {
            return remote_->FileForget(name);
        }, false);
    }

    bool FileDelete(const char* name) override {
        if (!save_files::IsSafeSaveName(name)) return false;
        EnsureStartupSync();

        const std::wstring path = save_files::PathFor(name);
        const bool deletedLocal = DeleteFileW(path.c_str()) != FALSE ||
                                  GetLastError() == ERROR_FILE_NOT_FOUND;
        if (remote_ && IsCloudEnabled()) {
            (void)guarded_call::ResultOr<bool>([&] {
                return remote_->FileDelete(name);
            }, false);
        }
        return deletedLocal;
    }

    SteamApiCall FileShare(const char* name) override {
        if (!remote_ || !name) return 0u;
        return guarded_call::ResultOr<SteamApiCall>([&] {
            return remote_->FileShare(name);
        }, 0u);
    }

    bool SetSyncPlatforms(const char* name, std::uint32_t platforms) override {
        if (!remote_ || !name) return true;
        return guarded_call::ResultOr<bool>([&] {
            return remote_->SetSyncPlatforms(name, platforms);
        }, true);
    }

    UGCFileWriteStreamHandle FileWriteStreamOpen(const char* name) override {
        if (!save_files::IsSafeSaveName(name)) return 0u;
        const UGCFileWriteStreamHandle handle = ++nextStreamHandle_;
        streams_.push_back({handle, name, {}});
        return handle;
    }

    bool FileWriteStreamWriteChunk(UGCFileWriteStreamHandle handle,
                                   const void* data,
                                   std::int32_t size) override {
        if (size < 0 || (size > 0 && !data)) return false;
        for (auto& stream : streams_) {
            if (stream.handle != handle) continue;
            if (stream.bytes.size() + static_cast<std::size_t>(size) >
                static_cast<std::size_t>(kMaxSaveBytes)) {
                return false;
            }
            const auto* first = static_cast<const unsigned char*>(data);
            stream.bytes.insert(stream.bytes.end(), first, first + size);
            return true;
        }
        return false;
    }

    bool FileWriteStreamClose(UGCFileWriteStreamHandle handle) override {
        for (auto it = streams_.begin(); it != streams_.end(); ++it) {
            if (it->handle != handle) continue;
            const std::string name = std::move(it->name);
            const std::vector<unsigned char> bytes = std::move(it->bytes);
            streams_.erase(it);
            return FileWrite(name.c_str(), bytes.data(),
                             static_cast<std::int32_t>(bytes.size()));
        }
        return false;
    }

    bool FileWriteStreamCancel(UGCFileWriteStreamHandle handle) override {
        for (auto it = streams_.begin(); it != streams_.end(); ++it) {
            if (it->handle != handle) continue;
            streams_.erase(it);
            return true;
        }
        return false;
    }

    bool FileExists(const char* name) override {
        EnsureStartupSync();
        return ReadLocalMeta(name, nullptr, nullptr);
    }

    bool FilePersisted(const char* name) override {
        if (!FileExists(name)) return false;
        if (!remote_ || !IsCloudEnabled()) return false;
        return guarded_call::ResultOr<bool>([&] {
            return remote_->FilePersisted(name);
        }, false);
    }

    std::int32_t GetFileSize(const char* name) override {
        EnsureStartupSync();
        std::int32_t size{};
        return ReadLocalMeta(name, &size, nullptr) ? size : 0;
    }

    std::int64_t GetFileTimestamp(const char* name) override {
        EnsureStartupSync();
        std::int64_t timestamp{};
        return ReadLocalMeta(name, nullptr, &timestamp) ? timestamp : 0;
    }

    std::uint32_t GetSyncPlatforms(const char* name) override {
        return FileExists(name) ? UINT32_MAX : 0u;
    }

    std::int32_t GetFileCount() override {
        EnsureStartupSync();
        catalog_ = ListLocalSaves();
        return static_cast<std::int32_t>(catalog_.size());
    }

    const char* GetFileNameAndSize(std::int32_t index,
                                   std::int32_t* size) override {
        EnsureStartupSync();
        if (index < 0 || static_cast<std::size_t>(index) >= catalog_.size()) {
            if (size) *size = 0;
            return "";
        }
        if (size) *size = catalog_[static_cast<std::size_t>(index)].size;
        return catalog_[static_cast<std::size_t>(index)].name.c_str();
    }

    bool GetQuota(std::int32_t* total, std::int32_t* available) override {
        if (!total || !available) return false;
        if (remote_ && guarded_call::ResultOr<bool>([&] {
                return remote_->GetQuota(total, available);
            }, false)) {
            return true;
        }
        *total = 100 * 1024 * 1024;
        *available = *total;
        return true;
    }

    bool IsCloudEnabledForAccount() override {
        return remote_ && guarded_call::ResultOr<bool>([&] {
            return remote_->IsCloudEnabledForAccount();
        }, false);
    }

    bool IsCloudEnabledForApp() override {
        return remote_ && guarded_call::ResultOr<bool>([&] {
            return remote_->IsCloudEnabledForApp();
        }, false);
    }

private:
    bool IsCloudEnabled() {
        return IsCloudEnabledForAccount() && IsCloudEnabledForApp();
    }

    void EnsureStartupSync() {
        if (initialSyncDone_ || !remote_ || !IsCloudEnabled()) return;
        initialSyncDone_ = true;

        const std::wstring root = save_files::Root();
        if (root.empty() || !save_files::EnsureDirectory(root)) return;

        const std::vector<CatalogEntry> localSaves = ListLocalSaves();
        std::vector<CatalogEntry> remoteSaves;
        const std::int32_t count = guarded_call::ResultOr<std::int32_t>(
            [&] { return remote_->GetFileCount(); }, 0);
        for (std::int32_t i = 0; i < count && i < 256; ++i) {
            std::int32_t size{};
            const char* name = guarded_call::ResultOr<const char*>([&] {
                return remote_->GetFileNameAndSize(i, &size);
            }, nullptr);
            if (!save_files::IsSafeSaveName(name) || size <= 0 ||
                size > kMaxSaveBytes) {
                continue;
            }
            const std::int64_t timestamp = guarded_call::ResultOr<std::int64_t>(
                [&] { return remote_->GetFileTimestamp(name); }, 0);
            if (timestamp <= 0) continue;
            remoteSaves.push_back({name, size, timestamp});
        }

        auto importRemote = [&](const CatalogEntry& remote, bool makeBackup) {
            std::vector<unsigned char> remoteBytes(
                static_cast<std::size_t>(remote.size));
            const std::int32_t read = guarded_call::ResultOr<std::int32_t>([&] {
                return remote_->FileRead(
                    remote.name.c_str(), remoteBytes.data(), remote.size);
            }, 0);
            if (read != remote.size) return;

            const std::wstring path = save_files::PathFor(remote.name.c_str());
            if (makeBackup) {
                std::vector<unsigned char> localBytes;
                if (save_files::ReadWholeFile(path, localBytes) &&
                    localBytes == remoteBytes) {
                    return;
                }
            }
            if (save_files::AtomicWritePath(
                    path, remoteBytes.data(), remote.size, makeBackup)) {
                save_files::SetFileUnixTimestamp(path, remote.timestamp);
                LogInfo("Steam Cloud sync: imported %s (%d bytes) to local save folder",
                        remote.name.c_str(), remote.size);
            }
        };

        auto uploadLocal = [&](const CatalogEntry& local) {
            std::vector<unsigned char> localBytes;
            if (!save_files::ReadWholeFile(
                    save_files::PathFor(local.name.c_str()), localBytes) ||
                localBytes.empty()) {
                return;
            }
            const bool uploaded = guarded_call::ResultOr<bool>([&] {
                return remote_->FileWrite(
                    local.name.c_str(), localBytes.data(),
                    static_cast<std::int32_t>(localBytes.size()));
            }, false);
            if (uploaded) {
                LogInfo("Steam Cloud sync: uploaded newer local %s (%u bytes) to Steam Cloud",
                        local.name.c_str(), static_cast<unsigned>(localBytes.size()));
            }
        };

        // Reconcile files present in Steam Cloud.
        for (const CatalogEntry& remote : remoteSaves) {
            const CatalogEntry* local = FindEntry(localSaves, remote.name.c_str());
            if (!local) {
                importRemote(remote, false);
            } else if (remote.timestamp > local->timestamp + kTimestampSlackSeconds) {
                importRemote(remote, true);
            } else if (local->timestamp > remote.timestamp + kTimestampSlackSeconds ||
                       local->size != remote.size) {
                uploadLocal(*local);
            }
        }

        // Upload local-only saves created while Steam Cloud was disabled.
        for (const CatalogEntry& local : localSaves) {
            if (!FindEntry(remoteSaves, local.name.c_str())) {
                uploadLocal(local);
            }
        }
    }

    Interface* remote_{};
    bool initialSyncDone_{};
    UGCFileWriteStreamHandle nextStreamHandle_{};
    std::vector<CatalogEntry> catalog_;
    std::vector<WriteStream> streams_;
};

Proxy g_proxy;

} // namespace

void* Wrap(void* original) {
    if (!original) return nullptr;
    g_proxy.SetRemote(static_cast<Interface*>(original));
    return &g_proxy;
}

} // namespace novafix::game::steam_cloud::remote_storage
