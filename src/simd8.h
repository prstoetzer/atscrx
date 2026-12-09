// SPDX-License-Identifier: GPL-3.0-or-later
// Minimal 8-lane float/int vectors on the GCC/Clang vector extension.
// Compiles to AVX on x86-64 and to pairs of NEON registers on Apple silicon.
#pragma once

#include <cstdint>
#if defined(__AVX__)
#include <immintrin.h>
#endif

namespace atscrx {
namespace simd {

typedef float v8f __attribute__((vector_size(32)));
typedef int32_t v8i __attribute__((vector_size(32)));
typedef float v8fu __attribute__((vector_size(32), aligned(4)));

inline v8f ld(const float* p) { return *(const v8fu*)p; }
inline void st(float* p, v8f v) { *(v8fu*)p = v; }
inline v8i as_i(v8f v) { return (v8i)v; }
inline v8f as_f(v8i v) { return (v8f)v; }
inline v8f sel(v8i m, v8f a, v8f b) { return as_f((as_i(a) & m) | (as_i(b) & ~m)); }
inline v8f vmin(v8f a, v8f b) { return sel(a < b, a, b); }
inline v8f vabs(v8f a) { return as_f(as_i(a) & (v8i{0, 0, 0, 0, 0, 0, 0, 0} + 0x7fffffff)); }
inline v8f splat(float x) { return v8f{x, x, x, x, x, x, x, x}; }
inline v8i zero_i() { return v8i{0, 0, 0, 0, 0, 0, 0, 0}; }
inline int movemask8(v8i x) {
#if defined(__AVX__)
    return _mm256_movemask_ps((__m256)x);
#else
    typedef uint32_t v8u __attribute__((vector_size(32)));
    const v8u b = ((v8u)x) >> 31;
    const v8u w = {1, 2, 4, 8, 16, 32, 64, 128};
    const v8u t = b * w;
    return (int)(t[0] + t[1] + t[2] + t[3] + t[4] + t[5] + t[6] + t[7]);
#endif
}

}  // namespace simd
}  // namespace atscrx
