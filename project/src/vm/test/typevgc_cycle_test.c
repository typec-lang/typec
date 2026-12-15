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


#define KIDS 4
#define TYPE_NODE 1
#define TYPE_LEAF 0

typedef struct node {
    tv_obj_header h;
    uint32_t id;
    void* kids[KIDS];
} node;


#define MAXN 20000
typedef struct { void* addr; int kids[KIDS]; int alive; int trav; } shadow;

static shadow  sh[MAXN];
static int     shn = 0;
static int     roots[64];
static int     nroots = 0;
static int     traversals;

static void reachable_set(char* out) {
    memset(out, 0, (size_t)shn);
    int stack[MAXN], top = 0;
    for (int r = 0; r < nroots; r++) {
        int id = roots[r];
        if (id >= 0 && !out[id]) { out[id] = 1; stack[top++] = id; }
    }
    while (top > 0) {
        int id = stack[--top];
        if (!sh[id].trav) continue;
        for (int k = 0; k < KIDS; k++) {
            int c = sh[id].kids[k];
            if (c >= 0 && !out[c]) { out[c] = 1; stack[top++] = c; }
        }
    }
}

static int is_allocated(tvgc* gc, void* p) {
    tvgc_arena* a = (tvgc_arena*)tvgc_arena_of(p);
    if (!a || a->magic != TVGC_ARENA_MAGIC || a->owner != gc) return 0;
    size_t cell = tvgc_cell_of(p);
    if (cell >= a->bump_cell) return 0;
    return tvgc_bm_test(tvgc_arena_block_bm(a), cell);
}


static void cb_traverse(tvgc* gc, void* obj) {
    traversals++;
    node* n = (node*)obj;
    if (n->h.type != TYPE_NODE) return;
    for (int k = 0; k < KIDS; k++) tvgc_mark(gc, n->kids[k]);
}

static void cb_roots(tvgc* gc, void* ctx) {
    (void)ctx;
    for (int r = 0; r < nroots; r++)
        if (roots[r] >= 0 && sh[roots[r]].alive) tvgc_mark(gc, sh[roots[r]].addr);
}


static void gc_setup(tvgc* gc) {
    tvgc_core_init(gc);
    gc->traverse = cb_traverse;
    gc->scan_roots = cb_roots;
    shn = 0; nroots = 0;
}

static void gc_teardown(tvgc* gc) {
    for (uint32_t i = 0; i < gc->arena_count; i++) {
        tvgc_gray_free(gc->arenas[i]);
        tvgc_arena_unmap(gc->arenas[i]);
    }
    free(gc->arenas);
    gc->arenas = NULL; gc->arena_count = 0; gc->arena_cap = 0;
    gc->cur_trav = gc->cur_notrav = NULL;
    gc->gray_q.size = 0;
    tvgc_core_destroy(gc);
}

static int mk(tvgc* gc, int type) {
    if (shn >= MAXN) return -1;
    void* p = tvgc_alloc(gc, sizeof(node), type);
    if (!p) return -1;
    node* n = (node*)p;
    n->id = (uint32_t)shn;
    for (int k = 0; k < KIDS; k++) n->kids[k] = NULL;
    sh[shn].addr = p; sh[shn].alive = 1;
    sh[shn].trav = tvgc_type_traversable(type);
    for (int k = 0; k < KIDS; k++) sh[shn].kids[k] = -1;
    return shn++;
}

static void link_slot(tvgc* gc, int parent, int slot, int child) {
    if (!sh[parent].trav) {
        printf("  FAIL: test stored a pointer into a non-traversable object\n");
        failures++;
        return;
    }
    node* p = (node*)sh[parent].addr;
    tvgc_barrier(gc, p);
    p->kids[slot] = child >= 0 ? sh[child].addr : NULL;
    sh[parent].kids[slot] = child;
}

static void audit(tvgc* gc, const char* where) {
    static char reach[MAXN];
    reachable_set(reach);
    int leaked = 0, lost = 0;
    for (int i = 0; i < shn; i++) {
        if (!sh[i].alive) continue;
        int alloc = is_allocated(gc, sh[i].addr);
        if (reach[i] && !alloc) {
            if (lost++ == 0)
                printf("  FAIL[%s]: node %d is reachable but was FREED\n", where, i);
        } else if (!reach[i] && alloc) {
            leaked++;
        }
    }
    if (lost) failures++;
    (void)leaked;
}


