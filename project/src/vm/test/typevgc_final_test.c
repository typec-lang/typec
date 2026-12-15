#include "../tvgc_core.h"
#include "../tvgc.h"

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

#define KIDS 4
#define TYPE_NODE 1
#define TYPE_LEAF 0

typedef struct { tv_obj_header h; uint32_t id; void* kids[KIDS]; } node;

static void* roots_v[16];
static int   nroots;

static void*    finalized[64];
static int      nfinalized;
static uint32_t finalized_id[64];

static void*  weak[64];
static int    nweak;
static int    weak_dropped;
static int    weak_ran_before_finalizers;
static int    finalizers_ran;

static void cb_traverse(tvgc* gc, void* obj) {
    node* n = (node*)obj;
    if (n->h.type != TYPE_NODE) return;
    for (int k = 0; k < KIDS; k++) tvgc_mark(gc, n->kids[k]);
}
static void cb_roots(tvgc* gc, void* ctx) {
    (void)ctx;
    for (int i = 0; i < nroots; i++) tvgc_mark(gc, roots_v[i]);
}

static void cb_finalize(tvgc* gc, void* obj) {
    (void)gc;
    finalizers_ran++;
    if (nfinalized < 64) {
        finalized[nfinalized] = obj;
        finalized_id[nfinalized] = ((node*)obj)->id;
        nfinalized++;
    }
}

static void cb_before_sweep(tvgc* gc, void* ctx) {
    (void)ctx;
    if (finalizers_ran == 0) weak_ran_before_finalizers = 1;
    int out = 0;
    for (int i = 0; i < nweak; i++) {
        if (tvgc_is_dead(gc, weak[i])) { weak_dropped++; continue; }
        weak[out++] = weak[i];
    }
    nweak = out;
}

static void setup(tvgc* gc) {
    tvgc_core_init(gc);
    gc->traverse = cb_traverse;
    gc->scan_roots = cb_roots;
    gc->finalize = cb_finalize;
    gc->before_sweep = cb_before_sweep;
    nroots = nfinalized = nweak = 0;
    weak_dropped = finalizers_ran = weak_ran_before_finalizers = 0;
}

static void teardown(tvgc* gc) {
    for (uint32_t i = 0; i < gc->arena_count; i++) {
        tvgc_gray_free(gc->arenas[i]);
        tvgc_arena_unmap(gc->arenas[i]);
    }
    free(gc->arenas);
    gc->arenas = NULL; gc->arena_count = gc->arena_cap = 0;
    gc->cur_trav = gc->cur_notrav = NULL;
    gc->gray_q.size = 0;
    tvgc_core_destroy(gc);
}

static void* mk(tvgc* gc, int type, uint32_t id) {
    void* p = tvgc_alloc(gc, sizeof(node), type);
    if (!p) return NULL;
    node* n = (node*)p;
    n->id = id;
    for (int k = 0; k < KIDS; k++) n->kids[k] = NULL;
    return p;
}

static int alive(tvgc* gc, void* p) {
    tvgc_arena* a = tvgc_resolve(gc, p);
    if (!a) return 0;
    size_t c = tvgc_cell_of(p);
    return c < a->bump_cell && tvgc_bm_test(tvgc_arena_block_bm(a), c);
}


static void test_immortal_survives(void) {
    printf("1. an immortal survives with nothing pointing at it\n");
    tvgc gc; setup(&gc);

    void* shared = mk(&gc, TYPE_NODE, 7);
    void* child  = mk(&gc, TYPE_NODE, 8);
    tvgc_barrier(&gc, shared);
    ((node*)shared)->kids[0] = child;

    tvgc_note_immortal(&gc, shared);

    for (int i = 0; i < 4; i++) { gc.is_major = 1; tvgc_collect_now(&gc); }

    CHECK(alive(&gc, shared), "the immortal was collected");
    CHECK(alive(&gc, child),
          "the immortal survived but its child did not — an immortal must be a "
          "ROOT, not merely an exempt block");
    printf("   ok — immortal and its child both survived 4 major cycles\n");
    teardown(&gc);
}

