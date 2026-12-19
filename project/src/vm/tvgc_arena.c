#include "tv_compat.h"
#include "tvgc_arena.h"
#include "tv_malloc.h"

#ifdef TVGC_ASAN
#include <stdio.h>
#endif


#define TVGC_FIT_PROBE_MAX   8

#define TVGC_SCAVENGE_BUDGET 64
#define TVGC_SCAVENGE_TRIES  2

#define TVGC_NO_CELL ((size_t)0)

#ifdef TVGC_ASAN
static void tvgc_asan_check_run(tvgc_arena* a, size_t cell, size_t cells,
                                const char* site);
#else
#  define tvgc_asan_check_run(a, cell, cells, site) ((void)0)
#endif

static inline tvgc_free_node* node_at(tvgc_arena* a, size_t cell) {
    return (tvgc_free_node*)tvgc_arena_cell(a, cell);
}


void tvgc_arena_init(tvgc_arena* a, void* owner, int traversable) {
    memset((char*)a + 16, 0, TVGC_ARENA_HDR - 16);
    atomic_store_explicit(&a->owner, owner, memory_order_relaxed);
    atomic_store_explicit(&a->magic, TVGC_ARENA_MAGIC, memory_order_relaxed);
    a->flags = traversable ? (uint16_t)TVGC_AF_TRAVERSABLE : 0u;
    a->bump_cell = (uint32_t)TVGC_FIRST_CELL;
    a->bump_end  = (uint32_t)TVGC_ARENA_CELLS;
    a->scavenge_cell = (uint32_t)TVGC_FIRST_CELL;
    a->bin_mask = 0;
    for (unsigned i = 0; i < TVGC_NUM_SIZE_CLASSES; i++) a->bins[i] = TVGC_SC_NIL;

    memset(tvgc_arena_block_bm(a), 0, TVGC_BM_BYTES);
    memset(tvgc_arena_mark_bm(a), 0, TVGC_BM_BYTES);

    TVGC_POISON(tvgc_arena_cell(a, TVGC_FIRST_CELL),
                (size_t)TVGC_DATA_CELLS << TVGC_CELL_SHIFT);
}


static void bin_push(tvgc_arena* a, size_t cell, size_t cells) {
    unsigned cls = tvgc_size_class(cells);
    TVGC_UNPOISON(tvgc_arena_cell(a, cell), TVGC_CELL_BYTES);
    tvgc_free_node* n = node_at(a, cell);
    n->next = a->bins[cls];
    n->size_cells = (uint16_t)cells;
    a->bins[cls] = (uint16_t)cell;
    a->bin_mask |= (uint64_t)1 << cls;
    a->free_cells += (uint32_t)cells;
}

static size_t bin_take(tvgc_arena* a, unsigned cls, size_t want, size_t* out_cells) {
    uint16_t prev = TVGC_SC_NIL;
    uint16_t cur = a->bins[cls];
    int probes = 0;

    while (cur != TVGC_SC_NIL && probes < TVGC_FIT_PROBE_MAX) {
        tvgc_free_node* n = node_at(a, cur);
        if ((size_t)n->size_cells >= want) {
            if (prev == TVGC_SC_NIL) a->bins[cls] = n->next;
            else                     node_at(a, prev)->next = n->next;
            if (a->bins[cls] == TVGC_SC_NIL) a->bin_mask &= ~((uint64_t)1 << cls);
            *out_cells = n->size_cells;
            a->free_cells -= n->size_cells;
            return cur;
        }
        prev = cur;
        cur = n->next;
        probes++;
    }
    return TVGC_NO_CELL;
}

static void* take_block(tvgc_arena* a, size_t cell, size_t have, size_t want) {
    tvgc_bmword* blk = tvgc_arena_block_bm(a);
    tvgc_bmword* mrk = tvgc_arena_mark_bm(a);

    tvgc_asan_check_run(a, cell, want, "take_block");

    tvgc_bm_set(blk, cell);
    tvgc_bm_clear(mrk, cell);

    void* obj = tvgc_arena_cell(a, cell);
    TVGC_UNPOISON(obj, want << TVGC_CELL_SHIFT);
    TVGC_ASAN_FILL(obj, want << TVGC_CELL_SHIFT);

    if (have > want) {
        size_t rest = cell + want;
        tvgc_bm_set(mrk, rest);
        TVGC_POISON(tvgc_arena_cell(a, rest), (have - want) << TVGC_CELL_SHIFT);
        bin_push(a, rest, have - want);
    }
    return obj;
}

