#ifndef TVGC_HUGE_H
#define TVGC_HUGE_H

#include <stdint.h>
#include <stddef.h>
#include <stdatomic.h>

#include "tvgc_geom.h"

/* The huge span stays 64 GiB whatever the unit size. */
#ifndef TVGC_HUGE_ARENAS
#define TVGC_HUGE_ARENAS ((size_t)(((size_t)64 << 30) / TVGC_ARENA_SIZE))
#endif

extern _Atomic(uint8_t*) tvgc_huge_base;
extern _Atomic size_t    tvgc_huge_span;

typedef struct tvgc_huge_ent {
    void*    addr;
    uint32_t cells;
    uint32_t used_cells;
    uint8_t  mark;
    uint8_t  type;
    void*    owner;
    uint64_t born_cycle;
} tvgc_huge_ent;

#define TVGC_HUGE_BORN_OLD (~(uint64_t)0)

#define TVGC_HUGE_TOMB ((void*)(uintptr_t)1)

typedef struct tvgc_huge_table {
    tvgc_huge_ent* slots;
    uint32_t mask;
    uint32_t count;
    uint32_t tombs;
} tvgc_huge_table;

int   tvgc_huge_init(size_t arenas);
void  tvgc_huge_destroy(void);

static inline int tvgc_in_huge(const void* p) {
    uint8_t* base = atomic_load_explicit(&tvgc_huge_base, memory_order_relaxed);
    size_t   span = atomic_load_explicit(&tvgc_huge_span, memory_order_relaxed);
    return (size_t)((const uint8_t*)p - base) < span;
}

void* tvgc_huge_alloc(tvgc_huge_table* t, void* owner, size_t bytes, int type);

tvgc_huge_ent* tvgc_huge_find(tvgc_huge_table* t, const void* p);

size_t tvgc_huge_sweep(tvgc_huge_table* t, void* owner, int major, uint64_t cycle_seq,
                       size_t* live_used_out);

void tvgc_huge_purge(void);

int   tvgc_huge_extract(tvgc_huge_table* t, void* owner,
                        tvgc_huge_ent** out, uint32_t* out_count);

int   tvgc_huge_reserve(tvgc_huge_table* t, uint32_t extra);

int   tvgc_huge_insert(tvgc_huge_table* t, void* owner, const tvgc_huge_ent* e);

void  tvgc_huge_free_block(const tvgc_huge_ent* e);

void  tvgc_huge_release_all(tvgc_huge_table* t, void* owner);

void  tvgc_huge_table_free(tvgc_huge_table* t);

size_t tvgc_huge_live_cells(tvgc_huge_table* t, void* owner);

#endif
