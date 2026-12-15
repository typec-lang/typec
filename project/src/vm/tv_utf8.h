
#ifndef TV_UTF8_H
#define TV_UTF8_H

#include "tv_compat.h"
#include <stdint.h>
#include <stddef.h>

#if defined(__SSE2__) || defined(_M_X64) || (defined(_M_IX86_FP) && _M_IX86_FP >= 2)
    #define TV_UTF8_USE_SIMD 1
    #include <emmintrin.h>
#elif defined(__ARM_NEON) || defined(__aarch64__)
    #define TV_UTF8_USE_SIMD 1
    #include <arm_neon.h>
#else
    #define TV_UTF8_USE_SIMD 0
#endif

static inline uint64_t tv_utf8_codepoint_count(const uint8_t* data, uint64_t byte_len) {
    uint64_t count = 0;
    uint64_t i = 0;

#if TV_UTF8_USE_SIMD
#if defined(__SSE2__) || defined(_M_X64) || (defined(_M_IX86_FP) && _M_IX86_FP >= 2)
    const __m128i c0 = _mm_set1_epi8((char)0xC0);
    const __m128i c1 = _mm_set1_epi8((char)0x80);
    uint64_t vec_end = byte_len & ~(uint64_t)15;
    for (; i < vec_end; i += 16) {
        __m128i v   = _mm_loadu_si128((const __m128i*)(data + i));
        __m128i hi  = _mm_and_si128(v, c0);
        __m128i cont = _mm_cmpeq_epi8(hi, c1);
        unsigned mask = (unsigned)_mm_movemask_epi8(cont);
        count += 16u - (uint64_t)__builtin_popcount(mask);
    }
#elif defined(__ARM_NEON) || defined(__aarch64__)
    const uint8x16_t c0 = vdupq_n_u8(0xC0);
    const uint8x16_t c1 = vdupq_n_u8(0x80);
    uint64_t vec_end = byte_len & ~(uint64_t)15;
    for (; i < vec_end; i += 16) {
        uint8x16_t v    = vld1q_u8(data + i);
        uint8x16_t hi   = vandq_u8(v, c0);
        uint8x16_t cont = vceqq_u8(hi, c1);
        unsigned set_bits = (unsigned)vaddvq_u8(vcntq_u8(cont));
        count += 16u - (uint64_t)(set_bits >> 3);
    }
#endif
#endif

    for (; i < byte_len; i++) {
        if ((data[i] & 0xC0) != 0x80)
            count++;
    }
    return count;
}

static inline int64_t tv_utf8_cp_to_byte(const uint8_t* data, uint64_t byte_len,
                                          int64_t cp_idx) {
    if (cp_idx < 0) {
        uint64_t total = tv_utf8_codepoint_count(data, byte_len);
        cp_idx = (int64_t)total + cp_idx;
        if (cp_idx < 0) return -1;
    }

    int64_t cp = 0;
    for (uint64_t i = 0; i < byte_len; i++) {
        if ((data[i] & 0xC0) != 0x80) {
            if (cp == cp_idx) return (int64_t)i;
            cp++;
        }
    }
    return -1;
}

static inline int tv_utf8_seq_len(uint8_t b0) {
    if (b0 < 0x80)           return 1;
    if ((b0 & 0xE0) == 0xC0) return 2;
    if ((b0 & 0xF0) == 0xE0) return 3;
    if ((b0 & 0xF8) == 0xF0) return 4;
    return 1;
}

static inline int tv_utf8_decode(const uint8_t* p, const uint8_t* end,
                                 uint32_t* out_cp) {
    uint8_t b0 = p[0];
    ptrdiff_t seq_len = tv_utf8_seq_len(b0);
    ptrdiff_t avail   = end - p;
    if (seq_len > avail) {
        *out_cp = 0xFFFD;
        return (int)avail;
    }
    if (b0 < 0x80) {
        *out_cp = b0;
        return 1;
    } else if ((b0 & 0xE0) == 0xC0) {
        *out_cp = ((uint32_t)(b0 & 0x1F) << 6) | (p[1] & 0x3F);
        return 2;
    } else if ((b0 & 0xF0) == 0xE0) {
        *out_cp = ((uint32_t)(b0 & 0x0F) << 12)
                | ((uint32_t)(p[1] & 0x3F) << 6)
                | (p[2] & 0x3F);
        return 3;
    } else if ((b0 & 0xF8) == 0xF0) {
        *out_cp = ((uint32_t)(b0 & 0x07) << 18)
                | ((uint32_t)(p[1] & 0x3F) << 12)
                | ((uint32_t)(p[2] & 0x3F) << 6)
                | (p[3] & 0x3F);
        return 4;
    }
    *out_cp = 0xFFFD;
    return 1;
}

