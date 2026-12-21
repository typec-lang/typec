#ifndef TV_DIAGNOSTICS_H
#define TV_DIAGNOSTICS_H

#include "tvgc.h"
#include "tv_io_platform.h"
#include <stdio.h>

/* Both drivers report the VM they actually link, before worker startup. */
static inline int tv_print_diagnostics(void) {
#ifdef TVGC_VERIFY
    printf("gc-stress=%u\n", (unsigned)tv_gc_stress_mode());
    puts("gc-verify=available");
#else
    puts("gc-stress=unsupported");
    puts("gc-verify=unsupported");
#endif
#ifdef TV_TESTING
    puts("share-san=available");
#else
    puts("share-san=unsupported");
#endif
#ifdef TV_GUARD_STATS
    puts("guard-stats=available");
#else
    puts("guard-stats=unsupported");
#endif
#ifdef TV_GUARD_PROBE
    puts("guard-probe=available");
#else
    puts("guard-probe=unsupported");
#endif
#ifdef TV_ASM_COUNTERS
    puts("asm-diag=available");
#else
    puts("asm-diag=unsupported");
#endif
#if TV_IO_HAS_URING
    puts("io-backend=io_uring");
#elif TV_IO_HAS_IOCP
    puts("io-backend=iocp");
#elif TV_IO_HAS_EPOLL
    puts("io-backend=epoll");
#elif TV_IO_HAS_KQUEUE
    puts("io-backend=kqueue");
#else
    puts("io-backend=none");
#endif
    return 0;
}

#endif
