#ifndef TV_TEST_GC_STRESS_H
#define TV_TEST_GC_STRESS_H

#include "../env/process_env.h"
#include "../tvgc.h"
#include <stdio.h>

/* A native test uses its own linked collector, even beside another typev. */
static inline int test_gc_stress(void) {
#ifdef TVGC_VERIFY
    return tv_gc_stress_mode();
#else
    int request = tv_env_first("TV_GC_STRESS");
    if (request == '1' || request == '2') {
        fprintf(stderr, "GC stress requires a test built with -DTV_TESTING=ON\n");
        return -1;
    }
    return 0;
#endif
}

#endif