static void test_survival_and_reclaim(void) {
    printf("1. reachable objects survive; unreachable ones are reclaimed\n");
    tvgc gc; gc_setup(&gc);

    int r = mk(&gc, TYPE_NODE);
    roots[nroots++] = r;
    int prev = r;
    for (int i = 0; i < 200; i++) {
        int c = mk(&gc, TYPE_NODE);
        link_slot(&gc, prev, 0, c);
        prev = c;
    }
    for (int i = 0; i < 800; i++) (void)mk(&gc, TYPE_NODE);

    for (int c = 0; c < 4; c++) {
        gc.is_major = 1;
        tvgc_collect_now(&gc);
        audit(&gc, "major cycles");
    }

    int orphans_alive = 0;
    for (int i = 201; i < shn; i++) if (is_allocated(&gc, sh[i].addr)) orphans_alive++;
    CHECK(orphans_alive == 0, "%d of 800 unreachable nodes were never reclaimed",
          orphans_alive);
    for (int i = 0; i <= 200; i++)
        if (!is_allocated(&gc, sh[i].addr)) { CHECK(0, "chain node %d was freed", i); break; }
    printf("   ok — 201 reachable kept, 800 orphans reclaimed\n");
    gc_teardown(&gc);
}

static void test_minor_skips_old(void) {
    printf("2. a minor cycle does not re-traverse the old live set\n");
    tvgc gc; gc_setup(&gc);

    int r = mk(&gc, TYPE_NODE);
    roots[nroots++] = r;
    int prev = r;
    for (int i = 0; i < 500; i++) {
        int c = mk(&gc, TYPE_NODE);
        link_slot(&gc, prev, 0, c);
        prev = c;
    }

    gc.is_major = 1;
    traversals = 0;
    tvgc_collect_now(&gc);
    int major_work = traversals;

    gc.is_major = 0;
    traversals = 0;
    tvgc_collect_now(&gc);
    int full_work = traversals;

    gc.is_major = 0;
    traversals = 0;
    tvgc_collect_now(&gc);
    int minor_work = traversals;

    printf("   traversals: major %d, full-after-major %d, minor %d\n",
           major_work, full_work, minor_work);
    CHECK(full_work >= 500, "the cycle after a resetting sweep should walk "
          "everything, walked %d", full_work);
    CHECK(minor_work * 10 < full_work,
          "a minor walked %d of %d — it is not skipping the old set",
          minor_work, full_work);
    audit(&gc, "after minors");
    printf("   ok — a minor walks %.1f%% of what a full traversal does\n",
           100.0 * minor_work / (full_work ? full_work : 1));
    gc_teardown(&gc);
}

static void test_barrier_across_minor(void) {
    printf("3. a young object linked into an old one survives a minor\n");
    tvgc gc; gc_setup(&gc);

    int r = mk(&gc, TYPE_NODE);
    roots[nroots++] = r;
    for (int i = 0; i < 100; i++) {
        int c = mk(&gc, TYPE_NODE);
        link_slot(&gc, r, i % KIDS, c);
    }
    gc.is_major = 1; tvgc_collect_now(&gc);
    gc.is_major = 0; tvgc_collect_now(&gc);

    int young = mk(&gc, TYPE_NODE);
    link_slot(&gc, r, 3, young);

    gc.is_major = 0;
    tvgc_collect_now(&gc);
    CHECK(is_allocated(&gc, sh[young].addr),
          "the young object was collected — the barrier did not survive the cycle");
    audit(&gc, "after linking young into old");
    printf("   ok\n");
    gc_teardown(&gc);
}


static uint64_t rs = 0xDEADBEEFCAFEBABEull;
static uint64_t rng(void) { rs ^= rs<<13; rs ^= rs>>7; rs ^= rs<<17; return rs; }

