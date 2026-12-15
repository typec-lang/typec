#include "../tvgc_core.h"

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

typedef struct { tvgc gc; tvgc_arena* a; void* mem; } fixture;

static void fx_init(fixture* f, int traversable) {
    tvgc_core_init(&f->gc);
    f->mem = tvgc_cage_take();
    if (!f->mem) { f->a = NULL; return; }
    f->a = (tvgc_arena*)f->mem;
    tvgc_arena_init(f->a, &f->gc, traversable);
}

static void fx_free(fixture* f) {
    if (f->a) tvgc_gray_free(f->a);
    tvgc_core_destroy(&f->gc);
    if (f->mem) tvgc_cage_give(f->mem);
}

static void* obj_alloc(fixture* f, size_t cells, int type) {
    void* p = tvgc_bump_alloc(f->a, cells);
    if (!p) return NULL;
    tv_obj_header* h = (tv_obj_header*)p;
    memset(h, 0, sizeof *h);
    h->type = (uint8_t)(type & 0xF);
    h->_gc_gray = tvgc_type_traversable(type) ? 1 : 0;
    return p;
}

static int is_black(fixture* f, void* o) {
    return tvgc_bm_test(tvgc_arena_mark_bm(f->a), tvgc_cell_of(o));
}
static int is_allocated(fixture* f, void* o) {
    return tvgc_bm_test(tvgc_arena_block_bm(f->a), tvgc_cell_of(o));
}
static void mark_black(fixture* f, void* o) {
    tvgc_bm_set(tvgc_arena_mark_bm(f->a), tvgc_cell_of(o));
}
static void sweep(fixture* f, int major) {
    tvgc_sweep_words(tvgc_arena_block_bm(f->a), tvgc_arena_mark_bm(f->a),
                     TVGC_BM_WORDS, major);
}


static void test_header_layout(void) {
    printf("1. the gray bit is where the assembler thinks it is\n");
    int rc = tvgc_hdr_selftest();
    CHECK(rc == 0, "header self-test returned %d "
          "(1 = gray bit not at 0x%X, 2 = type not in the low nibble)", rc, TVGC_GRAY_BIT);
    CHECK(sizeof(tv_obj_header) == 4, "header is %zu bytes", sizeof(tv_obj_header));
    printf("   ok — gray at 0x%X, type in the low nibble, header 4 bytes\n", TVGC_GRAY_BIT);
}

static void test_fast_path(void) {
    printf("2. an already-gray container costs nothing\n");
    fixture f; fx_init(&f, 1);
    if (!f.a) { CHECK(0, "fixture"); return; }

    void* c = obj_alloc(&f, 2, 1);
    CHECK(tvgc_is_gray(c), "a traversable object should be born gray");

    for (int i = 0; i < 100; i++) tvgc_barrier(&f.gc, c);
    CHECK(f.gc.ssb_top == 0, "100 stores into a gray object buffered %u entries",
          f.gc.ssb_top);
    printf("   ok — 100 stores, 0 SSB entries\n");
    fx_free(&f);
}

static void test_slow_path_and_dedup(void) {
    printf("3. a clean container is recorded once, not once per store\n");
    fixture f; fx_init(&f, 1);
    if (!f.a) { CHECK(0, "fixture"); return; }

    void* c = obj_alloc(&f, 2, 1);
    tvgc_clear_gray(c);

    tvgc_barrier(&f.gc, c);
    CHECK(f.gc.ssb_top == 1, "first store buffered %u entries", f.gc.ssb_top);
    CHECK(tvgc_is_gray(c), "the barrier must re-gray the container");

    for (int i = 0; i < 50; i++) tvgc_barrier(&f.gc, c);
    CHECK(f.gc.ssb_top == 1, "50 more stores buffered %u total — not deduplicating",
          f.gc.ssb_top);
    printf("   ok — 51 stores, 1 SSB entry\n");
    fx_free(&f);
}

static void test_overflow_drains(void) {
    printf("4. the SSB drains itself when it fills\n");
    fixture f; fx_init(&f, 1);
    if (!f.a) { CHECK(0, "fixture"); return; }

    const int N = TVGC_SSB_SLOTS * 3 + 7;
    for (int i = 0; i < N; i++) {
        void* o = obj_alloc(&f, 1, 1);
        if (!o) { CHECK(0, "alloc %d", i); break; }
        tvgc_clear_gray(o);
        mark_black(&f, o);
        tvgc_barrier(&f.gc, o);
        CHECK(f.gc.ssb_top < TVGC_SSB_SLOTS, "SSB exceeded its bound at %d", i);
    }
    tvgc_ssb_drain(&f.gc);
    CHECK(f.gc.ssb_dropped == 0, "%u SSB entries were dropped", f.gc.ssb_dropped);
    CHECK(f.a->gray_count == (uint32_t)N,
          "gray stack holds %u of %d dirtied objects", f.a->gray_count, N);
    printf("   ok — %d dirty objects, all reached the gray stack\n", N);
    fx_free(&f);
}

