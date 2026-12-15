
#include "../typev.h"
#include "../tv_process.h"
#include "../tv_scheduler.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdatomic.h>
#include "tv_thread.h"

#define ROUNDS       200
#define PER_ROUND    600
#define INITIAL_CAP  8
#define N_THIEVES    4

static tv_process*      items;
static tv_deque         deques[ROUNDS];
static _Atomic int      cur_round;
static _Atomic uint32_t seen[ROUNDS * PER_ROUND];
static _Atomic uint64_t taken_total;
static _Atomic uint64_t bad_pointers;

/* Records one process coming back out of round `r`. Returns 0 if the pointer
 * is not one this test ever pushed. */
static int record(int r, tv_process* p) {
    ptrdiff_t off = (uint8_t*)p - (uint8_t*)items;
    if (off < 0 || (size_t)off >= (size_t)PER_ROUND * sizeof(tv_process)
        || (size_t)off % sizeof(tv_process) != 0) {
        atomic_fetch_add_explicit(&bad_pointers, 1, memory_order_relaxed);
        return 0;
    }
    size_t idx = (size_t)off / sizeof(tv_process);
    atomic_fetch_add_explicit(&seen[(size_t)r * PER_ROUND + idx], 1,
                              memory_order_relaxed);
    atomic_fetch_add_explicit(&taken_total, 1, memory_order_relaxed);
    return 1;
}

static void* thief_thread(void* arg) {
    (void)arg;
    for (;;) {
        int r = atomic_load_explicit(&cur_round, memory_order_acquire);
        if (r >= ROUNDS) break;
        tv_process* p = tv_deque_steal(&deques[r]);
        if (p) record(r, p);
    }
    return NULL;
}

static int test_growth_under_theft(void) {
    printf("=== Deque growth with %d thieves stealing ===\n", N_THIEVES);

    for (int r = 0; r < ROUNDS; r++) {
        tv_deque_init(&deques[r], INITIAL_CAP);
    }
    atomic_store_explicit(&cur_round, 0, memory_order_release);

    tv_thread_t thieves[N_THIEVES];
    for (int i = 0; i < N_THIEVES; i++) {
        if (tv_thread_create(&thieves[i], thief_thread, NULL, 0) != 0) {
            printf("  FAILED: pthread_create\n");
            return 1;
        }
    }

    for (int r = 0; r < ROUNDS; r++) {
        atomic_store_explicit(&cur_round, r, memory_order_release);
        for (int i = 0; i < PER_ROUND; i++) {
            tv_deque_push(&deques[r], &items[i]);
        }
        /* Drain what the thieves left. A lost CAS returns NULL with the deque
         * still non-empty, so emptiness is decided by the counters. */
        for (;;) {
            tv_process* p = tv_deque_pop(&deques[r]);
            if (p) { record(r, p); continue; }
            int64_t b = atomic_load_explicit(&deques[r].bottom,
                                             memory_order_relaxed);
            int64_t t = atomic_load_explicit(&deques[r].top,
                                             memory_order_relaxed);
            if (b <= t) break;
        }
    }

    atomic_store_explicit(&cur_round, ROUNDS, memory_order_release);
    for (int i = 0; i < N_THIEVES; i++) tv_thread_join(thieves[i], NULL);

    for (int r = 0; r < ROUNDS; r++) tv_deque_destroy(&deques[r]);

    int failures = 0;
    uint64_t bad = atomic_load_explicit(&bad_pointers, memory_order_relaxed);
    if (bad != 0) {
        printf("  FAILED: %llu processes came back that were never pushed\n",
               (unsigned long long)bad);
        failures++;
    }

    uint64_t duplicates = 0, missing = 0;
    for (size_t i = 0; i < (size_t)ROUNDS * PER_ROUND; i++) {
        uint32_t n = atomic_load_explicit(&seen[i], memory_order_relaxed);
        if (n > 1) duplicates += n - 1;
        else if (n == 0) missing++;
    }
    if (duplicates != 0) {
        printf("  FAILED: %llu processes taken more than once\n",
               (unsigned long long)duplicates);
        failures++;
    }
    if (missing != 0) {
        printf("  FAILED: %llu processes never taken\n",
               (unsigned long long)missing);
        failures++;
    }

    uint64_t total = atomic_load_explicit(&taken_total, memory_order_relaxed);
    printf("  %d rounds x %d processes, %llu taken\n",
           ROUNDS, PER_ROUND, (unsigned long long)total);
    if (failures == 0) printf("  PASSED\n");
    return failures;
}

static int test_growth_preserves_order(void) {
    printf("=== Growth preserves last-in-first-out order ===\n");

    tv_deque dq;
    tv_deque_init(&dq, INITIAL_CAP);
    for (int i = 0; i < PER_ROUND; i++) tv_deque_push(&dq, &items[i]);

    int failures = 0;
    for (int i = PER_ROUND - 1; i >= 0; i--) {
        tv_process* p = tv_deque_pop(&dq);
        if (p != &items[i]) {
            printf("  FAILED: position %d gave %p, expected %p\n",
                   i, (void*)p, (void*)&items[i]);
            failures++;
            break;
        }
    }
    if (tv_deque_pop(&dq) != NULL) {
        printf("  FAILED: deque not empty after draining it\n");
        failures++;
    }
    tv_deque_destroy(&dq);

    if (failures == 0) printf("  PASSED (%d pushes from %d slots)\n",
                              PER_ROUND, INITIAL_CAP);
    return failures;
}

int main(void) {
    printf("============================================\n");
    printf("   Type-V Deque Growth Tests\n");
    printf("============================================\n");

    items = (tv_process*)calloc(PER_ROUND, sizeof(tv_process));
    if (!items) {
        printf("FAILED: out of memory\n");
        return 1;
    }

    int failures = 0;
    failures += test_growth_preserves_order();
    failures += test_growth_under_theft();

    printf("\n============================================\n");
    if (failures == 0) printf("All deque growth tests PASSED!\n");
    else               printf("SOME TESTS FAILED (%d)\n", failures);
    printf("============================================\n");

    free(items);
    return failures;
}
