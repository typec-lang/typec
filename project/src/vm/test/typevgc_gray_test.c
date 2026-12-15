#include "tvgc_test_arena.h"
#include "../tvgc_gray.h"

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

static int sound(tvgc_gray_queue* q, const char* where) {
    char why[256];
    if (tvgc_gq_check(q, why, sizeof why) != 0) {
        printf("  FAIL[%s]: %s\n", where, why);
        failures++;
        return 0;
    }
    return 1;
}

static tvgc_arena* fake_arenas(size_t n) {
    tvgc_arena* v = (tvgc_arena*)calloc(n, sizeof(tvgc_arena));
    for (size_t i = 0; i < n; i++) v[i].magic = TVGC_ARENA_MAGIC;
    return v;
}

static uint64_t rs = 0x9E3779B97F4A7C15ull;
static uint64_t rng(void) {
    rs ^= rs << 13; rs ^= rs >> 7; rs ^= rs << 17; return rs;
}

static void test_gray_stack(void) {
    printf("1. gray stack grows and pops in order\n");
    void* mem = NULL;
    mem = tvgc_test_arena_alloc(TVGC_ARENA_SIZE, TVGC_ARENA_SIZE);
    if (!mem) { CHECK(0, "oom"); return; }
    memset(mem, 0, TVGC_ARENA_SIZE);
    tvgc_arena* a = (tvgc_arena*)mem;
    tvgc_arena_init(a, NULL, 1);

    /* The stack holds at most one entry per cell of the arena. */
    enum { N = TVGC_DATA_CELLS < 5000 ? (int)TVGC_DATA_CELLS : 5000 };
    for (int i = 0; i < N; i++)
        if (!tvgc_gray_push(a, (uint16_t)(TVGC_FIRST_CELL + i))) { CHECK(0, "push %d failed", i); break; }
    CHECK(a->gray_count == N, "count %u, expected %d", a->gray_count, N);

    for (int i = N - 1; i >= 0; i--) {
        uint16_t c = tvgc_gray_pop(a);
        if (c != (uint16_t)(TVGC_FIRST_CELL + i)) { CHECK(0, "pop %d gave %u", i, c); break; }
    }
    CHECK(a->gray_count == 0, "stack should be empty");
    tvgc_gray_free(a);
    CHECK(a->gray_stack == NULL, "free should clear the pointer");
    printf("   ok — %d pushes and pops, LIFO\n", N);
    tvgc_test_arena_free(mem);
}

static void test_gray_stack_is_bounded(void) {
    printf("2. a gray stack cannot outgrow its arena\n");
    void* mem = NULL;
    mem = tvgc_test_arena_alloc(TVGC_ARENA_SIZE, TVGC_ARENA_SIZE);
    if (!mem) { CHECK(0, "oom"); return; }
    memset(mem, 0, TVGC_ARENA_SIZE);
    tvgc_arena* a = (tvgc_arena*)mem;
    tvgc_arena_init(a, NULL, 1);

    size_t pushed = 0;
    while (tvgc_gray_push(a, 1)) {
        if (++pushed > (size_t)TVGC_ARENA_CELLS + 16) break;
    }
    CHECK(pushed <= (size_t)TVGC_ARENA_CELLS,
          "pushed %zu entries into a %zu-cell arena", pushed, (size_t)TVGC_ARENA_CELLS);
    CHECK((size_t)a->gray_count == pushed,
          "count says %u after %zu successful pushes — the counter wrapped",
          (unsigned)a->gray_count, pushed);
    CHECK(!tvgc_gray_push(a, 1), "a full stack accepted another entry");
    CHECK((size_t)a->gray_count == pushed,
          "the refused push moved the count to %u", (unsigned)a->gray_count);
    printf("   ok — refused after %zu (arena has %zu cells)\n", pushed, (size_t)TVGC_ARENA_CELLS);
    tvgc_gray_free(a);
    tvgc_test_arena_free(mem);
}

static void test_priority_order(void) {
    printf("3. the queue really pops the largest gray stack first\n");
    tvgc_gray_queue q; tvgc_gq_init(&q);
    enum { N = 200 };
    tvgc_arena* v = fake_arenas(N);

    for (int i = 0; i < N; i++) {
        v[i].gray_count = (uint16_t)(rng() % 4096);
        tvgc_gq_push(&q, &v[i]);
        if (!sound(&q, "during push")) break;
    }

    uint32_t prev = 0xFFFFFFFFu;
    int popped = 0;
    for (;;) {
        tvgc_arena* a = tvgc_gq_pop(&q);
        if (!a) break;
        CHECK(a->gray_count <= prev, "popped %u after %u — out of order",
              a->gray_count, prev);
        CHECK((a->flags & TVGC_AF_IN_GRAY_Q) == 0, "popped arena still flagged queued");
        prev = a->gray_count;
        popped++;
        if (!sound(&q, "during pop")) break;
    }
    CHECK(popped == N, "popped %d of %d", popped, N);
    printf("   ok — %d arenas, non-increasing order\n", popped);
    tvgc_gq_destroy(&q); free(v);
}

