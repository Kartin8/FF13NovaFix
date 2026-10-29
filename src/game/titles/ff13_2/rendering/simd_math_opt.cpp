#include "game/titles/ff13_2/rendering/simd_math_opt.h"

#include "diagnostics/log.h"
#include "game/core/game_profile.h"
#include "game/core/image_view.h"
#include "game/shared/rendering/simd_math_helpers.h"
#include "patch/detour32.h"

#include <windows.h>
#include <emmintrin.h>
#include <intrin.h>

#include <cstddef>
#include <cstdint>
#include <cstring>
#include <span>

namespace novafix::game::xiii2_simd_math_opt {
namespace {

constexpr uintptr_t kPackColorRva       = 0x0066CD20u;
constexpr uintptr_t kColorCtorRva       = 0x00087A50u;
constexpr uintptr_t kPackUiVertexRva    = 0x00682780u;
constexpr uintptr_t kMat4MulVec4Rva     = 0x0012D240u;
constexpr uintptr_t kMat4MulMat4Rva     = 0x00037FE0u;
constexpr uintptr_t kMat4CopyRva        = 0x008B8B70u;
constexpr uintptr_t kMat4TransposeRva   = 0x0066B650u;
constexpr uintptr_t kQuatToMat4Rva      = 0x000B6DB0u;
constexpr uintptr_t kQuatMulRva         = 0x00125F90u;
constexpr uintptr_t kAutoSeDebugSendRva = 0x00688A70u;
constexpr uintptr_t kDepthBucketSortRva = 0x0085E980u;
constexpr uintptr_t kEmitSortedItemRva  = 0x0085E810u;

constexpr BYTE kPackColorPrefix[12] = {
    0x55, 0x8B, 0xEC, 0x83, 0xE4, 0xF0, 0x83, 0xEC, 0x30, 0x8B, 0x45, 0x08,
};
constexpr BYTE kColorCtorPrefix[12] = {
    0x55, 0x8B, 0xEC, 0x83, 0xE4, 0xF0, 0x83, 0xEC, 0x2C, 0xF3, 0x0F, 0x10,
};
constexpr BYTE kPackUiVertexPrefix[12] = {
    0x55, 0x8B, 0xEC, 0x83, 0xE4, 0xF0, 0x83, 0xEC, 0x44, 0x8B, 0x45, 0x14,
};
constexpr BYTE kMat4MulVec4Prefix[12] = {
    0x55, 0x8B, 0xEC, 0x83, 0xE4, 0xF0, 0x83, 0xEC, 0x10, 0x8B, 0x55, 0x0C,
};
constexpr BYTE kMat4MulMat4Prefix[16] = {
    0x83, 0xEC, 0x40, 0x56, 0x57, 0x8B, 0x7C, 0x24,
    0x50, 0x8B, 0xF1, 0x8D, 0x47, 0x30, 0x50, 0x8D,
};
constexpr BYTE kMat4CopyPrefix[16] = {
    0x83, 0xEC, 0x40, 0xF3, 0x0F, 0x10, 0x41, 0x30,
    0xF3, 0x0F, 0x11, 0x44, 0x24, 0x30, 0xF3, 0x0F,
};
constexpr BYTE kMat4TransposePrefix[16] = {
    0x55, 0x8B, 0xEC, 0x83, 0xE4, 0xF0, 0x83, 0xEC,
    0x50, 0xF3, 0x0F, 0x10, 0x59, 0x0C, 0xF3, 0x0F,
};
constexpr BYTE kQuatToMat4Prefix[16] = {
    0x55, 0x8B, 0xEC, 0x83, 0xE4, 0xF0, 0x83, 0xEC,
    0x60, 0x8B, 0x4D, 0x0C, 0xF3, 0x0F, 0x7E, 0x01,
};
constexpr BYTE kQuatMulPrefix[14] = {
    0x55, 0x8B, 0xEC, 0x83, 0xE4, 0xF0, 0x83, 0xEC,
    0x20, 0xF3, 0x0F, 0x10, 0x59, 0x0C,
};
constexpr BYTE kAutoSeDebugSendPrefix[13] = {
    0x53, 0x56, 0x57, 0x8B, 0xF1, 0x8B, 0x46, 0x04,
    0x6A, 0xFF, 0x50, 0xFF, 0x15,
};
constexpr BYTE kDepthBucketSortPrefix[16] = {
    0x8B, 0x44, 0x24, 0x08, 0x83, 0xEC, 0x08, 0x56,
    0x8B, 0xF1, 0xC7, 0x86, 0xA4, 0x00, 0x00, 0x00,
};

using AutoSeDebugSendFn = BOOL (__thiscall*)(
    BYTE* self, int a2, int a3, int a4, int a5, const void* src, size_t size);
using EmitSortedItemFn = uint32_t (__thiscall*)(BYTE* self, BYTE* item);

struct Float4Arg {
    float v[4];
};
static_assert(sizeof(Float4Arg) == 16u);

INIT_ONCE g_initOnce = INIT_ONCE_STATIC_INIT;
patch::Detour32 g_packColorDetour;
patch::Detour32 g_colorCtorDetour;
patch::Detour32 g_packUiVertexDetour;
patch::Detour32 g_mat4MulVec4Detour;
patch::Detour32 g_mat4MulMat4Detour;
patch::Detour32 g_mat4CopyDetour;
patch::Detour32 g_mat4TransposeDetour;
patch::Detour32 g_quatToMat4Detour;
patch::Detour32 g_quatMulDetour;
patch::Detour32 g_autoSeDebugSendDetour;
patch::Detour32 g_depthBucketSortDetour;
AutoSeDebugSendFn g_origAutoSeDebugSend = nullptr;
EmitSortedItemFn g_emitSortedItem = nullptr;

__forceinline uint32_t PackColorVec(__m128 v) noexcept {
    const __m128 one = _mm_set1_ps(1.0f);
    const __m128 zero = _mm_setzero_ps();
    const __m128 scale = _mm_set1_ps(255.0f);
    v = _mm_min_ps(v, one);
    v = _mm_max_ps(v, zero);
    v = _mm_mul_ps(v, scale);
    const __m128i i32 = _mm_cvttps_epi32(v);
    const __m128i i16 = _mm_packs_epi32(i32, i32);
    const __m128i u8 = _mm_packus_epi16(i16, i16);
    return static_cast<uint32_t>(_mm_cvtsi128_si32(u8));
}

uint32_t __cdecl PackColorHook(const float* rgba) {
    return PackColorVec(_mm_loadu_ps(rgba));
}

uint32_t* __fastcall ColorCtorHook(uint32_t* self, void*, Float4Arg rgba) {
    *self = PackColorVec(_mm_loadu_ps(rgba.v));
    return self;
}

float* __fastcall Mat4CopyHook(const float* src, void*, float* dst) {
    const __m128 r0 = _mm_loadu_ps(src + 0u);
    const __m128 r1 = _mm_loadu_ps(src + 4u);
    const __m128 r2 = _mm_loadu_ps(src + 8u);
    const __m128 r3 = _mm_loadu_ps(src + 12u);
    _mm_storeu_ps(dst + 0u, r0);
    _mm_storeu_ps(dst + 4u, r1);
    _mm_storeu_ps(dst + 8u, r2);
    _mm_storeu_ps(dst + 12u, r3);
    return dst;
}

float* __fastcall Mat4TransposeHook(const float* src, void*, float* dst) {
    __m128 r0 = _mm_loadu_ps(src + 0u);
    __m128 r1 = _mm_loadu_ps(src + 4u);
    __m128 r2 = _mm_loadu_ps(src + 8u);
    __m128 r3 = _mm_loadu_ps(src + 12u);
    _MM_TRANSPOSE4_PS(r0, r1, r2, r3);
    _mm_storeu_ps(dst + 0u, r0);
    _mm_storeu_ps(dst + 4u, r1);
    _mm_storeu_ps(dst + 8u, r2);
    _mm_storeu_ps(dst + 12u, r3);
    return dst;
}

float* __cdecl QuatToMat4Hook(float* outMat, const float* qPtr) {
    const __m128 q      = _mm_loadu_ps(qPtr);
    const __m128 q2     = _mm_add_ps(q, q);
    const __m128 qw     = _mm_shuffle_ps(q, q, 0xFF);
    const __m128 q_yzx  = _mm_shuffle_ps(q, q, 0xC9);
    const __m128 q_zxy  = _mm_shuffle_ps(q, q, 0xD2);
    const __m128 q2_yzx = _mm_shuffle_ps(q2, q2, 0xC9);
    const __m128 q2_zxy = _mm_shuffle_ps(q2, q2, 0xD2);

    const __m128 sqA  = _mm_mul_ps(q2_yzx, q_yzx);
    const __m128 sqB  = _mm_mul_ps(q2_zxy, q_zxy);
    const __m128 diag = _mm_sub_ps(_mm_sub_ps(_mm_set1_ps(1.0f), sqA), sqB);
    const __m128 add  = _mm_add_ps(_mm_mul_ps(q2_yzx, qw), _mm_mul_ps(q_zxy, q2));
    const __m128 sub  = _mm_sub_ps(_mm_mul_ps(q_yzx, q2), _mm_mul_ps(q2_zxy, qw));

    const __m128 t0 = _mm_move_ss(add, diag);
    const __m128 t2 = _mm_move_ss(diag, sub);
    const __m128 t3 = _mm_move_ss(sub, add);

    const __m128 maskXYZ = _mm_castsi128_ps(_mm_setr_epi32(-1, -1, -1, 0));
    const __m128 row0 = _mm_and_ps(_mm_shuffle_ps(t0, _mm_unpackhi_ps(t0, sub),  0x94), maskXYZ);
    const __m128 row1 = _mm_and_ps(_mm_shuffle_ps(t2, _mm_unpackhi_ps(t2, add),  0x94), maskXYZ);
    const __m128 row2 = _mm_and_ps(_mm_shuffle_ps(t3, _mm_unpackhi_ps(t3, diag), 0x94), maskXYZ);
    const __m128 row3 = _mm_setr_ps(0.0f, 0.0f, 0.0f, 1.0f);

    _mm_storeu_ps(outMat + 0u,  row0);
    _mm_storeu_ps(outMat + 4u,  row1);
    _mm_storeu_ps(outMat + 8u,  row2);
    _mm_storeu_ps(outMat + 12u, row3);
    return outMat;
}

float* __fastcall QuatMulHook(const float* a, void*, float* out, const float* b) {
    const __m128 qa = _mm_loadu_ps(a);
    const __m128 qb = _mm_loadu_ps(b);

    __m128 t4 = _mm_shuffle_ps(qa, qa, 0xC9);
    __m128 t3 = _mm_mul_ps(_mm_shuffle_ps(qa, qa, 0xFF), qb);
    __m128 t2 = _mm_mul_ps(_mm_shuffle_ps(qb, qb, 0xFF), qa);
    t2 = _mm_add_ps(t2, t3);

    t3 = _mm_mul_ps(_mm_shuffle_ps(qb, qb, 0xD2), t4);
    t4 = _mm_shuffle_ps(qa, qa, 0xD2);
    t2 = _mm_add_ps(t2, t3);

    t3 = _mm_mul_ps(_mm_shuffle_ps(qb, qb, 0xC9), t4);
    t2 = _mm_sub_ps(t2, t3);

    const __m128 p0   = _mm_mul_ps(qb, qa);
    const __m128 qaR  = _mm_shuffle_ps(qa, qa, 0x93);
    const __m128 qbR  = _mm_shuffle_ps(qb, qb, 0x93);
    const __m128 p1   = _mm_mul_ps(qbR, qaR);
    const __m128 sum  = _mm_add_ps(p1, p0);
    const __m128 sumS = _mm_shuffle_ps(sum, sum, 0x4E);
    const __m128 wvec = _mm_sub_ps(_mm_sub_ps(p0, p1), sumS);

    const __m128 hi  = _mm_unpackhi_ps(t2, wvec);
    const __m128 res = _mm_shuffle_ps(t2, hi, 0xC4);
    _mm_storeu_ps(out, res);
    return out;
}

uint32_t __cdecl PackUiVertexHook(uint32_t* out,
                                  const uint32_t* pos,
                                  const float* normal,
                                  const uint32_t* uv,
                                  const float* color) {
    const uint32_t p0 = pos[0];
    const uint32_t p1 = pos[1];
    const uint32_t p2 = pos[2];
    const uint32_t u0 = uv[0];
    const uint32_t u1 = uv[1];
    const uint32_t u3 = uv[3];

    const uint32_t c1 = PackColorVec(_mm_loadu_ps(color));

    const __m128 half = _mm_set1_ps(0.5f);
    const __m128 bias = _mm_setr_ps(0.5f, 0.5f, 0.5f, 0.0f);
    const __m128 nScaled = _mm_add_ps(
        _mm_mul_ps(_mm_loadu_ps(normal), half), bias);
    const uint32_t c2 = PackColorVec(nScaled);

    out[0] = p0;
    out[1] = p1;
    out[2] = p2;
    out[3] = c1;
    out[4] = u0;
    out[5] = u1;
    out[6] = c2;
    out[7] = u3;
    return c2;
}

// Retail leaves *(this + 8) null; skip the kernel mutex on that path.
BOOL __fastcall AutoSeDebugSendHook(BYTE* self, void*, int a2, int a3,
                                    int a4, int a5, const void* src,
                                    size_t size) {
    if (*reinterpret_cast<void* const*>(self + 8u) == nullptr) {
        return TRUE;
    }
    return g_origAutoSeDebugSend(self, a2, a3, a4, a5, src, size);
}

uint32_t __fastcall DepthBucketSortHook(BYTE* self, void*,
                                        const BYTE* itemVec, uint32_t passIdx) {
    *reinterpret_cast<uint32_t*>(self + 0xA4u) = 0u;
    const uintptr_t passesBegin = *reinterpret_cast<const uintptr_t*>(self + 0x18u);
    const uintptr_t passesEnd   = *reinterpret_cast<const uintptr_t*>(self + 0x1Cu);
    const uint32_t passCount =
        static_cast<uint32_t>(static_cast<int32_t>(passesEnd - passesBegin) >> 2);
    if (passIdx >= passCount) {
        return passIdx;
    }

    *reinterpret_cast<uint32_t*>(self + 0x28u) =
        reinterpret_cast<const uint32_t*>(passesBegin)[passIdx];

    BYTE** const begin = *reinterpret_cast<BYTE** const*>(itemVec + 4u);
    BYTE** const end   = *reinterpret_cast<BYTE** const*>(itemVec + 8u);
    const int32_t signedCount =
        static_cast<int32_t>(reinterpret_cast<uintptr_t>(end) -
                             reinterpret_cast<uintptr_t>(begin)) >> 2;
    uint32_t result = static_cast<uint32_t>(reinterpret_cast<uintptr_t>(begin));
    if (signedCount <= 0) {
        return result;
    }

    BYTE** const buckets = *reinterpret_cast<BYTE***>(self + 0x10u);
    const float maxZ  = *reinterpret_cast<const float*>(self + 0x30u);
    const float scale = *reinterpret_cast<const float*>(self + 0x80u);

    uint32_t nonEmptyMask[128];
    memset(nonEmptyMask, 0, sizeof(nonEmptyMask));

    const uint32_t count = static_cast<uint32_t>(signedCount);
    for (uint32_t i = 0u; i < count; ++i) {
        BYTE* const obj = begin[i];
        float z = *reinterpret_cast<const float*>(obj + 0x128u);
        if (!(0.0f <= z)) {
            z = 0.0f;
        } else if (z > maxZ) {
            z = maxZ;
        }
        const uint32_t bucketIdx =
            static_cast<uint32_t>(_mm_cvtt_ss2si(_mm_set_ss(z * scale))) & 0xFFFu;
        const uint32_t word = bucketIdx >> 5;
        const uint32_t bit  = 1u << (bucketIdx & 31u);
        BYTE* prev = nullptr;
        if ((nonEmptyMask[word] & bit) != 0u) {
            prev = buckets[bucketIdx];
        } else {
            nonEmptyMask[word] |= bit;
        }
        *reinterpret_cast<BYTE**>(obj + 0x124u) = prev;
        buckets[bucketIdx] = obj;
    }

    for (int32_t w = 127; w >= 0; --w) {
        uint32_t bits = nonEmptyMask[w];
        while (bits != 0u) {
            unsigned long bitIdx = 0u;
            _BitScanReverse(&bitIdx, bits);
            bits &= ~(1u << bitIdx);
            const uint32_t bucketIdx =
                (static_cast<uint32_t>(w) << 5) | static_cast<uint32_t>(bitIdx);
            for (BYTE* k = buckets[bucketIdx]; k != nullptr;
                 k = *reinterpret_cast<BYTE* const*>(k + 0x124u)) {
                BYTE* const pre  = *reinterpret_cast<BYTE* const*>(k + 0x11Cu);
                BYTE* const post = *reinterpret_cast<BYTE* const*>(k + 0x120u);
                if (pre) g_emitSortedItem(self, pre);
                result = g_emitSortedItem(self, k);
                if (post) result = g_emitSortedItem(self, post);
            }
        }
    }
    return result;
}

template <size_t N>
bool InstallPrefixHook(const ImageView& image, patch::Detour32& detour,
                       const char* name, uintptr_t rva, void* hook,
                       const BYTE (&prefix)[N], void** originalOut = nullptr) {
    const auto slice = image.At(static_cast<uint32_t>(rva), N);
    if (!slice) return false;
    BYTE* const target =
        const_cast<BYTE*>(reinterpret_cast<const BYTE*>(slice->data()));
    return memcmp(target, prefix, N) == 0 &&
           detour.Install(name, target, hook,
                          std::as_bytes(std::span{prefix}), originalOut);
}

BOOL CALLBACK Initialize(PINIT_ONCE, PVOID, PVOID*) {
    if (CurrentProfile().title != Title::FinalFantasyXIII2 ||
        !Supports(Capability::PerformanceOptimization)) {
        return TRUE;
    }

    const auto image = ImageView::FromModule(GetModuleHandleW(nullptr));
    if (!image) return TRUE;
    const uintptr_t base = reinterpret_cast<uintptr_t>(image->Bytes().data());

    unsigned installed = 0u;
    if (InstallPrefixHook(*image, g_packColorDetour, "ff13-2-simd:pack-color",
                          kPackColorRva, reinterpret_cast<void*>(&PackColorHook),
                          kPackColorPrefix)) {
        ++installed;
    }
    if (InstallPrefixHook(*image, g_colorCtorDetour, "ff13-2-simd:color-ctor",
                          kColorCtorRva, reinterpret_cast<void*>(&ColorCtorHook),
                          kColorCtorPrefix)) {
        ++installed;
    }
    if (InstallPrefixHook(*image, g_packUiVertexDetour, "ff13-2-simd:pack-ui-vertex",
                          kPackUiVertexRva, reinterpret_cast<void*>(&PackUiVertexHook),
                          kPackUiVertexPrefix)) {
        ++installed;
    }
    if (InstallPrefixHook(*image, g_mat4MulVec4Detour, "ff13-2-simd:mat4-mul-vec4",
                          kMat4MulVec4Rva,
                          reinterpret_cast<void*>(&simd_math::Mat4MulVec4Hook),
                          kMat4MulVec4Prefix)) {
        ++installed;
    }
    if (InstallPrefixHook(*image, g_mat4MulMat4Detour, "ff13-2-simd:mat4-mul-mat4",
                          kMat4MulMat4Rva,
                          reinterpret_cast<void*>(&simd_math::Mat4MulMat4Hook),
                          kMat4MulMat4Prefix)) {
        ++installed;
    }
    if (InstallPrefixHook(*image, g_mat4CopyDetour, "ff13-2-simd:mat4-copy",
                          kMat4CopyRva, reinterpret_cast<void*>(&Mat4CopyHook),
                          kMat4CopyPrefix)) {
        ++installed;
    }
    if (InstallPrefixHook(*image, g_mat4TransposeDetour, "ff13-2-simd:mat4-transpose",
                          kMat4TransposeRva,
                          reinterpret_cast<void*>(&Mat4TransposeHook),
                          kMat4TransposePrefix)) {
        ++installed;
    }
    if (InstallPrefixHook(*image, g_quatToMat4Detour, "ff13-2-simd:quat-to-mat4",
                          kQuatToMat4Rva,
                          reinterpret_cast<void*>(&QuatToMat4Hook),
                          kQuatToMat4Prefix)) {
        ++installed;
    }
    if (InstallPrefixHook(*image, g_quatMulDetour, "ff13-2-simd:quat-mul",
                          kQuatMulRva,
                          reinterpret_cast<void*>(&QuatMulHook),
                          kQuatMulPrefix)) {
        ++installed;
    }
    if (InstallPrefixHook(*image, g_autoSeDebugSendDetour,
                          "ff13-2-opt:auto-se-debug-send", kAutoSeDebugSendRva,
                          reinterpret_cast<void*>(&AutoSeDebugSendHook),
                          kAutoSeDebugSendPrefix,
                          reinterpret_cast<void**>(&g_origAutoSeDebugSend))) {
        ++installed;
    }
    {
        constexpr uintptr_t kEmitCallOff = 0x113u; // 0xC5EA93 - 0xC5E980
        const auto depthSlice =
            image->At(static_cast<uint32_t>(kDepthBucketSortRva), kEmitCallOff + 5u);
        if (depthSlice && image->At(static_cast<uint32_t>(kEmitSortedItemRva), 1u)) {
            BYTE* const depthBucketSortTarget =
                const_cast<BYTE*>(reinterpret_cast<const BYTE*>(depthSlice->data()));
            int32_t relCall = 0;
            memcpy(&relCall, depthBucketSortTarget + kEmitCallOff + 1u, sizeof(relCall));
            const uintptr_t resolvedCallee =
                reinterpret_cast<uintptr_t>(depthBucketSortTarget + kEmitCallOff + 5u) +
                static_cast<uintptr_t>(static_cast<intptr_t>(relCall));
            if (memcmp(depthBucketSortTarget, kDepthBucketSortPrefix,
                       sizeof(kDepthBucketSortPrefix)) == 0 &&
                depthBucketSortTarget[kEmitCallOff] == 0xE8u &&
                resolvedCallee == base + kEmitSortedItemRva) {
                g_emitSortedItem = reinterpret_cast<EmitSortedItemFn>(resolvedCallee);
                if (g_depthBucketSortDetour.Install(
                        "ff13-2-opt:depth-bucket-sort", depthBucketSortTarget,
                        reinterpret_cast<void*>(&DepthBucketSortHook),
                        std::as_bytes(std::span{kDepthBucketSortPrefix}))) {
                    ++installed;
                }
            }
        }
    }

    Log("XIII-2 SSE2/CPU hot-path optimization installed: %u/11 hooks", installed);
    return TRUE;
}

} // namespace

bool Initialize() {
    InitOnceExecuteOnce(&g_initOnce, &Initialize, nullptr, nullptr);
    return g_packColorDetour.IsInstalled() ||
           g_colorCtorDetour.IsInstalled() ||
           g_packUiVertexDetour.IsInstalled() ||
           g_mat4MulVec4Detour.IsInstalled() ||
           g_mat4MulMat4Detour.IsInstalled() ||
           g_mat4CopyDetour.IsInstalled() ||
           g_mat4TransposeDetour.IsInstalled() ||
           g_quatToMat4Detour.IsInstalled() ||
           g_quatMulDetour.IsInstalled() ||
           g_autoSeDebugSendDetour.IsInstalled() ||
           g_depthBucketSortDetour.IsInstalled();
}

} // namespace novafix::game::xiii2_simd_math_opt
