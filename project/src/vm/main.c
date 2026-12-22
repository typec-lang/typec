
#include "env/process_env.h"
#include "typev.h"
#include "tvloader.h"
#include "tvgc.h"
#include "tv_malloc.h"
#include "tv_runtime.h"
#include "tv_diagnostics.h"
#include "env/env.h"
#include <stdio.h>
#include <stdlib.h>
#include <inttypes.h>
#include "tv_compat.h"
#include "tv_sysinfo.h"
#include <signal.h>
#if defined(_WIN32)
#include <windows.h>
#include <io.h>
#else
#include <fcntl.h>
#include <unistd.h>
#endif

#ifdef TV_DEBUG_COUNTERS
#include "tv_thread.h"

extern void tv_channel_debug_dump_counters(void);
extern void tv_core_debug_dump_counters(void);

static tv_runtime* g_sigalrm_runtime = NULL;
static int g_dump_pipe[2] = {-1, -1};
static tv_thread_t g_dump_tid;

static void tv_sigalrm_handler(int sig) {
    (void)sig;
    char c = 1;
    (void)write(g_dump_pipe[1], &c, 1);
    signal(SIGALRM, tv_sigalrm_handler);
}

static void* tv_dump_thread(void* arg) {
    (void)arg;
    char buf[16];
    for (;;) {
        ssize_t n = read(g_dump_pipe[0], buf, sizeof(buf));
        if (n <= 0) break;

        tv_channel_debug_dump_counters();
        tv_core_debug_dump_counters();

        tv_runtime* rt = g_sigalrm_runtime;
        if (rt) {
            tv_pid_table* pt = &rt->pid_table;
            uint32_t cap = pt->capacity;
            uint32_t stuck = 0;
            fprintf(stderr, "\n=== STUCK PROCESS SCAN (live_count=%u) ===\n",
                    atomic_load(&rt->live_count));
            for (uint32_t i = 0; i < cap; i++) {
                tv_pid_entry* pe = &pt->entries[i];
                uint32_t redir = atomic_load_explicit(&pe->redirect_to,
                                                       memory_order_relaxed);
                if (redir != i) continue;
                tv_process* proc = pe->proc;
                if (!proc) continue;
                tv_packed_state_t ps_snap = tv_ps_load_relaxed(&proc->packed_state);
                uint32_t state = ps_state(ps_snap);
                uint32_t sgen = ps_select_gen(ps_snap);
                uintptr_t ast = ps_token(ps_snap);
                if (state >= 6) continue;
                fprintf(stderr, "  PID %u: state=%u select_gen=%u active_token=%p",
                        proc->pid, state, sgen, (void*)ast);
                if (state == 2 ) {
                    stuck++;
                    if (ast) {
                        tv_select_token* tok = (tv_select_token*)ast;
                        int32_t winner = atomic_load_explicit(&tok->winner,
                                                              memory_order_relaxed);
                        int32_t refcnt = atomic_load_explicit(&tok->refcount,
                                                              memory_order_relaxed);
                        uint8_t has_pend = atomic_load_explicit(&tok->has_pending,
                                                                memory_order_relaxed);
                        fprintf(stderr, " tok{winner=%d,refcnt=%d,has_pending=%u}",
                                winner, refcnt, has_pend);
                    }
                    fprintf(stderr, " *** STUCK ***");
                }
                fprintf(stderr, "\n");
            }
            fprintf(stderr, "=== END SCAN: %u stuck processes ===\n\n", stuck);
        }
    }
    return NULL;
}

static void tv_debug_dump_init(void) {
    if (pipe(g_dump_pipe) != 0) {
        perror("typev: pipe for debug dump");
        return;
    }
    signal(SIGALRM, tv_sigalrm_handler);
    tv_thread_create(&g_dump_tid, tv_dump_thread, NULL, 0);
}

static void tv_debug_dump_shutdown(void) {
    if (g_dump_pipe[1] >= 0) { close(g_dump_pipe[1]); g_dump_pipe[1] = -1; }
    tv_thread_join(g_dump_tid, NULL);
    if (g_dump_pipe[0] >= 0) { close(g_dump_pipe[0]); g_dump_pipe[0] = -1; }
}
#endif
#if defined(_MSC_VER)
/* The UCRT answers a bad argument by calling the invalid-parameter handler, and
   the default handler kills the process at 0xC0000409 -- no unwinding, no
   diagnostic. A guest reaches those calls: a stale descriptor into _close or
   _get_osfhandle, a null path into _sopen_s. POSIX returns EBADF or EINVAL and
   the program continues, and the guards written for that only get to run if the
   handler returns. This one does nothing, which is what makes them work. */
static void tv_ignore_invalid_param(const wchar_t* expr, const wchar_t* fn,
                                    const wchar_t* file, unsigned line,
                                    uintptr_t reserved) {
    (void)expr; (void)fn; (void)file; (void)line; (void)reserved;
}
#endif