static void test_push_is_idempotent(void) {
    printf("4. re-pushing a queued arena reorders, never duplicates\n");
    tvgc_gray_queue q; tvgc_gq_init(&q);
    enum { N = 64 };
    tvgc_arena* v = fake_arenas(N);

    for (int i = 0; i < N; i++) { v[i].gray_count = (uint16_t)(i + 1); tvgc_gq_push(&q, &v[i]); }
    CHECK(q.size == N, "size %u after %d pushes", q.size, N);

    for (int round = 0; round < 5; round++) {
        for (int i = 0; i < N; i++) {
            v[i].gray_count = (uint16_t)(rng() % 1000);
            tvgc_gq_push(&q, &v[i]);
        }
        CHECK(q.size == N, "size grew to %u — the queue duplicated entries", q.size);
        if (!sound(&q, "after repush")) break;
    }

    for (int i = 0; i < N; i++) { v[i].gray_count = (uint16_t)(N - i); tvgc_gq_push(&q, &v[i]); }
    sound(&q, "after lowering priorities");

    uint32_t prev = 0xFFFFFFFFu; int n = 0;
    for (tvgc_arena* a; (a = tvgc_gq_pop(&q)) != NULL; n++) {
        CHECK(a->gray_count <= prev, "out of order after reprioritise");
        prev = a->gray_count;
    }
    CHECK(n == N, "popped %d of %d after reprioritising", n, N);
    printf("   ok — %d arenas survived 6 rounds of reprioritising\n", N);
    tvgc_gq_destroy(&q); free(v);
}

static void test_remove(void) {
    printf("5. removal keeps the heap sound and the flags honest\n");
    tvgc_gray_queue q; tvgc_gq_init(&q);
    enum { N = 300 };
    tvgc_arena* v = fake_arenas(N);
    for (int i = 0; i < N; i++) { v[i].gray_count = (uint16_t)(rng() % 5000); tvgc_gq_push(&q, &v[i]); }

    int removed = 0;
    for (int i = 0; i < N; i++) {
        if ((rng() % 2) == 0) continue;
        tvgc_gq_remove(&q, &v[i]);
        removed++;
        CHECK((v[i].flags & TVGC_AF_IN_GRAY_Q) == 0, "removed arena still flagged");
        if (!sound(&q, "during remove")) break;
    }
    CHECK(q.size == (uint32_t)(N - removed), "size %u, expected %d", q.size, N - removed);

    for (int i = 0; i < N; i++) tvgc_gq_remove(&q, &v[i]);
    CHECK(q.size == 0, "queue should be empty, has %u", q.size);
    sound(&q, "after removing everything");

    for (int i = 0; i < N; i++)
        if (v[i].flags & TVGC_AF_IN_GRAY_Q) { CHECK(0, "arena %d still flagged", i); break; }
    printf("   ok — %d removed one by one, then all, no stale slots\n", removed);
    tvgc_gq_destroy(&q); free(v);
}

static void test_churn(void) {
    printf("6. randomised push/pop/remove churn\n");
    tvgc_gray_queue q; tvgc_gq_init(&q);
    enum { N = 128 };
    tvgc_arena* v = fake_arenas(N);
    size_t pushes = 0, pops = 0, removes = 0;

    for (int step = 0; step < 20000; step++) {
        int i = (int)(rng() % N);
        switch (rng() % 3) {
            case 0:
                v[i].gray_count = (uint16_t)(rng() % 2000);
                tvgc_gq_push(&q, &v[i]);
                pushes++;
                break;
            case 1: {
                tvgc_arena* a = tvgc_gq_pop(&q);
                if (a) { CHECK((a->flags & TVGC_AF_IN_GRAY_Q) == 0, "popped still flagged"); pops++; }
                break;
            }
            default:
                tvgc_gq_remove(&q, &v[i]);
                removes++;
                break;
        }
        if ((step % 97) == 0 && !sound(&q, "churn")) break;
    }
    sound(&q, "end of churn");

    uint32_t flagged = 0;
    for (int i = 0; i < N; i++) if (v[i].flags & TVGC_AF_IN_GRAY_Q) flagged++;
    CHECK(flagged == q.size, "%u arenas flagged queued but the heap holds %u",
          flagged, q.size);

    printf("   ok — %zu pushes, %zu pops, %zu removes; %u queued at the end\n",
           pushes, pops, removes, q.size);
    tvgc_gq_destroy(&q); free(v);
}

static void test_clear(void) {
    printf("7. clear leaves nothing believing it is queued\n");
    tvgc_gray_queue q; tvgc_gq_init(&q);
    enum { N = 50 };
    tvgc_arena* v = fake_arenas(N);
    for (int i = 0; i < N; i++) { v[i].gray_count = (uint16_t)i; tvgc_gq_push(&q, &v[i]); }
    tvgc_gq_clear(&q);
    CHECK(q.size == 0, "size %u after clear", q.size);
    for (int i = 0; i < N; i++)
        if (v[i].flags & TVGC_AF_IN_GRAY_Q) { CHECK(0, "arena %d still flagged after clear", i); break; }
    sound(&q, "after clear");
    printf("   ok\n");
    tvgc_gq_destroy(&q); free(v);
}

int main(void) {
    printf("Type-V GC — gray stacks and gray queue\n\n");
    test_gray_stack();
    test_gray_stack_is_bounded();
    test_priority_order();
    test_push_is_idempotent();
    test_remove();
    test_churn();
    test_clear();
    printf("\n%s\n", failures ? "FAILED" : "All gray-queue checks passed");
    return failures ? 1 : 0;
}
