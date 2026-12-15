
#include "tv_time.h"
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <stdatomic.h>
#include <stdbool.h>
#include "tv_thread.h"
#include <string.h>
#include <time.h>


#define CAS_ITERS   10000000
#define CAS_RUNS    10

static _Atomic uint64_t cas64_target;

typedef struct { uint64_t lo; uint64_t hi; } pair128_t;
typedef _Atomic pair128_t atomic_pair128_t;
static atomic_pair128_t cas128_target;


static double bench_cas64_uncontended(void) {
    atomic_store_explicit(&cas64_target, 0, memory_order_relaxed);

    uint64_t t0, t1;
    t0 = tv_now_ns();

    uint64_t val = 0;
    for (int i = 0; i < CAS_ITERS; i++) {
        uint64_t expected = val;
        uint64_t desired  = val + 1;
        atomic_compare_exchange_strong_explicit(
            &cas64_target, &expected, desired,
            memory_order_seq_cst, memory_order_relaxed);
        val = desired;
    }

    t1 = tv_now_ns();
    double elapsed = (double)(t1 - t0) / 1e9;
    return elapsed;
}

static double bench_cas128_uncontended(void) {
    pair128_t init = {0, 0};
    atomic_store_explicit(&cas128_target, init, memory_order_relaxed);

    uint64_t t0, t1;
    t0 = tv_now_ns();

    pair128_t val = {0, 0};
    for (int i = 0; i < CAS_ITERS; i++) {
        pair128_t expected = val;
        pair128_t desired  = { val.lo + 1, val.hi };
        atomic_compare_exchange_strong_explicit(
            &cas128_target, &expected, desired,
            memory_order_seq_cst, memory_order_relaxed);
        val = desired;
    }

    t1 = tv_now_ns();
    double elapsed = (double)(t1 - t0) / 1e9;
    return elapsed;
}


#define CAS_CONTENDED_THREADS 4
#define CAS_CONTENDED_ITERS   (CAS_ITERS / CAS_CONTENDED_THREADS)

static void* cas64_contended_worker(void* arg) {
    (void)arg;
    for (int i = 0; i < CAS_CONTENDED_ITERS; i++) {
        uint64_t old = atomic_load_explicit(&cas64_target, memory_order_relaxed);
        uint64_t desired;
        do {
            desired = old + 1;
        } while (!atomic_compare_exchange_weak_explicit(
            &cas64_target, &old, desired,
            memory_order_seq_cst, memory_order_relaxed));
    }
    return NULL;
}

static void* cas128_contended_worker(void* arg) {
    (void)arg;
    for (int i = 0; i < CAS_CONTENDED_ITERS; i++) {
        pair128_t old = atomic_load_explicit(&cas128_target, memory_order_relaxed);
        pair128_t desired;
        do {
            desired = (pair128_t){ old.lo + 1, old.hi };
        } while (!atomic_compare_exchange_weak_explicit(
            &cas128_target, &old, desired,
            memory_order_seq_cst, memory_order_relaxed));
    }
    return NULL;
}

static double bench_cas64_contended(void) {
    atomic_store_explicit(&cas64_target, 0, memory_order_relaxed);
    tv_thread_t threads[CAS_CONTENDED_THREADS];

    uint64_t t0, t1;
    t0 = tv_now_ns();

    for (int i = 0; i < CAS_CONTENDED_THREADS; i++)
        tv_thread_create(&threads[i], cas64_contended_worker, NULL, 0);
    for (int i = 0; i < CAS_CONTENDED_THREADS; i++)
        tv_thread_join(threads[i], NULL);

    t1 = tv_now_ns();
    double elapsed = (double)(t1 - t0) / 1e9;
    return elapsed;
}

static double bench_cas128_contended(void) {
    pair128_t init = {0, 0};
    atomic_store_explicit(&cas128_target, init, memory_order_relaxed);
    tv_thread_t threads[CAS_CONTENDED_THREADS];

    uint64_t t0, t1;
    t0 = tv_now_ns();

    for (int i = 0; i < CAS_CONTENDED_THREADS; i++)
        tv_thread_create(&threads[i], cas128_contended_worker, NULL, 0);
    for (int i = 0; i < CAS_CONTENDED_THREADS; i++)
        tv_thread_join(threads[i], NULL);

    t1 = tv_now_ns();
    double elapsed = (double)(t1 - t0) / 1e9;
    return elapsed;
}


