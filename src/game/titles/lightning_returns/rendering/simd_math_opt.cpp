#include "game/titles/lightning_returns/rendering/simd_math_opt.h"

#include "diagnostics/log.h"
#include "game/core/game_profile.h"
#include "game/core/image_view.h"
#include "game/shared/rendering/simd_math_helpers.h"
#include "patch/detour32.h"

#include <windows.h>
#include <emmintrin.h>

#include <cstddef>
#include <cstdint>
#include <cstring>
#include <span>

namespace novafix::game::lr_simd_math_opt {
namespace {

constexpr uintptr_t kMat4MulVec4Rva = 0x00008210u;
constexpr uintptr_t kMat4MulMat4Rva = 0x0000ACB0u;
constexpr uintptr_t kAabbExpandRva  = 0x000BB0B0u;

constexpr BYTE kAlignedPrologue16[16] = {
    0x53, 0x8B, 0xDC, 0x83, 0xEC, 0x08, 0x83, 0xE4,
    0xF0, 0x83, 0xC4, 0x04, 0x55, 0x8B, 0x6B, 0x04,
};
constexpr BYTE kMat4MulMat4Prefix16[16] = {
    0x55, 0x8B, 0xEC, 0x83, 0xEC, 0x44, 0x53, 0x56,
    0x57, 0x8B, 0x7D, 0x0C, 0x8B, 0xF1, 0x8D, 0x47,
};

INIT_ONCE g_initOnce = INIT_ONCE_STATIC_INIT;
patch::Detour32 g_mat4MulVec4Detour;
patch::Detour32 g_mat4MulMat4Detour;
patch::Detour32 g_aabbExpandDetour;

float* __fastcall AabbExpandHook(const float* aabb, void*,
                                 float* out, const float* point) {
    const __m128 p = _mm_loadu_ps(point);
    const __m128 newMin = _mm_min_ps(_mm_loadu_ps(aabb + 0), p);
    const __m128 newMax = _mm_max_ps(_mm_loadu_ps(aabb + 4), p);
    _mm_storeu_ps(out + 0, newMin);
    _mm_storeu_ps(out + 4, newMax);
    return out;
}

template <size_t N>
bool InstallPrefixHook(const ImageView& image, patch::Detour32& detour,
                       const char* name, uintptr_t rva, void* hook,
                       const BYTE (&prefix)[N]) {
    const auto slice = image.At(static_cast<uint32_t>(rva), N);
    if (!slice) return false;
    BYTE* const target =
        const_cast<BYTE*>(reinterpret_cast<const BYTE*>(slice->data()));
    return memcmp(target, prefix, N) == 0 &&
           detour.Install(name, target, hook, std::as_bytes(std::span{prefix}));
}

BOOL CALLBACK Initialize(PINIT_ONCE, PVOID, PVOID*) {
    if (CurrentProfile().title != Title::LightningReturns ||
        !Supports(Capability::PerformanceOptimization)) {
        return TRUE;
    }

    const auto image = ImageView::FromModule(GetModuleHandleW(nullptr));
    if (!image) return TRUE;

    unsigned installed = 0u;
    if (InstallPrefixHook(*image, g_mat4MulVec4Detour, "lr-simd:mat4-mul-vec4",
                          kMat4MulVec4Rva,
                          reinterpret_cast<void*>(&simd_math::Mat4MulVec4Hook),
                          kAlignedPrologue16)) {
        ++installed;
    }
    if (InstallPrefixHook(*image, g_mat4MulMat4Detour, "lr-simd:mat4-mul-mat4",
                          kMat4MulMat4Rva,
                          reinterpret_cast<void*>(&simd_math::Mat4MulMat4Hook),
                          kMat4MulMat4Prefix16)) {
        ++installed;
    }
    if (InstallPrefixHook(*image, g_aabbExpandDetour, "lr-simd:aabb-expand",
                          kAabbExpandRva, reinterpret_cast<void*>(&AabbExpandHook),
                          kAlignedPrologue16)) {
        ++installed;
    }

    Log("LR SSE2 hot-path optimization installed: %u/3 hooks", installed);
    return TRUE;
}

} // namespace

bool Initialize() {
    InitOnceExecuteOnce(&g_initOnce, &Initialize, nullptr, nullptr);
    return g_mat4MulVec4Detour.IsInstalled() ||
           g_mat4MulMat4Detour.IsInstalled() ||
           g_aabbExpandDetour.IsInstalled();
}

} // namespace novafix::game::lr_simd_math_opt
