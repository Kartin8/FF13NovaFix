#include "game/titles/ff13_2/resources/budget.h"

#include "diagnostics/log.h"
#include "game/core/game_profile.h"
#include "game/core/image_view.h"
#include "patch/detour32.h"
#include "patch/relative_branch.h"
#include "patch/transaction.h"
#include "performance/frame_metrics.h"

#include <windows.h>

#include <intrin.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <memory>
#include <span>

namespace novafix::game::xiii2_resource_budget {
namespace {

// sub_4330A0 spins until its budget expires on not-ready resources; never uncap on loading screens.
// Replace 10 ms Sleep polls in ThreadDelegate::CallSync / BattleMain with CV waits woken by Execute.
constexpr uint32_t kBudgetGetterRva       = 0x00035550u;
constexpr uint32_t kBudgetStorageRva      = 0x0211E370u;
constexpr uint32_t kModelBudgetReturnRva  = 0x0003334Au;
constexpr uint32_t kCutBudgetReturnRva    = 0x00026D4Bu;
constexpr uint32_t kActionBudgetReturnRva = 0x000275ABu;
constexpr size_t   kBudgetGetterSize      = 6u;

constexpr uint32_t kExecuteQueueRva       = 0x00282B90u;
constexpr size_t   kQueueHeadOffset       = 0x1068u;
constexpr uint32_t kGuiManagerGlobalRva   = 0x04D4DE0Cu;
constexpr size_t   kNowLoadingProductIdOff = 0x0914u;

constexpr uint32_t kDelegateFullSleepRva  = 0x002827FBu;
constexpr uint32_t kDelegateWaitSleepRva  = 0x00282900u;
constexpr uint32_t kBattleWaitSleepRva    = 0x000934E5u;

constexpr unsigned kAuthoredRate          = 30u;
constexpr uint32_t kModelMinBudgetUs      = 1'000u;
constexpr uint32_t kStreamMinBudgetUs     = 2'500u;
constexpr DWORD    kDelegateWaitTimeoutMs = 5u;

constexpr BYTE kExpectedExecutePrefix[12] = {
    0x55, 0x8B, 0xEC, 0x83, 0xE4, 0xF8,
    0x83, 0xEC, 0x38, 0x53, 0x55, 0x56,
};
constexpr BYTE kExpectedFullSleepCall[5]   = {0xE8, 0x60, 0x08, 0x00, 0x00};
constexpr BYTE kExpectedWaitSleepCall[5]   = {0xE8, 0x5B, 0x07, 0x00, 0x00};
constexpr BYTE kExpectedBattleSleepCall[5] = {0xE8, 0x76, 0xFB, 0x1E, 0x00};

using BudgetGetterFn = uint32_t(__cdecl*)();
using ExecuteQueueFn = void(__thiscall*)(BYTE* queue);

INIT_ONCE g_initializeOnce = INIT_ONCE_STATIC_INIT;
patch::Detour32 g_budgetGetterDetour;
patch::Detour32 g_executeQueueDetour;
BudgetGetterFn g_originalBudgetGetter = nullptr;
ExecuteQueueFn g_originalExecuteQueue = nullptr;
const BYTE* g_imageBase = nullptr;
BYTE* const* g_guiManagerGlobal = nullptr;
std::atomic_uint g_targetRate{0u};
std::atomic_bool g_installed{false};

SRWLOCK g_delegateCvLock = SRWLOCK_INIT;
CONDITION_VARIABLE g_delegateDoneCv = CONDITION_VARIABLE_INIT;
uint32_t g_delegateCompletedEpoch = 0u;
thread_local uint32_t g_lastObservedDelegateEpoch = 0u;

__forceinline bool IsNowLoadingActive() noexcept {
    if (!g_guiManagerGlobal) return false;
    const BYTE* const guiMgr = *g_guiManagerGlobal;
    if (!guiMgr) return false;
    return *reinterpret_cast<const volatile int32_t*>(
               guiMgr + kNowLoadingProductIdOff) >= 0;
}

uint32_t ScaleBudget(uint32_t originalBudgetUs, unsigned targetRate,
                     uint32_t minProgressUs) noexcept {
    if (originalBudgetUs == 0u || targetRate <= kAuthoredRate) {
        return originalBudgetUs;
    }

    const uint64_t scaled =
        static_cast<uint64_t>(originalBudgetUs) * kAuthoredRate / targetRate;
    return (std::min)(
        originalBudgetUs,
        (std::max)(minProgressUs, static_cast<uint32_t>(scaled)));
}

bool HasExpectedGetterContract(const BYTE* target,
                               const void* budgetStorage) noexcept {
    if (target[0] != 0xA1u || target[5] != 0xC3u) {
        return false;
    }

    uint32_t encodedAddress = 0u;
    memcpy(&encodedAddress, target + 1, sizeof(encodedAddress));
    return encodedAddress == static_cast<uint32_t>(
                                 reinterpret_cast<uintptr_t>(budgetStorage));
}

__forceinline uint32_t CallerRva(const void* caller) noexcept {
    if (!caller || !g_imageBase) return 0u;
    const uintptr_t address = reinterpret_cast<uintptr_t>(caller);
    const uintptr_t base = reinterpret_cast<uintptr_t>(g_imageBase);
    if (address < base) return 0u;
    return static_cast<uint32_t>(address - base);
}

uint32_t __cdecl BudgetGetterHook() {
    BudgetGetterFn original = g_originalBudgetGetter;
    if (!original) return 0u;

    const uint32_t caller = CallerRva(_ReturnAddress());
    const uint32_t originalBudget = original();

    uint32_t minProgressUs = 0u;
    if (caller == kModelBudgetReturnRva) {
        minProgressUs = kModelMinBudgetUs;
    } else if (caller == kCutBudgetReturnRva ||
               caller == kActionBudgetReturnRva) {
        minProgressUs = kStreamMinBudgetUs;
    } else {
        return originalBudget;
    }

    if (IsNowLoadingActive()) {
        return originalBudget;
    }

    return ScaleBudget(
        originalBudget, g_targetRate.load(std::memory_order_relaxed),
        minProgressUs);
}

void WaitForDelegateProgress() noexcept {
    AcquireSRWLockExclusive(&g_delegateCvLock);
    if (g_delegateCompletedEpoch == g_lastObservedDelegateEpoch) {
        SleepConditionVariableSRW(
            &g_delegateDoneCv, &g_delegateCvLock, kDelegateWaitTimeoutMs, 0u);
    }
    g_lastObservedDelegateEpoch = g_delegateCompletedEpoch;
    ReleaseSRWLockExclusive(&g_delegateCvLock);
}

void __cdecl DelegateWaitHook(uint32_t dwMilliseconds) {
    // Wake immediately only on loading screens so BgLoader doesn't flood gameplay frames.
    if (!IsNowLoadingActive()) {
        Sleep(dwMilliseconds);
        return;
    }
    WaitForDelegateProgress();
}

void __cdecl BattleWaitHook(uint32_t /*dwMilliseconds*/) {
    WaitForDelegateProgress();
}

void __fastcall ExecuteDelegateQueueHook(BYTE* queue, void*) {
    ExecuteQueueFn original = g_originalExecuteQueue;
    if (!original || !queue) return;

    const uint16_t headBefore =
        *reinterpret_cast<const volatile uint16_t*>(queue + kQueueHeadOffset);
    original(queue);
    const uint16_t headAfter =
        *reinterpret_cast<const volatile uint16_t*>(queue + kQueueHeadOffset);
    if (headAfter != headBefore) {
        AcquireSRWLockExclusive(&g_delegateCvLock);
        ++g_delegateCompletedEpoch;
        ReleaseSRWLockExclusive(&g_delegateCvLock);
        WakeAllConditionVariable(&g_delegateDoneCv);
    }
}

void InstallThreadDelegateWake(const ImageView& image, uintptr_t base) {
    BYTE* const executeTarget = reinterpret_cast<BYTE*>(base + kExecuteQueueRva);
    BYTE* const fullSleepSite = reinterpret_cast<BYTE*>(base + kDelegateFullSleepRva);
    BYTE* const waitSleepSite = reinterpret_cast<BYTE*>(base + kDelegateWaitSleepRva);

    if (!image.At(kExecuteQueueRva, sizeof(kExpectedExecutePrefix)) ||
        !image.At(kDelegateFullSleepRva, sizeof(kExpectedFullSleepCall)) ||
        !image.At(kDelegateWaitSleepRva, sizeof(kExpectedWaitSleepCall))) {
        LogWarning("XIII-2 ThreadDelegate wake opt skipped: RVA outside image");
        return;
    }

    if (memcmp(executeTarget, kExpectedExecutePrefix,
               sizeof(kExpectedExecutePrefix)) != 0 ||
        memcmp(fullSleepSite, kExpectedFullSleepCall,
               sizeof(kExpectedFullSleepCall)) != 0 ||
        memcmp(waitSleepSite, kExpectedWaitSleepCall,
               sizeof(kExpectedWaitSleepCall)) != 0) {
        LogWarning("XIII-2 ThreadDelegate wake opt skipped: byte contract mismatch");
        return;
    }

    const auto fullCall = patch::EncodeRelativeCall32(
        reinterpret_cast<uintptr_t>(fullSleepSite),
        reinterpret_cast<uintptr_t>(&DelegateWaitHook));
    const auto waitCall = patch::EncodeRelativeCall32(
        reinterpret_cast<uintptr_t>(waitSleepSite),
        reinterpret_cast<uintptr_t>(&DelegateWaitHook));
    if (!fullCall || !waitCall) {
        LogWarning("XIII-2 ThreadDelegate wake opt skipped: relative call out of range");
        return;
    }

    const std::span<const std::byte> execSpan(
        reinterpret_cast<const std::byte*>(kExpectedExecutePrefix),
        sizeof(kExpectedExecutePrefix));
    if (!g_executeQueueDetour.Install(
            "ff13-2-thread-delegate-execute", executeTarget,
            reinterpret_cast<void*>(&ExecuteDelegateQueueHook),
            execSpan,
            reinterpret_cast<void**>(&g_originalExecuteQueue))) {
        LogWarning("XIII-2 ThreadDelegate wake opt skipped: execute detour failed");
        return;
    }

    const size_t regionSize =
        static_cast<size_t>(kDelegateWaitSleepRva - kDelegateFullSleepRva) + 5u;
    patch::Transaction tx(
        "ff13-2-thread-delegate-cv-wait",
        std::span<std::byte>(reinterpret_cast<std::byte*>(fullSleepSite), regionSize),
        patch::registry::Kind::Detour);
    const bool added =
        tx.Add(0u,
               std::span<const std::byte>(
                   reinterpret_cast<const std::byte*>(kExpectedFullSleepCall),
                   sizeof(kExpectedFullSleepCall)),
               *fullCall) &&
        tx.Add(static_cast<size_t>(kDelegateWaitSleepRva - kDelegateFullSleepRva),
               std::span<const std::byte>(
                   reinterpret_cast<const std::byte*>(kExpectedWaitSleepCall),
                   sizeof(kExpectedWaitSleepCall)),
               *waitCall);
    bool applied = false;
    if (added) {
        const patch::ApplyStatus status = tx.Apply();
        applied = (status == patch::ApplyStatus::Applied ||
                   status == patch::ApplyStatus::AlreadyApplied);
    }
    if (!applied) {
        g_executeQueueDetour.RevertAndClear(g_originalExecuteQueue);
        LogWarning("XIII-2 ThreadDelegate wake opt skipped: call patch failed");
        return;
    }

    bool battlePatched = false;
    if (image.At(kBattleWaitSleepRva, sizeof(kExpectedBattleSleepCall))) {
        BYTE* const battleSite = reinterpret_cast<BYTE*>(base + kBattleWaitSleepRva);
        if (memcmp(battleSite, kExpectedBattleSleepCall,
                   sizeof(kExpectedBattleSleepCall)) == 0) {
            const auto battleCall = patch::EncodeRelativeCall32(
                reinterpret_cast<uintptr_t>(battleSite),
                reinterpret_cast<uintptr_t>(&BattleWaitHook));
            if (battleCall) {
                patch::Transaction btx(
                    "ff13-2-battle-loader-cv-wait",
                    std::span<std::byte>(reinterpret_cast<std::byte*>(battleSite), 5u),
                    patch::registry::Kind::Detour);
                const bool bAdded = btx.Add(
                    0u,
                    std::span<const std::byte>(
                        reinterpret_cast<const std::byte*>(kExpectedBattleSleepCall),
                        sizeof(kExpectedBattleSleepCall)),
                    *battleCall);
                if (bAdded) {
                    const patch::ApplyStatus bStatus = btx.Apply();
                    battlePatched = (bStatus == patch::ApplyStatus::Applied ||
                                     bStatus == patch::ApplyStatus::AlreadyApplied);
                }
            }
        }
    }

    Log("XIII-2 ThreadDelegate CV wake installed: exec=0x%X wait=0x%X battle=%s",
        static_cast<unsigned>(kExecuteQueueRva),
        static_cast<unsigned>(kDelegateWaitSleepRva),
        battlePatched ? "on" : "off");
}

BOOL CALLBACK Initialize(PINIT_ONCE, PVOID, PVOID*) {
    if (CurrentProfile().title != Title::FinalFantasyXIII2 ||
        !Supports(Capability::FramePacing)) {
        return TRUE;
    }

    const auto image = ImageView::FromModule(GetModuleHandleW(nullptr));
    if (!image) {
        LogWarning("XIII-2 resource budget correction disabled: main image unavailable");
        return TRUE;
    }

    const auto bytes = image->Bytes();
    const auto getter = image->At(kBudgetGetterRva, kBudgetGetterSize);
    const auto storage = image->At(kBudgetStorageRva, sizeof(uint32_t));
    const auto storageAddress = image->Address32(kBudgetStorageRva, sizeof(uint32_t));
    if (!getter || !storage || !storageAddress) {
        LogWarning("XIII-2 resource budget correction disabled: image is smaller than its RVA contract");
        return TRUE;
    }

    BYTE* const target =
        const_cast<BYTE*>(reinterpret_cast<const BYTE*>(getter->data()));
    const void* const budgetStorage = storage->data();
    if (!HasExpectedGetterContract(target, budgetStorage)) {
        LogWarning("XIII-2 resource budget correction disabled: byte contract mismatch at RVA 0x%X",
                   static_cast<unsigned>(kBudgetGetterRva));
        return TRUE;
    }

    const uintptr_t base = reinterpret_cast<uintptr_t>(bytes.data());
    if (image->At(kGuiManagerGlobalRva, sizeof(void*))) {
        g_guiManagerGlobal = reinterpret_cast<BYTE* const*>(base + kGuiManagerGlobalRva);
    }
    std::array<std::byte, kBudgetGetterSize> livePrefix{};
    memcpy(livePrefix.data(), target, livePrefix.size());
    g_imageBase = reinterpret_cast<const BYTE*>(bytes.data());
    if (!g_budgetGetterDetour.Install(
            "ff13-2-resource-budget", target,
            reinterpret_cast<void*>(&BudgetGetterHook),
            livePrefix,
            reinterpret_cast<void**>(&g_originalBudgetGetter))) {
        g_imageBase = nullptr;
        LogWarning("XIII-2 resource budget correction disabled: detour ownership failed");
        return TRUE;
    }

    InstallThreadDelegateWake(*image, base);
    g_installed.store(true, std::memory_order_release);
    return TRUE;
}

} // namespace

bool Initialize() {
    InitOnceExecuteOnce(&g_initializeOnce, &Initialize, nullptr, nullptr);
    return g_installed.load(std::memory_order_acquire);
}

void Pump() {
    if (!g_installed.load(std::memory_order_acquire)) return;

    const unsigned targetRate = performance::CurrentTargetRate();
    if (g_targetRate.load(std::memory_order_relaxed) != targetRate) {
        g_targetRate.store(targetRate, std::memory_order_relaxed);
    }
}

} // namespace novafix::game::xiii2_resource_budget
