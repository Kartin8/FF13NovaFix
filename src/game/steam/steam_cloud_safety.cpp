#include "game/steam/steam_cloud_safety.h"

#include "common/guarded_call.h"
#include "diagnostics/log.h"
#include "game/core/image_view.h"
#include "game/steam/steam_achievement_queue.h"
#include "game/steam/steam_remote_storage_proxy.h"
#include "patch/iat_hook.h"
#include "patch/pointer_hook.h"
#include "patch/registry.h"

#include <windows.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <cstdint>
#include <cstring>
#include <string>
#include <string_view>
#include <vector>

namespace novafix::game::steam_cloud {
namespace {

constexpr std::uint32_t kRetailAchievementCount = 32u;
constexpr std::size_t kAchievementStride = 396u;
constexpr std::size_t kAchievementIdentifierOffset = 4u;
constexpr std::size_t kAchievementStateOffset = 392u;
constexpr std::size_t kStatsCountOffset = 8u;
constexpr std::size_t kStatsTableOffset = 12u;
constexpr std::size_t kStatsReadyOffset = 16u;
constexpr std::size_t kStatsReceivedCallbackOffset = 20u;
constexpr std::size_t kStatsStoredCallbackOffset = 40u;
constexpr std::size_t kAchievementStoredCallbackOffset = 60u;
constexpr std::size_t kCallbackFlagsOffset = 4u;
constexpr unsigned char kCallbackRegistered = 1u;
constexpr int kUserStatsStoredCallback = 1102;
constexpr int kUserAchievementStoredCallback = 1103;

using SteamShutdownFn = void (__cdecl*)();
using SteamRemoteStorageFn = void* (__cdecl*)();
using SteamUserStatsFn = void* (__cdecl*)();
using SteamRegisterCallbackFn = void (__cdecl*)(void*, int);
using SteamUnregisterCallbackFn = void (__cdecl*)(void*);
using SteamRunCallbacksFn = void (__cdecl*)();
using GetAchievementFn = bool (__thiscall*)(void*, const char*, bool*);
using SetAchievementFn = bool (__thiscall*)(void*, const char*);
using StoreStatsFn = bool (__thiscall*)(void*);

struct CachedAchievement {
    std::string identifier;
    unsigned char* state{};
};

struct CachedBridge {
    HMODULE module{};
    void* bridgeObject{};
    void* statsObject{};
    std::array<CachedAchievement, kRetailAchievementCount> entries{};
    bool valid{};
};

SRWLOCK g_bridgeLock = SRWLOCK_INIT;
SRWLOCK g_achievementFlushLock = SRWLOCK_INIT;
CachedBridge g_bridge;

std::atomic_bool g_active{};
std::atomic_bool g_terminal{};
std::atomic_flag g_installing = ATOMIC_FLAG_INIT;
std::atomic<void*> g_statsReceivedCallback{};
std::atomic_bool g_shutdownRequested{};
std::atomic_bool g_shutdownCompleted{};

SteamShutdownFn g_originalShutdown{};
SteamRemoteStorageFn g_originalRemoteStorage{};
SteamUserStatsFn g_steamUserStats{};
SteamRegisterCallbackFn g_originalRegisterCallback{};
SteamUnregisterCallbackFn g_originalUnregisterCallback{};
SteamRunCallbacksFn g_originalRunCallbacks{};
void** g_achievementSlot{};
patch::registry::ClaimId g_achievementClaim{};
void* g_hardenedStatsObject{};
std::atomic_uint64_t g_nextPumpAt{};
std::atomic_uint64_t g_nextAchievementRetry{};
std::atomic_bool g_remoteStorageExceptionActive{};
std::atomic_bool g_callbackRegistrationExceptionActive{};
std::atomic_bool g_callbackUnregistrationExceptionActive{};
std::atomic_bool g_runCallbacksExceptionActive{};
std::atomic_bool g_achievementReactivationFailureLogged{};

constexpr std::uint64_t AchievementRetryDelayMs(bool storeWasAttempted) {
    return storeWasAttempted ? 60'000ULL : 1'000ULL;
}

void CompleteDeferredShutdown() {
    if (!g_shutdownRequested.load(std::memory_order_acquire) ||
        g_shutdownCompleted.load(std::memory_order_acquire) ||
        !g_originalShutdown) {
        return;
    }
    if (g_shutdownCompleted.exchange(true, std::memory_order_acq_rel)) return;
    if (!guarded_call::Run([&] { g_originalShutdown(); })) {
        Log("SteamAPI_Shutdown raised an exception after callback teardown: "
            "process shutdown continues safely");
    }
}

void __cdecl ProtectedShutdown() {
    g_shutdownRequested.store(true, std::memory_order_release);
    // Retail sgw.dll calls SteamAPI_Shutdown before unregistering its three callbacks.
    // Delay the real shutdown until callback 1101 is unregistered.
    if (!g_statsReceivedCallback.load(std::memory_order_acquire)) {
        CompleteDeferredShutdown();
    }
}

void* __cdecl ProtectedRemoteStorage() {
    if (!g_originalRemoteStorage) return nullptr;
    void* original{};
    if (!guarded_call::Run([&] { original = g_originalRemoteStorage(); })) {
        if (!g_remoteStorageExceptionActive.exchange(
                true, std::memory_order_acq_rel)) {
            LogWarning("SteamRemoteStorage raised an exception: sgw.dll will use LOCAL_SAVE "
                       "until the accessor recovers");
        }
        return nullptr;
    }
    g_remoteStorageExceptionActive.store(false, std::memory_order_release);
    return remote_storage::Wrap(original);
}

void __cdecl ProtectedRegisterCallback(void* callback, int callbackId) {
    if (callbackId == kUserStatsStoredCallback ||
        callbackId == kUserAchievementStoredCallback) {
        return;
    }
    if (!g_originalRegisterCallback) return;
    if (!guarded_call::Run([&] {
            g_originalRegisterCallback(callback, callbackId);
        })) {
        if (!g_callbackRegistrationExceptionActive.exchange(
                true, std::memory_order_acq_rel)) {
            LogWarning("sgw.dll Steam callback registration %d raised an exception; repeats suppressed until recovery",
                       callbackId);
        }
    } else {
        g_callbackRegistrationExceptionActive.store(
            false, std::memory_order_release);
    }
}

void __cdecl ProtectedUnregisterCallback(void* callback) {
    if (g_originalUnregisterCallback) {
        if (!guarded_call::Run([&] { g_originalUnregisterCallback(callback); })) {
            if (!g_callbackUnregistrationExceptionActive.exchange(
                    true, std::memory_order_acq_rel)) {
                LogWarning("sgw.dll Steam callback unregistration raised an exception; repeats suppressed until recovery");
            }
        } else {
            g_callbackUnregistrationExceptionActive.store(
                false, std::memory_order_release);
        }
    }
    void* expected = callback;
    if (expected && g_statsReceivedCallback.compare_exchange_strong(
            expected, nullptr, std::memory_order_acq_rel)) {
        CompleteDeferredShutdown();
    }
}

void __cdecl ProtectedRunCallbacks() {
    if (!g_originalRunCallbacks) return;
    if (!guarded_call::Run([&] { g_originalRunCallbacks(); })) {
        if (!g_runCallbacksExceptionActive.exchange(
                true, std::memory_order_acq_rel)) {
            LogWarning("SteamAPI_RunCallbacks raised an exception inside sgw.dll; repeats suppressed until recovery");
        }
    } else {
        g_runCallbacksExceptionActive.store(false, std::memory_order_release);
    }
}

bool ReadBoundedIdentifier(const char* identifier, const ImageView& image,
                           std::string& output) {
    output.clear();
    if (!identifier || !image.Contains(identifier, 1u)) return false;
    for (std::size_t index = 0u; index < 64u; ++index) {
        if (!image.Contains(identifier + index, 1u)) return false;
        const unsigned char c = static_cast<unsigned char>(identifier[index]);
        if (c == 0u) return !output.empty();
        if (!(c == '_' || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9'))) {
            return false;
        }
        output.push_back(static_cast<char>(c));
    }
    return false;
}

void** FindSingletonSlot(HMODULE bridge, const ImageView& image) {
    const auto* initializer = reinterpret_cast<const unsigned char*>(
        GetProcAddress(bridge, "white_steam_init"));
    if (!initializer || !image.Contains(initializer, 128u)) return nullptr;

    struct Candidate {
        void** slot{};
        unsigned references{};
    } candidates[8]{};
    unsigned candidateCount{};
    for (std::size_t offset = 0u; offset + 7u < 128u; ++offset) {
        const unsigned char* instruction = initializer + offset;
        const unsigned char* encoded{};
        if (instruction[0] == 0x83 && instruction[1] == 0x3D &&
            instruction[6] == 0x00) {
            encoded = instruction + 2;
        } else if (instruction[0] == 0xA1) {
            encoded = instruction + 1;
        } else if (instruction[0] == 0x8B && instruction[1] == 0x0D) {
            encoded = instruction + 2;
        } else {
            continue;
        }
        std::uint32_t absolute{};
        std::memcpy(&absolute, encoded, sizeof(absolute));
        auto** slot = reinterpret_cast<void**>(static_cast<std::uintptr_t>(absolute));
        if (!image.Contains(slot, sizeof(void*))) continue;
        auto existing = std::find_if(
            std::begin(candidates), std::begin(candidates) + candidateCount,
            [&](const Candidate& item) { return item.slot == slot; });
        if (existing != std::begin(candidates) + candidateCount) {
            ++existing->references;
        } else if (candidateCount < std::size(candidates)) {
            candidates[candidateCount++] = {slot, 1u};
        }
    }
    auto best = std::max_element(
        std::begin(candidates), std::begin(candidates) + candidateCount,
        [](const Candidate& left, const Candidate& right) {
            return left.references < right.references;
        });
    return best != std::begin(candidates) + candidateCount &&
        best->references >= 2u ? best->slot : nullptr;
}

// Discover and cache the sgw.dll singleton, stats object, and achievement table once.
bool ResolveBridgeLocked(HMODULE bridge) {
    if (g_bridge.valid && g_bridge.module == bridge) return true;
    const auto image = ImageView::FromModule(bridge);
    if (!image) return false;

    void** const singleton = FindSingletonSlot(bridge, *image);
    if (!singleton) return false;
    void* const object = *singleton;
    if (!object) return false;
    void** const vtable = *reinterpret_cast<void***>(object);
    if (!image->Contains(vtable, 12u * sizeof(void*)) ||
        !image->Contains(vtable[1], 1u)) {
        return false;
    }

    void* const stats = *reinterpret_cast<void**>(
        static_cast<unsigned char*>(object) + 8u);
    if (!stats) return false;
    const auto* const statsBytes = static_cast<const unsigned char*>(stats);
    const std::uint32_t count = *reinterpret_cast<const std::uint32_t*>(
        statsBytes + kStatsCountOffset);
    auto* const table = *reinterpret_cast<unsigned char* const*>(
        statsBytes + kStatsTableOffset);
    if (count != kRetailAchievementCount ||
        !image->Contains(table, count * kAchievementStride)) {
        return false;
    }

    CachedBridge resolved{};
    resolved.module = bridge;
    resolved.bridgeObject = object;
    resolved.statsObject = stats;
    for (std::uint32_t i = 1u; i < kRetailAchievementCount; ++i) {
        unsigned char* const entry = table + i * kAchievementStride;
        const char* const id = *reinterpret_cast<const char* const*>(
            entry + kAchievementIdentifierOffset);
        if (!ReadBoundedIdentifier(id, *image, resolved.entries[i].identifier) ||
            resolved.entries[i].identifier.rfind("ACV_", 0) != 0) {
            return false;
        }
        resolved.entries[i].state = entry + kAchievementStateOffset;
    }
    if (resolved.entries[1].identifier != "ACV_EVENT_00") return false;

    resolved.valid = true;
    g_bridge = std::move(resolved);
    return true;
}

bool StatsReady(void* statsObject) {
    return statsObject &&
           static_cast<const unsigned char*>(statsObject)[kStatsReadyOffset] != 0u;
}

void* CurrentUserStats() {
    if (!g_steamUserStats) {
        HMODULE steamApi = GetModuleHandleW(L"steam_api.dll");
        if (!steamApi) return nullptr;
        g_steamUserStats = reinterpret_cast<SteamUserStatsFn>(
            GetProcAddress(steamApi, "SteamUserStats"));
        if (!g_steamUserStats) return nullptr;
    }
    return guarded_call::ResultOr<void*>([&] { return g_steamUserStats(); }, nullptr);
}

bool QueryAchievement(void* stats, const char* identifier, bool& unlocked) {
    unlocked = false;
    if (!stats || !identifier) return false;
    void** vtable = *reinterpret_cast<void***>(stats);
    auto fn = reinterpret_cast<GetAchievementFn>(vtable[6]);
    return guarded_call::ResultOr<bool>(
        [&] { return fn(stats, identifier, &unlocked); }, false);
}

bool SetAchievement(void* stats, const char* identifier) {
    void** vtable = *reinterpret_cast<void***>(stats);
    auto fn = reinterpret_cast<SetAchievementFn>(vtable[7]);
    return guarded_call::ResultOr<bool>(
        [&] { return fn(stats, identifier); }, false);
}

bool StoreStats(void* stats) {
    void** vtable = *reinterpret_cast<void***>(stats);
    auto fn = reinterpret_cast<StoreStatsFn>(vtable[10]);
    return guarded_call::ResultOr<bool>([&] { return fn(stats); }, false);
}

CachedAchievement* FindCachedAchievementLocked(std::string_view identifier) {
    if (!g_bridge.valid) return nullptr;
    for (std::uint32_t i = 1u; i < kRetailAchievementCount; ++i) {
        if (g_bridge.entries[i].identifier == identifier) {
            return &g_bridge.entries[i];
        }
    }
    return nullptr;
}

bool FlushPendingAchievements(bool& storeAttempted) {
    storeAttempted = false;
    AcquireSRWLockExclusive(&g_achievementFlushLock);
    struct LockGuard {
        SRWLOCK* lock;
        ~LockGuard() { ReleaseSRWLockExclusive(lock); }
    } flushGuard{&g_achievementFlushLock};

    const std::vector<std::string> pending = achievement_queue::Snapshot();
    if (pending.empty()) return true;

    void* statsObject = nullptr;
    AcquireSRWLockShared(&g_bridgeLock);
    if (g_bridge.valid) statsObject = g_bridge.statsObject;
    ReleaseSRWLockShared(&g_bridgeLock);
    if (!StatsReady(statsObject)) return false;

    void* steamStats = CurrentUserStats();
    if (!steamStats) return false;

    std::vector<std::string> completed;
    std::vector<std::string> dirty;
    for (const std::string& name : pending) {
        unsigned char* statePtr = nullptr;
        AcquireSRWLockShared(&g_bridgeLock);
        if (CachedAchievement* entry = FindCachedAchievementLocked(name)) {
            statePtr = entry->state;
        }
        ReleaseSRWLockShared(&g_bridgeLock);
        if (!statePtr) continue;

        const bool locallyDirty = achievement_queue::IsDirty(name);
        bool unlocked{};
        if (locallyDirty) {
            dirty.push_back(name);
        } else if (QueryAchievement(steamStats, name.c_str(), unlocked)) {
            if (unlocked) {
                *statePtr = 1u;
                completed.push_back(name);
            } else if (SetAchievement(steamStats, name.c_str())) {
                *statePtr = 1u;
                achievement_queue::MarkDirty(name);
                dirty.push_back(name);
            }
        }
    }

    if (!dirty.empty()) {
        storeAttempted = true;
        if (StoreStats(steamStats)) {
            completed.insert(completed.end(), dirty.begin(), dirty.end());
        }
    }

    achievement_queue::Complete(completed);
    return !completed.empty();
}

void HardenNoopCallbacksLocked() {
    void* const stats = g_bridge.statsObject;
    if (!stats || stats == g_hardenedStatsObject ||
        !g_originalUnregisterCallback) {
        return;
    }

    auto* bytes = static_cast<unsigned char*>(stats);
    void* statsReceived = bytes + kStatsReceivedCallbackOffset;
    auto* statsReceivedFlags =
        static_cast<unsigned char*>(statsReceived) + kCallbackFlagsOffset;
    g_statsReceivedCallback.store(
        (*statsReceivedFlags & kCallbackRegistered) != 0u
            ? statsReceived : nullptr,
        std::memory_order_release);
    for (const std::size_t offset :
         {kStatsStoredCallbackOffset, kAchievementStoredCallbackOffset}) {
        void* callback = bytes + offset;
        auto* flags = static_cast<unsigned char*>(callback) + kCallbackFlagsOffset;
        if ((*flags & kCallbackRegistered) == 0u) continue;
        if (!guarded_call::Run([&] { g_originalUnregisterCallback(callback); })) {
            LogWarning("Unable to detach sgw.dll no-op Steam callback at +0x%zX",
                       offset);
        }
    }
    g_hardenedStatsObject = stats;
}

bool __fastcall ReliableAchievement(void* /*self*/, void*, int index) {
    std::string identifier;
    unsigned char* statePtr = nullptr;
    void* statsObject = nullptr;
    AcquireSRWLockShared(&g_bridgeLock);
    if (g_bridge.valid && index > 0 &&
        static_cast<std::uint32_t>(index) < kRetailAchievementCount) {
        identifier = g_bridge.entries[static_cast<std::size_t>(index)].identifier;
        statePtr = g_bridge.entries[static_cast<std::size_t>(index)].state;
        statsObject = g_bridge.statsObject;
    }
    ReleaseSRWLockShared(&g_bridgeLock);
    if (identifier.empty() || !statePtr) {
        LogWarning("sgw.dll rejected invalid achievement index: %d", index);
        return true;
    }

    // Online fast-path: unlock and store directly without touching disk.
    bool storedOnline = false;
    if (StatsReady(statsObject)) {
        if (void* steamStats = CurrentUserStats()) {
            bool unlocked = false;
            if (QueryAchievement(steamStats, identifier.c_str(), unlocked)) {
                if (unlocked) {
                    *statePtr = 1u;
                    storedOnline = true;
                } else if (SetAchievement(steamStats, identifier.c_str())) {
                    *statePtr = 1u;
                    if (StoreStats(steamStats)) {
                        storedOnline = true;
                    } else {
                        achievement_queue::MarkDirty(identifier);
                    }
                }
            }
        }
    }

    if (!storedOnline) {
        achievement_queue::Queue(identifier);
        g_nextAchievementRetry.store(
            GetTickCount64() + AchievementRetryDelayMs(false),
            std::memory_order_release);
    }
    return true;
}

void TryInstallAchievementHookLocked() {
    HardenNoopCallbacksLocked();
    if (g_achievementSlot) {
        const bool stillOwned =
            *g_achievementSlot == reinterpret_cast<void*>(&ReliableAchievement);
        if (!stillOwned && g_achievementClaim != 0) {
            if (patch::registry::ReactivateVtableClaim(g_achievementClaim)) {
                g_achievementReactivationFailureLogged.store(
                    false, std::memory_order_release);
            } else if (!g_achievementReactivationFailureLogged.exchange(
                           true, std::memory_order_acq_rel)) {
                LogError("sgw.dll achievement hook lost ownership and was not reactivated; repeats suppressed");
            }
        } else if (stillOwned) {
            g_achievementReactivationFailureLogged.store(
                false, std::memory_order_release);
        }
        return;
    }

    void** vtable = *reinterpret_cast<void***>(g_bridge.bridgeObject);
    void* original{};
    if (!patch::InstallPointerHook(
            "sgw:reliable-achievements", &vtable[1],
            reinterpret_cast<void*>(&ReliableAchievement), &original,
            patch::registry::Kind::VtableHook, &g_achievementClaim)) {
        return;
    }
    g_achievementSlot = &vtable[1];
}

void RetryAchievements() {
    const ULONGLONG now = GetTickCount64();
    if (now < g_nextAchievementRetry.load(std::memory_order_acquire)) return;
    if (!achievement_queue::HasPending()) return;

    bool storeAttempted{};
    FlushPendingAchievements(storeAttempted);
    g_nextAchievementRetry.store(
        now + AchievementRetryDelayMs(storeAttempted),
        std::memory_order_release);
}

bool PatchOptionalImport(HMODULE bridge, const char* name, void* replacement,
                         void** original) {
    if (PatchModuleImport(bridge, "sgw.dll", "steam_api.dll", name,
                          replacement, original)) {
        return true;
    }
    LogWarning("sgw.dll optional hardening unavailable: %s import contract mismatch",
               name);
    return false;
}

void TryInstall() {
    if (g_active.load(std::memory_order_acquire) ||
        g_terminal.load(std::memory_order_acquire) ||
        g_installing.test_and_set(std::memory_order_acquire)) {
        return;
    }
    HMODULE bridge = GetModuleHandleW(L"sgw.dll");
    if (!bridge) {
        g_installing.clear(std::memory_order_release);
        return;
    }

    if (!PatchModuleImport(
            bridge, "sgw.dll", "steam_api.dll", "SteamRemoteStorage",
            reinterpret_cast<void*>(&ProtectedRemoteStorage),
            reinterpret_cast<void**>(&g_originalRemoteStorage))) {
        g_terminal.store(true, std::memory_order_release);
        LogWarning("sgw.dll hardening disabled: SteamRemoteStorage import contract mismatch");
        g_installing.clear(std::memory_order_release);
        return;
    }

    PatchOptionalImport(
        bridge, "SteamAPI_Shutdown",
        reinterpret_cast<void*>(&ProtectedShutdown),
        reinterpret_cast<void**>(&g_originalShutdown));
    PatchOptionalImport(
        bridge, "SteamAPI_RegisterCallback",
        reinterpret_cast<void*>(&ProtectedRegisterCallback),
        reinterpret_cast<void**>(&g_originalRegisterCallback));
    PatchOptionalImport(
        bridge, "SteamAPI_UnregisterCallback",
        reinterpret_cast<void*>(&ProtectedUnregisterCallback),
        reinterpret_cast<void**>(&g_originalUnregisterCallback));
    PatchOptionalImport(
        bridge, "SteamAPI_RunCallbacks",
        reinterpret_cast<void*>(&ProtectedRunCallbacks),
        reinterpret_cast<void**>(&g_originalRunCallbacks));

    achievement_queue::LoadOnce();

    AcquireSRWLockExclusive(&g_bridgeLock);
    if (ResolveBridgeLocked(bridge)) {
        TryInstallAchievementHookLocked();
    }
    ReleaseSRWLockExclusive(&g_bridgeLock);

    g_active.store(true, std::memory_order_release);
    g_installing.clear(std::memory_order_release);
}

} // namespace

bool InstallEarly() {
    TryInstall();
    return InstallationViable();
}

bool InstallationViable() {
    return !g_terminal.load(std::memory_order_acquire);
}

void Pump() {
    const ULONGLONG now = GetTickCount64();
    ULONGLONG next = g_nextPumpAt.load(std::memory_order_relaxed);
    if (now < next) return;
    const ULONGLONG interval =
        g_active.load(std::memory_order_acquire) ? 1000u : 250u;
    if (!g_nextPumpAt.compare_exchange_strong(
            next, now + interval, std::memory_order_relaxed)) {
        return;
    }

    InstallEarly();
    if (!g_active.load(std::memory_order_acquire)) return;

    HMODULE bridge = GetModuleHandleW(L"sgw.dll");
    if (!bridge) return;

    bool bridgeReady = false;
    AcquireSRWLockExclusive(&g_bridgeLock);
    if (ResolveBridgeLocked(bridge)) {
        TryInstallAchievementHookLocked();
        bridgeReady = true;
    }
    ReleaseSRWLockExclusive(&g_bridgeLock);

    if (bridgeReady) RetryAchievements();
}

} // namespace novafix::game::steam_cloud
