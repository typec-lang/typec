#include "../tvgc_core.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#if !defined(_WIN32)
#include <signal.h>
#include <sys/wait.h>
#include <unistd.h>
#include "tv_compat.h"
#endif

static int failures = 0;
static char buf[8192];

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
typedef struct { tv_obj_header h; uint32_t id; void* kids[KIDS]; } node;

static void* roots_v[8];
static int   nroots;

static void cb_traverse(tvgc* gc, void* obj) {
    node* n = (node*)obj;
    for (int k = 0; k < KIDS; k++) tvgc_mark(gc, n->kids[k]);
}
static void cb_roots(tvgc* gc, void* ctx) {
    (void)ctx;
    for (int i = 0; i < nroots; i++) tvgc_mark(gc, roots_v[i]);
}

static size_t cb_min_cells(int type) {
    return type == TYPE_NODE ? tvgc_cells_for(sizeof(node)) : 1;
}

static void build(tvgc* gc) {
    tvgc_core_init(gc);
    gc->traverse = cb_traverse;
    gc->scan_roots = cb_roots;
    gc->min_cells = cb_min_cells;
    nroots = 0;

    void* r = tvgc_alloc(gc, sizeof(node), TYPE_NODE);
    memset((char*)r + sizeof(tv_obj_header), 0, sizeof(node) - sizeof(tv_obj_header));
    roots_v[nroots++] = r;

    void* prev = r;
    for (int i = 0; i < 400; i++) {
        void* c = tvgc_alloc(gc, sizeof(node), TYPE_NODE);
        if (!c) break;
        memset((char*)c + sizeof(tv_obj_header), 0, sizeof(node) - sizeof(tv_obj_header));
        tvgc_barrier(gc, prev);
        ((node*)prev)->kids[i % KIDS] = c;
        if (i % 3) prev = c;
    }
    gc->is_major = 1;
    tvgc_collect_now(gc);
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

static void mutate(const char* name, const char* want,
                   void (*corrupt)(tvgc*, tvgc_arena*)) {
    tvgc gc; build(&gc);
    if (gc.arena_count == 0) { CHECK(0, "%s: no arenas", name); return; }

    int clean = tvgc_verify(&gc, "pre", buf, sizeof buf);
    if (clean != 0) {
        printf("  FAIL[%s]: the heap was already dirty before corruption:\n%s", name, buf);
        failures++;
        teardown(&gc);
        return;
    }

    corrupt(&gc, gc.arenas[0]);
    int n = tvgc_verify(&gc, "post", buf, sizeof buf);
    if (n == 0) {
        printf("  FAIL: %-28s NOT DETECTED\n", name);
        failures++;
    } else if (want && !strstr(buf, want)) {
        printf("  FAIL: %-28s detected, but not as expected (wanted \"%s\"):\n%s",
               name, want, buf);
        failures++;
    } else {
        char* nl = strchr(buf, '\n'); if (nl) *nl = 0;
        printf("   %-28s -> %s\n", name, buf);
    }
    teardown(&gc);
}


static void c_interior_free(tvgc* gc, tvgc_arena* a) {
    (void)gc;
    tvgc_bmword* blk = tvgc_arena_block_bm(a);
    tvgc_bmword* mrk = tvgc_arena_mark_bm(a);
    for (size_t c = TVGC_FIRST_CELL; c + 1 < a->bump_cell; c++) {
        if (tvgc_is_live_start(blk, c) && !tvgc_is_block_start(blk, mrk, c + 1)) {
            tvgc_bm_set(mrk, c + 1);
            return;
        }
    }
}

static void c_flag_without_queue(tvgc* gc, tvgc_arena* a) {
    (void)gc;
    a->flags |= (uint16_t)TVGC_AF_IN_GRAY_Q;
}

static void c_gray_entry_dead(tvgc* gc, tvgc_arena* a) {
    tvgc_bmword* blk = tvgc_arena_block_bm(a);
    for (size_t c = TVGC_FIRST_CELL; c < a->bump_cell; c++) {
        if (!tvgc_is_live_start(blk, c)) {
            tvgc_gray_push(a, (uint16_t)c);
            tvgc_gq_push(&gc->gray_q, a);
            return;
        }
    }
}

static void c_bin_holds_live(tvgc* gc, tvgc_arena* a) {
    (void)gc;
    tvgc_bmword* blk = tvgc_arena_block_bm(a);
    for (size_t c = TVGC_FIRST_CELL; c < a->bump_cell; c++) {
        if (tvgc_is_live_start(blk, c)) {
            a->bins[0] = (uint16_t)c;
            a->bin_mask |= 1;
            return;
        }
    }
}

static void c_free_cells_lie(tvgc* gc, tvgc_arena* a) { (void)gc; a->free_cells += 37; }

static void c_mask_disagrees(tvgc* gc, tvgc_arena* a) {
    (void)gc;
    for (unsigned cls = 0; cls < TVGC_NUM_SIZE_CLASSES; cls++)
        if (a->bins[cls] == TVGC_SC_NIL) { a->bin_mask |= (uint64_t)1 << cls; return; }
}

static void c_bit_above_frontier(tvgc* gc, tvgc_arena* a) {
    (void)gc;
    if (a->bump_cell < TVGC_ARENA_CELLS)
        tvgc_bm_set(tvgc_arena_block_bm(a), a->bump_cell + 1);
}

static void c_bad_magic(tvgc* gc, tvgc_arena* a) { (void)gc; a->magic = 0xDEADBEEF; }

static void c_bad_frontier(tvgc* gc, tvgc_arena* a) {
    (void)gc;
    a->bump_end = (uint32_t)TVGC_ARENA_CELLS / 2;
}

static void c_overflow_unrecovered(tvgc* gc, tvgc_arena* a) { (void)a; gc->gray_overflow = 3; }

static void c_ssb_pending(tvgc* gc, tvgc_arena* a) {
    (void)a;
    gc->ssb[gc->ssb_top++] = (void*)0x1000;
}


static void test_clean(void) {
    printf("1. a healthy heap verifies clean\n");
    tvgc gc; build(&gc);

    int n = tvgc_verify(&gc, "built", buf, sizeof buf);
    if (n) printf("%s", buf);
    CHECK(n == 0, "%d violations on a heap the collector just built", n);

    for (int i = 0; i < 8; i++) {
        gc.is_major = (i % 3 == 0);
        tvgc_collect_now(&gc);
        n = tvgc_verify(&gc, "cycled", buf, sizeof buf);
        if (n) { printf("%s", buf); CHECK(0, "%d violations after cycle %d", n, i); break; }
    }
    printf("   ok — clean after build and 8 further cycles\n");
    teardown(&gc);
}

static void test_message_capacity(void) {
    tvgc gc; build(&gc);
    tvgc_arena *a = gc.arenas[0];
    a->flags |= TVGC_AF_MESSAGE_CAP;
    a->bump_end = a->bump_cell;
    CHECK(tvgc_verify(&gc, "bounded", buf, sizeof buf) == 0, "valid bounded message arena rejected: %s", buf);
    a->bump_end = a->bump_cell - 1;
    CHECK(tvgc_verify(&gc, "overflow", buf, sizeof buf) > 0, "frontier beyond message capacity was not detected");
    a->bump_end = TVGC_ARENA_CELLS + 1;
    CHECK(tvgc_verify(&gc, "oversize", buf, sizeof buf) > 0, "invalid message capacity was not detected");
    a->bump_end = TVGC_ARENA_CELLS;
    teardown(&gc);
}

static void test_alloc_floor(void) {
#if !defined(TVGC_VERIFY)
    printf("3. the allocation floor — skipped, TVGC_VERIFY is off in this build\n");
#elif defined(_WIN32)
    printf("3. the allocation floor — skipped, no fork on Windows\n");
#else
    printf("3. an allocation smaller than its type aborts\n");
    tvgc gc; build(&gc);

    fflush(NULL);
    pid_t pid = fork();
    if (pid == 0) {
        freopen("/dev/null", "w", stderr);
        tvgc_alloc(&gc, sizeof(node) - 16, TYPE_NODE);
        _exit(0);
    }
    int st = 0;
    waitpid(pid, &st, 0);
    CHECK(WIFSIGNALED(st) && WTERMSIG(st) == SIGABRT,
          "an undersized typed allocation went through (status %d)", st);
    if (WIFSIGNALED(st) && WTERMSIG(st) == SIGABRT)
        printf("   ok — the child aborted at the allocation itself\n");
    teardown(&gc);
#endif
}

int main(void) {
    printf("Type-V GC — heap verifier\n\n");
    test_clean();
    test_message_capacity();

    printf("2. every invariant, corrupted one at a time\n");
    mutate("live block silently shrunk", "needs",           c_interior_free);
    mutate("queued flag, not queued",   "flagged queued",  c_flag_without_queue);
    mutate("gray entry is not live",    "not a live block", c_gray_entry_dead);
    mutate("bin holds a live block",    "not a free block", c_bin_holds_live);
    mutate("free_cells miscounts",      "free_cells",      c_free_cells_lie);
    mutate("bin mask disagrees",        "mask says",       c_mask_disagrees);
    mutate("bit above the frontier",    "above the frontier", c_bit_above_frontier);
    mutate("arena magic wrong",         "magic",           c_bad_magic);
    mutate("frontier end wrong",        "bump_end",        c_bad_frontier);
    mutate("overflow unrecovered",      "overflows",       c_overflow_unrecovered);
    mutate("SSB not drained",           "SSB",             c_ssb_pending);

    printf("\n");
    test_alloc_floor();

    printf("\n%s\n", failures ? "FAILED" : "All verifier checks passed");
    return failures ? 1 : 0;
}