static void test_immortal_revoked(void) {
    printf("2. revoking immortality lets the object go\n");
    tvgc gc; setup(&gc);

    void* w = mk(&gc, TYPE_NODE, 9);
    tvgc_note_immortal(&gc, w);
    gc.is_major = 1; tvgc_collect_now(&gc);
    CHECK(alive(&gc, w), "immortal collected while flagged");
    CHECK(gc.imm_count == 1, "immortal list holds %u, expected 1", gc.imm_count);

    atomic_store_explicit(&((tv_obj_header*)w)->_gc_immortal, 0,
                          memory_order_relaxed);

    for (int i = 0; i < 3; i++) { gc.is_major = 1; tvgc_collect_now(&gc); }
    CHECK(!alive(&gc, w), "a revoked immortal was still kept alive — the list "
                          "is being trusted over the flag");
    CHECK(gc.imm_count == 0, "revoked entry not dropped from the list (%u left)",
          gc.imm_count);
    printf("   ok — collected after revocation, list compacted\n");
    teardown(&gc);
}

static void test_finalizers(void) {
    printf("3. finalizers run once, for the dead only, on intact objects\n");
    tvgc gc; setup(&gc);

    void* keep = mk(&gc, TYPE_NODE, 100);
    roots_v[nroots++] = keep;
    tvgc_register_finalizer(&gc, keep);

    void* dead[5];
    for (int i = 0; i < 5; i++) {
        dead[i] = mk(&gc, TYPE_NODE, 200u + (uint32_t)i);
        tvgc_register_finalizer(&gc, dead[i]);
    }
    CHECK(gc.fin_count == 6, "registered %u, expected 6", gc.fin_count);

    gc.is_major = 1; tvgc_collect_now(&gc);

    CHECK(nfinalized == 5, "%d finalizers ran, expected 5", nfinalized);
    for (int i = 0; i < nfinalized; i++) {
        CHECK(finalized[i] != keep, "a finalizer ran for a LIVE object");
        CHECK(finalized_id[i] >= 200 && finalized_id[i] < 205,
              "finalizer saw id %u — the body was not intact", finalized_id[i]);
    }
    CHECK(gc.fin_count == 1, "%u still registered, expected only the survivor",
          gc.fin_count);

    int before = nfinalized;
    for (int i = 0; i < 3; i++) { gc.is_major = 1; tvgc_collect_now(&gc); }
    CHECK(nfinalized == before, "%d extra finalizer runs — entries not removed",
          nfinalized - before);
    printf("   ok — 5 of 6 finalized, ids intact, none run twice\n");
    teardown(&gc);
}

static void test_weak_before_finalizers(void) {
    printf("4. weak tables are swept before finalizers, on live memory\n");
    tvgc gc; setup(&gc);

    void* keep = mk(&gc, TYPE_NODE, 300);
    roots_v[nroots++] = keep;
    weak[nweak++] = keep;

    for (int i = 0; i < 7; i++) {
        void* s = mk(&gc, TYPE_LEAF, 400u + (uint32_t)i);
        weak[nweak++] = s;
        tvgc_register_finalizer(&gc, s);
    }

    gc.is_major = 1; tvgc_collect_now(&gc);

    CHECK(weak_dropped == 7, "weak table dropped %d entries, expected 7", weak_dropped);
    CHECK(nweak == 1, "weak table holds %d entries, expected only the live one", nweak);
    CHECK(weak_ran_before_finalizers,
          "the weak sweep ran AFTER finalizers — a weak table could hand out a "
          "pointer to an object whose finalizer already released what it owned");
    printf("   ok — 7 dead entries unlinked, before any finalizer ran\n");
    teardown(&gc);
}

