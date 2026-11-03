#include "game/titles/ff13_2/rendering/gpu_sync_opt.h"

#include "diagnostics/log.h"
#include "game/core/game_profile.h"
#include "game/core/image_view.h"
#include "patch/detour32.h"
#include "patch/transaction.h"

#include <windows.h>
#include <d3d9.h>

#include <cstddef>
#include <cstdint>
#include <cstring>
#include <memory>
#include <span>

namespace novafix::game::xiii2_gpu_sync_opt {
namespace {

// Crystal Tools FF13-2 (ffxiii2img.exe) already pipelines 1 frame in flight via
// its native IssueEventQuery (0x804E7A -> 0x81CC70) and WaitEventQuery
// (0x804E64 -> 0x81CCA0) pair, but EndFrame (0x8027B0 -> 0x8027C2 -> 0x81CD10
// -> 0x81CBE0) ALSO drains the GPU to 0 frames in flight after every Present by
// allocating/waiting/releasing a brand-new D3DQUERYTYPE_EVENT.
//
// Meanwhile WaitEventQuery (0x81CCA0) busy-spins with D3DGETDATA_FLUSH +
// Sleep(0), burning ~100% of a core and starving driver/DXVK threads.
//
// NOPing the redundant 0x8027C2 post-Present drain (leaving 0x8027DD for
// frame_pacing_runtime and 0x81CBE0 intact for reset/shutdown flushes) and
// replacing 0x81CCA0 with flush-once + responsive backoff restores clean
// 1-frame-in-flight CPU/GPU overlap with zero extra D3D9 query allocations.
constexpr uintptr_t kEndFrameRva             = 0x008027B0u;
constexpr uintptr_t kEndFrameWaitCallOffset  = 0x00000012u; // 0x8027C2
constexpr uintptr_t kWaitEventQueryRva       = 0x0081CCA0u;
constexpr uintptr_t kRenderStateGlobalRva    = 0x04D6B400u;
constexpr uintptr_t kRenderContextGlobalRva  = 0x04D6BAA0u;
constexpr uintptr_t kEventQueryOffset        = 0x000005CCu;
constexpr uintptr_t kEventPendingOffset      = 0x000005D0u;

constexpr BYTE kEndFrameHead[9] = {
    0x56, 0x8B, 0xF1,                   // push esi; mov esi, ecx
    0xE8, 0x18, 0xCB, 0x01, 0x00,       // call 0x81F2D0 (Present)
    0xB9,                               // mov ecx, <g_renderState>
};
constexpr BYTE kEndFrameMid[17] = {
    0xE8, 0x6E, 0x87, 0x01, 0x00,       // call 0x81AF30 (ResetState)
    0xE8, 0x49, 0xA5, 0x01, 0x00,       // call 0x81CD10 (FullWaitGpuIdle)
    0xC7, 0x46, 0x40, 0xFF, 0xFF, 0xFF, 0xFF, // mov dword ptr [esi+40h], -1
};
constexpr BYTE kEndFrameWaitCall[5] = {
    0xE8, 0x49, 0xA5, 0x01, 0x00,
};
constexpr BYTE kNop5[5] = {
    0x90, 0x90, 0x90, 0x90, 0x90,
};
constexpr BYTE kWaitEventTail7[7] = {0x80, 0xB8, 0xD0, 0x05, 0x00, 0x00, 0x00};

INIT_ONCE g_initOnce = INIT_ONCE_STATIC_INIT;
std::unique_ptr<patch::Transaction> g_endFrameNopPatch;
patch::Detour32 g_waitEventDetour;

BYTE* const* g_renderContextGlobal = nullptr;

void WaitQueryResponsive(IDirect3DQuery9* query) {
    if (!query) return;
    uint32_t spins = 0u;
    for (;;) {
        const DWORD flags =
            (spins == 0u || (spins & 63u) == 0u) ? D3DGETDATA_FLUSH : 0u;
        const HRESULT hr = query->GetData(nullptr, 0u, flags);
        if (hr != S_FALSE) break;
        ++spins;
        if (spins <= 16u) {
            SwitchToThread();
        } else {
            Sleep(1u);
        }
    }
}

void __cdecl WaitEventQueryHook() {
    if (!g_renderContextGlobal) return;
    BYTE* const ctx = *g_renderContextGlobal;
    if (!ctx || ctx[kEventPendingOffset] == 0u) return;

    IDirect3DQuery9* const query =
        *reinterpret_cast<IDirect3DQuery9* const*>(ctx + kEventQueryOffset);
    if (query) {
        WaitQueryResponsive(query);
    }
    BYTE* const ctxAfter = *g_renderContextGlobal;
    if (ctxAfter) {
        ctxAfter[kEventPendingOffset] = 0u;
    }
}

BOOL CALLBACK InitializeImpl(PINIT_ONCE, PVOID, PVOID*) {
    if (CurrentProfile().title != Title::FinalFantasyXIII2 ||
        !Supports(Capability::PerformanceOptimization)) {
        return TRUE;
    }

    const auto image = ImageView::FromModule(GetModuleHandleW(nullptr));
    if (!image) return TRUE;
    const uintptr_t base = reinterpret_cast<uintptr_t>(image->Bytes().data());

    const auto endSlice = image->At(kEndFrameRva, 0x1Eu);
    const auto waitEventSlice = image->At(kWaitEventQueryRva, 12u);
    if (!endSlice || !waitEventSlice ||
        !image->At(kRenderContextGlobalRva, sizeof(BYTE*))) {
        LogWarning("XIII-2 GPU sync opt skipped: RVA out of image bounds");
        return TRUE;
    }

    BYTE* const endTarget =
        const_cast<BYTE*>(reinterpret_cast<const BYTE*>(endSlice->data()));
    BYTE* const waitEventTarget =
        const_cast<BYTE*>(reinterpret_cast<const BYTE*>(waitEventSlice->data()));

    uint32_t encodedRenderState = 0u;
    uint32_t encodedContextAddr = 0u;
    std::memcpy(&encodedRenderState, endTarget + 9u, sizeof(encodedRenderState));
    std::memcpy(&encodedContextAddr, waitEventTarget + 1u, sizeof(encodedContextAddr));

    const uint32_t expectedRenderState =
        static_cast<uint32_t>(base + kRenderStateGlobalRva);
    const uint32_t expectedContextAddr =
        static_cast<uint32_t>(base + kRenderContextGlobalRva);

    if (std::memcmp(endTarget, kEndFrameHead, sizeof(kEndFrameHead)) != 0 ||
        encodedRenderState != expectedRenderState ||
        std::memcmp(endTarget + 13u, kEndFrameMid, sizeof(kEndFrameMid)) != 0 ||
        waitEventTarget[0] != 0xA1u ||
        encodedContextAddr != expectedContextAddr ||
        std::memcmp(waitEventTarget + 5u, kWaitEventTail7, sizeof(kWaitEventTail7)) != 0) {
        LogWarning("XIII-2 GPU sync opt skipped: byte contract mismatch");
        return TRUE;
    }

    g_renderContextGlobal =
        reinterpret_cast<BYTE* const*>(base + kRenderContextGlobalRva);

    BYTE waitEventPrefix12[12];
    std::memcpy(waitEventPrefix12, waitEventTarget, sizeof(waitEventPrefix12));

    bool ok = g_waitEventDetour.Install(
        "ff13-2-gpu-sync:wait-event-query", waitEventTarget,
        reinterpret_cast<void*>(&WaitEventQueryHook),
        std::span<const std::byte>(
            reinterpret_cast<const std::byte*>(waitEventPrefix12),
            sizeof(waitEventPrefix12)));

    if (ok) {
        std::byte* const callSite =
            reinterpret_cast<std::byte*>(endTarget + kEndFrameWaitCallOffset);
        auto tx = std::make_unique<patch::Transaction>(
            "ff13-2-gpu-sync:post-present-flush-bypass",
            std::span<std::byte>(callSite, sizeof(kEndFrameWaitCall)));
        ok = tx->Add(
                 0u, std::as_bytes(std::span{kEndFrameWaitCall}),
                 std::as_bytes(std::span{kNop5})) &&
             tx->Apply() == patch::ApplyStatus::Applied;
        if (ok) {
            g_endFrameNopPatch = std::move(tx);
        }
    }

    if (!ok) {
        if (g_endFrameNopPatch) {
            g_endFrameNopPatch->Revert();
            g_endFrameNopPatch.reset();
        }
        g_waitEventDetour.Revert();
        LogWarning("XIII-2 GPU sync opt skipped: patch install failed");
        return TRUE;
    }

    Log("XIII-2 GPU sync opt installed: bypassed post-Present full GPU drain + responsive event query backoff");
    return TRUE;
}

} // namespace

bool Initialize() {
    InitOnceExecuteOnce(&g_initOnce, &InitializeImpl, nullptr, nullptr);
    return g_endFrameNopPatch != nullptr;
}

} // namespace novafix::game::xiii2_gpu_sync_opt
