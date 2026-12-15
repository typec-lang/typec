#ifndef TVGC_ARENA_H
#define TVGC_ARENA_H

#include "tv_compat.h"
#include <stdatomic.h>
#include <stdint.h>
#include <stddef.h>
#include <string.h>

#include "tvgc_geom.h"
#include "tvgc_sizeclass.h"
#include "tvgc_asan.h"

#define TVGC_ARENA_MAGIC 0x41524E41u

enum {
    TVGC_AF_TRAVERSABLE = 1u << 0,
    TVGC_AF_FIT_MODE    = 1u << 1,
    TVGC_AF_IN_GRAY_Q   = 1u << 3,

    TVGC_AF_MESSAGE_CAP = 1u << 7, /* deliberately bounded message arena */
    TVGC_AF_FULL        = 1u << 6
};

typedef struct tvgc_free_node {
    uint16_t next;
    uint16_t size_cells;
} tvgc_free_node;

_Static_assert(sizeof(tvgc_free_node) <= TVGC_CELL_BYTES,
               "free node must fit in one cell -- it lives inside the block");

typedef struct tvgc_arena {
    _Atomic uint32_t magic;
    uint16_t flags;

    _Atomic(void*)   owner;

    uint32_t bump_cell;
    uint32_t bump_end;

    uint16_t* gray_stack;

    uint32_t gray_count;
    uint32_t gray_cap;
    uint32_t free_cells;

    uint32_t gray_qpos;
    uint32_t scavenge_cell;

    uint64_t bin_mask;

    uint16_t bins[TVGC_NUM_SIZE_CLASSES];
} tvgc_arena;

_Static_assert(TVGC_NUM_SIZE_CLASSES <= 64,
               "bin_mask holds one bit per size class");

_Static_assert(sizeof(tvgc_arena) <= TVGC_ARENA_HDR,
               "arena header outgrew its reserved space and would overlap the "
               "block bitmap -- raise TVGC_ARENA_HDR in tvgc_geom.h");
_Static_assert(offsetof(tvgc_arena, magic) == 0 &&
               offsetof(tvgc_arena, owner) == 8 &&
               offsetof(tvgc_arena, bump_cell) == 16,
               "magic and owner are pinned: the cage's freelist link lives in "
               "the owner slot, and init memsets from the byte after owner");


static inline tvgc_bmword* tvgc_arena_block_bm(tvgc_arena* a) {
    return tvgc_block_bm((void*)a);
}
static inline tvgc_bmword* tvgc_arena_mark_bm(tvgc_arena* a) {
    return tvgc_mark_bm((void*)a);
}
static inline void* tvgc_arena_cell(tvgc_arena* a, size_t cell) {
    return (void*)((uint8_t*)a + (cell << TVGC_CELL_SHIFT));
}

static inline void* tvgc_bump_alloc(tvgc_arena* a, size_t cells) {
    size_t cell = a->bump_cell;
    if (cell + cells > a->bump_end) return NULL;
    a->bump_cell = (uint32_t)(cell + cells);
    tvgc_bm_set(tvgc_arena_block_bm(a), cell);
    void* p = tvgc_arena_cell(a, cell);
    TVGC_UNPOISON(p, cells << TVGC_CELL_SHIFT);
    TVGC_ASAN_FILL(p, cells << TVGC_CELL_SHIFT);
    return p;
}

static inline int tvgc_is_block_start(const tvgc_bmword* blk, const tvgc_bmword* mrk,
                                      size_t cell) {
    return tvgc_bm_test(blk, cell) || tvgc_bm_test(mrk, cell);
}

static inline int tvgc_is_live_start(const tvgc_bmword* blk, size_t cell) {
    return tvgc_bm_test(blk, cell);
}

static inline int tvgc_is_free_start(const tvgc_bmword* blk, const tvgc_bmword* mrk,
                                     size_t cell) {
    return !tvgc_bm_test(blk, cell) && tvgc_bm_test(mrk, cell);
}

static inline size_t tvgc_block_span(const tvgc_bmword* blk, const tvgc_bmword* mrk,
                                     size_t cell, size_t end_cell) {
    size_t p = cell + 1;
    if (p >= end_cell) return 1;

    size_t w = p / TVGC_BM_WORD_BITS;
    unsigned off = (unsigned)(p % TVGC_BM_WORD_BITS);
    tvgc_bmword starts = (blk[w] | mrk[w]) >> off;
    if (starts) {
        size_t hit = p + (size_t)__builtin_ctzll(starts);
        return (hit < end_cell ? hit : end_cell) - cell;
    }
    p += TVGC_BM_WORD_BITS - off;

    for (w = p / TVGC_BM_WORD_BITS; p < end_cell; w++, p += TVGC_BM_WORD_BITS) {
        tvgc_bmword s = blk[w] | mrk[w];
        if (s) {
            size_t hit = p + (size_t)__builtin_ctzll(s);
            return (hit < end_cell ? hit : end_cell) - cell;
        }
    }
    return end_cell - cell;
}


void  tvgc_arena_init(tvgc_arena* a, void* owner, int traversable);

void* tvgc_fit_alloc(tvgc_arena* a, size_t cells);

void* tvgc_fit_alloc_ex(tvgc_arena* a, size_t cells, int may_scavenge);

size_t tvgc_scavenge(tvgc_arena* a, size_t budget_cells);

size_t tvgc_scavenge_for(tvgc_arena* a, size_t budget_cells, size_t want);

void  tvgc_arena_rebuild_bins(tvgc_arena* a);

#ifdef TVGC_ASAN
void  tvgc_asan_resync(tvgc_arena* a);
#endif

#endif
