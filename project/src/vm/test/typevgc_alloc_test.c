#include "tvgc_test_arena.h"
#include "../tvgc_arena.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static int failures = 0;

#define CHECK(cond, ...)                                  \
    do {                                                  \
        if (!(cond)) {                                    \
            printf("  FAIL: ");                           \
            printf(__VA_ARGS__);                          \
            printf("   [%s:%d]\n", __FILE__, __LINE__);   \
            failures++;                                   \
        }                                                 \
    } while (0)

static tvgc_arena* make_arena(int traversable) {
    void* p = NULL;
    p = tvgc_test_arena_alloc(TVGC_ARENA_SIZE, TVGC_ARENA_SIZE);
    if (!p) return NULL;
    memset(p, 0, TVGC_ARENA_SIZE);
    tvgc_arena* a = (tvgc_arena*)p;
    tvgc_arena_init(a, (void*)0xABCDEF, traversable);
    return a;
}

static int verify(tvgc_arena* a, const char* where) {
    tvgc_bmword* blk = tvgc_arena_block_bm(a);
    tvgc_bmword* mrk = tvgc_arena_mark_bm(a);
    size_t end = a->bump_cell;
    int bad = 0;

    size_t cell = TVGC_FIRST_CELL, covered = 0, free_in_map = 0;
    while (cell < end) {
        int live = tvgc_is_live_start(blk, cell);
        int freeb = tvgc_is_free_start(blk, mrk, cell);
        if (!live && !freeb) {
            printf("  FAIL[%s]: cell %zu is an extent with no block before it\n", where, cell);
            return 1;
        }
        size_t span = tvgc_block_span(blk, mrk, cell, end);

        for (size_t i = 1; i < span; i++) {
            if (tvgc_bm_test(blk, cell + i) || tvgc_bm_test(mrk, cell + i)) {
                printf("  FAIL[%s]: cell %zu is interior to the block at %zu "
                       "but reads (%d,%d)\n", where, cell + i, cell,
                       tvgc_bm_test(blk, cell + i), tvgc_bm_test(mrk, cell + i));
                return 1;
            }
        }
        if (freeb) free_in_map += span;
        covered += span;
        cell += span;
    }
    if (covered != end - TVGC_FIRST_CELL) {
        printf("  FAIL[%s]: blocks cover %zu cells, region is %zu\n",
               where, covered, end - TVGC_FIRST_CELL);
        bad = 1;
    }

    for (size_t c = end; c < TVGC_ARENA_CELLS; c++) {
        if (tvgc_bm_test(blk, c) || tvgc_bm_test(mrk, c)) {
            printf("  FAIL[%s]: cell %zu is above the frontier but reads (%d,%d)\n",
                   where, c, tvgc_bm_test(blk, c), tvgc_bm_test(mrk, c));
            bad = 1;
            break;
        }
    }

    size_t binned = 0;
    for (unsigned cls = 0; cls < TVGC_NUM_SIZE_CLASSES; cls++) {
        uint16_t cur = a->bins[cls];
        int guard = 0;
        while (cur != TVGC_SC_NIL) {
            if (++guard > 200000) { printf("  FAIL[%s]: bin %u loops\n", where, cls); return 1; }
            tvgc_free_node* n = (tvgc_free_node*)tvgc_arena_cell(a, cur);
            if (!tvgc_is_free_start(blk, mrk, cur)) {
                printf("  FAIL[%s]: bin %u holds cell %u which is not a free block\n",
                       where, cls, cur);
                return 1;
            }
            size_t span = tvgc_block_span(blk, mrk, cur, end);
            if (span != n->size_cells) {
                printf("  FAIL[%s]: bin %u cell %u records %u cells, spans %zu\n",
                       where, cls, cur, n->size_cells, span);
                return 1;
            }
            if (tvgc_size_class(span) != cls) {
                printf("  FAIL[%s]: block of %zu cells is in bin %u, belongs in %u\n",
                       where, span, cls, tvgc_size_class(span));
                return 1;
            }
            binned += span;
            cur = n->next;
        }
    }
    if (binned != a->free_cells) {
        printf("  FAIL[%s]: free_cells says %u, bins hold %zu\n",
               where, a->free_cells, binned);
        bad = 1;
    }
    if (binned > free_in_map) {
        printf("  FAIL[%s]: bins hold %zu cells but the bitmap has %zu free\n",
               where, binned, free_in_map);
        bad = 1;
    }
    failures += bad;
    return bad;
}


