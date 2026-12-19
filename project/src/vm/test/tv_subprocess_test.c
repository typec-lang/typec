/* Drives the vendored subprocess library directly, without the VM. The child
 * in every case is this same binary re-run with a mode word as argv[1]. */
#include "vendor/subprocess/subprocess.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#ifdef _WIN32
#include <windows.h>
#include <direct.h>
#define tv_sleep_ms(ms) Sleep((DWORD)(ms))
#define tv_getcwd(b, n) _getcwd((b), (int)(n))
#define tv_mkdir(p)     _mkdir(p)
#else
#include <unistd.h>
#include <signal.h>
#include <sys/stat.h>
#include <limits.h>
#define tv_sleep_ms(ms) usleep((useconds_t)(ms) * 1000)
#define tv_getcwd(b, n) getcwd((b), (n))
#define tv_mkdir(p)     mkdir((p), 0755)
#endif

static int fails = 0;
#ifdef PATH_MAX
static char self_path[PATH_MAX];
#else
static char self_path[1024];
#endif

static void ok(int cond, const char* what) {
    if (cond) {
        printf("  ok   %s\n", what);
    } else {
        printf("  FAIL %s\n", what);
        fails++;
    }
}

/* ---- child modes ------------------------------------------------------- */

static int child_main(const char* mode) {
    if (strcmp(mode, "echo") == 0) {
        fputs("to-stdout", stdout);
        fflush(stdout);
        fputs("to-stderr", stderr);
        fflush(stderr);
        return 7;
    }
    if (strcmp(mode, "cat") == 0) {
        int c;
        while ((c = fgetc(stdin)) != EOF) fputc(c, stdout);
        fflush(stdout);
        return 0;
    }
    if (strcmp(mode, "sleep") == 0) {
        tv_sleep_ms(10000);
        return 0;
    }
    if (strcmp(mode, "cwd") == 0) {
        char buf[1024];
        if (!tv_getcwd(buf, sizeof(buf))) return 1;
        fputs(buf, stdout);
        fflush(stdout);
        return 0;
    }
    if (strcmp(mode, "env") == 0) {
        const char* v = getenv("TV_SP_TEST");
        fputs(v ? v : "(unset)", stdout);
        fflush(stdout);
        return 0;
    }
    fprintf(stderr, "unknown child mode %s\n", mode);
    return 97;
}

/* ---- helpers ----------------------------------------------------------- */

/* Reads a parent-side stream to EOF. Returns the byte count; buf is always
 * NUL-terminated. */
static size_t drain(tv_subprocess* p, int which, char* buf, size_t cap) {
    size_t total = 0;
    for (;;) {
        ssize_t n = which == 1 ? tv_subprocess_read_stdout(p, buf + total, cap - 1 - total)
                               : tv_subprocess_read_stderr(p, buf + total, cap - 1 - total);
        if (n <= 0) break;
        total += (size_t)n;
        if (total >= cap - 1) break;
    }
    buf[total] = 0;
    return total;
}

static void child_argv(const char* mode, const char* argv[3]) {
    argv[0] = self_path;
    argv[1] = mode;
    argv[2] = NULL;
}

/* ---- cases ------------------------------------------------------------- */

static void case_streams_and_exit_code(void) {
    printf("streams and exit code\n");
    const char* argv[3];
    child_argv("echo", argv);

    tv_subprocess_options opts;
    memset(&opts, 0, sizeof(opts));
    opts.argv = argv;
    opts.inherit_env = 1;

    tv_subprocess_error err = TV_SP_OK;
    tv_subprocess* p = tv_subprocess_spawn(&opts, &err);
    ok(p != NULL, "spawn succeeded");
    if (!p) return;

    ok(tv_subprocess_pid(p) > 0, "pid is set");

    /* The waitable object differs: Windows has the process HANDLE, POSIX has a
       readiness descriptor. Each is unsupported on the other. */
    {
        tv_subprocess_error wait_err = TV_SP_OK;
        int efd = tv_subprocess_exit_fd(p, &wait_err);
#if defined(_WIN32)
        ok(tv_subprocess_native_handle(p) != NULL, "native handle is set");
        ok(efd < 0 && wait_err == TV_SP_ERR_UNSUPPORTED,
           "exit fd reports unsupported");
#else
        ok(tv_subprocess_native_handle(p) == NULL, "no native handle on POSIX");
        ok(efd >= 0 && wait_err == TV_SP_OK, "exit fd is set");
#endif
    }

    char out[256], errbuf[256];
    drain(p, 1, out, sizeof(out));
    drain(p, 2, errbuf, sizeof(errbuf));
    ok(strcmp(out, "to-stdout") == 0, "stdout reached the parent");
    ok(strcmp(errbuf, "to-stderr") == 0, "stderr reached the parent");

    tv_subprocess_status st;
    memset(&st, 0, sizeof(st));
    ok(tv_subprocess_wait(p, &st) == TV_SP_OK, "wait returned OK");
    ok(st.exited == 1, "child exited normally");
    ok(st.exit_code == 7, "exit code survived");
    tv_subprocess_destroy(p);
}