static void test_is_dead_accuracy(void) {
    printf("5. is_dead is exact, including on already-free cells\n");
    tvgc gc; setup(&gc);

    void* live = mk(&gc, TYPE_NODE, 500);
    roots_v[nroots++] = live;
    void* dead = mk(&gc, TYPE_NODE, 501);

    gc.is_major = 1;
    tvgc_cycle_begin(&gc);
    while (tvgc_mark_step(&gc, 4096) > 0) { }

    CHECK(tvgc_is_marked(&gc, live), "the reachable object is not marked");
    CHECK(!tvgc_is_marked(&gc, dead), "the unreachable object is marked");
    CHECK(!tvgc_is_dead(&gc, live), "a reachable object reported dead");
    CHECK(tvgc_is_dead(&gc, dead), "an unreachable object not reported dead");

    tvgc_cycle_to_sweep(&gc);
    while (tvgc_sweep_step(&gc, 64) > 0) { }
    tvgc_cycle_end(&gc);

    CHECK(!tvgc_is_dead(&gc, dead), "a freed cell still reports 'dead' — the "
                                    "block bit is not being checked first");
    CHECK(!alive(&gc, dead), "the unreachable object was not freed");
    CHECK(alive(&gc, live), "the reachable object was freed");
    printf("   ok\n");
    teardown(&gc);
}

static void test_reclaimed_entry_drops(void) {
    printf("6. a reclaimed object's finalizer entry leaves the list\n");
    tvgc gc; setup(&gc);

    void* gone = mk(&gc, TYPE_NODE, 600);
    tvgc_register_finalizer(&gc, gone);
    CHECK(gc.fin_count == 1, "registered %u, expected 1", gc.fin_count);

    /* hand the cell back by hand: a free block start is block 0, mark 1 */
    tvgc_arena* a = tvgc_resolve(&gc, gone);
    size_t cell = tvgc_cell_of(gone);
    tvgc_bm_clear(tvgc_arena_block_bm(a), cell);
    tvgc_bm_set(tvgc_arena_mark_bm(a), cell);

    int before = nfinalized;
    size_t ran = tvgc_run_finalizers(&gc);
    CHECK(ran == 0 && nfinalized == before,
          "a finalizer ran for reclaimed storage");
    CHECK(gc.fin_count == 0,
          "the reclaimed entry is still on the list (%u) — it would hold its "
          "slot for the life of the process", gc.fin_count);
    printf("   ok — dropped without running\n");
    teardown(&gc);
}

static void test_push_failure_leaves_no_half_pin(void) {
#ifndef TVGC_VERIFY
    printf("7. list-growth failure — skipped, TVGC_VERIFY is off in this build\n");
#else
    printf("7. a failed list push leaves no half-pin behind\n");
    tvgc gc; setup(&gc);

    void* obj = mk(&gc, TYPE_NODE, 700);
    uint32_t overflow_before = gc.gray_overflow;

    tvgc_final_fail_pushes = 1;
    int noted = tvgc_note_immortal(&gc, obj);
    tvgc_final_fail_pushes = 0;

    CHECK(!noted, "a refused pin reported success");
    CHECK(gc.imm_count == 0, "the failed push still listed %u immortals",
          gc.imm_count);
    CHECK(!atomic_load_explicit(&((tv_obj_header*)obj)->_gc_immortal,
                                memory_order_relaxed),
          "the immortal flag survived a failed push — flagged but unlisted is "
          "the state the scan cannot see");
    CHECK(gc.gray_overflow == overflow_before,
          "the failure leaked into gray_overflow, which recovery zeroes");

    gc.is_major = 1; tvgc_collect_now(&gc);
    CHECK(!alive(&gc, obj), "the refused pin still kept the object alive");

    void* fin = mk(&gc, TYPE_NODE, 701);
    tvgc_final_fail_pushes = 1;
    int registered = tvgc_register_finalizer(&gc, fin);
    tvgc_final_fail_pushes = 0;
    CHECK(!registered, "a refused finalizer entry reported success");
    CHECK(gc.fin_count == 0, "the failed push still listed %u finalizers",
          gc.fin_count);
    CHECK(gc.gray_overflow == overflow_before,
          "the finalizer failure leaked into gray_overflow");

    void* again = mk(&gc, TYPE_NODE, 702);
    tvgc_note_immortal(&gc, again);
    CHECK(gc.imm_count == 1, "a later pin failed (%u listed)", gc.imm_count);
    gc.is_major = 1; tvgc_collect_now(&gc);
    CHECK(alive(&gc, again), "the later pin did not hold");

    printf("   ok — refusal is clean, the counter untouched, later pins work\n");
    teardown(&gc);
#endif
}

