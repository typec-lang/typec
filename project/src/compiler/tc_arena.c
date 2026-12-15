/**
 * tc_arena.c - Arena (bump) allocator implementation. See tc_arena.h.
 */

#include "tc_compat.h"
#include "tc_arena.h"

#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdatomic.h>

#define TC_ARENA_DEFAULT_BLOCK (1u << 20) /* 1 MiB */

struct tc_arena_block {
    tc_arena_block *next;     /* previous block in the chain */
    size_t          capacity; /* usable bytes in `data` */
    size_t          used;     /* bytes consumed so far */
    unsigned char   data[];   /* the storage */
};

static size_t tc_align_up(size_t n, size_t align) {
    return (n + (align - 1)) & ~(align - 1);
}

/* Process-wide arena accounting. `used` (tc_arena.total) is bytes HANDED OUT; these count
 * bytes actually RESERVED from malloc, which is what shows up as RSS. The two diverge badly
 * when many arenas each round up to a 1 MiB block — see `TYPEC_MEM=1`. */
_Atomic size_t tc_arena_reserved_total, tc_arena_reserved_live, tc_arena_reserved_peak;
_Atomic size_t tc_arena_blocks_total, tc_arena_blocks_live;
_Atomic size_t tc_arena_res_small, tc_arena_res_mid, tc_arena_res_big;
_Atomic size_t tc_arena_count, tc_arena_used_total;
/* Off unless TYPEC_MEM is set. Arena allocation is the hottest path in the compiler and blocks
 * are handed out from worker threads, so unconditional counters would be both a cost and a
 * DATA RACE in a codebase that is TSan-clean. One predictable branch when disabled. */
int tc_arena_stats;

static tc_arena_block *tc_arena_new_block(size_t capacity) {
    tc_arena_block *b = malloc(sizeof(tc_arena_block) + capacity);
    if (!b) {
        fprintf(stderr, "typec: out of memory (arena block of %zu bytes)\n", capacity);
        abort();
    }
    if (tc_arena_stats) {
        /* bucket by block size to attribute: 4 KiB = per-decl check jobs,
         * 64 KiB = per-function codegen jobs, >=1 MiB = the module/AST arenas. */
        if (capacity <= (1u << 12)) tc_arena_res_small += capacity;
        else if (capacity <= (1u << 16)) tc_arena_res_mid += capacity;
        else tc_arena_res_big += capacity;
        tc_arena_reserved_total += capacity;
        size_t live = (tc_arena_reserved_live += capacity);
        size_t peak = tc_arena_reserved_peak;
        while (live > peak && !atomic_compare_exchange_weak(&tc_arena_reserved_peak, &peak, live)) {}
        tc_arena_blocks_total++;
        tc_arena_blocks_live++;
    }
    b->next = NULL;
    b->capacity = capacity;
    b->used = 0;
    return b;
}

void tc_arena_init(tc_arena *a, size_t block_size) {
    if (tc_arena_stats) tc_arena_count++;
    a->head = NULL;
    a->block_size = block_size ? block_size : TC_ARENA_DEFAULT_BLOCK;
    a->total = 0;
    a->shared = 0;
    tc_mutex_init(&a->lock);
}

void tc_arena_set_shared(tc_arena *a) { a->shared = 1; }

void *tc_arena_alloc_aligned(tc_arena *a, size_t size, size_t align) {
    /* Align the ADDRESS, not the block offset: malloc only guarantees ~16-byte
     * alignment for b->data, so an aligned offset into an unaligned base would
     * hand out misaligned memory for align > 16 (caught by the unit suite). */
    /* Shared arenas serialise here. Unshared ones (every per-thread job arena —
     * the hot path) take one predictable branch and no lock. See tc_arena.h. */
    if (a->shared) tc_mutex_lock(&a->lock);

    tc_arena_block *b = a->head;
    size_t offset = b ? (size_t)(tc_align_up((uintptr_t)b->data + b->used, align) - (uintptr_t)b->data) : 0;

    if (!b || offset + size > b->capacity) {
        /* Need a new block. Oversized requests get their own exact block. */
        size_t cap = a->block_size;
        if (size + align > cap) cap = size + align;
        tc_arena_block *nb = tc_arena_new_block(cap);
        nb->next = a->head;
        a->head = nb;
        b = nb;
        offset = (size_t)(tc_align_up((uintptr_t)b->data + b->used, align) - (uintptr_t)b->data);
    }

    void *p = b->data + offset;
    b->used = offset + size;
    a->total += size;
    if (tc_arena_stats) tc_arena_used_total += size;

    if (a->shared) tc_mutex_unlock(&a->lock);
    return p;
}

void *tc_arena_alloc(tc_arena *a, size_t size) {
    return tc_arena_alloc_aligned(a, size, _Alignof(max_align_t));
}

char *tc_arena_strndup(tc_arena *a, const char *s, size_t n) {
    char *p = tc_arena_alloc_aligned(a, n + 1, 1);
    memcpy(p, s, n);
    p[n] = '\0';
    return p;
}

void tc_arena_destroy(tc_arena *a) {
    tc_arena_block *b = a->head;
    while (b) {
        tc_arena_block *next = b->next;
        if (tc_arena_stats) { tc_arena_blocks_live--; tc_arena_reserved_live -= b->capacity; }
        free(b);
        b = next;
    }
    a->head = NULL;
    a->total = 0;
    tc_mutex_destroy(&a->lock);
    a->shared = 0;
}