static void run_cas_benchmark(void) {
    printf("=== CAS Width Benchmark (items #13 + #15) ===\n");
    printf("Iterations: %d per run, %d runs\n\n", CAS_ITERS, CAS_RUNS);

    double sum64 = 0, sum128 = 0;
    double min64 = 1e9, min128 = 1e9;
    double max64 = 0, max128 = 0;

    printf("--- Uncontended (single thread) ---\n");
    for (int r = 0; r < CAS_RUNS; r++) {
        double t64  = bench_cas64_uncontended();
        double t128 = bench_cas128_uncontended();
        sum64  += t64;
        sum128 += t128;
        if (t64  < min64)  min64  = t64;
        if (t64  > max64)  max64  = t64;
        if (t128 < min128) min128 = t128;
        if (t128 > max128) max128 = t128;
    }
    double avg64  = sum64  / CAS_RUNS;
    double avg128 = sum128 / CAS_RUNS;
    double ns64   = avg64  / CAS_ITERS * 1e9;
    double ns128  = avg128 / CAS_ITERS * 1e9;

    printf("  64-bit CAS:  %.2f ns/op  (avg %.4fs, range %.4f–%.4f)\n", ns64,  avg64,  min64,  max64);
    printf("  128-bit CAS: %.2f ns/op  (avg %.4fs, range %.4f–%.4f)\n", ns128, avg128, min128, max128);
    printf("  Ratio: %.2fx\n\n", ns128 / ns64);

    double csum64 = 0, csum128 = 0;
    double cmin64 = 1e9, cmin128 = 1e9;
    double cmax64 = 0, cmax128 = 0;

    printf("--- Contended (%d threads) ---\n", CAS_CONTENDED_THREADS);
    for (int r = 0; r < CAS_RUNS; r++) {
        double t64  = bench_cas64_contended();
        double t128 = bench_cas128_contended();
        csum64  += t64;
        csum128 += t128;
        if (t64  < cmin64)  cmin64  = t64;
        if (t64  > cmax64)  cmax64  = t64;
        if (t128 < cmin128) cmin128 = t128;
        if (t128 > cmax128) cmax128 = t128;
    }
    double cavg64  = csum64  / CAS_RUNS;
    double cavg128 = csum128 / CAS_RUNS;
    double cns64   = cavg64  / CAS_ITERS * 1e9;
    double cns128  = cavg128 / CAS_ITERS * 1e9;

    printf("  64-bit CAS:  %.2f ns/op  (avg %.4fs, range %.4f–%.4f)\n", cns64,  cavg64,  cmin64,  cmax64);
    printf("  128-bit CAS: %.2f ns/op  (avg %.4fs, range %.4f–%.4f)\n", cns128, cavg128, cmin128, cmax128);
    printf("  Ratio: %.2fx\n\n", cns128 / cns64);

    double worst_ratio = cns128 / cns64;
    if (worst_ratio <= 2.0)
        printf("DECISION: 128-bit CAS is within 2x (%.2fx) — embed token pointer.\n", worst_ratio);
    else
        printf("DECISION: 128-bit CAS is >2x slower (%.2fx) — use 64-bit + plain pointer.\n", worst_ratio);
}


#define FS_ITERS    50000000
#define FS_RUNS     5
#define FS_THREADS  2

typedef struct {
    _Atomic uint64_t counter;
    int               offset;
} fs_ctx_t;

static _Alignas(256) uint8_t fs_buffer[512];

static void* fs_writer0(void* arg) {
    fs_ctx_t* ctx = (fs_ctx_t*)arg;
    _Atomic uint64_t* target = (_Atomic uint64_t*)&fs_buffer[0];
    (void)ctx;
    for (int i = 0; i < FS_ITERS; i++) {
        atomic_fetch_add_explicit(target, 1, memory_order_relaxed);
    }
    return NULL;
}

