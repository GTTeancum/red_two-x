// The Pentium III's vector units on the game's numbers, which lie in memory the other way round
#pragma once
#include <xmmintrin.h>

#include "ctx.h"

namespace rt::simd {

// The Pentium III fetches nothing ahead by itself: a loop over much memory says what comes. (near: into the
// first cache only, for what is read once)
[[gnu::always_inline]] inline void ahead(const void* p) { _mm_prefetch(static_cast<const char*>(p), _MM_HINT_T0); }
[[gnu::always_inline]] inline void near(const void* p) { _mm_prefetch(static_cast<const char*>(p), _MM_HINT_NTA); }
// words into memory that only the chip reads
inline void copyOut(u32* to, const u32* from, u32 words) {
    for (; words >= 8; words -= 8, to += 8, from += 8) {
        near(from + 32);
        const __m128 a = _mm_loadu_ps(reinterpret_cast<const float*>(from)), b = _mm_loadu_ps(reinterpret_cast<const float*>(from + 4));
        _mm_storeu_ps(reinterpret_cast<float*>(to), a), _mm_storeu_ps(reinterpret_cast<float*>(to + 4), b);
    }
    for (; words; words--) *to++ = *from++;
}

// 16 bytes, each word turned round. By MMX: four words written one by one would hold up the vector load
// after them. Whoever calls it calls done() before the x87 is next in use, which shares the registers.
[[gnu::always_inline]] inline void turn16(void* to, const void* from) {
    __asm__ volatile(
        "movq (%1), %%mm0\n\tmovq 8(%1), %%mm2\n\t"
        "pshufw $0xB1, %%mm0, %%mm0\n\tpshufw $0xB1, %%mm2, %%mm2\n\t"
        "movq %%mm0, %%mm1\n\tmovq %%mm2, %%mm3\n\t"
        "psllw $8, %%mm0\n\tpsrlw $8, %%mm1\n\tpsllw $8, %%mm2\n\tpsrlw $8, %%mm3\n\t"
        "por %%mm1, %%mm0\n\tpor %%mm3, %%mm2\n\t"
        "movq %%mm0, (%0)\n\tmovq %%mm2, 8(%0)"
        : : "r"(to), "r"(from) : "memory", "mm0", "mm1", "mm2", "mm3");
}
[[gnu::always_inline]] inline void done() {
    __asm__ volatile("emms" : : : "st", "st(1)", "st(2)", "st(3)", "st(4)", "st(5)", "st(6)", "st(7)");
}

struct alignas(16) Mtx {  // three rows of four
    float m[3][4];
};
[[gnu::noinline]] inline void load(Mtx& to, const void* from) {
    const u8* const f = static_cast<const u8*>(from);
    for (int i = 0; i < 3; i++) turn16(to.m[i], f + 16 * i);
}
// The last row, (0, 0, 0, 1), is understood
[[gnu::noinline]] inline void multiply(Mtx& out, const Mtx& a, const Mtx& b) {
    alignas(16) static const u32 kLast[4] = {0, 0, 0, ~0u};
    const __m128 last = _mm_load_ps(reinterpret_cast<const float*>(kLast));
    const __m128 b0 = _mm_load_ps(b.m[0]), b1 = _mm_load_ps(b.m[1]), b2 = _mm_load_ps(b.m[2]);
    for (int i = 0; i < 3; i++) {
        const __m128 r = _mm_load_ps(a.m[i]);
        const __m128 x = _mm_mul_ps(_mm_shuffle_ps(r, r, 0x00), b0), y = _mm_mul_ps(_mm_shuffle_ps(r, r, 0x55), b1),
                     z = _mm_mul_ps(_mm_shuffle_ps(r, r, 0xAA), b2);
        _mm_store_ps(out.m[i], _mm_add_ps(_mm_add_ps(_mm_add_ps(x, y), z), _mm_and_ps(r, last)));
    }
}
inline float rootEstimate(float x) { return _mm_cvtss_f32(_mm_rsqrt_ss(_mm_set_ss(x))); }  // 1 / its root, 12 bits
inline float root(float x) { return _mm_cvtss_f32(_mm_sqrt_ss(_mm_set_ss(x))); }

}  // namespace rt::simd