static void test_init(void) {
    printf("1. a fresh arena\n");
    tvgc_arena* a = make_arena(1);
    if (!a) { CHECK(0, "alloc"); return; }
    CHECK(a->magic == TVGC_ARENA_MAGIC, "magic not set");
    CHECK(a->bump_cell == TVGC_FIRST_CELL, "frontier should start at the first cell");
    CHECK(a->bump_end == TVGC_ARENA_CELLS, "frontier end should be the arena end");
    CHECK((a->flags & TVGC_AF_TRAVERSABLE) != 0, "traversable flag lost");
    CHECK(a->free_cells == 0, "a fresh arena has nothing binned");
    for (unsigned i = 0; i < TVGC_NUM_SIZE_CLASSES; i++)
        if (a->bins[i] != TVGC_SC_NIL) { CHECK(0, "bin %u not empty", i); break; }
    verify(a, "fresh");
    printf("   ok — %zu usable cells\n", (size_t)TVGC_DATA_CELLS);
    tvgc_test_arena_free(a);
}

static void test_bump(void) {
    printf("2. bump allocation\n");
    tvgc_arena* a = make_arena(0);
    if (!a) { CHECK(0, "alloc"); return; }

    void* prev = NULL;
    size_t total = 0;
    for (int i = 0; i < 500; i++) {
        size_t cells = (size_t)(i % 7) + 1;
        void* p = tvgc_bump_alloc(a, cells);
        if (!p) { CHECK(0, "bump failed early at %d", i); break; }
        CHECK(((uintptr_t)p & (TVGC_CELL_BYTES - 1)) == 0, "block %d not cell-aligned", i);
        CHECK(tvgc_arena_of(p) == (void*)a, "block %d escaped the arena", i);
        if (prev) CHECK((uint8_t*)p > (uint8_t*)prev, "bump went backwards at %d", i);
        CHECK(tvgc_is_live_start(tvgc_arena_block_bm(a), tvgc_cell_of(p)),
              "block %d has no block bit", i);
        prev = p;
        total += cells;
    }
    CHECK(a->bump_cell == TVGC_FIRST_CELL + total, "frontier %u, expected %zu",
          a->bump_cell, TVGC_FIRST_CELL + total);
    verify(a, "after bump");
    printf("   ok — 500 blocks, %zu cells\n", total);
    tvgc_test_arena_free(a);
}

static void test_bump_exhaustion(void) {
    printf("3. bump exhaustion is a clean NULL\n");
    tvgc_arena* a = make_arena(0);
    if (!a) { CHECK(0, "alloc"); return; }

    size_t n = 0;
    while (tvgc_bump_alloc(a, 4) != NULL) {
        n++;
        if (n > TVGC_DATA_CELLS) { CHECK(0, "bump never ran out"); break; }
    }
    CHECK(a->bump_cell + 4 > a->bump_end, "stopped with room left: %u + 4 <= %u",
          a->bump_cell, a->bump_end);
    CHECK(tvgc_bump_alloc(a, 4) == NULL, "should stay exhausted for this size");
    verify(a, "exhausted");
    printf("   ok — %zu blocks of 4 cells, %u/%zu cells used\n",
           n, a->bump_cell, (size_t)TVGC_ARENA_CELLS);
    tvgc_test_arena_free(a);
}

static void sweep_keeping(tvgc_arena* a, void** keep, size_t nkeep, int major) {
    tvgc_bmword* mrk = tvgc_arena_mark_bm(a);
    for (size_t i = 0; i < nkeep; i++)
        if (keep[i]) tvgc_bm_set(mrk, tvgc_cell_of(keep[i]));
    tvgc_sweep_words(tvgc_arena_block_bm(a), mrk, TVGC_BM_WORDS, major);
}

