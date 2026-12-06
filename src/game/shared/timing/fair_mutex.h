#pragma once

#include "diagnostics/log.h"
#include "game/core/game_profile.h"
#include "game/core/image_view.h"
#include "patch/detour32.h"
#include "patch/relative_branch.h"
#include "patch/transaction.h"

#include <windows.h>
#include <intrin.h>

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <span>

namespace novafix::game::fair_mutex {

#if !defined(_MSC_VER)
__forceinline LONG ReadAcquire(const volatile LONG* src) noexcept {
    return __atomic_load_n(src, __ATOMIC_ACQUIRE);
}
#endif

// FIFO ticket mutex replacing Win32 kernel CreateMutexA; plain CRITICAL_SECTION
// bargains and starves workers. Bit 0 tags our pointer (Win32 HANDLEs are 4-byte aligned).
constexpr uintptr_t kTagBit = 1u;

struct alignas(8) FairMutex {
    volatile LONG servingTicket;
    volatile LONG nextTicket;
    std::atomic<DWORD> ownerTid;
    uint32_t recursion;
    volatile LONG sleepingWaiters;
    volatile LONG unlockInFlight;
    SRWLOCK waitLock;
    CONDITION_VARIABLE waitCv;
};
static_assert(alignof(FairMutex) >= 8u);
static_assert(offsetof(FairMutex, servingTicket) == 0u);
static_assert(offsetof(FairMutex, nextTicket) == 4u);
static_assert(sizeof(std::atomic<DWORD>) == sizeof(DWORD));

__forceinline DWORD CurrentTid() {
    return static_cast<DWORD>(__readfsdword(0x24));
}

__forceinline LONG64 PackTickets(LONG serving, LONG next) {
    return static_cast<LONG64>(static_cast<uint32_t>(serving)) |
           (static_cast<LONG64>(static_cast<uint32_t>(next)) << 32);
}

__declspec(noinline) inline void LockSlow(FairMutex* m, LONG myTicket) {
    // Absorb short 1-10 us multi-thread critical sections in user-mode before
    // falling back to kernel sleep (avoids SleepConditionVariableSRW / WakeAll
    // thundering-herd storms on hot engine locks).
    for (int spin = 0; spin < 512; ++spin) {
        if (ReadAcquire(&m->servingTicket) == myTicket) return;
        YieldProcessor();
    }
    AcquireSRWLockExclusive(&m->waitLock);
    InterlockedIncrement(&m->sleepingWaiters);
    while (ReadAcquire(&m->servingTicket) != myTicket) {
        SleepConditionVariableSRW(&m->waitCv, &m->waitLock, INFINITE, 0u);
    }
    InterlockedDecrement(&m->sleepingWaiters);
    ReleaseSRWLockExclusive(&m->waitLock);
}

__declspec(noinline) inline void UnlockSlow(FairMutex* m) {
    // Pin the mutex against concurrent DestroySlot until any wake finishes.
    InterlockedIncrement(&m->unlockInFlight);
    // Full-barrier release of the next ticket; spinning waiters pick it up
    // immediately without touching waitLock or the kernel.
    InterlockedIncrement(&m->servingTicket);
    // Dekker pair with LockSlow's InterlockedIncrement(&sleepingWaiters) +
    // ReadAcquire(&servingTicket): guarantees no lost wakeup while skipping
    // waitLock + WakeAllConditionVariable whenever all waiters are spinning.
    if (ReadAcquire(&m->sleepingWaiters) != 0) {
        AcquireSRWLockExclusive(&m->waitLock);
        WakeAllConditionVariable(&m->waitCv);
        ReleaseSRWLockExclusive(&m->waitLock);
    }
    InterlockedDecrement(&m->unlockInFlight);
}

__forceinline void Lock(FairMutex* m) {
    const DWORD tid = CurrentTid();
    if (m->ownerTid.load(std::memory_order_relaxed) == tid) {
        ++m->recursion;
        return;
    }
    const LONG myTicket = static_cast<LONG>(
        static_cast<uint32_t>(InterlockedIncrement(&m->nextTicket)) - 1u);
    if (ReadAcquire(&m->servingTicket) != myTicket) {
        LockSlow(m, myTicket);
    }
    m->ownerTid.store(tid, std::memory_order_relaxed);
}

__forceinline BOOL Unlock(FairMutex* m) {
    const DWORD tid = CurrentTid();
    if (m->ownerTid.load(std::memory_order_relaxed) != tid) {
        return FALSE;
    }
    if (m->recursion > 0u) {
        --m->recursion;
        return TRUE;
    }
    m->ownerTid.store(0u, std::memory_order_relaxed);

    const LONG cur = m->servingTicket;
    const LONG next = static_cast<LONG>(static_cast<uint32_t>(cur) + 1u);
    const LONG64 uncontendedExpected = PackTickets(cur, next);
    const LONG64 uncontendedDesired = PackTickets(next, next);
    if (InterlockedCompareExchange64(
            reinterpret_cast<volatile LONG64*>(&m->servingTicket),
            uncontendedDesired, uncontendedExpected) ==
        uncontendedExpected) {
        return TRUE;
    }
    UnlockSlow(m);
    return TRUE;
}

__forceinline HANDLE CreateSlot(HANDLE heap, uintptr_t* self) {
    auto* m = static_cast<FairMutex*>(
        HeapAlloc(heap, HEAP_ZERO_MEMORY, sizeof(FairMutex)));
    if (!m) return nullptr;
    InitializeSRWLock(&m->waitLock);
    InitializeConditionVariable(&m->waitCv);
    const uintptr_t tagged = reinterpret_cast<uintptr_t>(m) | kTagBit;
    *self = tagged;
    SetLastError(ERROR_SUCCESS);
    return reinterpret_cast<HANDLE>(tagged);
}

__forceinline BOOL DestroySlot(HANDLE heap, uintptr_t* self) {
    const uintptr_t raw = *self;
    if ((raw & kTagBit) != 0u) {
        auto* m = reinterpret_cast<FairMutex*>(raw & ~kTagBit);
        *self = 0u;
        // Drain any in-flight UnlockSlow before freeing.
        while (ReadAcquire(&m->unlockInFlight) != 0) {
            YieldProcessor();
        }
        AcquireSRWLockExclusive(&m->waitLock);
        ReleaseSRWLockExclusive(&m->waitLock);
        HeapFree(heap, 0u, m);
        return TRUE;
    }
    return raw ? CloseHandle(reinterpret_cast<HANDLE>(raw)) : FALSE;
}

__forceinline DWORD LockSlot(uintptr_t* self) {
    const uintptr_t raw = *self;
    if ((raw & kTagBit) != 0u) {
        Lock(reinterpret_cast<FairMutex*>(raw & ~kTagBit));
        return WAIT_OBJECT_0;
    }
    return WaitForSingleObject(reinterpret_cast<HANDLE>(raw), INFINITE);
}

__forceinline BOOL UnlockSlot(uintptr_t* self) {
    const uintptr_t raw = *self;
    if ((raw & kTagBit) != 0u) {
        return Unlock(reinterpret_cast<FairMutex*>(raw & ~kTagBit));
    }
    return ReleaseMutex(reinterpret_cast<HANDLE>(raw));
}

// Replaces immediate Sleep(0) in Crystal Tools worker-pool join loops with a
// brief user-mode pause spin before yielding to the OS scheduler.
inline void __cdecl BarrierSpinYield() {
    thread_local uint32_t spins = 0u;
    thread_local uint64_t lastTsc = 0u;

    const uint64_t now = __rdtsc();
    if (now - lastTsc > 200'000ull) {
        spins = 0u;
    }

    if (++spins <= 64u) {
        lastTsc = now;
        YieldProcessor();
        YieldProcessor();
        YieldProcessor();
        YieldProcessor();
        return;
    }
    SwitchToThread();
    // Refresh timestamp after yield so a >50us OS timeslice does not reset spins to 0.
    lastTsc = __rdtsc();
}

inline HANDLE g_processHeap = nullptr;

inline HANDLE __fastcall CreateHook(uintptr_t* self, void*) {
    return CreateSlot(g_processHeap, self);
}

inline BOOL __fastcall DestroyHook(uintptr_t* self, void*) {
    return DestroySlot(g_processHeap, self);
}

inline int __fastcall LockRet1Hook(uintptr_t* self, void*) {
    (void)LockSlot(self);
    return 1;
}

inline DWORD __fastcall LockHook(uintptr_t* self, void*) {
    return LockSlot(self);
}

inline BOOL __fastcall UnlockHook(uintptr_t* self, void*) {
    return UnlockSlot(self);
}

struct TitleContract {
    const char* logPrefix;
    const char* createFeature;
    const char* destroyFeature;
    const char* lockRet1Feature;
    const char* lockFeature;
    const char* unlockFeature;
    uintptr_t createRva;
    uintptr_t destroyRva;
    uintptr_t lockRet1Rva;
    uintptr_t lockRva;
    uintptr_t unlockRva;
    uintptr_t createRelocRva;
    std::span<const BYTE> createPrefix;
    std::span<const BYTE> methodPrefix;
    const char* barrierFeature{};
    uintptr_t barrierSleepCallRva{};
    std::span<const BYTE> barrierSleepCall{};
};

struct InstalledHooks {
    patch::Detour32 create;
    patch::Detour32 destroy;
    patch::Detour32 lockRet1;
    patch::Detour32 lock;
    patch::Detour32 unlock;
};

inline bool InstallForTitle(const TitleContract& contract,
                            InstalledHooks& hooks) {
    if (!Supports(Capability::PerformanceOptimization)) return false;
    const auto image = ImageView::FromModule(GetModuleHandleW(nullptr));
    if (!image) return false;
    const uintptr_t base = reinterpret_cast<uintptr_t>(image->Bytes().data());

    const size_t fullCreatePrefixSize =
        contract.createPrefix.size() + sizeof(uint32_t);
    if (fullCreatePrefixSize > 32u) return false;

    const auto createSlice = image->At(
        static_cast<uint32_t>(contract.createRva), fullCreatePrefixSize);
    const auto destroySlice = image->At(
        static_cast<uint32_t>(contract.destroyRva), contract.methodPrefix.size());
    const auto lockRet1Slice = image->At(
        static_cast<uint32_t>(contract.lockRet1Rva), contract.methodPrefix.size());
    const auto lockSlice = image->At(
        static_cast<uint32_t>(contract.lockRva), contract.methodPrefix.size());
    const auto unlockSlice = image->At(
        static_cast<uint32_t>(contract.unlockRva), contract.methodPrefix.size());
    if (!createSlice || !destroySlice || !lockRet1Slice ||
        !lockSlice || !unlockSlice) {
        LogWarning("%s fast mutex skipped: RVA out of image bounds",
                   contract.logPrefix);
        return false;
    }

    BYTE* const createTarget   = const_cast<BYTE*>(reinterpret_cast<const BYTE*>(createSlice->data()));
    BYTE* const destroyTarget  = const_cast<BYTE*>(reinterpret_cast<const BYTE*>(destroySlice->data()));
    BYTE* const lockRet1Target = const_cast<BYTE*>(reinterpret_cast<const BYTE*>(lockRet1Slice->data()));
    BYTE* const lockTarget     = const_cast<BYTE*>(reinterpret_cast<const BYTE*>(lockSlice->data()));
    BYTE* const unlockTarget   = const_cast<BYTE*>(reinterpret_cast<const BYTE*>(unlockSlice->data()));

    uint32_t encodedReloc = 0u;
    memcpy(&encodedReloc, createTarget + contract.createPrefix.size(),
           sizeof(encodedReloc));
    const uint32_t expectedReloc =
        static_cast<uint32_t>(base + contract.createRelocRva);

    const bool contractMatches =
        memcmp(createTarget, contract.createPrefix.data(),
               contract.createPrefix.size()) == 0 &&
        encodedReloc == expectedReloc &&
        memcmp(destroyTarget, contract.methodPrefix.data(),
               contract.methodPrefix.size()) == 0 &&
        memcmp(lockRet1Target, contract.methodPrefix.data(),
               contract.methodPrefix.size()) == 0 &&
        memcmp(lockTarget, contract.methodPrefix.data(),
               contract.methodPrefix.size()) == 0 &&
        memcmp(unlockTarget, contract.methodPrefix.data(),
               contract.methodPrefix.size()) == 0;

    bool mutexInstalled = false;
    if (contractMatches) {
        g_processHeap = GetProcessHeap();

        BYTE createPrefixBuf[32]{};
        memcpy(createPrefixBuf, createTarget, fullCreatePrefixSize);
        const std::span<const std::byte> createSpan(
            reinterpret_cast<const std::byte*>(createPrefixBuf),
            fullCreatePrefixSize);
        const std::span<const std::byte> methodSpan(
            reinterpret_cast<const std::byte*>(contract.methodPrefix.data()),
            contract.methodPrefix.size());

        mutexInstalled =
            hooks.destroy.Install(contract.destroyFeature, destroyTarget,
                reinterpret_cast<void*>(&DestroyHook), methodSpan) &&
            hooks.lockRet1.Install(contract.lockRet1Feature, lockRet1Target,
                reinterpret_cast<void*>(&LockRet1Hook), methodSpan) &&
            hooks.lock.Install(contract.lockFeature, lockTarget,
                reinterpret_cast<void*>(&LockHook), methodSpan) &&
            hooks.unlock.Install(contract.unlockFeature, unlockTarget,
                reinterpret_cast<void*>(&UnlockHook), methodSpan) &&
            hooks.create.Install(contract.createFeature, createTarget,
                reinterpret_cast<void*>(&CreateHook), createSpan);

        if (!mutexInstalled) {
            hooks.create.Revert();
            hooks.unlock.Revert();
            hooks.lock.Revert();
            hooks.lockRet1.Revert();
            hooks.destroy.Revert();
            LogWarning("%s fast mutex skipped: detour install failed",
                       contract.logPrefix);
        } else {
            Log("%s fast mutex installed: fair FIFO user-mode mutex replacing kernel Mutex",
                contract.logPrefix);
        }
    } else {
        LogWarning("%s fast mutex skipped: byte contract mismatch",
                   contract.logPrefix);
    }

    if (contract.barrierSleepCallRva == 0u || contract.barrierSleepCall.empty()) {
        return mutexInstalled;
    }
    const auto barrierSlice = image->At(
        static_cast<uint32_t>(contract.barrierSleepCallRva),
        contract.barrierSleepCall.size());
    if (!barrierSlice) return mutexInstalled;
    BYTE* const barrierSite =
        const_cast<BYTE*>(reinterpret_cast<const BYTE*>(barrierSlice->data()));
    if (memcmp(barrierSite, contract.barrierSleepCall.data(),
               contract.barrierSleepCall.size()) != 0) {
        return mutexInstalled;
    }
    const auto replacement = patch::EncodeRelativeCall32(
        reinterpret_cast<uintptr_t>(barrierSite),
        reinterpret_cast<uintptr_t>(&BarrierSpinYield));
    if (!replacement) return mutexInstalled;

    patch::Transaction tx(
        contract.barrierFeature,
        std::span<std::byte>(
            reinterpret_cast<std::byte*>(barrierSite),
            contract.barrierSleepCall.size()),
        patch::registry::Kind::Detour);
    if (tx.Add(0u, std::as_bytes(contract.barrierSleepCall), *replacement) &&
        tx.Apply() == patch::ApplyStatus::Applied) {
        Log("%s worker-pool barrier spin-yield installed", contract.logPrefix);
    }
    return mutexInstalled;
}

} // namespace novafix::game::fair_mutex