static void case_stdin_round_trip(void) {
    printf("stdin round trip\n");
    const char* argv[3];
    child_argv("cat", argv);

    tv_subprocess_options opts;
    memset(&opts, 0, sizeof(opts));
    opts.argv = argv;
    opts.inherit_env = 1;

    tv_subprocess* p = tv_subprocess_spawn(&opts, NULL);
    ok(p != NULL, "spawn succeeded");
    if (!p) return;

    const char msg[] = "ping";
    ssize_t w = tv_subprocess_write_stdin(p, msg, sizeof(msg) - 1);
    ok(w == (ssize_t)(sizeof(msg) - 1), "wrote to child stdin");
    ok(tv_subprocess_close_stdin(p) == 0, "closed child stdin");

    char out[64];
    drain(p, 1, out, sizeof(out));
    ok(strcmp(out, "ping") == 0, "child echoed it back");

    tv_subprocess_status st;
    memset(&st, 0, sizeof(st));
    tv_subprocess_wait(p, &st);
    ok(st.exited == 1 && st.exit_code == 0, "child exited cleanly");
    tv_subprocess_destroy(p);
}

static void case_combine_stderr(void) {
    printf("combined stderr\n");
    const char* argv[3];
    child_argv("echo", argv);

    tv_subprocess_options opts;
    memset(&opts, 0, sizeof(opts));
    opts.argv = argv;
    opts.inherit_env = 1;
    opts.combine_stderr = 1;

    tv_subprocess* p = tv_subprocess_spawn(&opts, NULL);
    ok(p != NULL, "spawn succeeded");
    if (!p) return;

    ok(tv_subprocess_stderr_fd(p) == -1, "no separate stderr stream");

    char out[256];
    drain(p, 1, out, sizeof(out));
    ok(strstr(out, "to-stdout") != NULL, "stdout is in the combined stream");
    ok(strstr(out, "to-stderr") != NULL, "stderr is in the combined stream");

    tv_subprocess_status st;
    memset(&st, 0, sizeof(st));
    tv_subprocess_wait(p, &st);
    tv_subprocess_destroy(p);
}

static void case_timeout_and_terminate(void) {
    printf("timeout and terminate\n");
    const char* argv[3];
    child_argv("sleep", argv);

    tv_subprocess_options opts;
    memset(&opts, 0, sizeof(opts));
    opts.argv = argv;
    opts.inherit_env = 1;

    tv_subprocess* p = tv_subprocess_spawn(&opts, NULL);
    ok(p != NULL, "spawn succeeded");
    if (!p) return;

    tv_subprocess_status st;
    memset(&st, 0, sizeof(st));
    ok(tv_subprocess_wait_timeout(p, &st, 100) == TV_SP_OK, "wait_timeout returned OK");
    ok(st.running == 1, "child is still running after the timeout");

    memset(&st, 0, sizeof(st));
    ok(tv_subprocess_poll(p, &st) == TV_SP_OK && st.running == 1, "poll agrees it runs");

    ok(tv_subprocess_terminate(p) == TV_SP_OK, "terminate returned OK");

    memset(&st, 0, sizeof(st));
    ok(tv_subprocess_wait(p, &st) == TV_SP_OK, "wait reaped it");
    ok(st.running == 0, "child is gone");
#ifdef _WIN32
    /* TerminateProcess is not a signal; the library reports a normal exit. */
    ok(st.exited == 1, "terminate is reported as an exit on Windows");
#else
    ok(st.signaled == 1 && st.term_signal == SIGTERM, "terminate is reported as SIGTERM");
#endif
    tv_subprocess_destroy(p);
}

static void case_explicit_env(void) {
    printf("explicit environment\n");
    const char* argv[3];
    child_argv("env", argv);

    /* SystemRoot is kept on Windows: a CRT program started with it missing can
     * fail before main. The point of the case is the block construction. */
#ifdef _WIN32
    char sysroot[512];
    snprintf(sysroot, sizeof(sysroot), "SystemRoot=%s",
             getenv("SystemRoot") ? getenv("SystemRoot") : "C:\\Windows");
    const char* envp[] = { "TV_SP_TEST=hello", sysroot, NULL };
#else
    const char* envp[] = { "TV_SP_TEST=hello", NULL };
#endif

    tv_subprocess_options opts;
    memset(&opts, 0, sizeof(opts));
    opts.argv = argv;
    opts.envp = envp;

    tv_subprocess* p = tv_subprocess_spawn(&opts, NULL);
    ok(p != NULL, "spawn succeeded");
    if (!p) return;

    char out[256];
    drain(p, 1, out, sizeof(out));
    ok(strcmp(out, "hello") == 0, "the child saw the variable");

    tv_subprocess_status st;
    memset(&st, 0, sizeof(st));
    tv_subprocess_wait(p, &st);
    tv_subprocess_destroy(p);
}