static void* fs_writer1(void* arg) {
    fs_ctx_t* ctx = (fs_ctx_t*)arg;
    _Atomic uint64_t* target = (_Atomic uint64_t*)&fs_buffer[ctx->offset];
    for (int i = 0; i < FS_ITERS; i++) {
        atomic_fetch_add_explicit(target, 1, memory_order_relaxed);
    }
    return NULL;
}

static double bench_false_sharing(int offset) {
    memset(fs_buffer, 0, sizeof(fs_buffer));
    fs_ctx_t ctx = { .offset = offset };
    tv_thread_t t0, t1;

    uint64_t ts0, ts1;
    ts0 = tv_now_ns();

    tv_thread_create(&t0, fs_writer0, &ctx, 0);
    tv_thread_create(&t1, fs_writer1, &ctx, 0);
    tv_thread_join(t0, NULL);
    tv_thread_join(t1, NULL);

    ts1 = tv_now_ns();
    double elapsed = (double)(ts1 - ts0) / 1e9;
    return elapsed;
}

static void run_false_sharing_benchmark(void) {
    printf("=== False-Sharing Benchmark (item #14) ===\n");
    printf("Two threads doing fetch_add on atomics at varying offsets\n");
    printf("Iterations: %d per thread, %d runs per offset\n\n", FS_ITERS, FS_RUNS);

    int offsets[] = { 8, 16, 32, 48, 64, 96, 128, 192, 256 };
    int n_offsets = sizeof(offsets) / sizeof(offsets[0]);

    double baseline = 0;
    {
        uint64_t ts0, ts1;
        _Atomic uint64_t single = 0;
        ts0 = tv_now_ns();
        for (int i = 0; i < FS_ITERS; i++)
            atomic_fetch_add_explicit(&single, 1, memory_order_relaxed);
        ts1 = tv_now_ns();
        baseline = (double)(ts1 - ts0) / 1e9;
        double ns = baseline / FS_ITERS * 1e9;
        printf("  Baseline (single-thread fetch_add): %.2f ns/op\n\n", ns);
    }

    printf("  %6s  %8s  %8s  %s\n", "Offset", "ns/op", "Slowdown", "Notes");
    printf("  %6s  %8s  %8s  %s\n", "------", "------", "--------", "-----");

    double prev_ns = 0;
    int cliff_offset = 0;
    double cliff_ratio = 0;

    for (int o = 0; o < n_offsets; o++) {
        int off = offsets[o];
        double sum = 0;
        for (int r = 0; r < FS_RUNS; r++) {
            sum += bench_false_sharing(off);
        }
        double avg = sum / FS_RUNS;
        double ns  = avg / FS_ITERS * 1e9;
        double slowdown = ns / (baseline / FS_ITERS * 1e9);

        const char* note = "";
        if (prev_ns > 0 && ns < prev_ns * 0.5) {
            note = "<-- cliff";
            cliff_offset = off;
            cliff_ratio = prev_ns / ns;
        }
        printf("  %4d B  %7.2f   %7.2fx   %s\n", off, ns, slowdown, note);
        prev_ns = ns;
    }

    printf("\n");
    if (cliff_offset > 0)
        printf("DECISION: Cache-line cliff at %d bytes (%.1fx drop). Use %d-byte alignment for #20.\n",
               cliff_offset, cliff_ratio, cliff_offset);
    else
        printf("DECISION: No sharp cliff detected. Use 128-byte alignment (conservative) for #20.\n");
}


int main(int argc, char** argv) {
    bool run_cas = true;
    bool run_sharing = true;

    for (int i = 1; i < argc; i++) {
        if (strcmp(argv[i], "--cas") == 0) { run_cas = true; run_sharing = false; }
        else if (strcmp(argv[i], "--sharing") == 0) { run_cas = false; run_sharing = true; }
    }

    if (run_cas) {
        run_cas_benchmark();
        printf("\n");
    }
    if (run_sharing) {
        run_false_sharing_benchmark();
    }

    return 0;
}