static void test_churn(void) {
    printf("4. randomised churn, reachability audited every cycle\n");
    tvgc gc; gc_setup(&gc);

    for (int i = 0; i < 8; i++) {
        int r = mk(&gc, TYPE_NODE);
        roots[nroots++] = r;
    }

    int minors = 0, majors = 0;
    for (int cycle = 0; cycle < 40; cycle++) {
        for (int i = 0; i < 150 && shn < MAXN - 8; i++) {
            int type = (rng() % 4) ? TYPE_NODE : TYPE_LEAF;
            int c = mk(&gc, type);
            if (c < 0) break;
            int parent = roots[rng() % (uint64_t)nroots];
            for (int hop = 0; hop < 3; hop++) {
                int nxt = sh[parent].kids[rng() % KIDS];
                if (nxt >= 0 && sh[nxt].alive && sh[nxt].trav) parent = nxt; else break;
            }
            link_slot(&gc, parent, (int)(rng() % KIDS), c);
        }
        for (int i = 0; i < 60; i++) {
            int parent = roots[rng() % (uint64_t)nroots];
            for (int hop = 0; hop < 2; hop++) {
                int nxt = sh[parent].kids[rng() % KIDS];
                if (nxt >= 0 && sh[nxt].alive && sh[nxt].trav) parent = nxt; else break;
            }
            link_slot(&gc, parent, (int)(rng() % KIDS), -1);
        }

        tvgc_collect_now(&gc);
        if (gc.is_major) majors++; else minors++;
        audit(&gc, "churn");
        if (failures) break;
    }

    static char reach[MAXN];
    reachable_set(reach);
    int unreachable = 0, still_alloc = 0;
    for (int i = 0; i < shn; i++) {
        if (reach[i]) continue;
        unreachable++;
        if (is_allocated(&gc, sh[i].addr)) still_alloc++;
    }
    printf("   %d nodes, %d unreachable, %d of those still allocated\n",
           shn, unreachable, still_alloc);
    printf("   %d minor cycles, %d major, death-rate EMA %.2f\n",
           minors, majors, gc.young_death_rate);
    CHECK(unreachable > 0, "the workload produced no garbage — test is vacuous");
    CHECK(still_alloc * 2 < unreachable,
          "%d of %d unreachable nodes are still allocated — reclamation is not "
          "keeping up", still_alloc, unreachable);
    CHECK(majors > 0, "no major cycle ran in 40 collections");
    CHECK(minors > 0, "no minor cycle ran in 40 collections");
    printf("   ok\n");
    gc_teardown(&gc);
}


static void test_pacing(void) {
    printf("5. the collector paces itself, with no explicit collections\n");
    tvgc gc; gc_setup(&gc);

    int r = mk(&gc, TYPE_NODE);
    roots[nroots++] = r;
    int ring[64];
    for (int i = 0; i < 64; i++) ring[i] = -1;

    uint32_t peak_arenas = 0;
    for (int i = 0; i < 40000; i++) {
        int c = mk(&gc, (i % 5) ? TYPE_NODE : TYPE_LEAF);
        if (c < 0) { CHECK(0, "shadow exhausted at %d", i); break; }

        int slot = i % 64;
        if (ring[slot] >= 0) sh[ring[slot]].alive = 0;
        ring[slot] = c;
        link_slot(&gc, r, slot % KIDS, c);

        if (gc.arena_count > peak_arenas) peak_arenas = gc.arena_count;

        if (shn > MAXN - 16) {
            for (int k = 0; k < 64; k++) ring[k] = -1;
            nroots = 0; shn = 0;
            r = mk(&gc, TYPE_NODE); roots[nroots++] = r;
        }
    }

    printf("   allocated %llu cells, freed %llu, live estimate %llu\n",
           (unsigned long long)gc.cells_allocated,
           (unsigned long long)gc.cells_freed,
           (unsigned long long)gc.cells_live_est);
    printf("   peak arenas %u (%zu KB each), threshold %llu cells, EMA %.2f\n",
           peak_arenas, TVGC_ARENA_SIZE / 1024,
           (unsigned long long)gc.gc_threshold, gc.young_death_rate);

    CHECK(gc.cells_freed > 0, "nothing was ever collected — pacing never fired");
    CHECK(gc.cells_live_est * 4 < gc.cells_allocated,
          "live estimate %llu against %llu allocated — the collector believes a "
          "bounded live set is most of the heap",
          (unsigned long long)gc.cells_live_est,
          (unsigned long long)gc.cells_allocated);
    CHECK(gc.young_death_rate > 0.5,
          "death rate %.2f for a workload where nearly everything dies",
          gc.young_death_rate);
    CHECK(gc.gray_overflow == 0, "%u gray-stack overflows went unrecovered",
          gc.gray_overflow);
    CHECK(peak_arenas < 64, "heap grew to %u arenas for a 64-object live set",
          peak_arenas);
    printf("   ok — bounded live set kept the heap bounded\n");
    gc_teardown(&gc);
}