static void test_sweep_then_fit(void) {
    printf("4. sweep, scavenge, then allocate from the holes\n");
    tvgc_arena* a = make_arena(0);
    if (!a) { CHECK(0, "alloc"); return; }

    enum { N = 300 };
    void* blocks[N];
    for (int i = 0; i < N; i++) {
        blocks[i] = tvgc_bump_alloc(a, 3);
        CHECK(blocks[i] != NULL, "setup alloc %d failed", i);
    }
    verify(a, "before sweep");

    void* keep[N];
    size_t nkeep = 0;
    for (int i = 0; i < N; i++) if (i % 3 == 0) keep[nkeep++] = blocks[i];
    sweep_keeping(a, keep, nkeep, 1);
    verify(a, "after sweep");

    tvgc_arena_rebuild_bins(a);
    verify(a, "after rebuild");
    CHECK(a->free_cells == 0, "rebuild should bin nothing eagerly, binned %u",
          a->free_cells);

    size_t binned = tvgc_scavenge(a, (size_t)-1);
    verify(a, "after explicit scavenge");
    CHECK(binned > 0, "a full scavenge found nothing after a sweep that freed 200 blocks");
    printf("   %zu of %d blocks survived, %zu cells binned on demand\n", nkeep, N, binned);

    int served = 0;
    for (int i = 0; i < 40; i++) {
        void* p = tvgc_fit_alloc(a, 3);
        if (!p) break;
        CHECK(tvgc_arena_of(p) == (void*)a, "fit block escaped the arena");
        CHECK(tvgc_is_live_start(tvgc_arena_block_bm(a), tvgc_cell_of(p)),
              "fit block %d has no block bit", i);
        served++;
        if (verify(a, "during fit")) break;
    }
    CHECK(served > 0, "fit allocator served nothing from a fragmented arena");
    printf("   ok — fit served %d blocks from the holes\n", served);
    tvgc_test_arena_free(a);
}

static void test_coalescing_and_retraction(void) {
    printf("5. adjacent holes coalesce; a trailing hole returns to bump\n");
    tvgc_arena* a = make_arena(0);
    if (!a) { CHECK(0, "alloc"); return; }

    void* b[10];
    for (int i = 0; i < 10; i++) b[i] = tvgc_bump_alloc(a, 2);
    uint32_t high_water = a->bump_cell;

    sweep_keeping(a, NULL, 0, 1);
    tvgc_arena_rebuild_bins(a);
    verify(a, "all dead");
    CHECK(a->bump_cell == TVGC_FIRST_CELL,
          "frontier should retract to the start, sits at %u (was %u)",
          a->bump_cell, high_water);
    CHECK(a->free_cells == 0, "a fully retracted arena should bin nothing, has %u",
          a->free_cells);
    CHECK((a->flags & TVGC_AF_FIT_MODE) == 0, "should be back in bump mode");
    printf("   empty arena retracted %u cells back to bump\n", high_water - a->bump_cell);

    for (int i = 0; i < 10; i++) b[i] = tvgc_bump_alloc(a, 2);
    void* keep1[1] = { b[9] };
    sweep_keeping(a, keep1, 1, 1);
    tvgc_arena_rebuild_bins(a);
    (void)tvgc_scavenge(a, (size_t)-1);
    verify(a, "one survivor at the end");
    CHECK(a->free_cells == 18, "expected one coalesced 18-cell hole, binned %u",
          a->free_cells);
    unsigned cls = tvgc_size_class(18);
    CHECK(a->bins[cls] != TVGC_SC_NIL, "the 18-cell hole is not in bin %u", cls);
    printf("   ok — 9 dead 2-cell blocks became one 18-cell hole\n");
    tvgc_test_arena_free(a);
}

