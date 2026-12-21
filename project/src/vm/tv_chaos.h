#ifndef TV_CHAOS_H
#define TV_CHAOS_H

#ifdef TV_CHAOS_HOOKS
#include <stdatomic.h>
#include <stdint.h>
#include "tv_thread.h"
extern _Atomic uint64_t tv_chaos_yields;
void tv_chaos_delay(void);
static inline void tv_chaos_yield(void) {
    uint64_t n = atomic_fetch_add_explicit(&tv_chaos_yields, 1, memory_order_relaxed);
    /* Cover short runs too. After eight transitions sample one per
     * 65536, since stress tests can make millions of transitions. */
    if (n < 8 || (n & 65535) == 0) tv_chaos_delay();
    tv_thread_yield();
}
#define TV_CHAOS_YIELD() tv_chaos_yield()
extern void (*tv_chaos_probe)(int point);
#define TV_CHAOS_PROBE(point) do { if (tv_chaos_probe) tv_chaos_probe(point); } while (0)
#else
#define TV_CHAOS_YIELD() ((void)0)
#define TV_CHAOS_PROBE(point) ((void)0)
#endif

#endif