static void test_overflow_recovery(void) {
    printf("6. an object marked but never queued is still traversed\n");

    for (int recover = 0; recover <= 1; recover++) {
        tvgc gc; gc_setup(&gc);
        int r = mk(&gc, TYPE_NODE);
        roots[nroots++] = r;
        int child = mk(&gc, TYPE_LEAF);
        link_slot(&gc, r, 0, child);

        tvgc_arena* a = (tvgc_arena*)tvgc_arena_of(sh[r].addr);
        tvgc_arena* ca = (tvgc_arena*)tvgc_arena_of(sh[child].addr);
        tvgc_bm_set(tvgc_arena_mark_bm(a), tvgc_cell_of(sh[r].addr));
        tvgc_set_gray(sh[r].addr);
        tvgc_gray_push(a, (uint16_t)tvgc_cell_of(sh[r].addr));
        gc.gray_overflow = 1;

        CHECK(gc.ssb_top == 0, "fixture drifted: a pending store-buffer entry lets "
                               "the recovery drain re-queue the arena and empty its "
                               "stack, so the clear assertion below stops "
                               "discriminating");

        if (recover) tvgc_recover_overflow(&gc);

        int child_marked = tvgc_bm_test(tvgc_arena_mark_bm(ca),
                                        tvgc_cell_of(sh[child].addr));
        if (recover) {
            CHECK(child_marked, "recovery did not traverse the stranded object — "
                                "its child would be swept while reachable");
            CHECK(gc.gray_overflow == 0, "overflow flag not cleared");
            CHECK(a->gray_count == 0, "recovery left %u stale entries on the "
                                      "stranded arena's gray stack — a later cycle "
                                      "would traverse whatever occupies those cells",
                  a->gray_count);
            printf("   with recovery:    stranded object traversed, child marked, "
                   "stack cleaned\n");
        } else {
            CHECK(!child_marked, "the child was marked without recovery — "
                                 "this test cannot tell the two apart");
            printf("   without recovery: child left white (control holds)\n");
        }
        gc_teardown(&gc);
    }
    printf("   ok\n");
}


typedef struct { tv_obj_header h; uint32_t id; void* kids[KIDS]; char pad[1]; } bignode;

