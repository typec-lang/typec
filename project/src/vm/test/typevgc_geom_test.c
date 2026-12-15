#include "tvgc_test_arena.h"
#include "../tvgc_geom.h"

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

static void* alloc_arena(void) {
    void* p = NULL;
    p = tvgc_test_arena_alloc(TVGC_ARENA_SIZE, TVGC_ARENA_SIZE);
    if (!p) return NULL;
    memset(p, 0, TVGC_ARENA_SIZE);
    return p;
}

static void test_layout_constants(void) {
    printf("1. layout\n");
    printf("   arena %zu KB, %zu cells, header %zu B, bitmaps 2 x %zu B\n",
           TVGC_ARENA_SIZE / 1024, (size_t)TVGC_ARENA_CELLS,
           (size_t)TVGC_ARENA_HDR, (size_t)TVGC_BM_BYTES);
    printf("   data starts at %zu (cell %zu), %zu usable cells, overhead %.3f%%\n",
           (size_t)TVGC_DATA_OFS, (size_t)TVGC_FIRST_CELL,
           (size_t)TVGC_DATA_CELLS, 100.0 * TVGC_DATA_OFS / TVGC_ARENA_SIZE);

    CHECK(TVGC_BLOCK_BM_OFS >= TVGC_ARENA_HDR, "block bitmap overlaps the header");
    CHECK(TVGC_MARK_BM_OFS >= TVGC_BLOCK_BM_OFS + TVGC_BM_BYTES,
          "mark bitmap overlaps the block bitmap");
    CHECK(TVGC_DATA_OFS >= TVGC_MARK_BM_OFS + TVGC_BM_BYTES,
          "data area overlaps the mark bitmap");
    CHECK(TVGC_DATA_OFS + TVGC_DATA_BYTES == TVGC_ARENA_SIZE,
          "data area does not reach the end of the arena");
    CHECK(TVGC_BM_BYTES * 8 >= TVGC_ARENA_CELLS,
          "bitmap too small to cover every cell (%zu bits for %zu cells)",
          TVGC_BM_BYTES * 8, (size_t)TVGC_ARENA_CELLS);
}

static void test_address_roundtrip(void) {
    printf("2. every cell round-trips address <-> index\n");
    void* a = alloc_arena();
    if (!a) { CHECK(0, "could not allocate an aligned arena"); return; }

    CHECK(((uintptr_t)a & ~TVGC_ARENA_MASK_C) == 0, "arena is not self-aligned");

    for (size_t c = 0; c < TVGC_ARENA_CELLS; c++) {
        void* p = tvgc_cell_addr(a, c);
        if (tvgc_cell_of(p) != c) { CHECK(0, "cell %zu did not round-trip", c); break; }
        if (tvgc_arena_of(p) != a) { CHECK(0, "cell %zu resolved to wrong arena", c); break; }
        void* mid = (uint8_t*)p + TVGC_CELL_BYTES - 1;
        if (tvgc_cell_of(mid) != c) { CHECK(0, "interior of cell %zu resolved wrong", c); break; }
        if (tvgc_arena_of(mid) != a) { CHECK(0, "interior of cell %zu wrong arena", c); break; }
    }
    CHECK(tvgc_arena_of((uint8_t*)a + TVGC_ARENA_SIZE - 1) == a, "last byte escaped the arena");
    CHECK(tvgc_arena_of((uint8_t*)a + TVGC_ARENA_SIZE) != a, "one past the end still resolves here");

    printf("   ok — %zu cells, starts and interiors\n", (size_t)TVGC_ARENA_CELLS);
    tvgc_test_arena_free(a);
}