static void test_drain_filters(void) {
    printf("5. the drain keeps black objects and drops the rest\n");
    fixture f; fx_init(&f, 1);
    if (!f.a) { CHECK(0, "fixture"); return; }

    void* black = obj_alloc(&f, 1, 1);
    void* white = obj_alloc(&f, 1, 1);
    void* swept = obj_alloc(&f, 1, 1);
    mark_black(&f, black);

    tvgc_bm_clear(tvgc_arena_block_bm(f.a), tvgc_cell_of(swept));
    tvgc_bm_set(tvgc_arena_mark_bm(f.a), tvgc_cell_of(swept));

    tvgc_clear_gray(black); tvgc_clear_gray(white); tvgc_clear_gray(swept);
    tvgc_barrier(&f.gc, black);
    tvgc_barrier(&f.gc, white);
    tvgc_barrier(&f.gc, swept);
    CHECK(f.gc.ssb_top == 3, "expected 3 buffered, got %u", f.gc.ssb_top);

    tvgc_ssb_drain(&f.gc);
    CHECK(f.a->gray_count == 1, "gray stack holds %u, expected only the black one",
          f.a->gray_count);
    if (f.a->gray_count == 1)
        CHECK(f.a->gray_stack[0] == (uint16_t)tvgc_cell_of(black),
              "the wrong object reached the gray stack");
    CHECK((f.a->flags & TVGC_AF_IN_GRAY_Q) != 0, "arena should be queued");
    printf("   ok — black kept, white dropped, swept cell not dereferenced\n");
    fx_free(&f);
}


static void minor_cycle(fixture* f, void* container, void* child) {
    f->gc.state = TVGC_PHASE_MARK;
    f->gc.is_major = 0;
    tvgc_ssb_drain(&f->gc);

    for (tvgc_arena* a; (a = tvgc_gq_pop(&f->gc.gray_q)) != NULL; ) {
        while (a->gray_count > 0) {
            uint16_t cell = tvgc_gray_pop(a);
            void* obj = tvgc_arena_cell(a, cell);
            tvgc_clear_gray(obj);
            if (obj == container && child) mark_black(f, child);
        }
    }

    f->gc.state = TVGC_PHASE_SWEEP;
    sweep(f, 0);
    f->gc.state = TVGC_PHASE_PAUSE;
}

static void test_remembered_set(void) {
    printf("6. a young object stored into an OLD container survives a minor GC\n");

    for (int with_barrier = 0; with_barrier <= 1; with_barrier++) {
        fixture f; fx_init(&f, 1);
        if (!f.a) { CHECK(0, "fixture"); return; }

        void* container = obj_alloc(&f, 2, 1);
        mark_black(&f, container);
        tvgc_clear_gray(container);
        sweep(&f, 0);
        CHECK(is_black(&f, container), "the container should still be black");
        CHECK(!tvgc_is_gray(container), "an established object is not gray");

        void* young = obj_alloc(&f, 1, 0);
        CHECK(!is_black(&f, young), "a newly allocated object must be white");

        if (with_barrier) tvgc_barrier(&f.gc, container);

        minor_cycle(&f, container, young);

        int survived = is_allocated(&f, young);
        if (with_barrier) {
            CHECK(survived, "THE YOUNG OBJECT WAS COLLECTED WHILE REACHABLE — "
                            "the barrier did not make the next minor cycle "
                            "re-traverse its old container");
            CHECK(is_black(&f, young), "the survivor should be black after a minor sweep");
            printf("   with barrier:    young object survived%s\n",
                   survived ? "" : " -- NO");
        } else {
            CHECK(!survived, "the young object survived even WITHOUT the barrier — "
                             "this test cannot distinguish a working barrier from "
                             "a broken one");
            printf("   without barrier: young object collected (control holds)\n");
        }
        fx_free(&f);
    }
    printf("   ok — the gray queue is the remembered set, and it is load-bearing\n");
}

static void test_queue_survives_cycle_boundary(void) {
    printf("7. the gray queue is NOT cleared between cycles\n");
    fixture f; fx_init(&f, 1);
    if (!f.a) { CHECK(0, "fixture"); return; }

    void* c = obj_alloc(&f, 1, 1);
    mark_black(&f, c);
    tvgc_clear_gray(c);

    f.gc.state = TVGC_PHASE_PAUSE;
    tvgc_barrier(&f.gc, c);
    tvgc_ssb_drain(&f.gc);
    CHECK(!tvgc_gq_empty(&f.gc.gray_q), "the drain should have queued the arena");

    f.gc.state = TVGC_PHASE_MARK;
    CHECK(!tvgc_gq_empty(&f.gc.gray_q),
          "entering MARK emptied the gray queue — the remembered set is gone");
    CHECK(f.a->gray_count == 1, "the gray stack lost its entry");
    printf("   ok — the pause-time record is still there when marking begins\n");
    fx_free(&f);
}

int main(void) {
    printf("Type-V GC — write barrier and sequential store buffer\n\n");
    test_header_layout();
    test_fast_path();
    test_slow_path_and_dedup();
    test_overflow_drains();
    test_drain_filters();
    test_remembered_set();
    test_queue_survives_cycle_boundary();
    printf("\n%s\n", failures ? "FAILED" : "All barrier checks passed");
    return failures ? 1 : 0;
}
