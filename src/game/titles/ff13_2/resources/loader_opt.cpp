#include "game/titles/ff13_2/resources/loader_opt.h"

#include "diagnostics/log.h"
#include "game/core/game_profile.h"
#include "game/core/image_view.h"
#include "patch/detour32.h"
#include "patch/relative_branch.h"
#include "patch/transaction.h"

#include <windows.h>
#include <d3d9.h>

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <span>

namespace novafix::game::xiii2_loader_opt {
namespace {

constexpr uint32_t kDecodeRingSleepRva     = 0x002AB948u;
constexpr uint32_t kRingPushRva            = 0x002ABCD0u;

constexpr uint32_t kBgLoaderWaitSleepRva   = 0x0002F108u;
constexpr uint32_t kFileRawWaitSleepRva    = 0x002ABFDFu;
constexpr uint32_t kFileCompWaitSleepRva   = 0x002AC1CFu;
constexpr uint32_t kLoaderBgWaitSleepRva   = 0x00028DDBu;

constexpr uint32_t kD3dxCreateTexCallRva   = 0x008350A0u;
constexpr uint32_t kD3dxCreateCubeCallRva  = 0x00834F67u;
constexpr uint32_t kD3dxCreateVolCallRva   = 0x00834FD4u;

constexpr uint32_t kD3dxCreateTexThunkRva  = 0x00915BB0u;
constexpr uint32_t kD3dxCreateVolThunkRva  = 0x00915BB6u;
constexpr uint32_t kD3dxCreateCubeThunkRva = 0x00915BBCu;

constexpr BYTE kExpectedDecodeRingSleep[5] = {0xE8, 0x93, 0xB0, 0x62, 0x00};
constexpr BYTE kExpectedRingPushPrefix[12] = {
    0x83, 0xEC, 0x08, 0x53, 0x55, 0x56,
    0x8B, 0xE9, 0x8B, 0x8D, 0x1C, 0x02,
};

constexpr BYTE kExpectedBgLoaderSleep[5]   = {0xE8, 0x53, 0x2D, 0x25, 0x00};
constexpr BYTE kExpectedFileRawSleep[5]    = {0xE8, 0x7C, 0x5E, 0xFD, 0xFF};
constexpr BYTE kExpectedFileCompSleep[5]   = {0xE8, 0x8C, 0x5C, 0xFD, 0xFF};
constexpr BYTE kExpectedLoaderBgSleep[5]   = {0xE8, 0x80, 0x90, 0x25, 0x00};

constexpr BYTE kExpectedD3dxCreateTex[5]   = {0xE8, 0x0B, 0x0B, 0x0E, 0x00};
constexpr BYTE kExpectedD3dxCreateCube[5]  = {0xE8, 0x50, 0x0C, 0x0E, 0x00};
constexpr BYTE kExpectedD3dxCreateVol[5]   = {0xE8, 0xDD, 0x0B, 0x0E, 0x00};

constexpr UINT  kD3dxDefault               = 0xFFFFFFFFu;
constexpr UINT  kMaxDirectTexDim           = 16384u;
constexpr DWORD kDecodeWaitTimeoutMs       = 2u;

using RingPushFn = int(__thiscall*)(void* self, void* item);

using D3dxCreateTexFn = HRESULT(WINAPI*)(
    IDirect3DDevice9*, UINT, UINT, UINT, DWORD, D3DFORMAT, D3DPOOL,
    IDirect3DTexture9**);
using D3dxCreateCubeFn = HRESULT(WINAPI*)(
    IDirect3DDevice9*, UINT, UINT, DWORD, D3DFORMAT, D3DPOOL,
    IDirect3DCubeTexture9**);
using D3dxCreateVolFn = HRESULT(WINAPI*)(
    IDirect3DDevice9*, UINT, UINT, UINT, UINT, DWORD, D3DFORMAT, D3DPOOL,
    IDirect3DVolumeTexture9**);

INIT_ONCE g_initOnce = INIT_ONCE_STATIC_INIT;
std::atomic_bool g_installed{false};

patch::Detour32 g_ringPushDetour;
RingPushFn g_originalRingPush = nullptr;

SRWLOCK g_decodeCvLock = SRWLOCK_INIT;
CONDITION_VARIABLE g_decodeCv = CONDITION_VARIABLE_INIT;
uint32_t g_decodeEpoch = 0u;
thread_local uint32_t g_lastObservedDecodeEpoch = 0u;

D3dxCreateTexFn  g_originalD3dxCreateTex  = nullptr;
D3dxCreateCubeFn g_originalD3dxCreateCube = nullptr;
D3dxCreateVolFn  g_originalD3dxCreateVol  = nullptr;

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

__forceinline bool CanTryDirectTexture(UINT mipLevels, DWORD usage,
                                       D3DFORMAT format, D3DPOOL pool) noexcept {
    return mipLevels != kD3dxDefault &&
           format != D3DFMT_UNKNOWN &&
           (usage & D3DUSAGE_AUTOGENMIPMAP) == 0u &&
           static_cast<uint32_t>(pool) <= static_cast<uint32_t>(D3DPOOL_SCRATCH);
}

HRESULT WINAPI FastD3dxCreateTexture(
    IDirect3DDevice9* device, UINT width, UINT height, UINT mipLevels,
    DWORD usage, D3DFORMAT format, D3DPOOL pool, IDirect3DTexture9** outTex) {
    if (device && outTex &&
        width > 0u && width <= kMaxDirectTexDim &&
        height > 0u && height <= kMaxDirectTexDim &&
        CanTryDirectTexture(mipLevels, usage, format, pool)) {
        IDirect3DTexture9* tex = nullptr;
        const HRESULT hr = device->CreateTexture(
            width, height, mipLevels, usage, format, pool, &tex, nullptr);
        if (SUCCEEDED(hr) && tex) {
            *outTex = tex;
            return hr;
        }
    }
    return g_originalD3dxCreateTex(
        device, width, height, mipLevels, usage, format, pool, outTex);
}

HRESULT WINAPI FastD3dxCreateCubeTexture(
    IDirect3DDevice9* device, UINT size, UINT mipLevels, DWORD usage,
    D3DFORMAT format, D3DPOOL pool, IDirect3DCubeTexture9** outCube) {
    if (device && outCube &&
        size > 0u && size <= kMaxDirectTexDim &&
        CanTryDirectTexture(mipLevels, usage, format, pool)) {
        IDirect3DCubeTexture9* cube = nullptr;
        const HRESULT hr = device->CreateCubeTexture(
            size, mipLevels, usage, format, pool, &cube, nullptr);
        if (SUCCEEDED(hr) && cube) {
            *outCube = cube;
            return hr;
        }
    }
    return g_originalD3dxCreateCube(
        device, size, mipLevels, usage, format, pool, outCube);
}

HRESULT WINAPI FastD3dxCreateVolumeTexture(
    IDirect3DDevice9* device, UINT width, UINT height, UINT depth,
    UINT mipLevels, DWORD usage, D3DFORMAT format, D3DPOOL pool,
    IDirect3DVolumeTexture9** outVol) {
    if (device && outVol &&
        width > 0u && width <= kMaxDirectTexDim &&
        height > 0u && height <= kMaxDirectTexDim &&
        depth > 0u && depth <= kMaxDirectTexDim &&
        CanTryDirectTexture(mipLevels, usage, format, pool)) {
        IDirect3DVolumeTexture9* vol = nullptr;
        const HRESULT hr = device->CreateVolumeTexture(
            width, height, depth, mipLevels, usage, format, pool, &vol, nullptr);
        if (SUCCEEDED(hr) && vol) {
            *outVol = vol;
            return hr;
        }
    }
    return g_originalD3dxCreateVol(
        device, width, height, depth, mipLevels, usage, format, pool, outVol);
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

    const std::span<const std::byte> pushSpan(
        reinterpret_cast<const std::byte*>(kExpectedRingPushPrefix),
        sizeof(kExpectedRingPushPrefix));
    if (!g_ringPushDetour.Install(
            "ff13-2-decode-ring-push", pushTarget,
            reinterpret_cast<void*>(&RingPushHook),
            pushSpan,
            reinterpret_cast<void**>(&g_originalRingPush))) {
        return false;
    }

    if (!PatchCallSite(image, base, "ff13-2-decode-ring-cv-wait",
                       kDecodeRingSleepRva, kExpectedDecodeRingSleep,
                       reinterpret_cast<void*>(&DecodeRingWaitHook))) {
        g_ringPushDetour.RevertAndClear(g_originalRingPush);
        return false;
    }
    return true;
}

BOOL CALLBACK InitializeImpl(PINIT_ONCE, PVOID, PVOID*) {
    if (CurrentProfile().title != Title::FinalFantasyXIII2 ||
        !Supports(Capability::PerformanceOptimization)) {
        return TRUE;
    }

    const auto image = ImageView::FromModule(GetModuleHandleW(nullptr));
    if (!image) return TRUE;
    const uintptr_t base = reinterpret_cast<uintptr_t>(image->Bytes().data());

    const bool decodeCv = InstallDecodeRingCv(*image, base);

    unsigned sleepCount = 0u;
    if (PatchCallSite(*image, base, "ff13-2-bgloader-queue-sleep",
                      kBgLoaderWaitSleepRva, kExpectedBgLoaderSleep,
                      reinterpret_cast<void*>(&ShortLoaderSleepHook))) {
        ++sleepCount;
    }
    if (PatchCallSite(*image, base, "ff13-2-file-raw-wait-sleep",
                      kFileRawWaitSleepRva, kExpectedFileRawSleep,
                      reinterpret_cast<void*>(&ShortLoaderSleepHook))) {
        ++sleepCount;
    }
    if (PatchCallSite(*image, base, "ff13-2-file-comp-wait-sleep",
                      kFileCompWaitSleepRva, kExpectedFileCompSleep,
                      reinterpret_cast<void*>(&ShortLoaderSleepHook))) {
        ++sleepCount;
    }
    if (PatchCallSite(*image, base, "ff13-2-loader-bg-wait-sleep",
                      kLoaderBgWaitSleepRva, kExpectedLoaderBgSleep,
                      reinterpret_cast<void*>(&ShortLoaderSleepHook))) {
        ++sleepCount;
    }

    unsigned texFastPathCount = 0u;
    if (image->At(kD3dxCreateTexThunkRva, 6u) &&
        image->At(kD3dxCreateVolThunkRva, 6u) &&
        image->At(kD3dxCreateCubeThunkRva, 6u)) {
        g_originalD3dxCreateTex = reinterpret_cast<D3dxCreateTexFn>(
            base + kD3dxCreateTexThunkRva);
        g_originalD3dxCreateCube = reinterpret_cast<D3dxCreateCubeFn>(
            base + kD3dxCreateCubeThunkRva);
        g_originalD3dxCreateVol = reinterpret_cast<D3dxCreateVolFn>(
            base + kD3dxCreateVolThunkRva);

        if (PatchCallSite(*image, base, "ff13-2-fast-create-texture",
                          kD3dxCreateTexCallRva, kExpectedD3dxCreateTex,
                          reinterpret_cast<void*>(&FastD3dxCreateTexture))) {
            ++texFastPathCount;
        }
        if (PatchCallSite(*image, base, "ff13-2-fast-create-cube-texture",
                          kD3dxCreateCubeCallRva, kExpectedD3dxCreateCube,
                          reinterpret_cast<void*>(&FastD3dxCreateCubeTexture))) {
            ++texFastPathCount;
        }
        if (PatchCallSite(*image, base, "ff13-2-fast-create-volume-texture",
                          kD3dxCreateVolCallRva, kExpectedD3dxCreateVol,
                          reinterpret_cast<void*>(&FastD3dxCreateVolumeTexture))) {
            ++texFastPathCount;
        }
    }

    const bool anyApplied = decodeCv || sleepCount > 0u || texFastPathCount > 0u;
    if (anyApplied) {
        Log("XIII-2 loader opt installed: decodeCv=%s shortSleeps=%u/4 directTex=%u/3",
            decodeCv ? "on" : "off", sleepCount, texFastPathCount);
        g_installed.store(true, std::memory_order_release);
    }
    return TRUE;
}

} // namespace

bool Initialize() {
    InitOnceExecuteOnce(&g_initOnce, &InitializeImpl, nullptr, nullptr);
    return g_installed.load(std::memory_order_acquire);
}

} // namespace novafix::game::xiii2_loader_opt
