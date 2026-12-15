
#ifndef TV_STR_INTERN_INLINE_H
#define TV_STR_INTERN_INLINE_H

#include <string.h>

#ifdef TV_INTERN_STATS
extern uint64_t tv_intern_probes, tv_intern_phits;
#define TV_ISTAT_INL(c) ((c)++)
#else
#define TV_ISTAT_INL(c) ((void)0)
#endif

static inline uint32_t tv_str_fast_hash(const uint8_t* d, uint64_t len) {
    uint64_t h = len * 0x9E3779B97F4A7C15ull;
    if (len >= 4) {
        uint32_t a, b, c;
        memcpy(&a, d, 4);
        memcpy(&b, d + (len >> 1) - 2, 4);
        memcpy(&c, d + len - 4, 4);
        h ^= a; h *= 0xff51afd7ed558ccdull;
        h ^= b; h *= 0xc4ceb9fe1a85ec53ull;
        h ^= c; h *= 0xff51afd7ed558ccdull;
    } else {
        uint64_t a = 0;
        for (uint64_t i = 0; i < len; i++) a = (a << 8) | d[i];
        h ^= a; h *= 0xff51afd7ed558ccdull;
    }
    h ^= h >> 33;
    return (uint32_t)(h ^ (h >> 32));
}

static inline uint32_t tv_istr_hash(tv_gc* gc, const uint8_t* d, uint64_t len) {
    if (TV_UNLIKELY(gc->strhash_dense))
        return tv_gc_str_hash(gc, d, len);
    return tv_str_fast_hash(d, len);
}

static inline int tv_istr_eq(const uint8_t* a, const uint8_t* b, uint64_t len) {
    if (len >= 8) {
        uint64_t wa, wb;
        if (len > 32) return memcmp(a, b, len) == 0;
        { uint64_t i;
          for (i = 0; i + 8 < len; i += 8) {
              memcpy(&wa, a + i, 8);
              memcpy(&wb, b + i, 8);
              if (wa != wb) return 0;
          } }
        memcpy(&wa, a + len - 8, 8);
        memcpy(&wb, b + len - 8, 8);
        return wa == wb;
    }
    { uint64_t i;
      for (i = 0; i < len; i++) if (a[i] != b[i]) return 0;
      return 1; }
}

#if defined(__BYTE_ORDER__) && __BYTE_ORDER__ == __ORDER_BIG_ENDIAN__
#error "the intern table reads a control group as a little-endian 64-bit word"
#endif

#define TV_ISTR_LSB     0x0101010101010101ull
#define TV_ISTR_MSB     0x8080808080808080ull

static inline uint64_t tv_istr_group(const uint8_t* ctl, uint32_t g) {
    uint64_t grp;
    memcpy(&grp, ctl + ((size_t)g << 3), 8);
    return grp;
}

static inline uint64_t tv_istr_match(uint64_t grp, uint32_t h2) {
    uint64_t x = grp ^ (TV_ISTR_LSB * h2);
    return (x - TV_ISTR_LSB) & ~x & TV_ISTR_MSB;
}

static inline uint64_t tv_istr_match_empty(uint64_t grp) {
    return grp & ~(grp << 6) & TV_ISTR_MSB;
}

static inline uint32_t tv_istr_slot(uint32_t g, uint64_t m) {
    return (g << 3) + ((uint32_t)__builtin_ctzll(m) >> 3);
}

static inline tv_string* tv_istr_probe(tv_gc* gc, const uint8_t* d, uint64_t len, uint32_t h) {
    uint32_t gmask, g, step = 0, coll = 0;
    TV_ISTAT_INL(tv_intern_probes);
    if (!gc->strtab) { gc->probe_coll = 0; return NULL; }
    gmask = (gc->strtab_size >> 3) - 1;
    g = (h >> 7) & gmask;
    for (;;) {
        uint64_t grp = tv_istr_group(gc->strctl, g);
        uint64_t m = tv_istr_match(grp, h & 0x7F);
        while (m) {
            tv_string* s = gc->strtab[tv_istr_slot(g, m)];
            if (s->hash == h) {
                if (s->len == len && tv_istr_eq(s->data, d, len)) {
                    TV_ISTAT_INL(tv_intern_phits);
                    return s;
                }
                coll++;
            }
            m &= m - 1;
        }
        if (tv_istr_match_empty(grp)) break;
        g = (g + ++step) & gmask;
    }
    gc->probe_coll = coll;
    return NULL;
}

#endif
