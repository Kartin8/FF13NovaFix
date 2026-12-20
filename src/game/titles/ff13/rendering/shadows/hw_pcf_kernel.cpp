#include "game/titles/ff13/rendering/shadows/hw_pcf_kernel.h"

#include "diagnostics/log.h"
#include "game/core/image_view.h"
#include "game/titles/ff13/rendering/shadows/hw_pcf.h"
#include "patch/detour32.h"

#include <cstddef>
#include <cstdint>
#include <cstring>
#include <span>

namespace novafix::game::ff13_hw_shadow_pcf {
namespace {

// 4x4 rotated Minkowski kernel: ApplyParam supplies Q[0..3], PS expands +/-d0 and +/-d1.
struct Float4 {
    float x;
    float y;
    float z;
    float w;
};
static_assert(sizeof(Float4) == 16u);

constexpr Float2 kUnitQ[4] = {
    { +0.6638196f, +0.1778699f },
    { -0.1778699f, +0.6638196f },
    { -0.6638196f, -0.1778699f },
    { +0.1778699f, -0.6638196f },
};

constexpr Float4 kVanilla4Tap[4] = {
    { -0.5f, -1.5f, 0.0f, 0.0f },
    { -1.5f, +0.5f, 0.0f, 0.0f },
    { +0.5f, +1.5f, 0.0f, 0.0f },
    { +1.5f, -0.5f, 0.0f, 0.0f },
};

constexpr uint32_t kApplyParamRva = 0xB4A3C0u;
constexpr uint32_t kApplyParamGuardOff = 0x4CCu;
constexpr uint32_t kApplyParamTableOff = 0x5FFu;
constexpr BYTE kApplyParamPrefix[12] = {
    0x55, 0x8B, 0xEC, 0x83, 0xE4, 0xF0, 0x81, 0xEC, 0x30, 0x03, 0x00, 0x00,
};

using ApplyParamFn = void(__cdecl*)(
    uint32_t enableShadow, uint32_t mode, void* handles, void* shadowColor,
    void* param, const uint16_t* widths, float arg6, float arg7);

patch::Detour32 g_applyParamDetour;
ApplyParamFn g_origApplyParam = nullptr;
uint32_t* g_tableInitGuard = nullptr;
Float4* g_k4TapTable = nullptr;
volatile LONG g_applyParamHookAttempted = 0;
UINT g_appliedTableWidth = 0u;
bool g_tableModified = false;

void __cdecl ApplyParamHook(
    uint32_t enableShadow, uint32_t mode, void* handles, void* shadowColor,
    void* param, const uint16_t* widths, float arg6, float arg7) {
    if (g_k4TapTable && g_tableInitGuard) {
        if (IsActiveFast()) {
            const UINT w = (widths && widths[0] >= 512u && widths[0] <= 8192u)
                ? static_cast<UINT>(widths[0])
                : ActiveShadowWidth();
            if (!g_tableModified || g_appliedTableWidth != w) {
                // ApplyParam scales by blurScale / width (default blurScale = 0.5).
                const float scale = KernelRadiusTexels(w) * 2.0f;
                for (UINT k = 0u; k < 4u; ++k) {
                    g_k4TapTable[k].x = kUnitQ[k].x * scale;
                    g_k4TapTable[k].y = kUnitQ[k].y * scale;
                    g_k4TapTable[k].z = 0.0f;
                    g_k4TapTable[k].w = 0.0f;
                }
                *g_tableInitGuard |= 4u;
                g_appliedTableWidth = w;
                g_tableModified = true;
            }
        } else if (g_tableModified) {
            std::memcpy(g_k4TapTable, kVanilla4Tap, sizeof(kVanilla4Tap));
            g_appliedTableWidth = 0u;
            g_tableModified = false;
        }
    }
    if (g_origApplyParam) {
        g_origApplyParam(enableShadow, mode, handles, shadowColor, param, widths,
                         arg6, arg7);
    }
}

} // namespace

float KernelRadiusTexels(UINT width) noexcept {
    if (width <= 512u)  return 1.35f;
    if (width <= 1024u) return 1.85f;
    if (width <= 2048u) return 2.65f;
    if (width <= 4096u) return 3.20f;
    return 3.50f;
}

void InstallApplyParamHookOnce() noexcept {
    if (InterlockedCompareExchange(&g_applyParamHookAttempted, 1, 0) != 0) {
        return;
    }
    const auto image = ImageView::FromModule(GetModuleHandleW(nullptr));
    if (!image) return;

    const auto fnSpan = image->At(kApplyParamRva, kApplyParamTableOff + 11u);
    if (!fnSpan) {
        LogWarning("FF13 hardware shadow PCF: ApplyParam RVA out of range; keeping 4-tap offsets");
        return;
    }
    const BYTE* const fnBytes =
        reinterpret_cast<const BYTE*>(fnSpan->data());
    if (std::memcmp(fnBytes, kApplyParamPrefix, sizeof(kApplyParamPrefix)) != 0) {
        LogWarning("FF13 hardware shadow PCF: ApplyParam prologue mismatch; keeping 4-tap offsets");
        return;
    }
    const BYTE* const guardInsn = fnBytes + kApplyParamGuardOff;
    const BYTE* const tableInsn = fnBytes + kApplyParamTableOff;
    constexpr BYTE kTableLoadOp[7] = {0xC7, 0x84, 0x24, 0xC8, 0x02, 0x00, 0x00};
    if (guardInsn[0] != 0x8Bu || guardInsn[1] != 0x15u ||
        std::memcmp(tableInsn, kTableLoadOp, sizeof(kTableLoadOp)) != 0) {
        LogWarning("FF13 hardware shadow PCF: ApplyParam table layout mismatch; keeping 4-tap offsets");
        return;
    }

    uint32_t guardAddr = 0u;
    uint32_t tableAddr = 0u;
    std::memcpy(&guardAddr, guardInsn + 2u, sizeof(guardAddr));
    std::memcpy(&tableAddr, tableInsn + 7u, sizeof(tableAddr));
    uint32_t* const guardPtr = reinterpret_cast<uint32_t*>(
        static_cast<uintptr_t>(guardAddr));
    Float4* const tablePtr = reinterpret_cast<Float4*>(
        static_cast<uintptr_t>(tableAddr));
    if (!image->Contains(guardPtr, sizeof(uint32_t)) ||
        !image->Contains(tablePtr, sizeof(kVanilla4Tap))) {
        LogWarning("FF13 hardware shadow PCF: ApplyParam table addresses out of image");
        return;
    }

    g_tableInitGuard = guardPtr;
    g_k4TapTable = tablePtr;
    const bool ok = g_applyParamDetour.Install(
        "ff13-hw-shadow-pcf:apply-param",
        const_cast<std::byte*>(fnSpan->data()),
        reinterpret_cast<void*>(&ApplyParamHook),
        std::as_bytes(std::span{kApplyParamPrefix}),
        reinterpret_cast<void**>(&g_origApplyParam));
    if (ok) {
        LogDebug("FF13 hardware shadow PCF: hooked ApplyParam (guard=%p table=%p)",
                 static_cast<void*>(g_tableInitGuard),
                 static_cast<void*>(g_k4TapTable));
    } else {
        g_tableInitGuard = nullptr;
        g_k4TapTable = nullptr;
        LogWarning("FF13 hardware shadow PCF: ApplyParam detour failed; keeping 4-tap offsets");
    }
}

} // namespace novafix::game::ff13_hw_shadow_pcf