static void test_huge_blocks(void) {
    printf("7. huge blocks collect on the same schedule as everything else\n");
    tvgc gc; gc_setup(&gc);
    gc.sync_cycle_arenas = 0;   /* the schedule under test is the incremental one */
    gc.gc_threshold = TVGC_MIN_THRESHOLD_CELLS;   /* ... at the plain floor, no stagger */
    gc.alloc_trip = (int64_t)gc.gc_threshold;

    size_t huge_bytes = TVGC_HUGE_THRESHOLD + 4096;

    int r = mk(&gc, TYPE_NODE);
    roots[nroots++] = r;

    void* kept = tvgc_alloc(&gc, huge_bytes, TYPE_NODE);
    CHECK(kept != NULL, "huge allocation failed");
#ifdef TVGC_ASAN
    if (kept && !getenv("TVGC_ASAN_NOFILL"))
        CHECK(((uint8_t*)kept)[huge_bytes - 1] == 0xA5,
              "a huge extent was not filled with 0xA5 under ASan");
#endif
    CHECK(tvgc_in_huge(kept), "a huge block landed outside the huge reservation");
    CHECK(!tvgc_in_cage(kept), "a huge block landed in the ARENA cage — its "
                               "first bytes are object data and could be read "
                               "as an arena header");
    CHECK(((uintptr_t)kept & (TVGC_ARENA_SIZE - 1)) == 0, "huge block not arena-aligned");

    sh[shn].addr = kept; sh[shn].alive = 1; sh[shn].trav = 1;
    for (int k = 0; k < KIDS; k++) sh[shn].kids[k] = -1;
    int kept_id = shn++;
    ((bignode*)kept)->id = (uint32_t)kept_id;
    for (int k = 0; k < KIDS; k++) ((bignode*)kept)->kids[k] = NULL;
    link_slot(&gc, r, 0, kept_id);

    void* dead[6];
    for (int i = 0; i < 6; i++) {
        dead[i] = tvgc_alloc(&gc, huge_bytes, TYPE_LEAF);
        CHECK(dead[i] != NULL, "huge allocation %d failed", i);
    }

    size_t live_before = tvgc_huge_live_cells(&gc.huge, &gc);
    CHECK(gc.huge.count == 7, "table holds %u blocks, expected 7", gc.huge.count);

    for (int c = 0; c < 3; c++) { gc.is_major = 1; tvgc_collect_now(&gc); }

    CHECK(tvgc_huge_find(&gc.huge, kept) != NULL,
          "the reachable huge block was freed");
    int dead_left = 0;
    for (int i = 0; i < 6; i++) if (tvgc_huge_find(&gc.huge, dead[i])) dead_left++;
    CHECK(dead_left == 0, "%d of 6 unreachable huge blocks survived", dead_left);

    size_t live_after = tvgc_huge_live_cells(&gc.huge, &gc);
    printf("   %zu cells of huge blocks before, %zu after (7 blocks -> %u)\n",
           live_before, live_after, gc.huge.count);
    CHECK(live_after < live_before, "no huge memory was reclaimed");

    size_t span_before = tvgc_huge_span;
    for (int i = 0; i < 6; i++) {
        void* again = tvgc_alloc(&gc, huge_bytes, TYPE_LEAF);
        CHECK(again != NULL, "huge allocation %d failed after reclamation", i);
        sh[shn].addr = again; sh[shn].alive = 1; sh[shn].trav = 0;
        for (int k = 0; k < KIDS; k++) sh[shn].kids[k] = -1;
        link_slot(&gc, r, i % KIDS, shn);
        shn++;
    }
    CHECK(tvgc_huge_span == span_before,
          "the reservation grew from %zu to %zu instead of reusing the 6 "
          "reclaimed extents", span_before, tvgc_huge_span);

    printf("   ok — reachable kept, unreachable reclaimed, extents reused\n");
    gc_teardown(&gc);
}

static void test_huge_earned_mark_survives(void) {
    printf("huge: a mark EARNED by the birth cycle's traversal survives the next minor\n");
    tvgc gc; gc_setup(&gc);

    int c = mk(&gc, TYPE_NODE);
    roots[nroots++] = c;
    gc.is_major = 1; tvgc_collect_now(&gc);
    gc.is_major = 0; tvgc_collect_now(&gc);

    gc.is_major = 0;
    tvgc_cycle_begin(&gc);
    void* S = tvgc_alloc(&gc, TVGC_HUGE_THRESHOLD + 4096, TYPE_LEAF);
    CHECK(S != NULL, "huge allocation mid-MARK");
    tvgc_huge_ent* e = tvgc_huge_find(&gc.huge, S);
    CHECK(e && e->mark == 1, "MARK-phase huge birth is allocate-black");

    node* cp = (node*)sh[c].addr;
    tvgc_barrier(&gc, cp);
    cp->kids[0] = S;

    while (tvgc_mark_step(&gc, 4096) > 0) { }
    tvgc_cycle_to_sweep(&gc);
    while (tvgc_sweep_step(&gc, 64) > 0) { }
    tvgc_cycle_end(&gc);
    CHECK(tvgc_huge_find(&gc.huge, S) != NULL, "S survives its birth cycle");

    gc.is_major = 0;
    tvgc_collect_now(&gc);
    CHECK(tvgc_huge_find(&gc.huge, S) != NULL,
          "reachable huge block freed by the minor after its birth cycle");

    tvgc_huge_release_all(&gc.huge, &gc);
    gc_teardown(&gc);
}

