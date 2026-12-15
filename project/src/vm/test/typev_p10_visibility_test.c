#include "../typev.h"
#include "../tvloader.h"
#include "../tv_runtime.h"
#include "../env/env.h"
#include <stdio.h>
#include <stdlib.h>

#ifndef P10_MODE
#error "compile with -DP10_MODE=1|2|3"
#endif
#ifndef P10_FIXTURE
#error "compile with -DP10_FIXTURE=\"/path/to/p10_pipe.tvbc\""
#endif

/* MSVC has no setenv. _putenv_s is the equivalent that updates the CRT's copy,
   which is the one getenv reads back -- SetEnvironmentVariable writes the Win32
   block instead and would not be seen here. (That same distinction is the
   registered env.set/env.get bug in the stdenv plugin.) */
#if defined(_WIN32)
#define test_setenv(k, v) _putenv_s((k), (v))
#else
#define test_setenv(k, v) setenv((k), (v), 1)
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

    test_setenv("TV_VERIFY_TEARDOWN", "1");
#if P10_MODE != 2
    test_setenv("TV_GC_STRESS", "1");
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

    printf("p10 visibility mode %d: guest exit=%d, teardown clean\n",
           P10_MODE, status);
    return status == 0 ? 0 : 1;
}
