/**
 * tc_pool.h - Minimal thread pool: a load-balanced parallel-for.
 *
 * The compiler is designed to be multi-threaded (parse files in parallel,
 * type-check independent declarations in parallel, monomorphize + codegen
 * functions in parallel). This is the shared work-distribution primitive: it
 * runs `body(ctx, i)` for every `i` in `[0, n)` across worker threads, with
 * items claimed dynamically via an atomic counter so uneven workloads stay
 * balanced. It blocks until all items are done.
 */
#ifndef TC_POOL_H
#define TC_POOL_H

/* Run `body(ctx, i)` for each i in [0, n) across up to `nthreads` workers.
 * nthreads <= 0 → default to (CPU count, capped). nthreads == 1 → run serially
 * on the caller (no threads spawned). Blocks until all items complete.
 * `body` must be thread-safe across distinct `i` (no shared mutable state, or
 * its own synchronization). */
void tc_pool_parallel_for(int nthreads, int n, void (*body)(void *ctx, int i), void *ctx);

/* A sensible default worker count for this machine (online CPUs, capped). */
int  tc_pool_default_threads(void);

#endif /* TC_POOL_H */
