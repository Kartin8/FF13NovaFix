#include "game/titles/lightning_returns/rendering/render_opt.h"

#include "diagnostics/log.h"
#include "game/core/game_profile.h"
#include "game/core/image_view.h"
#include "game/shared/audio/auto_se_debug_bypass.h"
#include "patch/detour32.h"

#include <windows.h>
#include <d3d9.h>
#include <emmintrin.h>

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <span>

namespace novafix::game::lr_render_opt {
namespace {

constexpr uint32_t kAutoSeDebugWrite4Rva    = 0x0087AF20u;
constexpr uint32_t kAutoSeDebugWrite6Rva    = 0x0087AFA0u;
constexpr uint32_t kUploadSkinningRva       = 0x00665620u;
constexpr uint32_t kApplyMaterialVsRva      = 0x0065FBF0u;
constexpr uint32_t kApplyMaterialPsRva      = 0x0065FCB0u;
constexpr uint32_t kDeviceRva               = 0x04D0E944u;
constexpr uint32_t kSecurityCookieRva       = 0x01F482E8u;

constexpr BYTE kExpectedAutoSeWrite4[12] = {
    0x55, 0x8B, 0xEC, 0x56, 0x8B, 0xF1, 0x8B, 0x46, 0x04, 0x6A, 0xFF, 0x50,
};
constexpr BYTE kExpectedAutoSeWrite6[12] = {
    0x55, 0x8B, 0xEC, 0x53, 0x56, 0x57, 0x8B, 0xF1, 0x8B, 0x46, 0x04, 0x6A,
};
constexpr BYTE kExpectedUploadSkinning[16] = {
    0x55, 0x8B, 0xEC, 0x51, 0x53, 0x8B, 0x59, 0x0C,
    0x56, 0x33, 0xF6, 0x89, 0x4D, 0xFC, 0x85, 0xDB,
};
// Only first 6 bytes are copied by Detour32; bytes 7..10 hold relocated cookie address.
constexpr BYTE kExpectedMaterialPrefix6[6] = {
    0x55, 0x8B, 0xEC, 0x83, 0xEC, 0x1C,
};
constexpr BYTE kExpectedMaterialTail5[5] = {
    0x33, 0xC5, 0x89, 0x45, 0xFC,
};

constexpr uint32_t kSkinningStartReg = 21u;
constexpr uint32_t kSkinningMaxBatchBones = 78u;
constexpr uint32_t kMaterialMaxBatchRegs = 64u;

constexpr auto_se_debug::Contract kAutoSeDebugContract{
    "lr-autosedebug-write4",
    "lr-autosedebug-write6",
    kAutoSeDebugWrite4Rva,
    kAutoSeDebugWrite6Rva,
    kExpectedAutoSeWrite4,
    kExpectedAutoSeWrite6,
};

INIT_ONCE g_initOnce = INIT_ONCE_STATIC_INIT;
std::atomic_bool g_installed{false};

auto_se_debug::InstalledHooks g_autoSeHooks;
patch::Detour32 g_uploadSkinningDetour;
patch::Detour32 g_applyMaterialVsDetour;
patch::Detour32 g_applyMaterialPsDetour;

IDirect3DDevice9* const* g_devicePtr = nullptr;

void __fastcall UploadSkinningPaletteHook(const BYTE* self, void*) {
    if (!self || !g_devicePtr) return;
    const uint32_t count = *reinterpret_cast<const uint32_t*>(self + 0x0Cu);
    if (count == 0u) return;

    IDirect3DDevice9* const dev = *g_devicePtr;
    if (!dev) return;

    const BYTE* const* const bones =
        *reinterpret_cast<const BYTE* const* const*>(self + 0x10u);

    alignas(16) float batch[kSkinningMaxBatchBones * 12u];
    uint32_t runStartReg = 0u;
    uint32_t runBones = 0u;

    for (uint32_t i = 0u; i < count; ++i) {
        const BYTE* const bone = bones[i];
        const uint32_t reg = kSkinningStartReg + i * 3u;
        if (!bone) {
            if (runBones > 0u) {
                (void)dev->SetVertexShaderConstantF(
                    runStartReg, batch, runBones * 3u);
                runBones = 0u;
            }
            continue;
        }
        if (runBones == 0u) {
            runStartReg = reg;
        } else if (runBones >= kSkinningMaxBatchBones) {
            (void)dev->SetVertexShaderConstantF(
                runStartReg, batch, runBones * 3u);
            runStartReg = reg;
            runBones = 0u;
        }

        const float* const src = reinterpret_cast<const float*>(bone + 0x40u);
        float* const dst = batch + runBones * 12u;
        _mm_store_ps(dst + 0, _mm_loadu_ps(src + 0));
        _mm_store_ps(dst + 4, _mm_loadu_ps(src + 4));
        _mm_store_ps(dst + 8, _mm_loadu_ps(src + 8));
        ++runBones;
    }

    if (runBones > 0u) {
        (void)dev->SetVertexShaderConstantF(runStartReg, batch, runBones * 3u);
    }
}

template <bool IsPixelShader>
int __fastcall ApplyMaterialParamsHook(const BYTE* self, void*,
                                       const BYTE* shader, const BYTE* matData) {
    if (!self || !shader || !matData || !g_devicePtr) {
        return static_cast<int>(reinterpret_cast<uintptr_t>(shader));
    }
    const uint32_t count = *reinterpret_cast<const uint32_t*>(self + 0x0Cu);
    if (count == 0u) {
        return static_cast<int>(reinterpret_cast<uintptr_t>(shader));
    }

    IDirect3DDevice9* const dev = *g_devicePtr;
    if (!dev) {
        return static_cast<int>(reinterpret_cast<uintptr_t>(shader));
    }

    const uint16_t* const slots =
        *reinterpret_cast<const uint16_t* const*>(self + 0x10u);
    const BYTE* const regTable =
        *reinterpret_cast<const BYTE* const*>(shader + 0x08u);
    const uint32_t matTableOff =
        *reinterpret_cast<const uint32_t*>(matData + 0x0Cu);
    const uint32_t* const entryOffsets =
        reinterpret_cast<const uint32_t*>(matData + matTableOff);

    alignas(16) float batch[kMaterialMaxBatchRegs * 4u];
    UINT runStart = 0u;
    UINT runCount = 0u;
    int lastResult = static_cast<int>(reinterpret_cast<uintptr_t>(shader));

    const auto flush = [&]() {
        if (runCount == 0u) return;
        if constexpr (IsPixelShader) {
            lastResult = static_cast<int>(
                dev->SetPixelShaderConstantF(runStart, batch, runCount));
        } else {
            lastResult = static_cast<int>(
                dev->SetVertexShaderConstantF(runStart, batch, runCount));
        }
        runCount = 0u;
    };

    for (uint32_t i = 0u; i < count; ++i) {
        const uint16_t slot = slots[i];
        if (slot == 0u) continue;

        const UINT reg = *reinterpret_cast<const UINT*>(
            regTable + static_cast<size_t>(slot) * 8u - 4u);
        const float* const src = reinterpret_cast<const float*>(
            matData + entryOffsets[i] + 16u);

        if (runCount > 0u &&
            (reg != runStart + runCount || runCount >= kMaterialMaxBatchRegs)) {
            flush();
        }
        if (runCount == 0u) {
            runStart = reg;
        }
        _mm_store_ps(batch + static_cast<size_t>(runCount) * 4u,
                     _mm_loadu_ps(src));
        ++runCount;
    }

    flush();
    return lastResult;
}

bool MatchesMaterialPrologue(const ImageView& image, uintptr_t base,
                             uint32_t rva) noexcept {
    if (!image.At(rva, 16u)) return false;
    const BYTE* const p = reinterpret_cast<const BYTE*>(base + rva);
    if (memcmp(p, kExpectedMaterialPrefix6, sizeof(kExpectedMaterialPrefix6)) != 0 ||
        p[6] != 0xA1u ||
        memcmp(p + 11, kExpectedMaterialTail5, sizeof(kExpectedMaterialTail5)) != 0) {
        return false;
    }
    uint32_t cookieAddr = 0u;
    memcpy(&cookieAddr, p + 7, sizeof(cookieAddr));
    return cookieAddr == static_cast<uint32_t>(base + kSecurityCookieRva);
}

BOOL CALLBACK InitializeImpl(PINIT_ONCE, PVOID, PVOID*) {
    if (CurrentProfile().title != Title::LightningReturns ||
        !Supports(Capability::PerformanceOptimization)) {
        return TRUE;
    }

    const auto image = ImageView::FromModule(GetModuleHandleW(nullptr));
    if (!image || !image->At(kDeviceRva, sizeof(void*))) return TRUE;

    const uintptr_t base = reinterpret_cast<uintptr_t>(image->Bytes().data());
    g_devicePtr = reinterpret_cast<IDirect3DDevice9* const*>(base + kDeviceRva);

    const unsigned autoSeCount = auto_se_debug::Install(
        *image, kAutoSeDebugContract, g_autoSeHooks);

    bool skinning = false;
    if (image->At(kUploadSkinningRva, sizeof(kExpectedUploadSkinning))) {
        BYTE* const target = reinterpret_cast<BYTE*>(base + kUploadSkinningRva);
        if (memcmp(target, kExpectedUploadSkinning, sizeof(kExpectedUploadSkinning)) == 0) {
            skinning = g_uploadSkinningDetour.Install(
                "lr-upload-skinning-palette", target,
                reinterpret_cast<void*>(&UploadSkinningPaletteHook),
                std::as_bytes(std::span{kExpectedUploadSkinning}));
        }
    }

    unsigned matCount = 0u;
    if (MatchesMaterialPrologue(*image, base, kApplyMaterialVsRva)) {
        BYTE* const target = reinterpret_cast<BYTE*>(base + kApplyMaterialVsRva);
        if (g_applyMaterialVsDetour.Install(
                "lr-apply-material-vs", target,
                reinterpret_cast<void*>(&ApplyMaterialParamsHook<false>),
                std::as_bytes(std::span{kExpectedMaterialPrefix6}))) {
            ++matCount;
        }
    }
    if (MatchesMaterialPrologue(*image, base, kApplyMaterialPsRva)) {
        BYTE* const target = reinterpret_cast<BYTE*>(base + kApplyMaterialPsRva);
        if (g_applyMaterialPsDetour.Install(
                "lr-apply-material-ps", target,
                reinterpret_cast<void*>(&ApplyMaterialParamsHook<true>),
                std::as_bytes(std::span{kExpectedMaterialPrefix6}))) {
            ++matCount;
        }
    }

    if (autoSeCount > 0u || skinning || matCount > 0u) {
        Log("LR render opt installed: autoSeDebug=%u/2 skinning=%s materialBatch=%u/2",
            autoSeCount, skinning ? "on" : "off", matCount);
        g_installed.store(true, std::memory_order_release);
    }
    return TRUE;
}

} // namespace

bool Initialize() {
    InitOnceExecuteOnce(&g_initOnce, &InitializeImpl, nullptr, nullptr);
    return g_installed.load(std::memory_order_acquire);
}

} // namespace novafix::game::lr_render_opt