void* tvgc_fit_alloc_ex(tvgc_arena* a, size_t cells, int may_scavenge) {
    if (cells == 0) return NULL;

    int tried_scavenge = 0;
    for (;;) {
        unsigned cls = tvgc_size_class(cells);
        size_t have = 0;

        size_t cell = bin_take(a, cls, cells, &have);
        if (cell != TVGC_NO_CELL) return take_block(a, cell, have, cells);

        uint64_t higher = a->bin_mask & ~(((uint64_t)2 << cls) - 1);
        if (higher) {
            unsigned c2 = (unsigned)__builtin_ctzll(higher);
            cell = bin_take(a, c2, cells, &have);
            if (cell != TVGC_NO_CELL) return take_block(a, cell, have, cells);
        }

        if (!may_scavenge) return NULL;
        if (tried_scavenge >= TVGC_SCAVENGE_TRIES) {
            a->flags |= (uint16_t)TVGC_AF_FULL;
            return NULL;
        }
        tried_scavenge++;
        if (a->scavenge_cell >= a->bump_cell) {
            a->flags |= (uint16_t)TVGC_AF_FULL;
            return NULL;
        }
        tvgc_scavenge_for(a, TVGC_SCAVENGE_BUDGET, cells);
    }
}

void* tvgc_fit_alloc(tvgc_arena* a, size_t cells) {
    return tvgc_fit_alloc_ex(a, cells, 1);
}

#ifdef TVGC_ASAN
void tvgc_asan_resync(tvgc_arena* a) {
    TVGC_POISON(tvgc_arena_cell(a, TVGC_FIRST_CELL),
                (size_t)TVGC_DATA_CELLS << TVGC_CELL_SHIFT);

    const tvgc_bmword* blk = tvgc_arena_block_bm(a);
    const tvgc_bmword* mrk = tvgc_arena_mark_bm(a);
    size_t end = a->bump_cell;

    for (size_t cell = TVGC_FIRST_CELL; cell < end; ) {
        if (tvgc_is_live_start(blk, cell)) {
            size_t span = tvgc_block_span(blk, mrk, cell, end);
            TVGC_UNPOISON(tvgc_arena_cell(a, cell), span << TVGC_CELL_SHIFT);
            cell += span;
        } else if (tvgc_is_free_start(blk, mrk, cell)) {
            cell += tvgc_block_span(blk, mrk, cell, end);
        } else {
            cell++;
        }
    }

    for (unsigned i = 0; i < TVGC_NUM_SIZE_CLASSES; i++) {
        uint16_t c = a->bins[i];
        while (c != TVGC_SC_NIL) {
            TVGC_UNPOISON(tvgc_arena_cell(a, c), TVGC_CELL_BYTES);
            c = node_at(a, c)->next;
        }
    }
}

static void tvgc_asan_check_run(tvgc_arena* a, size_t cell, size_t cells,
                                const char* site) {
    const tvgc_bmword* blk = tvgc_arena_block_bm(a);
    const tvgc_bmword* mrk = tvgc_arena_mark_bm(a);
    size_t end = a->bump_cell;

    for (size_t p = cell + 1; p < cell + cells && p < end; p++) {
        if (tvgc_is_live_start(blk, p)) {
            fprintf(stderr, "[tvgc] OVERLAP at %s: run cell=%zu+%zu contains "
                            "live block start %zu (arena %p)\n",
                    site, cell, cells, p, (void*)a);
            abort();
        }
    }
    for (size_t p = cell; p-- > TVGC_FIRST_CELL; ) {
        if (!tvgc_is_block_start(blk, mrk, p)) continue;
        if (tvgc_is_live_start(blk, p)) {
            size_t span = tvgc_block_span(blk, mrk, p, end);
            if (p + span > cell) {
                fprintf(stderr, "[tvgc] OVERLAP at %s: run cell=%zu+%zu vs live "
                                "block %zu span=%zu (arena %p)\n",
                        site, cell, cells, p, span, (void*)a);
                abort();
            }
        }
        break;
    }
}
#endif

#ifdef TVGC_STAT
extern void tvgc_dbg_scav(unsigned long cells);
#endif

