#ifndef TVGC_CAGE_H
#define TVGC_CAGE_H

#include <stdint.h>
#include <stddef.h>
#include <stdatomic.h>

#include "tvgc_geom.h"

/* The span stays 16 GiB whatever the arena size: 65536 arenas of 256 KB, four
 * times as many of 64 KB. */
#ifndef TVGC_CAGE_ARENAS
#define TVGC_CAGE_ARENAS ((size_t)(((size_t)16 << 30) / TVGC_ARENA_SIZE))
#endif

#ifndef TVGC_CAGE_POOL_MAX
#define TVGC_CAGE_POOL_MAX 4096u
#endif

extern _Atomic(uint8_t*) tvgc_cage_base;
extern _Atomic size_t    tvgc_cage_span;

int   tvgc_cage_init(size_t arenas);
void  tvgc_cage_destroy(void);

void* tvgc_cage_take(void);
void  tvgc_cage_give(void* arena);

void  tvgc_cage_stats(size_t* placed, size_t* recycled, size_t* in_use);
void  tvgc_cage_advise_stats(size_t* advised, size_t* failed);

/* Relaxed is enough: the span only grows until teardown, and a real object's
   pointer reaches a thread through a handoff that ordered its arena's growth first. */
static inline int tvgc_in_cage(const void* p) {
    uint8_t* base = atomic_load_explicit(&tvgc_cage_base, memory_order_relaxed);
    size_t   span = atomic_load_explicit(&tvgc_cage_span, memory_order_relaxed);
    return (size_t)((const uint8_t*)p - base) < span;
}

#endif
