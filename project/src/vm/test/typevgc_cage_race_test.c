/* Two TSan regressions. Scenario 1: growers advance both frontiers
   while a prober classifies. Scenario 2: a foreign resolver races
   an arena's magic and owner through its whole lifecycle. */
#include "../tvgc_core.h"

#include "tv_thread.h"
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>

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

#define CAGE_TAKES  512
#define HUGE_ALLOCS 64

static void* taken[CAGE_TAKES];
static void* huge_ptrs[HUGE_ALLOCS];
static tvgc_huge_table huge_tbl;
static atomic_int growers_done;
static volatile unsigned long sink;

static void* grow_cage(void* arg) {
    (void)arg;
    for (int i = 0; i < CAGE_TAKES; i++) {
        taken[i] = tvgc_cage_take();
        if ((i & 15) == 15) tv_thread_yield();
    }
    atomic_fetch_add_explicit(&growers_done, 1, memory_order_relaxed);
    return NULL;
}

static void* grow_huge(void* arg) {
    (void)arg;
    for (int i = 0; i < HUGE_ALLOCS; i++) {
        huge_ptrs[i] = tvgc_huge_alloc(&huge_tbl, &huge_tbl,
                                       TVGC_ARENA_SIZE + 1, 0);
        if ((i & 7) == 7) tv_thread_yield();
    }
    atomic_fetch_add_explicit(&growers_done, 1, memory_order_relaxed);
    return NULL;
}

static void* probe(void* arg) {
    (void)arg;
    int   local = 0;
    void* heap  = malloc(64);
    const void* probes[4];
    probes[0] = &local;
    probes[1] = heap;
    probes[2] = (void*)(uintptr_t)0x1000;
    probes[3] = (void*)&probe;

    unsigned long n = 0;
    while (atomic_load_explicit(&growers_done, memory_order_relaxed) < 2) {
        for (int i = 0; i < 4; i++) {
            n += (unsigned long)tvgc_in_cage(probes[i]);
            n += (unsigned long)tvgc_in_huge(probes[i]);
        }
    }
    sink = n;
    free(heap);
    return NULL;
}

#define CYCLE_ROUNDS 4000

static tvgc res_gc;
static tvgc own_gc;
static _Atomic(void*) cycled_arena;
static atomic_int cycler_done;
static volatile unsigned long res_sink;

static void* cycle_arena(void* arg) {
    (void)arg;
    for (int i = 0; i < CYCLE_ROUNDS; i++) {
        void* a = tvgc_cage_take();
        if (!a) break;
        tvgc_arena_init((tvgc_arena*)a, &own_gc, 1);
        tvgc_adopt_arena(&own_gc, (tvgc_arena*)a);
        if (i == 0)
            atomic_store_explicit(&cycled_arena, a, memory_order_release);
        tvgc_release_arena(&own_gc, (tvgc_arena*)a);
        tvgc_cage_give(a);
        if ((i & 63) == 63) tv_thread_yield();
    }
    atomic_fetch_add_explicit(&cycler_done, 1, memory_order_relaxed);
    return NULL;
}

static void* resolve_probe(void* arg) {
    (void)arg;
    void* base;
    while (!(base = atomic_load_explicit(&cycled_arena, memory_order_acquire)))
        tv_thread_yield();
    const void* inside = (const char*)base + TVGC_DATA_OFS;
    const void* header = (const char*)base + 8;
    unsigned long n = 0;
    while (atomic_load_explicit(&cycler_done, memory_order_relaxed) < 1) {
        n += (unsigned long)(tvgc_resolve(&res_gc, inside) != NULL);
        n += (unsigned long)(tvgc_resolve(&res_gc, header) != NULL);
    }
    res_sink = n;
    return NULL;
}

static void test_resolve_vs_lifecycle(void) {
    printf("2. a foreign resolver races an arena through its whole lifecycle\n");
    tvgc_core_init(&res_gc);
    tvgc_core_init(&own_gc);

    tv_thread_t tc2, tp2;
    tv_thread_create(&tp2, resolve_probe, NULL, 0);
    tv_thread_create(&tc2, cycle_arena, NULL, 0);
    tv_thread_join(tc2, NULL);
    tv_thread_join(tp2, NULL);

    CHECK(res_sink == 0,
          "%lu foreign resolves claimed ownership of another collector's "
          "arena mid-lifecycle", res_sink);

    free(own_gc.arenas);
    own_gc.arenas = NULL; own_gc.arena_count = own_gc.arena_cap = 0;
    tvgc_core_destroy(&own_gc);
    tvgc_core_destroy(&res_gc);
    printf("   ok — %d lifecycle rounds, every foreign resolve rejected\n",
           CYCLE_ROUNDS);
}

int main(void) {
    printf("Type-V GC — frontier growth vs concurrent classification\n\n");
    printf("1. growers advance both spans while a prober classifies\n");
    CHECK(tvgc_cage_init(CAGE_TAKES + 64) == 0, "cage init failed");
    CHECK(tvgc_huge_init(HUGE_ALLOCS * 2 + 16) == 0, "huge init failed");

    tv_thread_t tc, th, tp;
    tv_thread_create(&tp, probe, NULL, 0);
    tv_thread_create(&tc, grow_cage, NULL, 0);
    tv_thread_create(&th, grow_huge, NULL, 0);
    tv_thread_join(tc, NULL);
    tv_thread_join(th, NULL);
    tv_thread_join(tp, NULL);

    for (int i = 0; i < CAGE_TAKES; i++) {
        CHECK(taken[i] != NULL, "cage take %d failed", i);
        if (taken[i]) CHECK(tvgc_in_cage(taken[i]),
                            "arena %d not classified in-cage after growth", i);
    }
    for (int i = 0; i < HUGE_ALLOCS; i++) {
        CHECK(huge_ptrs[i] != NULL, "huge alloc %d failed", i);
        if (huge_ptrs[i]) CHECK(tvgc_in_huge(huge_ptrs[i]),
                                "huge block %d not classified in-huge after growth", i);
    }
    int stack_probe = 0;
    CHECK(!tvgc_in_cage(&stack_probe), "a stack address classified in-cage");
    CHECK(!tvgc_in_huge(&stack_probe), "a stack address classified in-huge");
    CHECK(sink == 0, "%lu non-heap probes classified as heap during growth", sink);
    printf("   ok — %d arenas and %d huge blocks classified after concurrent growth\n",
           CAGE_TAKES, HUGE_ALLOCS);

    for (int i = 0; i < CAGE_TAKES; i++) if (taken[i]) tvgc_cage_give(taken[i]);

    test_resolve_vs_lifecycle();

    tvgc_huge_release_all(&huge_tbl, &huge_tbl);
    tvgc_huge_table_free(&huge_tbl);
    tvgc_cage_destroy();
    tvgc_huge_destroy();
    printf("\n%s\n", failures ? "FAILED" : "All frontier-race checks passed");
    return failures ? 1 : 0;
}
