/**
 * tc_pool.c - Load-balanced parallel-for over POSIX threads. See tc_pool.h.
 */
#define _POSIX_C_SOURCE 200809L
#if defined(__APPLE__)
/* _SC_NPROCESSORS_ONLN is an extension Darwin hides under strict POSIX. */
#define _DARWIN_C_SOURCE 1
#endif

#include "tc_pool.h"

#include "tc_sync.h"
#include <stdatomic.h>
#include "tc_compat.h"

#define TC_POOL_MAX_THREADS 64

typedef struct {
    atomic_int next;                 /* next item index to claim */
    int        n;                    /* total items */
    void     (*body)(void *, int);
    void      *ctx;
} pf_state;

static void *pf_worker(void *arg) {
    pf_state *s = (pf_state *)arg;
    for (;;) {
        int i = atomic_fetch_add_explicit(&s->next, 1, memory_order_relaxed);
        if (i >= s->n) break;
        s->body(s->ctx, i);
    }
    return NULL;
}

int tc_pool_default_threads(void) {
    long n = tc_cpu_count();
    if (n < 1) n = 1;
    if (n > TC_POOL_MAX_THREADS) n = TC_POOL_MAX_THREADS;
    return (int)n;
}

void tc_pool_parallel_for(int nthreads, int n, void (*body)(void *ctx, int i), void *ctx) {
    if (n <= 0) return;
    if (nthreads <= 0) nthreads = tc_pool_default_threads();
    if (nthreads > n) nthreads = n;
    if (nthreads <= 1) {                          /* serial: run on the caller, no threads */
        for (int i = 0; i < n; i++) body(ctx, i);
        return;
    }
    if (nthreads > TC_POOL_MAX_THREADS) nthreads = TC_POOL_MAX_THREADS;

    pf_state s;
    atomic_init(&s.next, 0);
    s.n = n; s.body = body; s.ctx = ctx;

    tc_thread th[TC_POOL_MAX_THREADS];
    /* Workers recurse as deep as the main thread (parser/checker descent), and
     * the three platforms disagree on the default stack: 512KB on Darwin, 8MB on
     * Linux, 1MB from the PE header on Windows. Name it so depth limits are
     * platform-independent. */
    int spawned = nthreads - 1;                   /* the caller is one worker too */
    for (int i = 0; i < spawned; i++)
        if (tc_thread_create(&th[i], pf_worker, &s, 8u << 20) != 0) { spawned = i; break; }

    pf_worker(&s);                                /* the calling thread participates */

    for (int i = 0; i < spawned; i++)
        tc_thread_join(th[i]);
}
