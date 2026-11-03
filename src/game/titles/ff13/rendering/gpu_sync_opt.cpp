#include "game/titles/ff13/rendering/gpu_sync_opt.h"

#include "diagnostics/log.h"
#include "game/core/game_profile.h"
#include "game/core/image_view.h"
#include "patch/detour32.h"

#include <windows.h>
#include <d3d9.h>

#include <cstddef>
#include <cstdint>
#include <cstring>
#include <span>

namespace novafix::game::ff13_gpu_sync_opt {
namespace {

// Crystal Tools FF13 drains the GPU to 0 frames in flight twice per frame:
// once between 3D and UI (sub_E8D440) and once after Present (sub_E8D460),
// plus an extra debug GPU-timestamp query (sub_EAFD50) on each flush.
//
// Replacing the mid-frame flush with state reset only and pipelining the
// end-of-frame event query (wait N-1, issue N) lets CPU and GPU overlap
// while keeping max 1 frame in flight and preserving full idle flushes on
// shutdown/reset/capture paths.
constexpr uintptr_t kMidFrameFlushRva  = 0x00A8D440u;
constexpr uintptr_t kEndFrameSyncRva   = 0x00A8D460u;
constexpr uintptr_t kWaitFramePaceRva  = 0x00A8D560u;
constexpr uintptr_t kResetStateRva     = 0x00AACF90u;
constexpr uintptr_t kPresentResetRtRva = 0x00AAD090u;
constexpr uintptr_t kWaitGpuIdleRva    = 0x00AB1670u;
constexpr uintptr_t kDeviceGlobalRva   = 0x0243EAC0u;

constexpr BYTE kMidFrameFlushBytes[16] = {
    0x55, 0x8B, 0xEC, 0x51, 0x89, 0x4D, 0xFC, 0xE8,
    0x24, 0xED, 0x01, 0x00, 0x8B, 0xE5, 0x5D, 0xC3,
};
constexpr BYTE kEndFrameSyncPrefix[17] = {
    0x55, 0x8B, 0xEC, 0x51, 0x89, 0x4D, 0xFC,
    0xE8, 0x24, 0xFC, 0x01, 0x00,
    0xE8, 0xFF, 0xEC, 0x01, 0x00,
};
constexpr BYTE kWaitGpuIdlePrefix2[2] = {0x51, 0xA1};

using VoidCallFn = int (__cdecl*)();
using WaitFramePaceFn = DWORD (__thiscall*)(BYTE* self);

INIT_ONCE g_initOnce = INIT_ONCE_STATIC_INIT;
patch::Detour32 g_midFrameDetour;
patch::Detour32 g_endFrameDetour;
patch::Detour32 g_waitGpuIdleDetour;

VoidCallFn g_resetState = nullptr;
VoidCallFn g_presentAndResetRt = nullptr;
WaitFramePaceFn g_waitFramePace = nullptr;
VoidCallFn g_origWaitGpuIdle = nullptr;
IDirect3DDevice9* const* g_deviceGlobal = nullptr;

SRWLOCK g_queryLock = SRWLOCK_INIT;
IDirect3DDevice9* g_queryDevice = nullptr;
IDirect3DQuery9* g_frameQueries[2] = {nullptr, nullptr};
bool g_queryIssued[2] = {false, false};
uint32_t g_querySlot = 0u;

void ReleaseQueriesLocked() {
    for (uint32_t i = 0u; i < 2u; ++i) {
        if (g_frameQueries[i]) {
            g_frameQueries[i]->Release();
            g_frameQueries[i] = nullptr;
        }
        g_queryIssued[i] = false;
    }
    g_queryDevice = nullptr;
    g_querySlot = 0u;
}

void ReleaseAllQueries() {
    AcquireSRWLockExclusive(&g_queryLock);
    ReleaseQueriesLocked();
    ReleaseSRWLockExclusive(&g_queryLock);
}

void PumpPipelinedEventSync() {
    if (!g_deviceGlobal) return;
    IDirect3DDevice9* const device = *g_deviceGlobal;
    if (!device) return;

    AcquireSRWLockExclusive(&g_queryLock);
    if (g_queryDevice != device) {
        ReleaseQueriesLocked();
        g_queryDevice = device;
    }

    const uint32_t cur = g_querySlot & 1u;
    const uint32_t prev = cur ^ 1u;
    g_querySlot = prev;

    if (!g_frameQueries[cur]) {
        (void)device->CreateQuery(D3DQUERYTYPE_EVENT, &g_frameQueries[cur]);
    }

    IDirect3DQuery9* const waitQuery = g_queryIssued[prev] ? g_frameQueries[prev] : nullptr;
    IDirect3DQuery9* const issueQuery = g_frameQueries[cur];
    g_queryIssued[prev] = false;

    if (issueQuery) {
        g_queryIssued[cur] = SUCCEEDED(issueQuery->Issue(D3DISSUE_END));
    }

    if (waitQuery) {
        uint32_t spins = 0u;
        for (;;) {
            const DWORD flags =
                (spins == 0u || (spins & 63u) == 0u) ? D3DGETDATA_FLUSH : 0u;
            const HRESULT hr = waitQuery->GetData(nullptr, 0u, flags);
            if (hr != S_FALSE) break;
            ++spins;
            if (spins <= 16u) {
                SwitchToThread();
            } else {
                Sleep(1u);
            }
        }
    }
    ReleaseSRWLockExclusive(&g_queryLock);
}

int __fastcall MidFrameFlushHook(BYTE*, void*) {
    return g_resetState();
}

DWORD __fastcall EndFrameSyncHook(BYTE* self, void*) {
    g_presentAndResetRt();
    PumpPipelinedEventSync();
    g_resetState();
    *reinterpret_cast<uint32_t*>(self + 0x40u) = 0xFFFFFFFFu;
    return g_waitFramePace(self);
}

int __cdecl WaitGpuIdleHook() {
    ReleaseAllQueries();
    return g_origWaitGpuIdle();
}

BOOL CALLBACK Initialize(PINIT_ONCE, PVOID, PVOID*) {
    if (CurrentProfile().title != Title::FinalFantasyXIII ||
        !Supports(Capability::PerformanceOptimization)) {
        return TRUE;
    }

    const auto image = ImageView::FromModule(GetModuleHandleW(nullptr));
    if (!image) return TRUE;
    const uintptr_t base = reinterpret_cast<uintptr_t>(image->Bytes().data());

    const auto midSlice = image->At(kMidFrameFlushRva, sizeof(kMidFrameFlushBytes));
    const auto endSlice = image->At(kEndFrameSyncRva, 0x23u);
    const auto idleSlice = image->At(kWaitGpuIdleRva, 6u);
    if (!midSlice || !endSlice || !idleSlice ||
        !image->At(kResetStateRva, 1u) ||
        !image->At(kPresentResetRtRva, 1u) ||
        !image->At(kWaitFramePaceRva, 1u) ||
        !image->At(kDeviceGlobalRva, sizeof(IDirect3DDevice9*))) {
        LogWarning("XIII pipelined GPU sync skipped: RVA out of image bounds");
        return TRUE;
    }

    BYTE* const midTarget = const_cast<BYTE*>(reinterpret_cast<const BYTE*>(midSlice->data()));
    BYTE* const endTarget = const_cast<BYTE*>(reinterpret_cast<const BYTE*>(endSlice->data()));
    BYTE* const idleTarget = const_cast<BYTE*>(reinterpret_cast<const BYTE*>(idleSlice->data()));

    // Verify call target inside sub_E8D460 at +0x1E == sub_E8D560
    int32_t waitPaceRel = 0;
    memcpy(&waitPaceRel, endTarget + 0x1Fu, sizeof(waitPaceRel));
    const uintptr_t waitPaceResolved =
        reinterpret_cast<uintptr_t>(endTarget + 0x23u) +
        static_cast<uintptr_t>(static_cast<intptr_t>(waitPaceRel));

    uint32_t encodedDeviceAddr = 0u;
    memcpy(&encodedDeviceAddr, idleTarget + 2u, sizeof(encodedDeviceAddr));
    const uint32_t expectedDeviceAddr = static_cast<uint32_t>(base + kDeviceGlobalRva);

    if (memcmp(midTarget, kMidFrameFlushBytes, sizeof(kMidFrameFlushBytes)) != 0 ||
        memcmp(endTarget, kEndFrameSyncPrefix, sizeof(kEndFrameSyncPrefix)) != 0 ||
        endTarget[0x1Eu] != 0xE8u ||
        waitPaceResolved != base + kWaitFramePaceRva ||
        memcmp(idleTarget, kWaitGpuIdlePrefix2, sizeof(kWaitGpuIdlePrefix2)) != 0 ||
        encodedDeviceAddr != expectedDeviceAddr) {
        LogWarning("XIII pipelined GPU sync skipped: byte contract mismatch");
        return TRUE;
    }

    g_resetState = reinterpret_cast<VoidCallFn>(base + kResetStateRva);
    g_presentAndResetRt = reinterpret_cast<VoidCallFn>(base + kPresentResetRtRva);
    g_waitFramePace = reinterpret_cast<WaitFramePaceFn>(base + kWaitFramePaceRva);
    g_deviceGlobal = reinterpret_cast<IDirect3DDevice9* const*>(base + kDeviceGlobalRva);

    BYTE idlePrefix6[6];
    memcpy(idlePrefix6, idleTarget, sizeof(idlePrefix6));

    const bool ok =
        g_waitGpuIdleDetour.Install(
            "ff13-gpu-sync:wait-idle", idleTarget,
            reinterpret_cast<void*>(&WaitGpuIdleHook),
            std::span<const std::byte>(
                reinterpret_cast<const std::byte*>(idlePrefix6), sizeof(idlePrefix6)),
            reinterpret_cast<void**>(&g_origWaitGpuIdle)) &&
        g_midFrameDetour.Install(
            "ff13-gpu-sync:mid-frame", midTarget,
            reinterpret_cast<void*>(&MidFrameFlushHook),
            std::as_bytes(std::span{kMidFrameFlushBytes})) &&
        g_endFrameDetour.Install(
            "ff13-gpu-sync:end-frame", endTarget,
            reinterpret_cast<void*>(&EndFrameSyncHook),
            std::as_bytes(std::span{kEndFrameSyncPrefix}));

    if (!ok) {
        g_endFrameDetour.Revert();
        g_midFrameDetour.Revert();
        g_waitGpuIdleDetour.Revert();
        g_origWaitGpuIdle = nullptr;
        LogWarning("XIII pipelined GPU sync skipped: detour install failed");
        return TRUE;
    }

    Log("XIII pipelined GPU sync installed: removed mid-frame flush & debug timestamp stall, 1-frame-in-flight overlap");
    return TRUE;
}

} // namespace

bool Initialize() {
    InitOnceExecuteOnce(&g_initOnce, &Initialize, nullptr, nullptr);
    return g_endFrameDetour.IsInstalled();
}

void BeforeDeviceReset(IDirect3DDevice9* device) {
    AcquireSRWLockExclusive(&g_queryLock);
    if (!device || g_queryDevice == device) {
        ReleaseQueriesLocked();
    }
    ReleaseSRWLockExclusive(&g_queryLock);
}

} // namespace novafix::game::ff13_gpu_sync_opt
