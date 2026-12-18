#include "game/titles/lightning_returns/resources/loader_opt.h"

#include "diagnostics/log.h"
#include "game/core/game_profile.h"
#include "game/core/image_view.h"
#include "patch/detour32.h"
#include "patch/relative_branch.h"
#include "patch/transaction.h"

#include <windows.h>

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <span>

namespace novafix::game::lr_loader_opt {
namespace {

constexpr uint32_t kDecodeRingSleepRva = 0x0034ADC2u;
constexpr uint32_t kRingPushRva        = 0x0034B240u;

constexpr uint32_t kBgLoaderSleepRva   = 0x000B3880u;
constexpr uint32_t kLoaderBgSleepRva   = 0x000ACEFBu;
constexpr uint32_t kFileRawSleepRva    = 0x0034B70Au;
constexpr uint32_t kFileCompSleepRva   = 0x0034B8EDu;

constexpr BYTE kExpectedDecodeRingSleep[5] = {0xE8, 0xF9, 0x72, 0x2B, 0x00};
constexpr BYTE kExpectedRingPushPrefix[12] = {
    0x55, 0x8B, 0xEC, 0x83, 0xEC, 0x10,
    0x53, 0x8B, 0xD9, 0x8B, 0x8B, 0x9C,
};

constexpr BYTE kExpectedBgLoaderSleep[5] = {0xE8, 0xBB, 0x1D, 0x27, 0x00};
constexpr BYTE kExpectedLoaderBgSleep[5] = {0xE8, 0x40, 0x87, 0x27, 0x00};
constexpr BYTE kExpectedFileRawSleep[5]  = {0xE8, 0x31, 0x9F, 0xFD, 0xFF};
constexpr BYTE kExpectedFileCompSleep[5] = {0xE8, 0x4E, 0x9D, 0xFD, 0xFF};

constexpr DWORD kDecodeWaitTimeoutMs = 2u;

using RingPushFn = int(__thiscall*)(void* self, void* item);

INIT_ONCE g_initOnce = INIT_ONCE_STATIC_INIT;
std::atomic_bool g_installed{false};

patch::Detour32 g_ringPushDetour;
RingPushFn g_originalRingPush = nullptr;

SRWLOCK g_decodeCvLock = SRWLOCK_INIT;
CONDITION_VARIABLE g_decodeCv = CONDITION_VARIABLE_INIT;
uint32_t g_decodeEpoch = 0u;
thread_local uint32_t g_lastObservedDecodeEpoch = 0u;

int __fastcall RingPushHook(void* self, void*, void* item) {
    RingPushFn original = g_originalRingPush;
    const int result = original ? original(self, item) : 0;
    if (result != 0) {
        AcquireSRWLockExclusive(&g_decodeCvLock);
        ++g_decodeEpoch;
        ReleaseSRWLockExclusive(&g_decodeCvLock);
        WakeAllConditionVariable(&g_decodeCv);
    }
    return result;
}

void __cdecl DecodeRingWaitHook(uint32_t /*dwMilliseconds*/) {
    AcquireSRWLockExclusive(&g_decodeCvLock);
    if (g_decodeEpoch == g_lastObservedDecodeEpoch) {
        SleepConditionVariableSRW(
            &g_decodeCv, &g_decodeCvLock, kDecodeWaitTimeoutMs, 0u);
    }
    g_lastObservedDecodeEpoch = g_decodeEpoch;
    ReleaseSRWLockExclusive(&g_decodeCvLock);
}

int __cdecl ShortLoaderSleepHook() {
    Sleep(1u);
    return 0;
}

bool PatchCallSite(const ImageView& image, uintptr_t base, const char* name,
                   uint32_t rva, const BYTE (&expected)[5], void* replacement) {
    if (!image.At(rva, sizeof(expected))) return false;
    BYTE* const site = reinterpret_cast<BYTE*>(base + rva);
    if (memcmp(site, expected, sizeof(expected)) != 0) return false;

    const auto encoded = patch::EncodeRelativeCall32(
        reinterpret_cast<uintptr_t>(site),
        reinterpret_cast<uintptr_t>(replacement));
    if (!encoded) return false;

    patch::Transaction tx(
        name,
        std::span<std::byte>(reinterpret_cast<std::byte*>(site), 5u),
        patch::registry::Kind::Detour);
    if (!tx.Add(0u,
                std::span<const std::byte>(
                    reinterpret_cast<const std::byte*>(expected),
                    sizeof(expected)),
                *encoded)) {
        return false;
    }
    const patch::ApplyStatus status = tx.Apply();
    return status == patch::ApplyStatus::Applied ||
           status == patch::ApplyStatus::AlreadyApplied;
}

bool InstallDecodeRingCv(const ImageView& image, uintptr_t base) {
    if (!image.At(kRingPushRva, sizeof(kExpectedRingPushPrefix)) ||
        !image.At(kDecodeRingSleepRva, sizeof(kExpectedDecodeRingSleep))) {
        return false;
    }
    BYTE* const pushTarget = reinterpret_cast<BYTE*>(base + kRingPushRva);
    if (memcmp(pushTarget, kExpectedRingPushPrefix,
               sizeof(kExpectedRingPushPrefix)) != 0) {
        return false;
    }

    if (!g_ringPushDetour.Install(
            "lr-decode-ring-push", pushTarget,
            reinterpret_cast<void*>(&RingPushHook),
            std::as_bytes(std::span{kExpectedRingPushPrefix}),
            reinterpret_cast<void**>(&g_originalRingPush))) {
        return false;
    }

    if (!PatchCallSite(image, base, "lr-decode-ring-cv-wait",
                       kDecodeRingSleepRva, kExpectedDecodeRingSleep,
                       reinterpret_cast<void*>(&DecodeRingWaitHook))) {
        g_ringPushDetour.RevertAndClear(g_originalRingPush);
        return false;
    }
    return true;
}

BOOL CALLBACK InitializeImpl(PINIT_ONCE, PVOID, PVOID*) {
    if (CurrentProfile().title != Title::LightningReturns ||
        !Supports(Capability::PerformanceOptimization)) {
        return TRUE;
    }

    const auto image = ImageView::FromModule(GetModuleHandleW(nullptr));
    if (!image) return TRUE;
    const uintptr_t base = reinterpret_cast<uintptr_t>(image->Bytes().data());

    const bool decodeCv = InstallDecodeRingCv(*image, base);

    unsigned sleepCount = 0u;
    if (PatchCallSite(*image, base, "lr-bgloader-queue-sleep",
                      kBgLoaderSleepRva, kExpectedBgLoaderSleep,
                      reinterpret_cast<void*>(&ShortLoaderSleepHook))) {
        ++sleepCount;
    }
    if (PatchCallSite(*image, base, "lr-loader-bg-wait-sleep",
                      kLoaderBgSleepRva, kExpectedLoaderBgSleep,
                      reinterpret_cast<void*>(&ShortLoaderSleepHook))) {
        ++sleepCount;
    }
    if (PatchCallSite(*image, base, "lr-file-raw-wait-sleep",
                      kFileRawSleepRva, kExpectedFileRawSleep,
                      reinterpret_cast<void*>(&ShortLoaderSleepHook))) {
        ++sleepCount;
    }
    if (PatchCallSite(*image, base, "lr-file-comp-wait-sleep",
                      kFileCompSleepRva, kExpectedFileCompSleep,
                      reinterpret_cast<void*>(&ShortLoaderSleepHook))) {
        ++sleepCount;
    }

    if (decodeCv || sleepCount > 0u) {
        Log("LR loader opt installed: decodeCv=%s shortSleeps=%u/4",
            decodeCv ? "on" : "off", sleepCount);
        g_installed.store(true, std::memory_order_release);
    }
    return TRUE;
}

} // namespace

bool Initialize() {
    InitOnceExecuteOnce(&g_initOnce, &InitializeImpl, nullptr, nullptr);
    return g_installed.load(std::memory_order_acquire);
}

} // namespace novafix::game::lr_loader_opt