static void test_bitmap_writes_stay_in_bounds(void) {
    printf("3. bitmap writes stay inside their bitmap\n");
    void* a = alloc_arena();
    if (!a) { CHECK(0, "could not allocate an aligned arena"); return; }

    uint8_t* base = (uint8_t*)a;
    tvgc_bmword* blk = tvgc_block_bm(a);
    tvgc_bmword* mrk = tvgc_mark_bm(a);

    CHECK((uint8_t*)blk == base + TVGC_BLOCK_BM_OFS, "block bitmap accessor disagrees with offset");
    CHECK((uint8_t*)mrk == base + TVGC_MARK_BM_OFS, "mark bitmap accessor disagrees with offset");

    for (size_t c = 0; c < TVGC_ARENA_CELLS; c++) {
        tvgc_bm_set(blk, c);
        tvgc_bm_set(mrk, c);
    }

    for (size_t i = 0; i < TVGC_ARENA_HDR; i++)
        if (base[i] != 0) { CHECK(0, "header byte %zu was written by a bitmap set", i); break; }
    for (size_t i = TVGC_DATA_OFS; i < TVGC_ARENA_SIZE; i++)
        if (base[i] != 0) { CHECK(0, "data byte %zu was written by a bitmap set", i); break; }

    for (size_t c = 0; c < TVGC_ARENA_CELLS; c++) {
        if (!tvgc_bm_test(blk, c) || !tvgc_bm_test(mrk, c)) {
            CHECK(0, "cell %zu bit did not read back", c);
            break;
        }
    }
    printf("   ok — %zu cells set in both bitmaps, header and data untouched\n",
           (size_t)TVGC_ARENA_CELLS);
    tvgc_test_arena_free(a);
}

static void test_metadata_cells_are_inert(void) {
    printf("4. metadata cells sweep to themselves\n");
    void* a = alloc_arena();
    if (!a) { CHECK(0, "could not allocate an aligned arena"); return; }
    tvgc_bmword* blk = tvgc_block_bm(a);
    tvgc_bmword* mrk = tvgc_mark_bm(a);

    for (int major = 0; major <= 1; major++) {
        memset(blk, 0, TVGC_BM_BYTES);
        memset(mrk, 0, TVGC_BM_BYTES);
        size_t freed = tvgc_sweep_words(blk, mrk, TVGC_FIRST_BM_WORD, major);
        CHECK(freed == 0, "major=%d: sweeping metadata words freed %zu cells", major, freed);
        for (size_t w = 0; w < TVGC_FIRST_BM_WORD; w++)
            if (blk[w] || mrk[w]) { CHECK(0, "major=%d: metadata word %zu changed", major, w); break; }
    }
    printf("   ok — %zu metadata words inert under both formulas\n", (size_t)TVGC_FIRST_BM_WORD);
    tvgc_test_arena_free(a);
}

static void test_cells_for(void) {
    printf("5. size -> cell count\n");
    CHECK(tvgc_cells_for(0) == 0, "0 bytes should need 0 cells");
    CHECK(tvgc_cells_for(1) == 1, "1 byte needs 1 cell");
    CHECK(tvgc_cells_for(16) == 1, "16 bytes needs 1 cell");
    CHECK(tvgc_cells_for(17) == 2, "17 bytes needs 2 cells");
    CHECK(tvgc_cells_for(32) == 2, "32 bytes needs 2 cells");
    for (size_t b = 1; b <= 4096; b++) {
        size_t n = tvgc_cells_for(b);
        if (n * TVGC_CELL_BYTES < b) { CHECK(0, "%zu bytes -> %zu cells is too few", b, n); break; }
        if ((n - 1) * TVGC_CELL_BYTES >= b) { CHECK(0, "%zu bytes -> %zu cells is too many", b, n); break; }
    }
    printf("   ok\n");
}

int main(void) {
    printf("Type-V GC — arena geometry (arena %zu KB)\n\n", TVGC_ARENA_SIZE / 1024);
    test_layout_constants();
    test_address_roundtrip();
    test_bitmap_writes_stay_in_bounds();
    test_metadata_cells_are_inert();
    test_cells_for();
    printf("\n%s\n", failures ? "FAILED" : "All geometry checks passed");
    return failures ? 1 : 0;
}
