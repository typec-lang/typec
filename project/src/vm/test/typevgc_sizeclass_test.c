#include "../tvgc_sizeclass.h"

#include <stdio.h>
#include <string.h>

static int failures = 0;

static int tvgc_class_guarantees(unsigned cls, size_t cells) {
    return tvgc_class_min_cells(cls) >= cells;
}

static unsigned tvgc_class_for_guaranteed(size_t cells) {
    unsigned cls = tvgc_size_class(cells);
    if (tvgc_class_guarantees(cls, cells)) return cls;
    return cls + 1u < TVGC_NUM_SIZE_CLASSES ? cls + 1u : TVGC_NUM_SIZE_CLASSES;
}

#define CHECK(cond, ...)                                  \
    do {                                                  \
        if (!(cond)) {                                    \
            printf("  FAIL: ");                           \
            printf(__VA_ARGS__);                          \
            printf("   [%s:%d]\n", __FILE__, __LINE__);   \
            failures++;                                   \
        }                                                 \
    } while (0)

#define MAXCELLS ((size_t)TVGC_DATA_CELLS)

static void test_bounds_agree(void) {
    printf("1. every block size lands in a bin whose bounds contain it\n");
    unsigned worst = 0;
    for (size_t n = 1; n <= MAXCELLS; n++) {
        unsigned cls = tvgc_size_class(n);
        if (cls > worst) worst = cls;
        if (cls >= TVGC_NUM_SIZE_CLASSES) {
            CHECK(0, "%zu cells -> class %u, past the %u bins that exist",
                  n, cls, TVGC_NUM_SIZE_CLASSES);
            return;
        }
        size_t lo = tvgc_class_min_cells(cls), hi = tvgc_class_max_cells(cls);
        if (n < lo || n > hi) {
            CHECK(0, "%zu cells -> class %u, whose range is %zu..%zu", n, cls, lo, hi);
            return;
        }
    }
    printf("   ok — 1..%zu cells, highest class used %u of %u bins\n",
           MAXCELLS, worst, TVGC_NUM_SIZE_CLASSES);
}

static void test_monotonic_and_partitioning(void) {
    printf("2. classes are monotonic and partition the size range\n");
    unsigned prev = tvgc_size_class(1);
    CHECK(prev == 0, "1 cell should be class 0, got %u", prev);
    for (size_t n = 2; n <= MAXCELLS; n++) {
        unsigned cls = tvgc_size_class(n);
        if (cls < prev) { CHECK(0, "class went backwards at %zu cells", n); return; }
        if (cls > prev + 1) { CHECK(0, "class skipped a bin at %zu cells", n); return; }
        prev = cls;
    }
    for (unsigned c = 1; c <= prev; c++) {
        size_t prev_hi = tvgc_class_max_cells(c - 1);
        size_t lo = tvgc_class_min_cells(c);
        if (lo != prev_hi + 1) {
            CHECK(0, "gap or overlap between class %u (..%zu) and %u (%zu..)",
                  c - 1, prev_hi, c, lo);
            return;
        }
    }
    printf("   ok — contiguous, no gaps, no overlaps\n");
}

static void test_exact_regime_is_exact(void) {
    printf("3. the exact regime really is exact\n");
    for (size_t n = 1; n <= TVGC_SC_EXACT; n++) {
        unsigned cls = tvgc_size_class(n);
        CHECK(cls == (unsigned)n - 1, "%zu cells -> class %u, want %zu", n, cls, n - 1);
        CHECK(tvgc_class_min_cells(cls) == n && tvgc_class_max_cells(cls) == n,
              "class %u should hold exactly %zu cells, holds %zu..%zu", cls, n,
              tvgc_class_min_cells(cls), tvgc_class_max_cells(cls));
        CHECK(tvgc_class_guarantees(cls, n), "exact class %u must guarantee %zu cells", cls, n);
    }
    printf("   ok — 1..%u cells are single-size bins\n", TVGC_SC_EXACT);
}

static void test_power_of_two_regime(void) {
    printf("4. the power-of-two regime doubles\n");
    unsigned c = tvgc_size_class(TVGC_SC_EXACT + 1);
    CHECK(c == TVGC_SC_EXACT, "first non-exact class should be %u, got %u", TVGC_SC_EXACT, c);
    for (unsigned cls = TVGC_SC_EXACT; cls < TVGC_NUM_SIZE_CLASSES; cls++) {
        size_t lo = tvgc_class_min_cells(cls), hi = tvgc_class_max_cells(cls);
        if (lo > MAXCELLS) break;
        CHECK(hi == 2 * (lo - 1), "class %u range %zu..%zu is not a doubling", cls, lo, hi);
        CHECK(tvgc_size_class(lo) == cls, "class %u min %zu classifies as %u",
              cls, lo, tvgc_size_class(lo));
        if (hi <= MAXCELLS)
            CHECK(tvgc_size_class(hi) == cls, "class %u max %zu classifies as %u",
                  cls, hi, tvgc_size_class(hi));
    }
    printf("   ok\n");
}

static void test_guarantee_predicate(void) {
    printf("5. the guarantee predicate never lies\n");
    int checked = 0;
    for (size_t n = 1; n <= MAXCELLS; n++) {
        unsigned base = tvgc_size_class(n);
        for (unsigned cls = base; cls < TVGC_NUM_SIZE_CLASSES && cls <= base + 2; cls++) {
            size_t lo = tvgc_class_min_cells(cls);
            if (lo > MAXCELLS) break;
            if (tvgc_class_guarantees(cls, n) && lo < n) {
                CHECK(0, "class %u claims to guarantee %zu cells but can hold %zu",
                      cls, n, lo);
                return;
            }
            checked++;
        }
    }
    for (size_t n = 1; n <= MAXCELLS; n++) {
        unsigned cls = tvgc_class_for_guaranteed(n);
        if (cls >= TVGC_NUM_SIZE_CLASSES) continue;
        if (!tvgc_class_guarantees(cls, n)) {
            CHECK(0, "class_for_guaranteed(%zu) = %u, which does not guarantee it", n, cls);
            return;
        }
    }
    printf("   ok — %d (size, bin) pairs, and the guaranteed-bin helper\n", checked);
}

static void test_nil_sentinel(void) {
    printf("6. the empty-bin sentinel cannot collide with a real cell\n");
    CHECK((size_t)TVGC_SC_NIL < TVGC_FIRST_CELL,
          "sentinel %u is a cell a free block could start at "
          "(first allocatable cell is %zu, arena has %zu cells)",
          (unsigned)TVGC_SC_NIL, (size_t)TVGC_FIRST_CELL, (size_t)TVGC_ARENA_CELLS);
    CHECK(TVGC_FIRST_CELL > 0, "cell 0 must be inside the header");
    printf("   ok — sentinel %u, first allocatable cell %zu, arena has %zu cells\n",
           (unsigned)TVGC_SC_NIL, (size_t)TVGC_FIRST_CELL, (size_t)TVGC_ARENA_CELLS);
}

int main(void) {
    printf("Type-V GC — segregated-fit size classes (arena %zu KB)\n\n",
           TVGC_ARENA_SIZE / 1024);
    test_bounds_agree();
    test_monotonic_and_partitioning();
    test_exact_regime_is_exact();
    test_power_of_two_regime();
    test_guarantee_predicate();
    test_nil_sentinel();
    printf("\n%s\n", failures ? "FAILED" : "All size-class checks passed");
    return failures ? 1 : 0;
}