static uint64_t rng_state = 0x2545F4914F6CDD1Dull;
static uint64_t rng(void) {
    rng_state ^= rng_state << 13; rng_state ^= rng_state >> 7; rng_state ^= rng_state << 17;
    return rng_state;
}

static void test_random_churn(void) {
    printf("6. randomised churn, structure checked every round\n");
    tvgc_arena* a = make_arena(0);
    if (!a) { CHECK(0, "alloc"); return; }

    enum { LIVE = 400, ROUNDS = 60 };
    void* live[LIVE];
    memset(live, 0, sizeof live);

    size_t allocs = 0, fits = 0;
    for (int round = 0; round < ROUNDS; round++) {
        for (int i = 0; i < LIVE; i++) {
            if (live[i]) continue;
            size_t cells = 1 + (size_t)(rng() % 40);
            void* p = NULL;
            if (!(a->flags & TVGC_AF_FIT_MODE)) p = tvgc_bump_alloc(a, cells);
            if (!p) { p = tvgc_fit_alloc(a, cells); if (p) fits++; }
            if (!p) {
                p = tvgc_bump_alloc(a, cells);
                if (!p) { a->flags |= TVGC_AF_FIT_MODE; continue; }
            }
            live[i] = p;
            allocs++;
        }
        if (verify(a, "after fill")) break;

        void* keep[LIVE];
        size_t nkeep = 0;
        for (int i = 0; i < LIVE; i++) {
            if (!live[i]) continue;
            if ((rng() % 100) < 55) { live[i] = NULL; continue; }
            keep[nkeep++] = live[i];
        }
        sweep_keeping(a, keep, nkeep, 1);
        tvgc_arena_rebuild_bins(a);
        if (verify(a, "after sweep+rebuild")) break;

        for (size_t i = 0; i < nkeep; i++) {
            if (!tvgc_is_live_start(tvgc_arena_block_bm(a), tvgc_cell_of(keep[i]))) {
                CHECK(0, "round %d: a survivor lost its block bit", round);
                round = ROUNDS;
                break;
            }
        }
    }
    printf("   ok — %zu allocations (%zu from the fit allocator) over %d rounds\n",
           allocs, fits, ROUNDS);
    tvgc_test_arena_free(a);
}

static void test_no_overlap_ever(void) {
    printf("7. no two live blocks ever overlap\n");
    tvgc_arena* a = make_arena(0);
    if (!a) { CHECK(0, "alloc"); return; }

    static uint32_t owner[TVGC_ARENA_CELLS];
    memset(owner, 0, sizeof owner);

    uint32_t id = 0;
    for (int round = 0; round < 12; round++) {
        for (int i = 0; i < 250; i++) {
            size_t cells = 1 + (size_t)(rng() % 12);
            void* p = tvgc_bump_alloc(a, cells);
            if (!p) p = tvgc_fit_alloc(a, cells);
            if (!p) continue;
            id++;
            size_t c0 = tvgc_cell_of(p);
            for (size_t k = 0; k < cells; k++) {
                if (owner[c0 + k] != 0) {
                    CHECK(0, "cell %zu handed to block %u while block %u holds it",
                          c0 + k, id, owner[c0 + k]);
                    return;
                }
                owner[c0 + k] = id;
            }
        }
        sweep_keeping(a, NULL, 0, 1);
        tvgc_arena_rebuild_bins(a);
        memset(owner, 0, sizeof owner);
        if (verify(a, "overlap round")) break;
    }
    printf("   ok — %u blocks placed, no cell issued twice\n", id);
    tvgc_test_arena_free(a);
}

int main(void) {
    printf("Type-V GC — arena and block allocator (arena %zu KB, header %zu B)\n\n",
           TVGC_ARENA_SIZE / 1024, sizeof(tvgc_arena));
    test_init();
    test_bump();
    test_bump_exhaustion();
    test_sweep_then_fit();
    test_coalescing_and_retraction();
    test_random_churn();
    test_no_overlap_ever();
    printf("\n%s\n", failures ? "FAILED" : "All allocator checks passed");
    return failures ? 1 : 0;
}