static inline const uint8_t* tv_utf8_next(const uint8_t* p, const uint8_t* end) {
    int seq_len = tv_utf8_seq_len(*p);
    return (seq_len < end - p) ? p + seq_len : end;
}

static inline int tv_utf8_is_valid(const uint8_t* data, uint64_t len) {
    uint64_t i = 0;
    while (i < len) {
        uint8_t b0 = data[i];
        int seq_len;
        if (b0 < 0x80) {
            seq_len = 1;
        } else if ((b0 & 0xE0) == 0xC0) {
            seq_len = 2;
            if (b0 < 0xC2) return 0;
        } else if ((b0 & 0xF0) == 0xE0) {
            seq_len = 3;
        } else if ((b0 & 0xF8) == 0xF0) {
            seq_len = 4;
            if (b0 > 0xF4) return 0;
        } else {
            return 0;
        }
        if (i + (uint64_t)seq_len > len) return 0;
        for (int j = 1; j < seq_len; j++) {
            if ((data[i + j] & 0xC0) != 0x80) return 0;
        }
        if (seq_len == 3) {
            uint32_t cp = ((uint32_t)(b0 & 0x0F) << 12)
                        | ((uint32_t)(data[i+1] & 0x3F) << 6)
                        | (data[i+2] & 0x3F);
            if (cp < 0x800) return 0;
            if (cp >= 0xD800 && cp <= 0xDFFF) return 0;
        }
        if (seq_len == 4) {
            uint32_t cp = ((uint32_t)(b0 & 0x07) << 18)
                        | ((uint32_t)(data[i+1] & 0x3F) << 12)
                        | ((uint32_t)(data[i+2] & 0x3F) << 6)
                        | (data[i+3] & 0x3F);
            if (cp < 0x10000 || cp > 0x10FFFF) return 0;
        }
        i += (uint64_t)seq_len;
    }
    return 1;
}

/* The sequence at p: how many bytes it covers and whether it is well-formed. For ill-formed
 * input the count is the maximal subpart (Unicode 3.9, table 3-7), at least one byte. */
static inline int tv_utf8_seq_scan(const uint8_t* p, const uint8_t* end, int* valid) {
    uint8_t b0 = p[0];
    uint8_t lo = 0x80, hi = 0xBF;
    int need;
    *valid = 0;
    if (b0 < 0x80) { *valid = 1; return 1; }
    if (b0 < 0xC2) return 1;
    if (b0 < 0xE0) need = 1;
    else if (b0 < 0xF0) { need = 2; if (b0 == 0xE0) lo = 0xA0; else if (b0 == 0xED) hi = 0x9F; }
    else if (b0 < 0xF5) { need = 3; if (b0 == 0xF0) lo = 0x90; else if (b0 == 0xF4) hi = 0x8F; }
    else return 1;
    for (int i = 1; i <= need; i++) {
        if (p + i >= end) return i;
        uint8_t b = p[i];
        if (b < lo || b > hi) return i;
        lo = 0x80; hi = 0xBF;
    }
    *valid = 1;
    return need + 1;
}

/* The byte length of `data` once every ill-formed subpart is replaced by U+FFFD (three bytes). */
static inline uint64_t tv_utf8_repair_len(const uint8_t* data, uint64_t len) {
    const uint8_t* p = data;
    const uint8_t* end = data + len;
    uint64_t out = 0;
    while (p < end) {
        int valid;
        int n = tv_utf8_seq_scan(p, end, &valid);
        out += valid ? (uint64_t)n : 3;
        p += n;
    }
    return out;
}

/* Writes the repaired text into dst (sized by tv_utf8_repair_len) and returns the bytes written. */
static inline uint64_t tv_utf8_repair_into(uint8_t* dst, const uint8_t* data, uint64_t len) {
    const uint8_t* p = data;
    const uint8_t* end = data + len;
    uint64_t out = 0;
    while (p < end) {
        int valid;
        int n = tv_utf8_seq_scan(p, end, &valid);
        if (valid) {
            for (int i = 0; i < n; i++) dst[out + (uint64_t)i] = p[i];
            out += (uint64_t)n;
        } else {
            dst[out] = 0xEF; dst[out + 1] = 0xBF; dst[out + 2] = 0xBD;
            out += 3;
        }
        p += n;
    }
    return out;
}

static inline uint64_t tv_utf8_byte_to_cp(const uint8_t* data, uint64_t byte_offset) {
    uint64_t count = 0;
    for (uint64_t i = 0; i < byte_offset; i++) {
        if ((data[i] & 0xC0) != 0x80)
            count++;
    }
    return count;
}

#endif
