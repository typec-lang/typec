/**
 * tc_arena.h - Arena (bump) allocator for typec.
 *
 * All compiler IR (tokens, AST, types) is arena-owned and freed wholesale —
 * no per-object free in the hot paths. An arena is a linked list of large
 * blocks; allocation is a pointer bump. Per the design, the compiler is
 * multi-threaded, so the intended use is one arena per worker thread.
 *
 * THREAD SAFETY IS A PROPERTY OF THE ARENA, NOT OF ITS CALLERS.
 * A fresh arena is unsynchronised: `tc_arena_alloc` is a plain pointer bump and
 * costs nothing, which is what the per-job arenas want. An arena that WILL be
 * allocated from by more than one thread must be marked with
 * tc_arena_set_shared() before those threads start.
 *
 * That guarantee lives here rather than in the callers on purpose. It used to be
 * each caller's job, and the root arena ended up with TWO independent locks over
 * one bump pointer — the sem interner's (tc_sem.c intern_d) and the mono
 * registry's (tc_cg_names.c mono_get). Each critical section was correct alone;
 * neither excluded the other, so two lowering threads bumped the same `used` and
 * were handed the SAME address. A mangled mono name landed on top of an interned
 * tc_sem, whose `kind` then read back as ASCII and fell to the conservative arm of
 * tc_codegen_irtype — emitting a class field as `struct` where it was `array`.
 * Silent miscompilation, roughly 1 run in 400, invisible to ASan (the memory is
 * validly allocated, just handed out twice).
 */

#ifndef TC_ARENA_H
#define TC_ARENA_H

#include <stddef.h>

#include "tc_sync.h"

typedef struct tc_arena_block tc_arena_block;

typedef struct tc_arena {
    tc_arena_block *head;       /* current (most recent) block, or NULL */
    size_t          block_size; /* default size for new blocks */
    size_t          total;      /* bytes handed out (stats) */
    int             shared;     /* 1 → serialise allocation on `lock` (see tc_arena_set_shared) */
    tc_mutex        lock;       /* leaf lock: nothing else is acquired while it is held */
} tc_arena;

/* Initialise an arena. block_size 0 selects a sane default. Unshared by default. */
void  tc_arena_init(tc_arena *a, size_t block_size);

/* Declare that this arena will be allocated from by several threads, so every
 * allocation serialises on its own leaf lock. Call BEFORE any thread that will
 * use it is started; idempotent. Per-thread arenas must NOT be marked — they are
 * the hot path (one call per IR instruction) and stay lock-free. */
void  tc_arena_set_shared(tc_arena *a);

/* Allocate `size` bytes, aligned to max_align_t. Never returns NULL (aborts
 * on OOM — a compiler that can't allocate can't continue). */
void *tc_arena_alloc(tc_arena *a, size_t size);

/* Allocate `size` bytes aligned to `align` (a power of two). */
void *tc_arena_alloc_aligned(tc_arena *a, size_t size, size_t align);

/* Copy `n` bytes of `s` plus a NUL terminator into the arena. */
char *tc_arena_strndup(tc_arena *a, const char *s, size_t n);

/* Process-wide arena accounting, for `TYPEC_MEM=1`. `tc_arena.total` is bytes HANDED OUT by
 * one arena; these are bytes RESERVED from malloc across ALL arenas, which is what becomes
 * RSS. They diverge sharply when many short-lived arenas each round up to a 1 MiB block. */
extern _Atomic size_t tc_arena_reserved_total, tc_arena_reserved_live, tc_arena_reserved_peak;
extern _Atomic size_t tc_arena_blocks_total, tc_arena_blocks_live;
extern _Atomic size_t tc_arena_res_small, tc_arena_res_mid, tc_arena_res_big;
extern _Atomic size_t tc_arena_count, tc_arena_used_total;
extern int tc_arena_stats;   /* set once from TYPEC_MEM before any allocation */

/* Free every block. The arena is reusable after a fresh tc_arena_init. */
void  tc_arena_destroy(tc_arena *a);

#endif /* TC_ARENA_H */
