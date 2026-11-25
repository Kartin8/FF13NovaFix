#include "compat/compatibility.h"

#include "diagnostics/log.h"
#include "common/module_path.h"

#include <windows.h>
#include <tlhelp32.h>

#include <algorithm>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <span>
#include <string_view>
#include <vector>

namespace novafix::compat::compatibility {
namespace {

constexpr std::uint64_t kMaximumScannedDllSize = 128ull * 1024ull * 1024ull;

bool ContainsAscii(std::span<const std::byte> image, std::string_view marker) {
    if (marker.empty() || image.size() < marker.size()) return false;
    const auto* cursor = reinterpret_cast<const unsigned char*>(image.data());
    const auto* const end = cursor + image.size();
    const unsigned char first = static_cast<unsigned char>(marker.front());
    while (static_cast<std::size_t>(end - cursor) >= marker.size()) {
        const void* match = std::memchr(
            cursor, first, static_cast<std::size_t>(end - cursor) - marker.size() + 1);
        if (!match) return false;
        const auto* candidate = static_cast<const unsigned char*>(match);
        if (std::memcmp(candidate, marker.data(), marker.size()) == 0) return true;
        cursor = candidate + 1;
    }
    return false;
}

bool ContainsWideAscii(std::span<const std::byte> image, std::string_view marker) {
    if (marker.empty() || image.size() < marker.size() * 2) return false;
    const auto* cursor = reinterpret_cast<const unsigned char*>(image.data());
    const auto* const end = cursor + image.size();
    const std::size_t bytesRequired = marker.size() * 2;
    const unsigned char first = static_cast<unsigned char>(marker.front());
    while (static_cast<std::size_t>(end - cursor) >= bytesRequired) {
        const void* match = std::memchr(
            cursor, first, static_cast<std::size_t>(end - cursor) - bytesRequired + 1);
        if (!match) return false;
        const auto* candidate = static_cast<const unsigned char*>(match);
        bool equal = true;
        for (std::size_t index = 0; index < marker.size(); ++index) {
            if (candidate[index * 2] !=
                    static_cast<unsigned char>(marker[index]) ||
                candidate[index * 2 + 1] != 0) {
                equal = false;
                break;
            }
        }
        if (equal) return true;
        cursor = candidate + 1;
    }
    return false;
}

bool Contains(std::span<const std::byte> image, std::string_view marker) {
    return ContainsAscii(image, marker) || ContainsWideAscii(image, marker);
}

ForeignProduct ClassifyHandle(HANDLE file) {
    // Stream in 64 KB chunks with overlap so we never allocate up to 128 MB on 32-bit x86.
    constexpr std::size_t kChunkBytes = 64u * 1024u;
    constexpr std::size_t kOverlapBytes = 64u;
    std::vector<std::byte> buffer(kOverlapBytes + kChunkBytes);

    bool hasIni = false;
    bool hasLog = false;
    bool hasOneTweak = false;
    bool hasTitle = false;
    bool hasExe = false;
    std::size_t carry = 0u;

    for (;;) {
        DWORD read = 0u;
        if (!ReadFile(file, buffer.data() + carry, static_cast<DWORD>(kChunkBytes),
                      &read, nullptr)) {
            return ForeignProduct::None;
        }
        if (read == 0u) break;

        const std::span<const std::byte> window(buffer.data(), carry + read);
        if (!hasIni) hasIni = Contains(window, "FF13Fix.ini");
        if (!hasLog) hasLog = Contains(window, "FF13Fix.log");
        if (!hasOneTweak) hasOneTweak = Contains(window, "OneTweakNG");
        if (!hasTitle) hasTitle = Contains(window, "Final Fantasy XIII");
        if (!hasExe) hasExe = Contains(window, "ffxiiiimg.exe");

        if ((hasIni && (hasLog || hasOneTweak || hasTitle || hasExe)) ||
            (hasOneTweak && hasLog && (hasTitle || hasExe))) {
            return ForeignProduct::FF13FixFamily;
        }

        const std::size_t total = carry + read;
        carry = std::min<std::size_t>(total, kOverlapBytes);
        std::memmove(buffer.data(), buffer.data() + total - carry, carry);
    }
    return ForeignProduct::None;
}

const char* ProductName(ForeignProduct product) {
    switch (product) {
    case ForeignProduct::None: return "none";
    case ForeignProduct::FF13FixFamily: return "FF13Fix or FF13Fix PLUS";
    }
    return "unknown";
}

struct CachedClassification {
    std::wstring path;
    ForeignProduct product{ForeignProduct::None};
};

INIT_ONCE g_scanOnce = INIT_ONCE_STATIC_INIT;
SRWLOCK g_lock = SRWLOCK_INIT;
std::vector<Detection> g_blocked;
std::vector<Detection> g_active;
std::vector<CachedClassification> g_classificationCache;
std::atomic_bool g_allowsChanges{true};

bool SamePath(const std::wstring& left, const std::wstring& right) {
    return !left.empty() && !right.empty() && path::Equivalent(left, right);
}

bool ContainsPath(const std::vector<Detection>& values, const std::wstring& candidate) {
    return std::any_of(values.begin(), values.end(), [&](const Detection& value) {
        return SamePath(value.path, candidate);
    });
}

ForeignProduct ClassifyFile(const std::wstring& filePath) {
    AcquireSRWLockShared(&g_lock);
    for (const CachedClassification& cached : g_classificationCache) {
        if (SamePath(cached.path, filePath)) {
            const ForeignProduct result = cached.product;
            ReleaseSRWLockShared(&g_lock);
            return result;
        }
    }
    ReleaseSRWLockShared(&g_lock);

    HANDLE file = CreateFileW(filePath.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE |
        FILE_SHARE_DELETE, nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (file == INVALID_HANDLE_VALUE) return ForeignProduct::None;

    LARGE_INTEGER size{};
    if (!GetFileSizeEx(file, &size) || size.QuadPart <= 0 ||
        static_cast<std::uint64_t>(size.QuadPart) > kMaximumScannedDllSize) {
        CloseHandle(file);
        return ForeignProduct::None;
    }

    const ForeignProduct product = ClassifyHandle(file);
    CloseHandle(file);

    AcquireSRWLockExclusive(&g_lock);
    bool exists = false;
    for (const CachedClassification& cached : g_classificationCache) {
        if (SamePath(cached.path, filePath)) {
            exists = true;
            break;
        }
    }
    if (!exists) {
        g_classificationCache.push_back({filePath, product});
    }
    ReleaseSRWLockExclusive(&g_lock);
    return product;
}

void Record(std::vector<Detection>& destination, ForeignProduct product,
            const std::wstring& filePath) {
    if (product == ForeignProduct::None || filePath.empty() ||
        ContainsPath(destination, filePath)) {
        return;
    }
    destination.push_back({product, filePath});
}

BOOL CALLBACK ScanLoadedModules(PINIT_ONCE, PVOID, PVOID*) {
    const std::wstring ownPath = path::ModuleFile(path::OwnModule());
    const std::wstring& moduleDirectory =
        settings::storage::ModuleDirectory();

    HANDLE snapshot = CreateToolhelp32Snapshot(
        TH32CS_SNAPMODULE | TH32CS_SNAPMODULE32, GetCurrentProcessId());
    if (snapshot != INVALID_HANDLE_VALUE) {
        MODULEENTRY32W module{};
        module.dwSize = sizeof(module);
        if (Module32FirstW(snapshot, &module)) {
            do {
                const std::wstring modulePath = module.szExePath;
                if (SamePath(modulePath, ownPath) ||
                    !path::IsWithinDirectory(modulePath, moduleDirectory)) {
                    continue;
                }
                const ForeignProduct product = ClassifyFile(modulePath);
                if (product == ForeignProduct::None) continue;
                AcquireSRWLockExclusive(&g_lock);
                Record(g_active, product, modulePath);
                ReleaseSRWLockExclusive(&g_lock);
            } while (Module32NextW(snapshot, &module));
        }
        CloseHandle(snapshot);
    }

    AcquireSRWLockShared(&g_lock);
    const bool active = !g_active.empty();
    ReleaseSRWLockShared(&g_lock);
    g_allowsChanges.store(!active, std::memory_order_release);

    if (active) {
        LogWarning("FF13Fix detected: overlapping NovaFix features disabled");
    }
    return TRUE;
}

void EnsureScanned() {
    InitOnceExecuteOnce(&g_scanOnce, &ScanLoadedModules, nullptr, nullptr);
}

} // namespace

static bool ShouldBlockFile(const std::wstring& filePath, const char* kind) {
    if (filePath.empty()) return false;
    const ForeignProduct product = ClassifyFile(filePath);
    if (product == ForeignProduct::None) return false;

    AcquireSRWLockExclusive(&g_lock);
    Record(g_blocked, product, filePath);
    ReleaseSRWLockExclusive(&g_lock);
    Log("Competing %s blocked: product=%s path=%ls",
        kind, ProductName(product), filePath.c_str());
    return true;
}

bool ShouldBlockBackend(const std::wstring& filePath) {
    return ShouldBlockFile(filePath, "D3D9 backend");
}

bool ShouldBlockExtraLibrary(const std::wstring& filePath) {
    return ShouldBlockFile(filePath, "add-on");
}

bool AllowsNovaFixChanges() {
    EnsureScanned();
    return g_allowsChanges.load(std::memory_order_acquire);
}

Report CurrentReport() {
    EnsureScanned();
    AcquireSRWLockShared(&g_lock);
    Report report{g_blocked, g_active};
    ReleaseSRWLockShared(&g_lock);
    return report;
}

} // namespace novafix::compat::compatibility
