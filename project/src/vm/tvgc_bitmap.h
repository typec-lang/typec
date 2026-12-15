#ifndef TVGC_BITMAP_H
#define TVGC_BITMAP_H

#include "tv_compat.h"
#include <stdint.h>
#include <stddef.h>

typedef uint64_t tvgc_bmword;
#define TVGC_BM_WORD_BITS  64
#define TVGC_BM_WORD_CELLS TVGC_BM_WORD_BITS

enum {
    TVGC_CELL_EXTENT = 0,
    TVGC_CELL_FREE   = 1,
    TVGC_CELL_WHITE  = 2,
    TVGC_CELL_BLACK  = 3
};

static inline tvgc_bmword tvgc_sweep_block_word(tvgc_bmword block, tvgc_bmword mark) {
    return block & mark;
}

static inline tvgc_bmword tvgc_sweep_mark_word(tvgc_bmword block, tvgc_bmword mark,
                                               int major) {
    return major ? (block ^ mark) : (block | mark);
}

static inline tvgc_bmword tvgc_sweep_freed_word(tvgc_bmword block, tvgc_bmword mark) {
    return block & ~mark;
}

#if defined(__ARM_NEON) || defined(__aarch64__)
#  include <arm_neon.h>
#  define TVGC_BM_SIMD 1
#elif defined(__SSE2__) || defined(_M_X64) || defined(__x86_64__)
#  include <emmintrin.h>
#  define TVGC_BM_SIMD 1
#else
#  define TVGC_BM_SIMD 0
#endif

static inline size_t tvgc_sweep_words(tvgc_bmword* block, tvgc_bmword* mark,
                                      size_t nwords, int major) {
    size_t freed_blocks = 0;
    size_t i = 0;

#if TVGC_BM_SIMD
    for (; i + 2 <= nwords; i += 2) {
#  if defined(__ARM_NEON) || defined(__aarch64__)
        uint64x2_t b = vld1q_u64(block + i);
        uint64x2_t m = vld1q_u64(mark + i);
        uint64x2_t nb = vandq_u64(b, m);
        uint64x2_t nm = major ? veorq_u64(b, m) : vorrq_u64(b, m);
        uint64x2_t fr = vbicq_u64(b, m);
        vst1q_u64(block + i, nb);
        vst1q_u64(mark + i, nm);
        uint64_t f0 = vgetq_lane_u64(fr, 0), f1 = vgetq_lane_u64(fr, 1);
#  else
        __m128i b = _mm_loadu_si128((const __m128i*)(block + i));
        __m128i m = _mm_loadu_si128((const __m128i*)(mark + i));
        __m128i nb = _mm_and_si128(b, m);
        __m128i nm = major ? _mm_xor_si128(b, m) : _mm_or_si128(b, m);
        __m128i fr = _mm_andnot_si128(m, b);
        _mm_storeu_si128((__m128i*)(block + i), nb);
        _mm_storeu_si128((__m128i*)(mark + i), nm);
        uint64_t f0, f1;
        {
            uint64_t tmp[2];
            _mm_storeu_si128((__m128i*)tmp, fr);
            f0 = tmp[0]; f1 = tmp[1];
        }
#  endif
        freed_blocks += (size_t)__builtin_popcountll(f0);
        freed_blocks += (size_t)__builtin_popcountll(f1);
    }
#endif

    for (; i < nwords; i++) {
        tvgc_bmword b = block[i], m = mark[i];
        freed_blocks += (size_t)__builtin_popcountll((unsigned long long)tvgc_sweep_freed_word(b, m));
        block[i] = tvgc_sweep_block_word(b, m);
        mark[i]  = tvgc_sweep_mark_word(b, m, major);
    }
    return freed_blocks;
}

static inline int tvgc_bm_test(const tvgc_bmword* bm, size_t cell) {
    return (int)((bm[cell / TVGC_BM_WORD_BITS] >> (cell % TVGC_BM_WORD_BITS)) & 1u);
}

static inline void tvgc_bm_set(tvgc_bmword* bm, size_t cell) {
    bm[cell / TVGC_BM_WORD_BITS] |= (tvgc_bmword)1 << (cell % TVGC_BM_WORD_BITS);
}

static inline void tvgc_bm_clear(tvgc_bmword* bm, size_t cell) {
    bm[cell / TVGC_BM_WORD_BITS] &= ~((tvgc_bmword)1 << (cell % TVGC_BM_WORD_BITS));
}

#endif
