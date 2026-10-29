#pragma once

#include <emmintrin.h>

namespace novafix::game::simd_math {

inline float* __fastcall Mat4MulVec4Hook(const float* mat, void*,
                                         float* out, const float* vec) {
    const __m128 v = _mm_loadu_ps(vec);
    const __m128 r0 = _mm_mul_ps(
        _mm_loadu_ps(mat + 0), _mm_shuffle_ps(v, v, _MM_SHUFFLE(0, 0, 0, 0)));
    const __m128 r1 = _mm_mul_ps(
        _mm_loadu_ps(mat + 4), _mm_shuffle_ps(v, v, _MM_SHUFFLE(1, 1, 1, 1)));
    const __m128 r2 = _mm_mul_ps(
        _mm_loadu_ps(mat + 8), _mm_shuffle_ps(v, v, _MM_SHUFFLE(2, 2, 2, 2)));
    const __m128 r3 = _mm_mul_ps(
        _mm_loadu_ps(mat + 12), _mm_shuffle_ps(v, v, _MM_SHUFFLE(3, 3, 3, 3)));
    _mm_storeu_ps(out, _mm_add_ps(_mm_add_ps(_mm_add_ps(r0, r1), r2), r3));
    return out;
}

inline float* __fastcall Mat4MulMat4Hook(const float* lhs, void*,
                                         float* out, const float* rhs) {
    const __m128 m0 = _mm_loadu_ps(lhs + 0);
    const __m128 m1 = _mm_loadu_ps(lhs + 4);
    const __m128 m2 = _mm_loadu_ps(lhs + 8);
    const __m128 m3 = _mm_loadu_ps(lhs + 12);

    auto mulCol = [m0, m1, m2, m3](__m128 v) noexcept -> __m128 {
        const __m128 r0 = _mm_mul_ps(m0, _mm_shuffle_ps(v, v, _MM_SHUFFLE(0, 0, 0, 0)));
        const __m128 r1 = _mm_mul_ps(m1, _mm_shuffle_ps(v, v, _MM_SHUFFLE(1, 1, 1, 1)));
        const __m128 r2 = _mm_mul_ps(m2, _mm_shuffle_ps(v, v, _MM_SHUFFLE(2, 2, 2, 2)));
        const __m128 r3 = _mm_mul_ps(m3, _mm_shuffle_ps(v, v, _MM_SHUFFLE(3, 3, 3, 3)));
        return _mm_add_ps(_mm_add_ps(_mm_add_ps(r0, r1), r2), r3);
    };

    const __m128 c0 = mulCol(_mm_loadu_ps(rhs + 0));
    const __m128 c1 = mulCol(_mm_loadu_ps(rhs + 4));
    const __m128 c2 = mulCol(_mm_loadu_ps(rhs + 8));
    const __m128 c3 = mulCol(_mm_loadu_ps(rhs + 12));

    _mm_storeu_ps(out + 0, c0);
    _mm_storeu_ps(out + 4, c1);
    _mm_storeu_ps(out + 8, c2);
    _mm_storeu_ps(out + 12, c3);
    return out;
}

} // namespace novafix::game::simd_math