static FILE* result_stream(void) {
#if defined(_WIN32)
    int fd = _dup(2);
    if (fd < 0) return NULL;
    if (fd >= 3 && SetHandleInformation((HANDLE)_get_osfhandle(fd), HANDLE_FLAG_INHERIT, 0)) {
        FILE* stream = _fdopen(fd, "w");
        if (stream) return stream;
    }
    _close(fd);
#else
    int fd = fcntl(STDERR_FILENO, F_DUPFD_CLOEXEC, 3);
    if (fd < 0) return NULL;
    FILE* stream = fdopen(fd, "w");
    if (stream) return stream;
    close(fd);
#endif
    return NULL;
}

int main(int argc, char** argv) {
    if (argc == 2 && !strcmp(argv[1], "--diagnostics")) return tv_print_diagnostics();
#if defined(_MSC_VER)
    _set_invalid_parameter_handler(tv_ignore_invalid_param);
#endif
    /* Windows has no SIGPIPE: a write to a closed pipe or socket fails with an
       error return instead of raising, so there is nothing to ignore. */
#ifdef SIGPIPE
    signal(SIGPIPE, SIG_IGN);
#endif
    /* The intent is that output is not held back. glibc reads size 0 as "pick a
       size"; MSVC rejects it outright and its invalid-parameter handler fast-fails
       the process before main gets any further. MSVC also has no line buffering at
       all — _IOLBF is documented as identical to _IOFBF — so unbuffered is the
       closest honest equivalent there. */
#if defined(_MSC_VER)
    setvbuf(stdout, NULL, _IONBF, 0);
#else
    setvbuf(stdout, NULL, _IOLBF, 0);
#endif
#ifdef TV_DEBUG_COUNTERS
    tv_debug_dump_init();
#endif
    if (argc < 2) {
        fprintf(stderr, "Usage: %s [-L <libdir>]... <file.tvbc> [args...]\n", argv[0]);
        return 1;
    }

    if (tv_arena_cage_init(64 * 1024) != 0) {
        fprintf(stderr, "typev: cannot start without the collector's address reservations\n");
        return TV_EXIT_OOM;
    }

    typev_env_init();

    int argi = 1;
    while (argi < argc && argv[argi][0] == '-') {
        if (strcmp(argv[argi], "-L") == 0) {
            if (argi + 1 >= argc) {
                fprintf(stderr, "typev: -L requires an argument\n");
                return 1;
            }
            typev_env_add_lib_path(argv[++argi]);
        } else {
            fprintf(stderr, "typev: unknown option '%s'\n", argv[argi]);
            return 1;
        }
        argi++;
    }

    if (argi >= argc) {
        fprintf(stderr, "Usage: %s [-L <libdir>]... <file.tvbc> [args...]\n", argv[0]);
        return 1;
    }

    const char* path = argv[argi];

    tv_loaded_program* prog = tv_load_file(path);
    if (!prog) {
        fprintf(stderr, "typev: failed to load '%s'\n", path);
        return 1;
    }

    fprintf(stderr, "typev: loaded '%s' (v%u, %u functions, entry=%u)\n",
           path, prog->version, prog->num_functions, prog->entry_func_index);
    fflush(stderr);

    int ncpu = tv_default_workers();
    char* nw = tv_env_get("TV_WORKERS");
    if (nw) {
        char* end = NULL;
        long v = strtol(nw, &end, 10);
        if (end != nw && *end == '\0' && v >= 0 && v <= 1024) {
            ncpu = (int)v;
        } else {
            fprintf(stderr,
                    "typev: TV_WORKERS='%s' is not a count between 0 and 1024; using %d\n",
                    nw, ncpu);
        }
    }
    tv_env_free(nw);
    FILE* report = result_stream();
    tv_runtime* rt = tv_runtime_create(prog, (uint32_t)ncpu, 4, TV_PID_CAPACITY);

    int user_argi = argi + 1;
    tv_runtime_set_args(rt, argc - user_argi, &argv[user_argi]);

#ifdef TV_DEBUG_STATS
    tv_runtime_set_stats_path(rt, path);
#endif
#ifdef TV_DEBUG_COUNTERS
    g_sigalrm_runtime = rt;
#endif

    tv_runtime_wait(rt);

    int failed = rt->root_exit_status != 0;
    int result = failed ? rt->root_error_code : (int)(uint8_t)rt->root_result.u64;
    if (report) {
        fprintf(report, failed ? "typev: process crashed (exit code %d)\n" : "typev: exit code %d\n", result);
        fclose(report);
    }

#ifdef TV_DEBUG_COUNTERS
    tv_debug_dump_shutdown();
#endif
    tv_runtime_destroy(rt, 1 );
    tv_program_free(prog);
    tv_arena_cage_destroy();

    return result;
}
