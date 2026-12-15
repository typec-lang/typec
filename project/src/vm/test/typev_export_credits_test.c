
#include "../tv_scheduler.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdatomic.h>
#include "tv_thread.h"

#define N_WORKERS   8
#define STORM_RUNS  200
#define MIX_ITERS   100000

static tv_scheduler sched;

static int32_t credits_now(void) {
    return atomic_load_explicit(&sched.export_credits, memory_order_relaxed);
}

static int in_band(int32_t v) {
    return v >= -N_WORKERS && v <= N_WORKERS;
}

static int test_bounds_single(void) {
    printf("=== Saturation at both ends, single thread ===\n");
    int failures = 0;

    atomic_store_explicit(&sched.export_credits, 0, memory_order_relaxed);
    for (int i = 0; i < 300; i++) {
        int32_t after = tv_export_credits_charge(&sched, (i & 1) ? 2 : 1);
        if (!in_band(after)) {
            printf("  FAILED: charge returned %d, outside [%d, %d]\n",
                   after, -N_WORKERS, N_WORKERS);
            failures++;
            break;
        }
    }
    if (credits_now() != -N_WORKERS) {
        printf("  FAILED: 300 charges landed at %d, expected the floor %d\n",
               credits_now(), -N_WORKERS);
        failures++;
    }

    int minted = 0;
    for (int i = 0; i < 300; i++) {
        if (tv_export_credits_mint(&sched)) minted++;
    }
    if (credits_now() != N_WORKERS) {
        printf("  FAILED: 300 mints landed at %d, expected the cap %d\n",
               credits_now(), N_WORKERS);
        failures++;
    }
    if (minted != 2 * N_WORKERS) {
        printf("  FAILED: %d mints reported landing, expected %d\n",
               minted, 2 * N_WORKERS);
        failures++;
    }
    if (tv_export_credits_mint(&sched)) {
        printf("  FAILED: a mint at the cap reported landing\n");
        failures++;
    }

    if (failures == 0) printf("  PASSED\n");
    return failures;
}

/* The #25 storm: every thief passes the credits>0 gate against the same value
 * and lands its whole -3, which unclamped arithmetic takes to 1 - 3N. */
static _Atomic int storm_go;

static void* storm_thread(void* arg) {
    (void)arg;
    while (!atomic_load_explicit(&storm_go, memory_order_acquire)) { }
    tv_export_credits_charge(&sched, 1);
    tv_export_credits_charge(&sched, 2);
    return NULL;
}

static int test_storm(void) {
    printf("=== %d-thief storm from credits=1 stops at the floor ===\n",
           N_WORKERS);
    int failures = 0;

    for (int run = 0; run < STORM_RUNS; run++) {
        atomic_store_explicit(&sched.export_credits, 1, memory_order_relaxed);
        atomic_store_explicit(&storm_go, 0, memory_order_release);

        tv_thread_t t[N_WORKERS];
        for (int i = 0; i < N_WORKERS; i++) {
            if (tv_thread_create(&t[i], storm_thread, NULL, 0) != 0) {
                printf("  FAILED: pthread_create\n");
                return 1;
            }
        }
        atomic_store_explicit(&storm_go, 1, memory_order_release);
        for (int i = 0; i < N_WORKERS; i++) tv_thread_join(t[i], NULL);

        int32_t v = credits_now();
        if (v != -N_WORKERS) {
            printf("  FAILED: run %d landed at %d, expected %d "
                   "(unclamped arithmetic gives %d)\n",
                   run, v, -N_WORKERS, 1 - 3 * N_WORKERS);
            failures++;
            break;
        }
    }

    if (failures == 0) printf("  PASSED (%d runs)\n", STORM_RUNS);
    return failures;
}

static _Atomic int mix_stop;
static _Atomic uint64_t out_of_band;

static void* mix_charger(void* arg) {
    (void)arg;
    for (int i = 0; i < MIX_ITERS; i++) {
        int32_t a = tv_export_credits_charge(&sched, 1);
        int32_t b = tv_export_credits_charge(&sched, 2);
        if (!in_band(a) || !in_band(b))
            atomic_fetch_add_explicit(&out_of_band, 1, memory_order_relaxed);
    }
    return NULL;
}

static void* mix_minter(void* arg) {
    (void)arg;
    while (!atomic_load_explicit(&mix_stop, memory_order_acquire)) {
        tv_export_credits_mint(&sched);
    }
    return NULL;
}

static void* mix_watcher(void* arg) {
    (void)arg;
    while (!atomic_load_explicit(&mix_stop, memory_order_acquire)) {
        if (!in_band(credits_now()))
            atomic_fetch_add_explicit(&out_of_band, 1, memory_order_relaxed);
    }
    return NULL;
}

static int test_mixed_contention(void) {
    printf("=== %d chargers vs one minter, every observation in band ===\n",
           N_WORKERS);
    int failures = 0;

    atomic_store_explicit(&sched.export_credits, 0, memory_order_relaxed);
    atomic_store_explicit(&mix_stop, 0, memory_order_release);
    atomic_store_explicit(&out_of_band, 0, memory_order_relaxed);

    tv_thread_t chargers[N_WORKERS], minter, watcher;
    for (int i = 0; i < N_WORKERS; i++) {
        if (tv_thread_create(&chargers[i], mix_charger, NULL, 0) != 0) {
            printf("  FAILED: pthread_create\n");
            return 1;
        }
    }
    if (tv_thread_create(&minter, mix_minter, NULL, 0) != 0 ||
        tv_thread_create(&watcher, mix_watcher, NULL, 0) != 0) {
        printf("  FAILED: pthread_create\n");
        return 1;
    }

    for (int i = 0; i < N_WORKERS; i++) tv_thread_join(chargers[i], NULL);
    atomic_store_explicit(&mix_stop, 1, memory_order_release);
    tv_thread_join(minter, NULL);
    tv_thread_join(watcher, NULL);

    uint64_t oob = atomic_load_explicit(&out_of_band, memory_order_relaxed);
    if (oob != 0) {
        printf("  FAILED: %llu observations outside [%d, %d]\n",
               (unsigned long long)oob, -N_WORKERS, N_WORKERS);
        failures++;
    }
    if (!in_band(credits_now())) {
        printf("  FAILED: final value %d outside the band\n", credits_now());
        failures++;
    }

    if (failures == 0)
        printf("  PASSED (%d charges against a free-running minter)\n",
               N_WORKERS * MIX_ITERS * 2);
    return failures;
}

int main(void) {
    printf("=================================================\n");
    printf("   Type-V Export Credit Band Tests\n");
    printf("=================================================\n");

    memset(&sched, 0, sizeof(sched));
    sched.num_workers = N_WORKERS;

    int failures = 0;
    failures += test_bounds_single();
    failures += test_storm();
    failures += test_mixed_contention();

    printf("\n=================================================\n");
    if (failures == 0) printf("All export credit tests PASSED!\n");
    else               printf("SOME TESTS FAILED (%d)\n", failures);
    printf("=================================================\n");

    return failures;
}