#include "../typev.h"
#include "../tvloader.h"
#include "../tv_runtime.h"
#include "../env/env.h"
#include "gc_stress.h"
#include <stdio.h>
#include <stdlib.h>

#ifndef P10_MODE
#error "compile with -DP10_MODE=1|2|3"
#endif
#ifndef P10_FIXTURE
#error "compile with -DP10_FIXTURE=\"/path/to/p10_pipe.tvbc\""
#endif

int main(void) {
    typev_env_init();

    {
        TypeV_ENV env = get_env();
        char probe[1024];
        snprintf(probe, sizeof(probe), "%s/stdio/libstdio%s",
                 env.exe_dir ? env.exe_dir : ".", env.dynlib_ext);
        FILE* f = fopen(probe, "rb");
        if (!f) {
            fprintf(stderr,
                "p10 visibility: FFI plugins not found beside this binary "
                "(%s missing).\nBuild into the standard build dir — this is "
                "NOT a test-failure signal.\n", probe);
            return 3;
        }
        fclose(f);
    }

#ifdef TVGC_VERIFY
    int stress = P10_MODE != 2;
    if (tv_env_set("TV_VERIFY_TEARDOWN", "1") ||
        tv_env_set("TV_GC_STRESS", stress ? "1" : "0") || test_gc_stress() != stress) {
        fprintf(stderr, "p10 visibility: cannot configure collector checks\n");
        return 2;
    }
#else
    if (test_gc_stress() < 0) return 2;
    printf("p10 visibility: skipping teardown checks%s (build with -DTV_TESTING=ON)\n",
           P10_MODE == 2 ? "" : " and GC stress");
#endif

    tv_loaded_program* prog = tv_load_file(P10_FIXTURE);
    if (!prog) {
        fprintf(stderr, "p10 visibility: cannot load fixture %s\n", P10_FIXTURE);
        return 2;
    }

    int nw = getenv("TV_WORKERS") ? atoi(getenv("TV_WORKERS")) : 4;
    if (nw < 1) nw = 1;
    tv_runtime* rt = tv_runtime_create(prog, (uint32_t)nw, 4, 1048576);
    tv_runtime_wait(rt);
    int status = rt->root_exit_status;
    tv_runtime_destroy(rt, 0);
    tv_program_free(prog);

    printf("p10 visibility mode %d: guest exit=%d", P10_MODE, status);
#ifdef TVGC_VERIFY
    printf(", gc-stress=%d, teardown clean", stress);
#endif
    putchar('\n');
    return status == 0 ? 0 : 1;
}