size_t tvgc_scavenge_for(tvgc_arena* a, size_t budget_cells, size_t want) {
    tvgc_bmword* blk = tvgc_arena_block_bm(a);
    tvgc_bmword* mrk = tvgc_arena_mark_bm(a);

    size_t end  = a->bump_cell;
    size_t cell = a->scavenge_cell;
    if (cell < TVGC_FIRST_CELL) cell = TVGC_FIRST_CELL;

    size_t scanned = 0, binned = 0;

    while (cell < end && scanned < budget_cells) {
        if (tvgc_is_free_start(blk, mrk, cell)) {
            __builtin_prefetch(tvgc_arena_cell(a, cell), 1, 1);
            size_t span = tvgc_block_span(blk, mrk, cell, end);

            size_t next = cell + span;
            while (next < end && tvgc_is_free_start(blk, mrk, next)) {
                size_t s2 = tvgc_block_span(blk, mrk, next, end);
                tvgc_bm_clear(mrk, next);
                span += s2;
                next += s2;
            }

            if (cell + span == end) {
                tvgc_bm_clear(mrk, cell);
                a->bump_cell = (uint32_t)cell;
                end = cell;
                scanned += span;
                break;
            }

            TVGC_POISON(tvgc_arena_cell(a, cell), span << TVGC_CELL_SHIFT);
            bin_push(a, cell, span);
            binned  += span;
            scanned += span;
            cell    += span;

            if (want && span >= want) {
                a->scavenge_cell = (uint32_t)cell;
                return binned;
            }
        } else if (tvgc_is_live_start(blk, cell)) {
            size_t span = tvgc_block_span(blk, mrk, cell, end);
            scanned += span;
            cell    += span;
        } else {
            cell++;
            scanned++;
        }
    }

#ifdef TVGC_STAT
    tvgc_dbg_scav((unsigned long)scanned);
#endif
    a->scavenge_cell = (uint32_t)cell;

    if (a->bump_cell == (uint32_t)TVGC_FIRST_CELL)
        a->flags &= (uint16_t)~TVGC_AF_FIT_MODE;
    return binned;
}

void tvgc_arena_rebuild_bins(tvgc_arena* a) {
    for (unsigned i = 0; i < TVGC_NUM_SIZE_CLASSES; i++) a->bins[i] = TVGC_SC_NIL;
    a->bin_mask = 0;
    a->free_cells = 0;
    a->scavenge_cell = (uint32_t)TVGC_FIRST_CELL;
    a->flags &= (uint16_t)~TVGC_AF_FULL;

    const tvgc_bmword* blk = tvgc_arena_block_bm(a);
    tvgc_bmword any = 0;
    for (size_t w = TVGC_FIRST_BM_WORD; w < TVGC_BM_WORDS; w++) any |= blk[w];

    if (any == 0) {
        memset(tvgc_arena_block_bm(a), 0, TVGC_BM_BYTES);
        memset(tvgc_arena_mark_bm(a), 0, TVGC_BM_BYTES);
        a->bump_cell = (uint32_t)TVGC_FIRST_CELL;
        a->flags &= (uint16_t)~TVGC_AF_FIT_MODE;
        return;
    }

    tvgc_bmword* blkw = tvgc_arena_block_bm(a);
    tvgc_bmword* mrkw = tvgc_arena_mark_bm(a);
    size_t bump = a->bump_cell;
    if (bump <= TVGC_FIRST_CELL) return;

    size_t last_w = (bump - 1) / TVGC_BM_WORD_BITS;
    size_t live = (size_t)-1;
    for (size_t w = last_w + 1; w-- > TVGC_FIRST_BM_WORD; ) {
        tvgc_bmword v = blkw[w];
        if (w == last_w) {
            size_t bits = bump - w * TVGC_BM_WORD_BITS;
            if (bits < TVGC_BM_WORD_BITS) v &= ((tvgc_bmword)1 << bits) - 1;
        }
        if (v) {
            live = w * TVGC_BM_WORD_BITS +
                   (TVGC_BM_WORD_BITS - 1u - (size_t)__builtin_clzll((unsigned long long)v));
            break;
        }
    }
    if (live == (size_t)-1) return;

    size_t end = bump;
    for (size_t c = live + 1; c < bump; c++) {
        if (tvgc_bm_test(mrkw, c)) { end = c; break; }
    }
    if (end >= bump) return;

    for (size_t c = end; c < bump; ) {
        size_t w = c / TVGC_BM_WORD_BITS;
        size_t b = c % TVGC_BM_WORD_BITS;
        size_t n = TVGC_BM_WORD_BITS - b;
        if (c + n > bump) n = bump - c;
        tvgc_bmword mask = (n == TVGC_BM_WORD_BITS)
                         ? ~(tvgc_bmword)0
                         : ((((tvgc_bmword)1 << n) - 1) << b);
        mrkw[w] &= ~mask;
        blkw[w] &= ~mask;
        c += n;
    }
    a->bump_cell = (uint32_t)end;
    a->flags &= (uint16_t)~TVGC_AF_FIT_MODE;
}

size_t tvgc_scavenge(tvgc_arena* a, size_t budget_cells) {
    return tvgc_scavenge_for(a, budget_cells, 0);
}