static void case_cwd(void) {
    printf("working directory\n");
    char dir[1024];
#ifdef _WIN32
    char tmp[MAX_PATH];
    DWORD n = GetTempPathA((DWORD)sizeof(tmp), tmp);
    if (n == 0 || n >= sizeof(tmp)) { strcpy(tmp, ".\\"); }
    snprintf(dir, sizeof(dir), "%stv_sp_cwd_case", tmp);
#else
    snprintf(dir, sizeof(dir), "/tmp/tv_sp_cwd_case");
#endif
    tv_mkdir(dir);

    const char* argv[3];
    child_argv("cwd", argv);

    tv_subprocess_options opts;
    memset(&opts, 0, sizeof(opts));
    opts.argv = argv;
    opts.inherit_env = 1;
    opts.cwd = dir;

    tv_subprocess* p = tv_subprocess_spawn(&opts, NULL);
    ok(p != NULL, "spawn succeeded");
    if (!p) return;

    char out[1024];
    drain(p, 1, out, sizeof(out));
    /* Compared by tail, not equality: the path the child reports back may be
     * canonicalised differently from the one handed in. */
    size_t olen = strlen(out);
    const char* leaf = "tv_sp_cwd_case";
    size_t llen = strlen(leaf);
    ok(olen >= llen && strcmp(out + olen - llen, leaf) == 0,
       "the child started in the requested directory");

    tv_subprocess_status st;
    memset(&st, 0, sizeof(st));
    tv_subprocess_wait(p, &st);
    tv_subprocess_destroy(p);
}

static void case_missing_program(void) {
    printf("missing program\n");
    const char* argv[] = { "tv-subprocess-no-such-program", NULL };

    tv_subprocess_options opts;
    memset(&opts, 0, sizeof(opts));
    opts.argv = argv;
    opts.inherit_env = 1;
    opts.search_path = 1;

    tv_subprocess_error err = TV_SP_OK;
    tv_subprocess* p = tv_subprocess_spawn(&opts, &err);
    ok(p == NULL, "spawn refused");
    ok(err == TV_SP_ERR_NOTFOUND, "reported as not found");
    if (p) tv_subprocess_destroy(p);
}

static void case_platform_limits(void) {
    printf("documented platform limits\n");
    const char* argv[3];
    child_argv("sleep", argv);

    tv_subprocess_options opts;
    memset(&opts, 0, sizeof(opts));
    opts.argv = argv;
    opts.inherit_env = 1;

    tv_subprocess* p = tv_subprocess_spawn(&opts, NULL);
    ok(p != NULL, "spawn succeeded");
    if (!p) return;

    tv_subprocess_error err = TV_SP_OK;
    int efd = tv_subprocess_exit_fd(p, &err);
#ifdef _WIN32
    ok(efd == -1 && err == TV_SP_ERR_UNSUPPORTED, "no exit fd on Windows");
    ok(tv_subprocess_set_nonblocking(tv_subprocess_stdout_fd(p), 1) != 0,
       "anonymous pipes cannot go non-blocking on Windows");
    ok(tv_subprocess_signal(p, 2) == TV_SP_ERR_UNSUPPORTED,
       "only SIGTERM and SIGKILL are honoured on Windows");
#else
    (void)efd;
    ok(tv_subprocess_set_nonblocking(tv_subprocess_stdout_fd(p), 1) == 0,
       "pipes go non-blocking on POSIX");
    ok(tv_subprocess_signal(p, SIGINT) == TV_SP_OK, "arbitrary signals work on POSIX");
#endif

    tv_subprocess_kill(p);
    tv_subprocess_status st;
    memset(&st, 0, sizeof(st));
    tv_subprocess_wait(p, &st);
    tv_subprocess_destroy(p);
}

/* ---- driver ------------------------------------------------------------ */

static void resolve_self(const char* argv0) {
#ifdef _WIN32
    if (GetModuleFileNameA(NULL, self_path, (DWORD)sizeof(self_path)) == 0)
        snprintf(self_path, sizeof(self_path), "%s", argv0);
#else
    if (!realpath(argv0, self_path))
        snprintf(self_path, sizeof(self_path), "%s", argv0);
#endif
}

int main(int argc, char** argv) {
    setvbuf(stdout, NULL, _IONBF, 0);
    setvbuf(stderr, NULL, _IONBF, 0);

    if (argc == 2) return child_main(argv[1]);

    resolve_self(argv[0]);
    printf("driving %s\n\n", self_path);

    case_streams_and_exit_code();
    case_stdin_round_trip();
    case_combine_stderr();
    case_timeout_and_terminate();
    case_explicit_env();
    case_cwd();
    case_missing_program();
    case_platform_limits();

    if (fails == 0) {
        printf("\nALL CASES PASSED\n");
        return 0;
    }
    printf("\n%d CHECK(S) FAILED\n", fails);
    return 1;
}
