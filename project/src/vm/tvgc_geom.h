#ifndef TVGC_GEOM_H
#define TVGC_GEOM_H

#include <stdint.h>
#include <stddef.h>

#include "tvgc_bitmap.h"

#ifndef TVGC_ARENA_SHIFT
#define TVGC_ARENA_SHIFT 18
#endif

#if TVGC_ARENA_SHIFT < 16 || TVGC_ARENA_SHIFT > 20
#error "TVGC_ARENA_SHIFT must be 16..20 (64 KB .. 1 MB)"
#endif

#define TVGC_ARENA_SIZE   ((size_t)1 << TVGC_ARENA_SHIFT)
#define TVGC_ARENA_MASK_C (~((uintptr_t)TVGC_ARENA_SIZE - 1))

#define TVGC_CELL_SHIFT 4
#define TVGC_CELL_BYTES ((size_t)1 << TVGC_CELL_SHIFT)

#define TVGC_ARENA_CELLS (TVGC_ARENA_SIZE >> TVGC_CELL_SHIFT)

#define TVGC_BM_WORDS ((size_t)TVGC_ARENA_CELLS / TVGC_BM_WORD_BITS)
#define TVGC_BM_BYTES (TVGC_BM_WORDS * sizeof(tvgc_bmword))

#define TVGC_ARENA_HDR ((size_t)192)

#define TVGC_BLOCK_BM_OFS (TVGC_ARENA_HDR)
#define TVGC_MARK_BM_OFS  (TVGC_ARENA_HDR + TVGC_BM_BYTES)
#define TVGC_META_BYTES   (TVGC_ARENA_HDR + 2 * TVGC_BM_BYTES)

#define TVGC_FIRST_CELL   ((TVGC_META_BYTES + TVGC_CELL_BYTES - 1) >> TVGC_CELL_SHIFT)
#define TVGC_DATA_OFS     (TVGC_FIRST_CELL << TVGC_CELL_SHIFT)
#define TVGC_DATA_BYTES   (TVGC_ARENA_SIZE - TVGC_DATA_OFS)
#define TVGC_DATA_CELLS   (TVGC_ARENA_CELLS - TVGC_FIRST_CELL)

#define TVGC_FIRST_BM_WORD (TVGC_FIRST_CELL / TVGC_BM_WORD_BITS)

#ifndef TVGC_HUGE_SHIFT
#define TVGC_HUGE_SHIFT (TVGC_ARENA_SHIFT - 3)
#endif
#define TVGC_HUGE_THRESHOLD ((size_t)1 << TVGC_HUGE_SHIFT)


static inline void* tvgc_arena_of(const void* p) {
    return (void*)((uintptr_t)p & TVGC_ARENA_MASK_C);
}

static inline size_t tvgc_cell_of(const void* p) {
    return (size_t)(((uintptr_t)p & ~TVGC_ARENA_MASK_C) >> TVGC_CELL_SHIFT);
}

static inline void* tvgc_cell_addr(void* arena_base, size_t cell) {
    return (void*)((uintptr_t)arena_base + (cell << TVGC_CELL_SHIFT));
}

static inline tvgc_bmword* tvgc_block_bm(void* arena_base) {
    return (tvgc_bmword*)((uint8_t*)arena_base + TVGC_BLOCK_BM_OFS);
}

static inline tvgc_bmword* tvgc_mark_bm(void* arena_base) {
    return (tvgc_bmword*)((uint8_t*)arena_base + TVGC_MARK_BM_OFS);
}

static inline size_t tvgc_cells_for(size_t bytes) {
    return (bytes + TVGC_CELL_BYTES - 1) >> TVGC_CELL_SHIFT;
}

_Static_assert(TVGC_ARENA_SIZE >= 64 * 1024 && TVGC_ARENA_SIZE <= 1024 * 1024,
               "arena size must be 64 KB .. 1 MB");
_Static_assert((TVGC_ARENA_SIZE & (TVGC_ARENA_SIZE - 1)) == 0,
               "arena size must be a power of two -- arena_of() is a mask");
_Static_assert(TVGC_CELL_BYTES == 16, "cells must be 16 bytes");
_Static_assert(TVGC_ARENA_CELLS % TVGC_BM_WORD_BITS == 0,
               "arena cells must tile bitmap words exactly, or the sweep needs a "
               "partial-word tail it does not have");
_Static_assert(TVGC_META_BYTES <= TVGC_DATA_OFS,
               "data area must start at or after the metadata it follows");
_Static_assert(TVGC_DATA_CELLS > 0, "arena has no usable cells");
_Static_assert(TVGC_ARENA_CELLS <= 65536,
               "cell indices must fit in uint16_t -- gray stacks and free-list "
               "heads store them as 16-bit");
_Static_assert(TVGC_HUGE_THRESHOLD < TVGC_DATA_BYTES,
               "huge threshold must leave blocks that actually fit in an arena");
_Static_assert(TVGC_DATA_OFS * 64 <= TVGC_ARENA_SIZE * 2,
               "metadata overhead exceeded 3% -- header or bitmaps grew wrong");

#endif