static void test_run_all_at_teardown(void) {
    printf("8. the teardown walk finalizes every entry, live or dead\n");
    tvgc gc; setup(&gc);

    void* live = mk(&gc, TYPE_NODE, 800);
    roots_v[nroots++] = live;
    tvgc_register_finalizer(&gc, live);
    tvgc_note_immortal(&gc, live);

    void* dead1 = mk(&gc, TYPE_NODE, 801);
    void* dead2 = mk(&gc, TYPE_NODE, 802);
    tvgc_register_finalizer(&gc, dead1);
    tvgc_register_finalizer(&gc, dead2);
    CHECK(gc.fin_count == 3, "registered %u, expected 3", gc.fin_count);

    int before = nfinalized;
    size_t ran = tvgc_run_finalizers_all(&gc);
    CHECK(ran == 3, "the walk ran %zu finalizers, expected all 3", ran);
    CHECK(nfinalized - before == 3, "%d callbacks fired, expected 3",
          nfinalized - before);
    CHECK(gc.fin_count == 0, "%u entries left after the walk", gc.fin_count);

    int found_live = 0;
    for (int i = before; i < nfinalized; i++)
        if (finalized[i] == live) found_live = 1;
    CHECK(found_live, "the rooted, immortal entry was skipped — at teardown "
                      "everything dies, liveness must not be consulted");
    printf("   ok — all three finalized, list emptied\n");
    teardown(&gc);
}

static void test_payload_cache_drained(void) {
    printf("9. the payload cache is released when the heap dies\n");
    tvgc gc; setup(&gc);

    int small = tv_arr_cache_class(64);
    int large = tv_arr_cache_class(256);

    /* return three payloads the way a finalizer returns them */
    void* a = tv_arr_data_alloc(&gc, 64);
    void* b = tv_arr_data_alloc(&gc, 64);
    void* c = tv_arr_data_alloc(&gc, 256);
    tv_arr_data_free(&gc, a, 64);
    tv_arr_data_free(&gc, b, 64);
    tv_arr_data_free(&gc, c, 256);

    CHECK(gc.arr_data_cache[small].count == 2,
          "the cache holds %u blocks of 64 bytes, expected 2",
          gc.arr_data_cache[small].count);
    CHECK(gc.arr_data_cache[large].count == 1,
          "the cache holds %u blocks of 256 bytes, expected 1",
          gc.arr_data_cache[large].count);

    teardown(&gc);

    CHECK(gc.arr_data_cache[small].count == 0 && gc.arr_data_cache[small].head == NULL,
          "%u blocks of 64 bytes outlived the heap — the cache is the only "
          "thing holding them", gc.arr_data_cache[small].count);
    CHECK(gc.arr_data_cache[large].count == 0 && gc.arr_data_cache[large].head == NULL,
          "%u blocks of 256 bytes outlived the heap",
          gc.arr_data_cache[large].count);
    printf("   ok — cached blocks released, both classes empty\n");
}

int main(void) {
    printf("Type-V GC — immortals, finalizers, weak tables\n\n");
    test_immortal_survives();
    test_immortal_revoked();
    test_finalizers();
    test_weak_before_finalizers();
    test_is_dead_accuracy();
    test_reclaimed_entry_drops();
    test_push_failure_leaves_no_half_pin();
    test_run_all_at_teardown();
    test_payload_cache_drained();
    printf("\n%s\n", failures ? "FAILED" : "All finalization checks passed");
    return failures ? 1 : 0;
}