static void test_huge_container_remembered_set(void) {
    printf("huge: a store into a BLACK HUGE container survives the SSB drain\n");
    tvgc gc; gc_setup(&gc);

    void* H = tvgc_alloc(&gc, TVGC_HUGE_THRESHOLD + sizeof(node), TYPE_NODE);
    CHECK(H != NULL, "huge traversable allocation");
    node* hp = (node*)H;
    hp->id = (uint32_t)shn;
    for (int k = 0; k < KIDS; k++) hp->kids[k] = NULL;
    sh[shn].addr = H; sh[shn].alive = 1; sh[shn].trav = 1;
    for (int k = 0; k < KIDS; k++) sh[shn].kids[k] = -1;
    int h = shn++;
    roots[nroots++] = h;
    gc.is_major = 1; tvgc_collect_now(&gc);
    gc.is_major = 0; tvgc_collect_now(&gc);

    int y = mk(&gc, TYPE_LEAF);
    tvgc_barrier(&gc, H);
    hp->kids[0] = sh[y].addr;
    sh[h].kids[0] = y;

    gc.is_major = 0;
    tvgc_collect_now(&gc);
    tvgc_arena* a = tvgc_resolve(&gc, sh[y].addr);
    CHECK(a && tvgc_bm_test(tvgc_arena_block_bm(a), tvgc_cell_of(sh[y].addr)),
          "young child stored into a black huge container was swept");

    CHECK(!tvgc_is_gray(H), "huge container's gray bit cleared after traversal");
    int y2 = mk(&gc, TYPE_LEAF);
    tvgc_barrier(&gc, H);
    hp->kids[1] = sh[y2].addr;
    sh[h].kids[1] = y2;
    gc.is_major = 0;
    tvgc_collect_now(&gc);
    tvgc_arena* a2 = tvgc_resolve(&gc, sh[y2].addr);
    CHECK(a2 && tvgc_bm_test(tvgc_arena_block_bm(a2), tvgc_cell_of(sh[y2].addr)),
          "SECOND store round into the huge container lost its child (latched gray?)");

    tvgc_huge_release_all(&gc.huge, &gc);
    gc_teardown(&gc);
}

static void test_huge_trav_earned_mark_survives(void) {
    printf("huge: a TRAVERSABLE huge block earning its mark mid-cycle survives the next minor\n");
    tvgc gc; gc_setup(&gc);

    int c = mk(&gc, TYPE_NODE);
    roots[nroots++] = c;
    gc.is_major = 1; tvgc_collect_now(&gc);
    gc.is_major = 0; tvgc_collect_now(&gc);

    gc.is_major = 0;
    tvgc_cycle_begin(&gc);
    void* S = tvgc_alloc(&gc, TVGC_HUGE_THRESHOLD + sizeof(node), TYPE_NODE);
    CHECK(S != NULL, "traversable huge allocation mid-MARK");
    node* sp = (node*)S;
    sp->id = 0xBEEF;
    for (int k = 0; k < KIDS; k++) sp->kids[k] = NULL;
    tvgc_huge_ent* e = tvgc_huge_find(&gc.huge, S);
    CHECK(e && e->mark == 0, "MARK-phase TRAVERSABLE huge birth is white");

    node* cp = (node*)sh[c].addr;
    tvgc_barrier(&gc, cp);
    cp->kids[0] = S;

    while (tvgc_mark_step(&gc, 4096) > 0) { }
    tvgc_cycle_to_sweep(&gc);
    while (tvgc_sweep_step(&gc, 64) > 0) { }
    tvgc_cycle_end(&gc);
    CHECK(tvgc_huge_find(&gc.huge, S) != NULL, "S survives its birth cycle");

    gc.is_major = 0;
    tvgc_collect_now(&gc);
    CHECK(tvgc_huge_find(&gc.huge, S) != NULL,
          "reachable TRAVERSABLE huge block freed by the minor after its birth cycle");

    tvgc_huge_release_all(&gc.huge, &gc);
    gc_teardown(&gc);
}

int main(void) {
    printf("Type-V GC — full cycle against a real object graph\n\n");
    test_survival_and_reclaim();
    test_minor_skips_old();
    test_barrier_across_minor();
    test_churn();
    test_pacing();
    test_overflow_recovery();
    test_huge_blocks();
    test_huge_earned_mark_survives();
    test_huge_trav_earned_mark_survives();
    test_huge_container_remembered_set();
    printf("\n%s\n", failures ? "FAILED" : "All cycle checks passed");
    return failures ? 1 : 0;
}
