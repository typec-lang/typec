#include "../tvgc_core.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static int failures = 0;
static int unmarked_mode;
static int adopt_test(tvgc* gc, tvgc_package* pkg) {
    return unmarked_mode ? tvgc_adopt_unmarked(gc, pkg) : tvgc_adopt(gc, pkg);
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

#define KIDS 4
#define TYPE_NODE 1
#define TYPE_LEAF 0
typedef struct { tv_obj_header h; uint32_t id; void* kids[KIDS]; } node;

typedef struct { tvgc gc; void* roots[16]; int nroots; int finalized; } proc;

static proc* current_for_roots[4];
static int   nprocs;

static void cb_traverse(tvgc* gc, void* obj) {
    node* n = (node*)obj;
    if (n->h.type != TYPE_NODE) return;
    for (int k = 0; k < KIDS; k++) tvgc_mark(gc, n->kids[k]);
}
static void cb_roots(tvgc* gc, void* ctx) {
    proc* p = (proc*)ctx;
    (void)gc;
    for (int i = 0; i < p->nroots; i++) tvgc_mark(gc, p->roots[i]);
}
static void cb_finalize(tvgc* gc, void* obj) {
    (void)obj;
    for (int i = 0; i < nprocs; i++)
        if (&current_for_roots[i]->gc == gc) { current_for_roots[i]->finalized++; return; }
}

static void proc_init(proc* p) {
    memset(p, 0, sizeof *p);
    tvgc_core_init(&p->gc);
    p->gc.traverse = cb_traverse;
    p->gc.scan_roots = cb_roots;
    p->gc.finalize = cb_finalize;
    p->gc.ctx = p;
    if (nprocs < 4) current_for_roots[nprocs++] = p;
}

static void proc_free(proc* p) {
    for (uint32_t i = 0; i < p->gc.arena_count; i++) {
        tvgc_gray_free(p->gc.arenas[i]);
        tvgc_arena_unmap(p->gc.arenas[i]);
    }
    free(p->gc.arenas);
    p->gc.arenas = NULL; p->gc.arena_count = p->gc.arena_cap = 0;
    p->gc.cur_trav = p->gc.cur_notrav = NULL;
    p->gc.gray_q.size = 0;
    tvgc_core_destroy(&p->gc);
}

static void* mk(tvgc* gc, int type, uint32_t id) {
    void* p = tvgc_alloc(gc, sizeof(node), type);
    if (!p) return NULL;
    node* n = (node*)p;
    n->id = id;
    for (int k = 0; k < KIDS; k++) n->kids[k] = NULL;
    return p;
}
static void link_slot(tvgc* gc, void* parent, int slot, void* child) {
    tvgc_barrier(gc, parent);
    ((node*)parent)->kids[slot] = child;
}
static int alive_in(tvgc* gc, void* p) {
    if (tvgc_in_huge(p)) return tvgc_huge_find(&gc->huge, p) != NULL;
    tvgc_arena* a = tvgc_resolve(gc, p);
    if (!a) return 0;
    size_t c = tvgc_cell_of(p);
    return c < a->bump_cell && tvgc_bm_test(tvgc_arena_block_bm(a), c);
}


static void test_retain_only(void) {
    printf("1. retain_only keeps the named closure and nothing else\n");
    proc child; proc_init(&child);

    void* result = mk(&child.gc, TYPE_NODE, 1);
    void* r_kid  = mk(&child.gc, TYPE_NODE, 2);
    void* r_gk   = mk(&child.gc, TYPE_LEAF, 3);
    link_slot(&child.gc, result, 0, r_kid);
    link_slot(&child.gc, r_kid, 0, r_gk);

    void* local = mk(&child.gc, TYPE_NODE, 99);
    child.roots[child.nroots++] = local;
    void* prev = local;
    void* locals[300];
    int nlocal = 0;
    for (int i = 0; i < 300; i++) {
        void* c = mk(&child.gc, TYPE_NODE, 1000u + (uint32_t)i);
        if (!c) break;
        link_slot(&child.gc, prev, i % KIDS, c);
        locals[nlocal++] = c;
        prev = c;
    }

    void* keep[1] = { result };
    tvgc_retain_only(&child.gc, keep, 1);

    CHECK(alive_in(&child.gc, result), "the retained root was freed");
    CHECK(alive_in(&child.gc, r_kid),  "a child of the retained root was freed");
    CHECK(alive_in(&child.gc, r_gk),   "a grandchild of the retained root was freed");

    int survivors = 0;
    for (int i = 0; i < nlocal; i++) if (alive_in(&child.gc, locals[i])) survivors++;
    CHECK(survivors == 0, "%d of %d process-local objects survived retain_only "
                          "-- the whole point is to shrink to the result",
          survivors, nlocal);
    printf("   ok — closure of 3 kept, %d local objects discarded\n", nlocal);
    proc_free(&child);
}

static void test_transfer(void) {
    printf("2. arenas change hands and the parent can collect on them\n");
    proc parent; proc_init(&parent);
    proc child;  proc_init(&child);

    void* pown = mk(&parent.gc, TYPE_NODE, 500);
    parent.roots[parent.nroots++] = pown;
    for (int i = 0; i < 50; i++) link_slot(&parent.gc, pown, i % KIDS, mk(&parent.gc, TYPE_NODE, 600u + (uint32_t)i));

    void* result = mk(&child.gc, TYPE_NODE, 1);
    child.roots[child.nroots++] = result;
    void* chain[40];
    void* prev = result;
    for (int i = 0; i < 40; i++) {
        chain[i] = mk(&child.gc, TYPE_NODE, 100u + (uint32_t)i);
        link_slot(&child.gc, prev, 0, chain[i]);
        prev = chain[i];
    }
    void* big = tvgc_alloc(&child.gc, TVGC_HUGE_THRESHOLD + 64, TYPE_LEAF);
    CHECK(big != NULL, "huge allocation failed");
    link_slot(&child.gc, result, 1, big);
    tvgc_register_finalizer(&child.gc, chain[0]);

    for (int i = 0; i < 200; i++) (void)mk(&child.gc, TYPE_NODE, 9000u + (uint32_t)i);

    void* keep[1] = { result };
    tvgc_retain_only(&child.gc, keep, 1);

    CHECK(alive_in(&child.gc, big), "retain_only freed a huge block reachable "
                                    "from the retained root");
    CHECK(child.gc.fin_count == 1, "%u finalizer entries survived retain_only, "
                                   "expected 1", child.gc.fin_count);
    uint32_t moved_arenas = child.gc.arena_count;

    tvgc_package pkg;
    tvgc_detach(&child.gc, &pkg);

    CHECK(child.gc.arena_count == 0, "the donor kept %u arenas", child.gc.arena_count);
    CHECK(child.gc.cur_trav == NULL && child.gc.cur_notrav == NULL,
          "the donor kept an allocation cursor into memory it gave away");
    CHECK(tvgc_gq_empty(&child.gc.gray_q), "the donor's gray queue still holds arenas");
    CHECK(pkg.arena_count == moved_arenas, "package holds %u of %u arenas",
          pkg.arena_count, moved_arenas);
    CHECK(pkg.huge_count == 1, "package holds %u huge blocks, expected 1", pkg.huge_count);
    CHECK(pkg.fin_count == 1, "package holds %u finalizer entries, expected 1", pkg.fin_count);

    CHECK(adopt_test(&parent.gc, &pkg), "adopt failed");

    CHECK(tvgc_resolve(&parent.gc, result) != NULL,
          "the adopted result does not resolve to the parent");
    CHECK(tvgc_huge_find(&parent.gc.huge, big) != NULL,
          "the adopted huge block is not in the parent's table -- it would be "
          "unmarkable, and freed on the parent's next major cycle");

    parent.roots[parent.nroots++] = result;
    for (int c = 0; c < 6; c++) {
        parent.gc.is_major = (c % 2 == 0);
        tvgc_collect_now(&parent.gc);

        if (!alive_in(&parent.gc, result)) { CHECK(0, "adopted result freed at cycle %d", c); break; }
        if (!alive_in(&parent.gc, big))    { CHECK(0, "adopted huge block freed at cycle %d", c); break; }
        if (!alive_in(&parent.gc, pown))   { CHECK(0, "the parent's OWN data was freed at cycle %d", c); break; }
        int lost = 0;
        for (int i = 0; i < 40; i++) if (!alive_in(&parent.gc, chain[i])) lost++;
        if (lost) { CHECK(0, "%d of 40 adopted chain nodes freed at cycle %d", lost, c); break; }
    }

    char why[2048];
    int v = tvgc_verify(&parent.gc, "post-adopt", why, sizeof why);
    if (v) printf("%s", why);
    CHECK(v == 0, "%d verifier violations after adoption", v);

    printf("   ok — %u arenas, 1 huge block, 41 objects survived 6 parent cycles\n",
           moved_arenas);
    proc_free(&parent);
    proc_free(&child);
}

static void test_donor_reusable(void) {
    printf("3. the emptied donor is safe to reuse\n");
    proc parent; proc_init(&parent);
    proc child;  proc_init(&child);

    void* result = mk(&child.gc, TYPE_NODE, 1);
    child.roots[child.nroots++] = result;
    for (int i = 0; i < 100; i++) (void)mk(&child.gc, TYPE_NODE, 200u + (uint32_t)i);

    void* keep[1] = { result };
    tvgc_retain_only(&child.gc, keep, 1);

    tvgc_package pkg;
    tvgc_detach(&child.gc, &pkg);
    CHECK(adopt_test(&parent.gc, &pkg), "adopt failed");
    parent.roots[parent.nroots++] = result;

    child.nroots = 0;
    void* fresh = mk(&child.gc, TYPE_NODE, 777);
    CHECK(fresh != NULL, "the recycled donor could not allocate");
    child.roots[child.nroots++] = fresh;
    for (int i = 0; i < 300; i++) (void)mk(&child.gc, TYPE_NODE, 800u + (uint32_t)i);

    for (int c = 0; c < 5; c++) {
        child.gc.is_major = 1;
        tvgc_collect_now(&child.gc);
    }
    CHECK(alive_in(&child.gc, fresh), "the recycled donor freed its own new root");
    CHECK(alive_in(&parent.gc, result),
          "the recycled donor's cycles freed memory it had GIVEN AWAY -- it kept "
          "a cursor into transferred arenas");

    char why[2048];
    CHECK(tvgc_verify(&child.gc, "donor", why, sizeof why) == 0, "donor heap: %s", why);
    CHECK(tvgc_verify(&parent.gc, "parent", why, sizeof why) == 0, "parent heap: %s", why);

    printf("   ok — donor allocated and collected 5x without touching the parent's heap\n");
    proc_free(&parent);
    proc_free(&child);
}

static void test_chain_of_adoptions(void) {
    printf("4. a chain of deaths, each adopting the last\n");
    enum { N = 5 };
    proc p[N];
    for (int i = 0; i < N; i++) { nprocs = 0; proc_init(&p[i]); }
    nprocs = 0;
    for (int i = 0; i < N; i++) if (nprocs < 4) current_for_roots[nprocs++] = &p[i];

    void* carried = mk(&p[0].gc, TYPE_NODE, 1);
    p[0].roots[p[0].nroots++] = carried;
    void* tail = carried;
    for (int i = 0; i < 10; i++) {
        void* c = mk(&p[0].gc, TYPE_NODE, 10u + (uint32_t)i);
        link_slot(&p[0].gc, tail, 0, c);
        tail = c;
    }

    for (int i = 0; i + 1 < N; i++) {
        for (int k = 0; k < 80; k++) (void)mk(&p[i].gc, TYPE_NODE, 5000u + (uint32_t)k);

        void* keep[1] = { carried };
        tvgc_retain_only(&p[i].gc, keep, 1);

        tvgc_package pkg;
        tvgc_detach(&p[i].gc, &pkg);
        CHECK(adopt_test(&p[i + 1].gc, &pkg), "adopt %d failed", i);

        p[i + 1].roots[p[i + 1].nroots++] = carried;
        p[i + 1].gc.is_major = 1;
        tvgc_collect_now(&p[i + 1].gc);

        if (!alive_in(&p[i + 1].gc, carried)) {
            CHECK(0, "the carried value was lost at hand-off %d", i);
            break;
        }
    }

    int len = 0;
    node* n = (node*)carried;
    while (n && len < 100) {
        if (!alive_in(&p[N - 1].gc, n)) { CHECK(0, "chain node %d is dead", len); break; }
        n = (node*)n->kids[0];
        len++;
    }
    CHECK(len == 11, "chain is %d long after %d hand-offs, expected 11", len, N - 1);
    printf("   ok — an 11-node graph survived %d successive adoptions\n", N - 1);
    for (int i = 0; i < N; i++) proc_free(&p[i]);
}

static void test_adopt_relists_pins(void) {
    printf("5. adoption keeps the immortal and finalizer lists whole\n");
    proc parent; proc_init(&parent);
    proc child;  proc_init(&child);

    void* pinned = mk(&child.gc, TYPE_NODE, 1);
    void* doomed = mk(&child.gc, TYPE_NODE, 2);
    tvgc_note_immortal(&child.gc, pinned);
    tvgc_register_finalizer(&child.gc, doomed);
    CHECK(child.gc.imm_count == 1, "the donor lists %u immortals, expected 1",
          child.gc.imm_count);

    /* No roots at all: after the hand-off only the pin keeps `pinned` alive. */
    tvgc_package pkg;
    tvgc_detach(&child.gc, &pkg);
    CHECK(pkg.imm_count == 1, "the package carries %u immortals, expected 1",
          pkg.imm_count);
    CHECK(pkg.fin_count == 1, "the package carries %u finalizer entries, expected 1",
          pkg.fin_count);

    CHECK(adopt_test(&parent.gc, &pkg), "adopt failed");

    CHECK(parent.gc.imm_count == 1,
          "the adopter lists %u immortals — the pin was dropped at the hand-off",
          parent.gc.imm_count);
    CHECK(parent.gc.fin_count == 1,
          "the adopter lists %u finalizer entries, expected 1", parent.gc.fin_count);

    for (int c = 0; c < 3; c++) {
        parent.gc.is_major = 1;
        tvgc_collect_now(&parent.gc);
        if (!alive_in(&parent.gc, pinned)) {
            CHECK(0, "the pinned object was swept at the adopter's major %d", c);
            break;
        }
    }

    printf("   ok — pin and finalizer entry both crossed the hand-off\n");
    proc_free(&parent);
    proc_free(&child);
}

static void test_adopt_reserve_refusal(void) {
#ifndef TVGC_VERIFY
    printf("6. adoption refusal — skipped, TVGC_VERIFY is off in this build\n");
#else
    printf("6. a refused adoption leaves both sides untouched\n");
    proc parent; proc_init(&parent);
    proc child;  proc_init(&child);

    void* pinned = mk(&child.gc, TYPE_NODE, 1);
    tvgc_note_immortal(&child.gc, pinned);
    void* doomed = mk(&child.gc, TYPE_NODE, 2);
    tvgc_register_finalizer(&child.gc, doomed);

    tvgc_package pkg;
    tvgc_detach(&child.gc, &pkg);

    uint32_t imm_before = parent.gc.imm_count;
    uint32_t fin_before = parent.gc.fin_count;
    uint32_t arenas_before = parent.gc.arena_count;

    tvgc_final_fail_pushes = 1;
    int adopted = adopt_test(&parent.gc, &pkg);
    tvgc_final_fail_pushes = 0;

    CHECK(!adopted, "adopt claimed success under a refused reservation");
    CHECK(parent.gc.imm_count == imm_before && parent.gc.fin_count == fin_before,
          "the refusal still touched the adopter's lists");
    CHECK(parent.gc.arena_count == arenas_before,
          "the refusal merged arenas anyway (%u -> %u)",
          arenas_before, parent.gc.arena_count);
    CHECK(pkg.imm_count == 1 && pkg.fin_count == 1 && pkg.arena_count > 0,
          "the refused package lost its freight");

    CHECK(adopt_test(&parent.gc, &pkg), "the retry failed");
    CHECK(parent.gc.imm_count == imm_before + 1,
          "the retry did not deliver the pin (%u listed)", parent.gc.imm_count);
    parent.gc.is_major = 1;
    tvgc_collect_now(&parent.gc);
    CHECK(alive_in(&parent.gc, pinned), "the pin did not hold after the retry");

    printf("   ok — refusal fails whole, the retry delivers everything\n");
    proc_free(&parent);
    proc_free(&child);
#endif
}

static void test_retain_only_mid_mark(void) {
    printf("7. retain_only called mid-mark keeps the closure's children\n");
    proc child; proc_init(&child);

    void* result = mk(&child.gc, TYPE_NODE, 1);
    void* r_kid  = mk(&child.gc, TYPE_NODE, 2);
    link_slot(&child.gc, result, 0, r_kid);
    void* local = mk(&child.gc, TYPE_NODE, 99);

    /* Die mid-mark: the root is marked and queued but never traversed, so its
       child carries no mark when the retain arrives. */
    child.roots[child.nroots++] = result;
    child.gc.is_major = 1;
    tvgc_cycle_begin(&child.gc);

    void* keep[1] = { result };
    tvgc_retain_only(&child.gc, keep, 1);

    CHECK(alive_in(&child.gc, result), "the retained root was freed");
    CHECK(alive_in(&child.gc, r_kid),
          "the retained root survived but its child was swept — the stale mark "
          "short-circuited the retain scan");
    CHECK(!alive_in(&child.gc, local),
          "an object outside the closure survived a mid-mark retain");

    char why[2048];
    int v = tvgc_verify(&child.gc, "mid-mark-retain", why, sizeof why);
    if (v) printf("%s", why);
    CHECK(v == 0, "%d verifier violations after the mid-mark retain", v);

    printf("   ok — closure intact, everything else gone\n");
    proc_free(&child);
}

static void test_retain_only_post_minor(void) {
    printf("8. retain_only after a minor sweep prunes the stale-marked heap\n");
    proc child; proc_init(&child);

    void* result = mk(&child.gc, TYPE_NODE, 1);
    void* r_kid  = mk(&child.gc, TYPE_NODE, 2);
    link_slot(&child.gc, result, 0, r_kid);
    enum { NLOCAL = 40 };
    void* locals[NLOCAL];
    for (int i = 0; i < NLOCAL; i++) {
        locals[i] = mk(&child.gc, TYPE_NODE, 100u + (uint32_t)i);
        child.roots[child.nroots % 16] = locals[i];
    }

    /* One completed minor with everything rooted: mark' = block|mark leaves
       every survivor black. Then the roots drop and the process "dies". */
    child.nroots = 0;
    child.roots[child.nroots++] = result;
    for (int i = 0; i < NLOCAL && child.nroots < 15; i++)
        child.roots[child.nroots++] = locals[i];
    child.gc.is_major = 0;
    tvgc_collect_now(&child.gc);

    void* keep[1] = { result };
    tvgc_retain_only(&child.gc, keep, 1);

    CHECK(alive_in(&child.gc, result), "the retained root was freed");
    CHECK(alive_in(&child.gc, r_kid), "the retained root's child was freed");
    int survivors = 0;
    for (int i = 0; i < NLOCAL; i++)
        if (alive_in(&child.gc, locals[i])) survivors++;
    CHECK(survivors == 0,
          "%d of %d minor-blackened locals survived the retain — the stale "
          "marks were trusted", survivors, NLOCAL);

    printf("   ok — %d stale-marked locals pruned, closure kept\n", NLOCAL);
    proc_free(&child);
}

static void test_retain_only_keeps_free_map(void) {
    printf("9. the retain wipe keeps the free-block map\n");
    proc child; proc_init(&child);

    /* The arena's first usable cell becomes a free-block start: the first
       allocation dies at a major, leaving (block 0, mark 1) at FIRST_CELL. */
    void* first = mk(&child.gc, TYPE_NODE, 1);
    void* result = mk(&child.gc, TYPE_NODE, 2);
    (void)first;
    child.roots[child.nroots++] = result;
    child.gc.is_major = 1;
    tvgc_collect_now(&child.gc);

    void* keep[1] = { result };
    tvgc_retain_only(&child.gc, keep, 1);

    CHECK(alive_in(&child.gc, result), "the retained root was freed");
    char why[2048];
    int v = tvgc_verify(&child.gc, "post-retain-firstcell", why, sizeof why);
    if (v) printf("%s", why);
    CHECK(v == 0, "%d verifier violations — the wipe erased the free map "
                  "(the first free-block start has no block before it)", v);

    printf("   ok — free starts survive the wipe\n");
    proc_free(&child);
}

static void test_detach_reserve_strand(void) {
#ifndef TVGC_VERIFY
    printf("10. detach under refusal — skipped, TVGC_VERIFY is off in this build\n");
#else
    printf("10. a refused split still delivers every entry\n");
    proc parent; proc_init(&parent);
    proc child;  proc_init(&child);

    void* pinned = mk(&child.gc, TYPE_NODE, 1);
    tvgc_note_immortal(&child.gc, pinned);
    void* doomed = mk(&child.gc, TYPE_NODE, 2);
    tvgc_register_finalizer(&child.gc, doomed);

    tvgc_final_fail_pushes = 2;
    tvgc_package pkg;
    tvgc_detach(&child.gc, &pkg);
    tvgc_final_fail_pushes = 0;

    CHECK(pkg.fin_count == 1 && pkg.imm_count == 1,
          "the refused growth stranded an entry (fin %u, imm %u)",
          pkg.fin_count, pkg.imm_count);
    CHECK(child.gc.fin_count == 0 && child.gc.imm_count == 0,
          "an owned entry stayed on the donor (fin %u, imm %u)",
          child.gc.fin_count, child.gc.imm_count);

    CHECK(adopt_test(&parent.gc, &pkg), "the adopt failed");
    parent.gc.is_major = 1;
    tvgc_collect_now(&parent.gc);
    CHECK(alive_in(&parent.gc, pinned),
          "the pin crossed unlisted and the adopter's major swept it");

    printf("   ok — the reserve absorbs the refusal, nothing strands\n");
    proc_free(&parent);
    proc_free(&child);
#endif
}

static void test_adopt_partial_splice(void) {
#ifndef TVGC_VERIFY
    printf("11. adoption mid-loop refusal — skipped, TVGC_VERIFY is off in this build\n");
#else
    printf("11. a refused adoption splices nothing and the retry delivers\n");
    proc parent; proc_init(&parent);
    proc child;  proc_init(&child);

    parent.gc.alloc_trip = INT64_MAX / 2;
    child.gc.alloc_trip = INT64_MAX / 2;
    void* own_pin = mk(&parent.gc, TYPE_NODE, 3);
    tvgc_note_immortal(&parent.gc, own_pin);
    void* own_fin = mk(&parent.gc, TYPE_NODE, 4);
    tvgc_register_finalizer(&parent.gc, own_fin);
    CHECK(tvgc_alloc(&parent.gc, 31744, TYPE_LEAF) != NULL, "parent seed failed");
    int guard = 0;
    while (parent.gc.arena_count + 1 < parent.gc.arena_cap && guard++ < 4096)
        CHECK(tvgc_alloc(&parent.gc, 31744, TYPE_LEAF) != NULL,
              "parent seed failed");
    CHECK(parent.gc.arena_count + 1 == parent.gc.arena_cap,
          "seed geometry drifted (parent %u/%u arenas)",
          parent.gc.arena_count, parent.gc.arena_cap);
    for (int i = 0; i < 9; i++)
        CHECK(tvgc_alloc(&child.gc, 31744, TYPE_LEAF) != NULL,
              "child seed failed");

    void* pinned = mk(&child.gc, TYPE_NODE, 1);
    tvgc_note_immortal(&child.gc, pinned);
    void* doomed = mk(&child.gc, TYPE_NODE, 2);
    tvgc_register_finalizer(&child.gc, doomed);
    CHECK(child.gc.arena_count == 3,
          "seed geometry drifted (child %u arenas)", child.gc.arena_count);

    tvgc_package pkg;
    tvgc_detach(&child.gc, &pkg);
    uint32_t before = parent.gc.arena_count;

    tvgc_final_fail_pushes = 1;
    int adopted = adopt_test(&parent.gc, &pkg);
    tvgc_final_fail_pushes = 0;

    CHECK(!adopted, "adopt claimed success under a refused growth");
    CHECK(parent.gc.arena_count == before,
          "the refusal spliced %u arena(s) anyway",
          parent.gc.arena_count - before);
    CHECK(pkg.arena_count == 3 && pkg.fin_count == 1 && pkg.imm_count == 1,
          "the refused package lost its freight (arenas %u, fin %u, imm %u)",
          pkg.arena_count, pkg.fin_count, pkg.imm_count);

    CHECK(adopt_test(&parent.gc, &pkg), "the retry failed");
    parent.gc.is_major = 1;
    tvgc_collect_now(&parent.gc);
    CHECK(alive_in(&parent.gc, pinned), "the pin did not hold after the retry");

    printf("   ok — the refusal fails whole before any splice\n");
    proc_free(&parent);
    proc_free(&child);
#endif
}

static void test_adopt_huge_refusal(void) {
#ifndef TVGC_VERIFY
    printf("12. huge-reserve refusal — skipped, TVGC_VERIFY is off in this build\n");
#else
    printf("12. a refused huge reserve fails whole and the retry delivers\n");
    proc parent; proc_init(&parent);
    proc child;  proc_init(&child);

    void* own_pin = mk(&parent.gc, TYPE_NODE, 5);
    tvgc_note_immortal(&parent.gc, own_pin);
    void* own_fin = mk(&parent.gc, TYPE_NODE, 6);
    tvgc_register_finalizer(&parent.gc, own_fin);

    void* hobj = tvgc_alloc(&child.gc, 65536, TYPE_LEAF);
    CHECK(hobj != NULL && tvgc_in_huge(hobj), "the huge seed is not huge");
    void* pinned = mk(&child.gc, TYPE_NODE, 7);
    tvgc_note_immortal(&child.gc, pinned);

    tvgc_package pkg;
    tvgc_detach(&child.gc, &pkg);
    CHECK(pkg.huge_count == 1, "the huge entry did not travel (%u)",
          pkg.huge_count);
    uint32_t before = parent.gc.arena_count;

    tvgc_final_fail_pushes = 1;
    int adopted = adopt_test(&parent.gc, &pkg);
    tvgc_final_fail_pushes = 0;

    CHECK(!adopted, "adopt claimed success under a refused huge reserve");
    CHECK(parent.gc.arena_count == before && parent.gc.huge.count == 0,
          "the refusal touched the adopter (%u arenas, %u huge)",
          parent.gc.arena_count, parent.gc.huge.count);

    CHECK(adopt_test(&parent.gc, &pkg), "the retry failed");
    CHECK(tvgc_huge_find(&parent.gc.huge, hobj) != NULL,
          "the huge entry did not arrive on the retry");
    parent.gc.is_major = 1;
    tvgc_collect_now(&parent.gc);
    CHECK(alive_in(&parent.gc, pinned), "the pin did not hold after the retry");

    printf("   ok — the huge gate refuses before any splice\n");
    proc_free(&parent);
    proc_free(&child);
#endif
}

static void test_merge_refusal_keeps_both(void) {
#ifndef TVGC_VERIFY
    printf("13. merge refusal — skipped, TVGC_VERIFY is off in this build\n");
#else
    printf("13. a refused merge keeps both packages whole\n");
    proc parent; proc_init(&parent);
    proc a; proc_init(&a);
    proc b; proc_init(&b);

    void* pin_a = mk(&a.gc, TYPE_NODE, 1);
    tvgc_note_immortal(&a.gc, pin_a);
    void* pin_b = mk(&b.gc, TYPE_NODE, 2);
    tvgc_note_immortal(&b.gc, pin_b);
    void* fin_b = mk(&b.gc, TYPE_NODE, 3);
    tvgc_register_finalizer(&b.gc, fin_b);

    tvgc_package pa; tvgc_detach(&a.gc, &pa);
    tvgc_package pb; tvgc_detach(&b.gc, &pb);

    tvgc_final_fail_pushes = 1;
    int merged = tvgc_package_merge(&pa, &pb);
    tvgc_final_fail_pushes = 0;

    CHECK(!merged, "the merge claimed success under a refused growth");
    CHECK(pa.arena_count == 1 && pa.imm_count == 1,
          "the destination changed under a refusal (%u arenas, %u pins)",
          pa.arena_count, pa.imm_count);
    CHECK(pb.arena_count == 1 && pb.imm_count == 1 && pb.fin_count == 1,
          "the source lost freight under a refusal (%u arenas, %u pins, %u fin)",
          pb.arena_count, pb.imm_count, pb.fin_count);

    CHECK(tvgc_package_merge(&pa, &pb), "the clean retry failed");
    CHECK(pa.arena_count == 2 && pa.imm_count == 2 && pa.fin_count == 1,
          "the retry did not combine everything");

    CHECK(adopt_test(&parent.gc, &pa), "adopting the combined package failed");
    parent.gc.is_major = 1;
    tvgc_collect_now(&parent.gc);
    CHECK(alive_in(&parent.gc, pin_a) && alive_in(&parent.gc, pin_b),
          "a pin did not survive adoption of the merged package");

    printf("   ok — refusal keeps both sides; the retry combines them\n");
    proc_free(&parent);
    proc_free(&a);
    proc_free(&b);
#endif
}

/* A donated object can be born gray or have a pending donor barrier. Detach
 * drops that work, so adoption must not leave a gray bit with no receiver
 * queue entry: the first receiver store would then skip its barrier. */
static void test_adopt_receiver_mutation(void) {
    printf("14. received containers retain newly attached receiver children\n");
    for (int phase = TVGC_PHASE_PAUSE; phase <= TVGC_PHASE_SWEEP; phase++) {
        for (int major = 0; major <= 1; major++) {
            for (int huge = 0; huge <= 1; huge++) {
                for (int dirty = 0; dirty <= 1; dirty++) {
                    nprocs = 0;
                    proc src, dst; proc_init(&src); proc_init(&dst);
                    src.gc.alloc_trip = dst.gc.alloc_trip = INT64_MAX / 2;
                    node* received = huge
                        ? tvgc_alloc(&src.gc, 65536, TYPE_NODE)
                        : mk(&src.gc, TYPE_NODE, 1);
                    CHECK(received != NULL, "container allocation failed");
                    if (!received) abort();
                    received->id = 1;
                    memset(received->kids, 0, sizeof received->kids);
                    src.roots[src.nroots++] = received;
                    if (dirty) {
                        src.gc.is_major = 0;
                        tvgc_collect_now(&src.gc);
                        link_slot(&src.gc, received, 1, received);
                    }
                    /* Give the receiver an already-swept arena as well as the
                     * unswept imported arena in the SWEEP case. */
                    dst.roots[dst.nroots++] = mk(&dst.gc, TYPE_NODE, 10);
                    dst.gc.is_major = (uint32_t)major;
                    if (phase != TVGC_PHASE_PAUSE) tvgc_cycle_begin(&dst.gc);
                    if (phase == TVGC_PHASE_SWEEP) {
                        tvgc_cycle_to_sweep(&dst.gc);
                        CHECK(tvgc_sweep_step(&dst.gc, 1) == 1,
                              "receiver seed was not swept");
                    }
                    tvgc_package pkg; tvgc_detach(&src.gc, &pkg);
                    CHECK(adopt_test(&dst.gc, &pkg), "mutation adopt failed");
                    src.nroots = 0;
                    dst.roots[dst.nroots++] = received;
                    /* Keep pacing out of the way so the store happens in the
                     * phase under test, and root the child ONLY through it. */
                    dst.gc.alloc_trip = INT64_MAX / 2;
                    node* child = mk(&dst.gc, TYPE_NODE, 42);
                    node* grandchild = mk(&dst.gc, TYPE_NODE, 43);
                    link_slot(&dst.gc, child, 0, grandchild);
                    link_slot(&dst.gc, received, 0, child);
                    if (phase == TVGC_PHASE_PAUSE) tvgc_cycle_begin(&dst.gc);
                    if (phase != TVGC_PHASE_SWEEP) tvgc_cycle_to_sweep(&dst.gc);
                    while (tvgc_sweep_step(&dst.gc, 64)) { }
                    tvgc_cycle_end(&dst.gc);
                    for (int cycle = 0; cycle < 3; cycle++) {
                        int alive = alive_in(&dst.gc, received) &&
                                    alive_in(&dst.gc, child) && alive_in(&dst.gc, grandchild);
                        CHECK(alive, "lost receiver child: phase=%d major=%d huge=%d dirty=%d cycle=%d",
                              phase, major, huge, dirty, cycle);
                        if (!alive) break; /* Don't trace a freed child in a later cycle. */
                        dst.gc.is_major = (uint32_t)(cycle & 1);
                        tvgc_collect_now(&dst.gc);
                    }
                    proc_free(&src); proc_free(&dst);
                }
            }
        }
    }
}

static void test_detach_huge_gray_queue(void) {
    printf("15. detached huge objects leave no donor tracing work\n");
    nprocs = 0;
    proc src, dst; proc_init(&src); proc_init(&dst);
    node* obj = tvgc_alloc(&src.gc, 65536, TYPE_NODE);
    CHECK(obj != NULL, "huge container allocation failed");
    if (!obj) abort();
    memset(obj->kids, 0, sizeof obj->kids);
    src.roots[src.nroots++] = obj;
    tvgc_cycle_begin(&src.gc);
    CHECK(src.gc.huge_gray_count == 1, "seed did not queue huge traversal");
    tvgc_package pkg; tvgc_detach(&src.gc, &pkg);
    CHECK(src.gc.huge_gray_count == 0, "donor still holds moved huge traversal");
    CHECK(adopt_test(&dst.gc, &pkg), "huge queue adopt failed");
    src.nroots = 0;
    dst.roots[dst.nroots++] = obj;
    dst.gc.alloc_trip = INT64_MAX / 2;
    node* child = mk(&dst.gc, TYPE_NODE, 42);
    link_slot(&dst.gc, obj, 0, child);
    tvgc_collect_now(&src.gc); /* Reusing the donor must not consume that barrier. */
    tvgc_collect_now(&dst.gc);
    CHECK(alive_in(&dst.gc, child), "donor reuse lost the receiver child");
    proc_free(&src); proc_free(&dst);
}

/* Roots must be traced on arrival; unreachable donation garbage should not
 * receive an artificial extra collection of life. Preserve pin/finalizer rules. */
static void test_unmarked_first_collection(void) {
    printf("16. unmarked import reclaims unreachable donated objects on first cycle\n");
    for (int major = 0; major <= 1; major++) {
        nprocs = 0;
        proc src, dst; proc_init(&src); proc_init(&dst);
        src.gc.alloc_trip = INT64_MAX / 2;
        node* root = mk(&src.gc, TYPE_NODE, 1);
        node* child = mk(&src.gc, TYPE_NODE, 2);
        node* dead = mk(&src.gc, TYPE_NODE, 3);
        link_slot(&src.gc, root, 0, child);
        link_slot(&src.gc, child, 0, root);
        CHECK(tvgc_register_finalizer(&src.gc, dead), "register dead finalizer");
        tvgc_package pkg; tvgc_detach(&src.gc, &pkg);
        CHECK(tvgc_adopt_unmarked(&dst.gc, &pkg), "unmarked import failed");
        dst.roots[dst.nroots++] = root;
        tvgc_arena* a = tvgc_resolve(&dst.gc, root);
        CHECK(a && !tvgc_bm_test(tvgc_arena_mark_bm(a), tvgc_cell_of(root)),
              "incoming root was marked prematurely");
        dst.gc.is_major = (uint32_t)major;
        tvgc_collect_now(&dst.gc);
        CHECK(alive_in(&dst.gc, root) && alive_in(&dst.gc, child), "lost cycle");
        CHECK(!alive_in(&dst.gc, dead), "unreachable donation survived first cycle");
        CHECK(dst.finalized == 1, "donated finalizer count=%d", dst.finalized);
        proc_free(&src); proc_free(&dst);
    }
}

int main(void) {
    printf("Type-V GC — cross-collector heap transfer\n\n");
    for (unmarked_mode = 0; unmarked_mode <= 1; unmarked_mode++) {
    printf("Import mode: %s\n", unmarked_mode ? "unmarked" : "baseline");
    nprocs = 0;
    test_retain_only();
    test_transfer();
    test_donor_reusable();
    test_chain_of_adoptions();
    test_adopt_relists_pins();
    test_adopt_reserve_refusal();
    test_retain_only_mid_mark();
    test_retain_only_post_minor();
    test_retain_only_keeps_free_map();
    test_detach_reserve_strand();
    test_adopt_partial_splice();
    test_adopt_huge_refusal();
    test_merge_refusal_keeps_both();
    test_adopt_receiver_mutation();
    test_detach_huge_gray_queue();
    }
    test_unmarked_first_collection();
    printf("\n%s\n", failures ? "FAILED" : "All transfer checks passed");
    return failures ? 1 : 0;
}
