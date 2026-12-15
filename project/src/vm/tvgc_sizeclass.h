#ifndef TVGC_SIZECLASS_H
#define TVGC_SIZECLASS_H

#include "tv_compat.h"
#include <stdint.h>
#include <stddef.h>

#include "tvgc_geom.h"

#define TVGC_SC_EXACT      32u
#define TVGC_SC_EXACT_LOG  5u

#define TVGC_NUM_SIZE_CLASSES 44u

#define TVGC_SC_NIL ((uint16_t)0u)

static inline unsigned tvgc_bitlen(size_t n) {
    return (unsigned)(64 - __builtin_clzll((unsigned long long)n));
}

static inline unsigned tvgc_size_class(size_t cells) {
    if (cells <= TVGC_SC_EXACT) return (unsigned)cells - 1u;
    return TVGC_SC_EXACT + (tvgc_bitlen(cells - 1) - TVGC_SC_EXACT_LOG) - 1u;
}

static inline size_t tvgc_class_min_cells(unsigned cls) {
    if (cls < TVGC_SC_EXACT) return (size_t)cls + 1u;
    return ((size_t)1 << (cls - TVGC_SC_EXACT + TVGC_SC_EXACT_LOG)) + 1u;
}

static inline size_t tvgc_class_max_cells(unsigned cls) {
    if (cls < TVGC_SC_EXACT) return (size_t)cls + 1u;
    return (size_t)1 << (cls - TVGC_SC_EXACT + TVGC_SC_EXACT_LOG + 1u);
}

_Static_assert(TVGC_DATA_CELLS < 65536,
               "cell indices must fit in uint16_t");
_Static_assert(TVGC_SC_EXACT + (16u - TVGC_SC_EXACT_LOG) < TVGC_NUM_SIZE_CLASSES,
               "TVGC_NUM_SIZE_CLASSES too small for a 65535-cell free block");
_Static_assert((TVGC_SC_EXACT & (TVGC_SC_EXACT - 1)) == 0,
               "TVGC_SC_EXACT must be a power of two, or the log is wrong");
_Static_assert((1u << TVGC_SC_EXACT_LOG) == TVGC_SC_EXACT,
               "TVGC_SC_EXACT_LOG must be log2(TVGC_SC_EXACT)");

#endif
