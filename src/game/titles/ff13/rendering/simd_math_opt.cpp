#include "game/titles/ff13/rendering/simd_math_opt.h"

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

namespace novafix::game::ff13_simd_math_opt {
namespace {

constexpr uintptr_t kMat4MulVec4UnalignedRva = 0x000559B0u;
constexpr uintptr_t kMat4MulVec4Rva          = 0x00055F00u;
constexpr uintptr_t kMat4MulMat4Rva          = 0x00057750u;
constexpr uintptr_t kVec4DotRva              = 0x00310860u;
constexpr uintptr_t kMat3MulVec3Rva          = 0x00311F40u;
constexpr uintptr_t kTestAabbOccludedRva     = 0x00B14110u;
constexpr uintptr_t kSecurityCookieRva       = 0x022E5A84u;

constexpr BYTE kMat4MulVec4UnalignedPrefix[13] = {
    0x55, 0x8B, 0xEC, 0x83, 0xE4, 0xF0, 0x81, 0xEC, 0x10, 0x02, 0x00, 0x00, 0xA1,
};
constexpr BYTE kMat4MulVec4Prefix[13] = {
    0x55, 0x8B, 0xEC, 0x83, 0xE4, 0xF0, 0x81, 0xEC, 0x90, 0x01, 0x00, 0x00, 0xA1,
};
constexpr BYTE kMat4MulMat4Prefix[13] = {
    0x55, 0x8B, 0xEC, 0x83, 0xE4, 0xF0, 0x81, 0xEC, 0x90, 0x00, 0x00, 0x00, 0xA1,
};
constexpr BYTE kMat3MulVec3Prefix[13] = {
    0x55, 0x8B, 0xEC, 0x83, 0xE4, 0xF0, 0x81, 0xEC, 0x30, 0x01, 0x00, 0x00, 0xA1,
};
constexpr BYTE kVec4DotPrefix[13] = {
    0x55, 0x8B, 0xEC, 0x83, 0xE4, 0xF0, 0x81, 0xEC, 0xF0, 0x00, 0x00, 0x00, 0xA1,
};
constexpr BYTE kTestAabbOccludedPrefix[13] = {
    0x55, 0x8B, 0xEC, 0x83, 0xE4, 0xF0, 0x81, 0xEC, 0x50, 0x06, 0x00, 0x00, 0xA1,
};

INIT_ONCE g_initOnce = INIT_ONCE_STATIC_INIT;
patch::Detour32 g_mat4MulVec4UnalignedDetour;
patch::Detour32 g_mat4MulVec4Detour;
patch::Detour32 g_mat4MulMat4Detour;
patch::Detour32 g_mat3MulVec3Detour;
patch::Detour32 g_vec4DotDetour;
patch::Detour32 g_testAabbOccludedDetour;

__forceinline __m128 AbsVec(__m128 v) noexcept {
    const __m128 zero = _mm_setzero_ps();
    return _mm_max_ps(_mm_sub_ps(zero, v), v);
}

__forceinline __m128 DotVec4(__m128 a, __m128 b) noexcept {
    const __m128 p = _mm_mul_ps(a, b);
    const __m128 py = _mm_shuffle_ps(p, p, _MM_SHUFFLE(1, 1, 1, 1));
    const __m128 pz = _mm_shuffle_ps(p, p, _MM_SHUFFLE(2, 2, 2, 2));
    const __m128 pw = _mm_shuffle_ps(p, p, _MM_SHUFFLE(3, 3, 3, 3));
    return _mm_add_ps(_mm_add_ps(_mm_add_ps(p, py), pz), pw);
}

__forceinline __m128 MulMat3Vec3(const float* mat, __m128 v) noexcept {
    const __m128 r0 = _mm_mul_ps(
        _mm_loadu_ps(mat + 0), _mm_shuffle_ps(v, v, _MM_SHUFFLE(0, 0, 0, 0)));
    const __m128 r1 = _mm_mul_ps(
        _mm_loadu_ps(mat + 4), _mm_shuffle_ps(v, v, _MM_SHUFFLE(1, 1, 1, 1)));
    const __m128 r2 = _mm_mul_ps(
        _mm_loadu_ps(mat + 8), _mm_shuffle_ps(v, v, _MM_SHUFFLE(2, 2, 2, 2)));
    return _mm_add_ps(_mm_add_ps(r0, r1), r2);
}

__forceinline __m128 EvalPlaneGroup(const float* mat, __m128 pos,
                                    __m128 halfExt) noexcept {
    const __m128 c0 = _mm_loadu_ps(mat + 0);
    const __m128 c1 = _mm_loadu_ps(mat + 4);
    const __m128 c2 = _mm_loadu_ps(mat + 8);

    const __m128 px = _mm_shuffle_ps(pos, pos, _MM_SHUFFLE(0, 0, 0, 0));
    const __m128 py = _mm_shuffle_ps(pos, pos, _MM_SHUFFLE(1, 1, 1, 1));
    const __m128 pz = _mm_shuffle_ps(pos, pos, _MM_SHUFFLE(2, 2, 2, 2));
    const __m128 dist = _mm_add_ps(
        _mm_add_ps(_mm_mul_ps(c0, px), _mm_mul_ps(c1, py)),
        _mm_mul_ps(c2, pz));

    const __m128 ex = _mm_shuffle_ps(halfExt, halfExt, _MM_SHUFFLE(0, 0, 0, 0));
    const __m128 ey = _mm_shuffle_ps(halfExt, halfExt, _MM_SHUFFLE(1, 1, 1, 1));
    const __m128 ez = _mm_shuffle_ps(halfExt, halfExt, _MM_SHUFFLE(2, 2, 2, 2));
    const __m128 radius = _mm_add_ps(
        _mm_add_ps(_mm_mul_ps(AbsVec(c0), ex), _mm_mul_ps(AbsVec(c1), ey)),
        _mm_mul_ps(AbsVec(c2), ez));

    return _mm_add_ps(dist, radius);
}

float* __fastcall Mat3MulVec3Hook(const float* mat, void*,
                                  float* out, const float* vec) {
    _mm_storeu_ps(out, MulMat3Vec3(mat, _mm_loadu_ps(vec)));
    return out;
}

float* __fastcall Vec4DotHook(const float* a, void*,
                              float* out, const float* b) {
    _mm_storeu_ps(out, DotVec4(_mm_loadu_ps(a), _mm_loadu_ps(b)));
    return out;
}

struct Occluder {
    float mat0[12];            // +0x00 (frustum plane matrix 0 / box group 0)
    float mat1[12];            // +0x30 (frustum extent matrix / box group 1)
    union {
        struct {
            float normal[4];   // +0x60 (type == 0: plane normal)
            float origin[4];   // +0x70 (type == 0: plane origin)
        } plane;
        float mat2[12];        // +0x60 (type == 1: box group 2)
    };
    int32_t type;              // +0x90 (0 = frustum+plane, 1 = 3-group box)
    float boxOffset[3];        // +0x94 (type == 1: offset applied before group 2)
};
static_assert(sizeof(Occluder) == 0xA0u);
static_assert(offsetof(Occluder, mat0) == 0x00u);
static_assert(offsetof(Occluder, mat1) == 0x30u);
static_assert(offsetof(Occluder, plane.normal) == 0x60u);
static_assert(offsetof(Occluder, plane.origin) == 0x70u);
static_assert(offsetof(Occluder, mat2) == 0x60u);
static_assert(offsetof(Occluder, type) == 0x90u);
static_assert(offsetof(Occluder, boxOffset) == 0x94u);

char __cdecl TestAabbOccludedHook(const float* aabb, const Occluder* occluders,
                                  uint32_t occluderCount, const float* eyePos) {
    const __m128 aabbMin = _mm_loadu_ps(aabb + 0);
    const __m128 aabbMax = _mm_loadu_ps(aabb + 4);
    const __m128 center = _mm_mul_ps(_mm_add_ps(aabbMin, aabbMax), _mm_set1_ps(0.5f));
    const __m128 halfExt = _mm_sub_ps(aabbMax, center);
    const __m128 relCenter = _mm_sub_ps(center, _mm_loadu_ps(eyePos));

    for (uint32_t i = 0u; i < occluderCount; ++i) {
        const Occluder& occ = occluders[i];
        if (occ.type == 0) {
            const __m128 vPos = MulMat3Vec3(occ.mat0, relCenter);
            const __m128 vExt = MulMat3Vec3(occ.mat1, halfExt);
            if (_mm_movemask_ps(_mm_add_ps(vPos, vExt)) == 0xF) {
                const __m128 planeNormal = _mm_loadu_ps(occ.plane.normal);
                const __m128 planeOrigin = _mm_loadu_ps(occ.plane.origin);
                const __m128 dExt = DotVec4(AbsVec(planeNormal), halfExt);
                const __m128 dPos = DotVec4(planeNormal, _mm_sub_ps(relCenter, planeOrigin));
                if (_mm_cvtss_f32(_mm_add_ss(dPos, dExt)) < 0.0f) {
                    return 1;
                }
            }
        } else if (occ.type == 1) {
            const __m128 r0 = EvalPlaneGroup(occ.mat0, relCenter, halfExt);
            const __m128 r1 = EvalPlaneGroup(occ.mat1, relCenter, halfExt);
            const __m128 boxOffset = _mm_setr_ps(
                occ.boxOffset[0], occ.boxOffset[1], occ.boxOffset[2], 0.0f);
            const __m128 r2 = EvalPlaneGroup(
                occ.mat2, _mm_sub_ps(relCenter, boxOffset), halfExt);
            const __m128 combined = _mm_max_ps(_mm_max_ps(r0, r1), r2);
            if ((_mm_movemask_ps(combined) & 7) == 7) {
                return 1;
            }
        }
    }
    return 0;
}

bool InstallCookieGuardedHook(const ImageView& image, patch::Detour32& detour,
                              const char* name, uintptr_t rva, void* hook,
                              const BYTE (&prefix)[13], uint32_t expectedCookie) {
    const auto slice = image.At(static_cast<uint32_t>(rva),
                                sizeof(prefix) + sizeof(expectedCookie));
    if (!slice) return false;
    BYTE* const target =
        const_cast<BYTE*>(reinterpret_cast<const BYTE*>(slice->data()));
    uint32_t encodedCookie = 0u;
    memcpy(&encodedCookie, target + sizeof(prefix), sizeof(encodedCookie));
    if (memcmp(target, prefix, sizeof(prefix)) != 0 ||
        encodedCookie != expectedCookie) {
        return false;
    }

    BYTE verifiedPrefix[sizeof(prefix) + sizeof(encodedCookie)];
    memcpy(verifiedPrefix, target, sizeof(verifiedPrefix));
    return detour.Install(
        name, target, hook,
        std::span<const std::byte>(
            reinterpret_cast<const std::byte*>(verifiedPrefix),
            sizeof(verifiedPrefix)));
}

BOOL CALLBACK Initialize(PINIT_ONCE, PVOID, PVOID*) {
    if (CurrentProfile().title != Title::FinalFantasyXIII ||
        !Supports(Capability::PerformanceOptimization)) {
        return TRUE;
    }

    const auto image = ImageView::FromModule(GetModuleHandleW(nullptr));
    if (!image) return TRUE;
    const uintptr_t base = reinterpret_cast<uintptr_t>(image->Bytes().data());

    const uint32_t expectedCookie = static_cast<uint32_t>(base + kSecurityCookieRva);

    unsigned installed = 0u;
    if (InstallCookieGuardedHook(
            *image, g_mat4MulVec4UnalignedDetour, "ff13-simd:mat4-mul-vec4-unaligned",
            kMat4MulVec4UnalignedRva,
            reinterpret_cast<void*>(&simd_math::Mat4MulVec4Hook),
            kMat4MulVec4UnalignedPrefix, expectedCookie)) {
        ++installed;
    }
    if (InstallCookieGuardedHook(
            *image, g_mat4MulVec4Detour, "ff13-simd:mat4-mul-vec4",
            kMat4MulVec4Rva,
            reinterpret_cast<void*>(&simd_math::Mat4MulVec4Hook),
            kMat4MulVec4Prefix, expectedCookie)) {
        ++installed;
    }
    if (InstallCookieGuardedHook(
            *image, g_mat4MulMat4Detour, "ff13-simd:mat4-mul-mat4",
            kMat4MulMat4Rva,
            reinterpret_cast<void*>(&simd_math::Mat4MulMat4Hook),
            kMat4MulMat4Prefix, expectedCookie)) {
        ++installed;
    }
    if (InstallCookieGuardedHook(
            *image, g_mat3MulVec3Detour, "ff13-simd:mat3-mul-vec3",
            kMat3MulVec3Rva,
            reinterpret_cast<void*>(&Mat3MulVec3Hook),
            kMat3MulVec3Prefix, expectedCookie)) {
        ++installed;
    }
    if (InstallCookieGuardedHook(
            *image, g_vec4DotDetour, "ff13-simd:vec4-dot",
            kVec4DotRva,
            reinterpret_cast<void*>(&Vec4DotHook),
            kVec4DotPrefix, expectedCookie)) {
        ++installed;
    }
    if (InstallCookieGuardedHook(
            *image, g_testAabbOccludedDetour, "ff13-simd:occlusion-aabb",
            kTestAabbOccludedRva,
            reinterpret_cast<void*>(&TestAabbOccludedHook),
            kTestAabbOccludedPrefix, expectedCookie)) {
        ++installed;
    }

    Log("XIII SSE2/CPU hot-path optimization installed: %u/6 hooks", installed);
    return TRUE;
}

} // namespace

bool Initialize() {
    InitOnceExecuteOnce(&g_initOnce, &Initialize, nullptr, nullptr);
    return g_mat4MulVec4Detour.IsInstalled() ||
           g_mat4MulMat4Detour.IsInstalled() ||
           g_mat3MulVec3Detour.IsInstalled() ||
           g_vec4DotDetour.IsInstalled() ||
           g_testAabbOccludedDetour.IsInstalled();
}

} // namespace novafix::game::ff13_simd_math_opt
