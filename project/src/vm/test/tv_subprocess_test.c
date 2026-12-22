/* Drives the vendored subprocess library directly, without the VM. The child
 * in every case is this same binary re-run with a mode word as argv[1]. */
#include "vendor/subprocess/subprocess.h"

#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#ifdef _WIN32
#include <windows.h>
#include <direct.h>
#include <fcntl.h>
#include <io.h>
#define tv_sleep_ms(ms) Sleep((DWORD)(ms))
#define tv_getcwd(b, n) _getcwd((b), (int)(n))
#define tv_mkdir(p)     _mkdir(p)
#else
#include <unistd.h>
#include <signal.h>
#include <sys/stat.h>
#include <sys/wait.h>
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

enum { BULK_BYTES = 200000 };

static unsigned char pattern(size_t at, int stream) {
    return (unsigned char)(at ^ (stream == 0 ? 0x55 : 0xaa));
}

static int emit_bulk(FILE* dest, int stream) {
    unsigned char buf[4096];
    for (size_t at = 0; at < BULK_BYTES;) {
        size_t n = BULK_BYTES - at;
        if (n > sizeof buf) n = sizeof buf;
        for (size_t i = 0; i < n; i++) buf[i] = pattern(at + i, stream);
        if (fwrite(buf, 1, n, dest) != n) return 1;
        at += n;
    }
    return 0;
}

static int child_main(const char* mode) {
#ifndef _WIN32
    if (!strcmp(mode, "null-streams")) {
        struct stat expected, actual;
        if (stat("/dev/null", &expected) != 0) return 1;
        for (int i = 0; i < 3; i++) {
            if (fstat(i, &actual) != 0 || !S_ISCHR(actual.st_mode) || actual.st_rdev != expected.st_rdev) return 2;
        }
        char ch;
        return read(0, &ch, 1) != 0 || write(1, "x", 1) != 1 || write(2, "y", 1) != 1;
    }
    if (!strcmp(mode, "closed-launch")) {
        const char* argv[] = {self_path, "cat", NULL};
        for (int i = 0; i < 3; i++) close(i);
        tv_subprocess* child = tv_subprocess_spawnv(argv, NULL);
        if (!child) return 1;
        int sent = tv_subprocess_write_stdin(child, "x", 1) == 1;
        tv_subprocess_close_stdin(child);
        char ch;
        int echoed = tv_subprocess_read_stdout(child, &ch, 1) == 1 && ch == 'x';
        tv_subprocess_status st;
        int done = tv_subprocess_wait(child, &st) == TV_SP_OK && st.exited && st.exit_code == 0;
        tv_subprocess_destroy(child);
        return !(sent && echoed && done);
    }
#endif
    if (!strcmp(mode, "bulk-out") || !strcmp(mode, "bulk-err") || !strcmp(mode, "early-eof")) {
#ifdef _WIN32
        _setmode(_fileno(stdout), _O_BINARY);
        _setmode(_fileno(stderr), _O_BINARY);
#endif
        int first = !strcmp(mode, "bulk-err");
        FILE* streams[] = {stdout, stderr};
        if (emit_bulk(streams[first], first)) return 96;
        if (!strcmp(mode, "early-eof")) fclose(streams[first]);
        if (emit_bulk(streams[!first], !first)) return 96;
        return 7;
    }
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

static void case_capture(const char* mode) {
    printf("paired reads (%s)\n", mode);
    const char* argv[3];
    child_argv(mode, argv);
    tv_subprocess* p = tv_subprocess_spawnv(argv, NULL);
    ok(p != NULL, "spawn succeeded");
    if (!p) return;
#ifndef _WIN32
    pid_t pid = (pid_t)tv_subprocess_pid(p);
#endif
    unsigned char out[16381], err[8191];
    size_t n[2], total[2] = {0, 0};
    unsigned char* buf[] = {out, err};
    ok(tv_subprocess_read_output(p, out, 0, err, sizeof err, &n[0], &n[1]) < 0 && errno == EINVAL,
       "empty stdout buffer rejected");
    ok(tv_subprocess_read_output(p, out, sizeof out, err, 0, &n[0], &n[1]) < 0 && errno == EINVAL,
       "empty stderr buffer rejected");
    ok(tv_subprocess_read_output(p, out, sizeof out, out, sizeof out, &n[0], &n[1]) < 0 &&
       errno == EINVAL, "aliased stream buffers rejected");
    ok(tv_subprocess_read_output(p, out, sizeof out, err, sizeof err, &n[0], &n[0]) < 0 &&
       errno == EINVAL, "aliased count outputs rejected");
    int exact = 1;
    for (;;) {
        if (tv_subprocess_read_output(p, out, sizeof out, err, sizeof err, &n[0], &n[1]) < 0 ||
            n[0] > sizeof out || n[1] > sizeof err) {
            exact = 0;
            break;
        }
        if (!n[0] && !n[1]) break;
        for (int j = 0; j < 2; j++) {
            for (size_t i = 0; i < n[j]; i++) {
                if (buf[j][i] != pattern(total[j] + i, j)) exact = 0;
            }
            total[j] += n[j];
        }
    }
    ok(exact && total[0] == BULK_BYTES && total[1] == BULK_BYTES, "both binary streams intact");
    ok(tv_subprocess_stdout_fd(p) == -1 && tv_subprocess_stderr_fd(p) == -1, "both pipes closed");
    tv_subprocess_status st;
    if (tv_subprocess_wait_timeout(p, &st, 2000) != TV_SP_OK || st.running) {
        ok(0, "child exited in time");
        tv_subprocess_kill(p);
        tv_subprocess_wait(p, &st);
    } else {
        ok(st.exited && st.exit_code == 7 && !st.signaled, "child exit status");
        ok(tv_subprocess_poll(p, &st) == TV_SP_OK && !st.running && st.exit_code == 7,
           "reaped status cached");
#ifndef _WIN32
        ok(waitpid(pid, NULL, WNOHANG) == -1 && errno == ECHILD, "child reaped");
#endif
    }
    tv_subprocess_destroy(p);
}

#ifdef _WIN32
static void case_inherited_input(int headless) {
    printf("selective handle inheritance (%s)\n", headless ? "no stdin" : "private stdin");
    HANDLE saved = GetStdHandle(STD_INPUT_HANDLE), input = NULL, writer = NULL;
    if (!headless) {
        if (!CreatePipe(&input, &writer, NULL, 0)) {
            ok(0, "create private stdin");
            return;
        }
        ok(SetHandleInformation(writer, HANDLE_FLAG_INHERIT, HANDLE_FLAG_INHERIT),
           "unrelated writer is inheritable");
    }
    const char* argv[3];
    child_argv(headless ? "echo" : "cat", argv);
    tv_subprocess_options opts = {0};
    opts.argv = argv;
    opts.inherit_env = 1;
    opts.in.kind = TV_SP_STDIO_INHERIT;
    ok(SetStdHandle(STD_INPUT_HANDLE, input), "set stdin");
    tv_subprocess* p = tv_subprocess_spawn(&opts, NULL);
    ok(SetStdHandle(STD_INPUT_HANDLE, saved), "restore stdin");
    if (input) {
        DWORD flags, n;
        ok(GetHandleInformation(input, &flags) && !(flags & HANDLE_FLAG_INHERIT),
           "parent stdin still private");
        CloseHandle(input);
        if (p) ok(WriteFile(writer, "x", 1, &n, NULL) && n == 1, "write to stdin");
        CloseHandle(writer);
    }
    ok(p != NULL, "spawn succeeded");
    if (!p) return;
    tv_subprocess_status st;
    if (tv_subprocess_wait_timeout(p, &st, 2000) != TV_SP_OK || st.running) {
        ok(0, "no inherited writer keeps stdin open");
        tv_subprocess_kill(p);
        tv_subprocess_wait(p, &st);
    } else {
        char buf[32];
        drain(p, 1, buf, sizeof buf);
        ok(!strcmp(buf, headless ? "to-stdout" : "x"), "child saw the selected handles");
    }
    tv_subprocess_destroy(p);
}
#else
static void case_null_streams(const char* mode) {
    const char* argv[3];
    child_argv(mode, argv);
    tv_subprocess_options opts = {0};
    opts.argv = argv;
    opts.in.kind = opts.out.kind = opts.err.kind = TV_SP_STDIO_IGNORE;
    tv_subprocess* child = tv_subprocess_spawn(&opts, NULL);
    ok(child != NULL, "start child with ignored streams");
    if (!child) return;
    tv_subprocess_status st;
    ok(tv_subprocess_wait(child, &st) == TV_SP_OK && st.exited && st.exit_code == 0, mode);
    tv_subprocess_destroy(child);
}

static void case_capture_error(void) {
    printf("paired read error\n");
    const char* argv[3];
    child_argv("sleep", argv);
    tv_subprocess* p = tv_subprocess_spawnv(argv, NULL);
    ok(p != NULL, "spawn succeeded");
    if (!p) return;
    close(tv_subprocess_stderr_fd(p));
    char out, err;
    size_t n, m;
    ok(tv_subprocess_read_output(p, &out, 1, &err, 1, &n, &m) < 0 && errno == EBADF,
       "bad descriptor reported");
    ok(tv_subprocess_stdout_fd(p) == -1 && tv_subprocess_stderr_fd(p) == -1,
       "read failure closes both streams");
    tv_subprocess_kill(p);
    tv_subprocess_wait(p, NULL);
    tv_subprocess_destroy(p);
}
#endif

#ifdef __APPLE__
static void case_unrelated_writer(void) {
    printf("unrelated pipe writer\n");
    int fds[2];
    if (pipe(fds) != 0) {
        ok(0, "create a pipe before setting close-on-exec");
        return;
    }
    const char* argv[3];
    child_argv("cat", argv);
    tv_subprocess_options opts = {0};
    opts.argv = argv;
    opts.in.kind = TV_SP_STDIO_PIPE;
    opts.out.kind = opts.err.kind = TV_SP_STDIO_IGNORE;
    tv_subprocess* other = tv_subprocess_spawn(&opts, NULL);
    ok(other != NULL, "start a child blocked on its own stdin");

    child_argv("echo", argv);
    opts.in.kind = TV_SP_STDIO_IGNORE;
    opts.out.kind = TV_SP_STDIO_FD;
    opts.out.fd = fds[1];
    tv_subprocess* writer = tv_subprocess_spawn(&opts, NULL);
    close(fds[1]);
    ok(writer != NULL, "pass the writer explicitly to the intended child");
    tv_subprocess_status st;
    if (writer) {
        ok(tv_subprocess_wait(writer, &st) == TV_SP_OK && st.exited && st.exit_code == 7,
           "the intended writer exited");
        tv_subprocess_destroy(writer);
    }
    if (tv_subprocess_set_nonblocking(fds[0], 1) != 0) {
        ok(0, "make the EOF check nonblocking");
    } else {
        char buf[32];
        ok(read(fds[0], buf, sizeof buf) == 9 && !memcmp(buf, "to-stdout", 9),
           "the selected stdout arrived");
        ok(read(fds[0], buf, sizeof buf) == 0, "EOF arrives while the unrelated child is alive");
    }
    close(fds[0]);
    if (other) {
        ok(tv_subprocess_poll(other, &st) == TV_SP_OK && st.running, "the other child is still waiting");
        tv_subprocess_close_stdin(other);
        ok(tv_subprocess_wait(other, &st) == TV_SP_OK && st.exited && st.exit_code == 0, "release the other child");
        tv_subprocess_destroy(other);
    }
}
#endif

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
    ok(tv_subprocess_pid(p) == 0, "a reaped child has no pid");
    ok(tv_subprocess_wait(p, &st) == TV_SP_OK && st.exit_code == 7 &&
       tv_subprocess_pid(p) == 0, "a repeated wait retains status but no pid");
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
    long pid = tv_subprocess_pid(p);
    ok(tv_subprocess_wait_timeout(p, &st, 100) == TV_SP_OK, "wait_timeout returned OK");
    ok(st.running == 1, "child is still running after the timeout");

    memset(&st, 0, sizeof(st));
    ok(tv_subprocess_poll(p, &st) == TV_SP_OK && st.running == 1, "poll agrees it runs");
    ok(pid > 0 && tv_subprocess_pid(p) == pid, "timeout and pending poll keep the pid");

    ok(tv_subprocess_terminate(p) == TV_SP_OK, "terminate returned OK");

    memset(&st, 0, sizeof(st));
    ok(tv_subprocess_wait(p, &st) == TV_SP_OK, "wait reaped it");
    ok(st.running == 0, "child is gone");
    ok(tv_subprocess_pid(p) == 0, "a reaped terminated child has no pid");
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

static void case_argv0(void) {
    printf("custom argv[0]\n");
    const char* argv[] = { self_path, "arguments", "two words", NULL };
    tv_subprocess_options opts = {0};
    opts.argv = argv;
    opts.argv0 = "typec alias\\";
    opts.inherit_env = 1;

    tv_subprocess_error err = TV_SP_OK;
    tv_subprocess* p = tv_subprocess_spawn(&opts, &err);
    ok(p != NULL && err == TV_SP_OK, "spawned the specified program");
    if (p) {
        char out[128];
        drain(p, 1, out, sizeof(out));
        ok(strcmp(out, "typec alias\\|two words") == 0,
           "the child saw the alias and the remaining argument");
        tv_subprocess_status st;
        ok(tv_subprocess_wait(p, &st) == TV_SP_OK && st.exited && st.exit_code == 0,
           "child exited cleanly");
        tv_subprocess_destroy(p);
    }
    ok(argv[0] == self_path, "the caller's vector is unchanged");

    const char* missing[] = { "tv-subprocess-no-such-program", "arguments", "x", NULL };
    opts.argv = missing;
    opts.argv0 = self_path;
    opts.search_path = 1;
    p = tv_subprocess_spawn(&opts, &err);
    ok(!p && err == TV_SP_ERR_NOTFOUND, "a valid argv[0] cannot replace a missing program");
    if (p) {
        tv_subprocess_status st;
        tv_subprocess_wait(p, &st);
        tv_subprocess_destroy(p);
    }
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

    if (argc > 1 && strcmp(argv[1], "arguments") == 0) {
        if (argc != 3) return 98;
        printf("%s|%s", argv[0], argv[2]);
        return 0;
    }
    resolve_self(argv[0]);
    if (argc == 2) return child_main(argv[1]);

    printf("driving %s\n\n", self_path);

    case_streams_and_exit_code();
    case_capture("bulk-out");
    case_capture("bulk-err");
    case_capture("early-eof");
#ifdef _WIN32
    case_inherited_input(0);
    case_inherited_input(1);
#else
    case_capture_error();
    case_null_streams("null-streams");
    case_null_streams("closed-launch");
#endif
#ifdef __APPLE__
    case_unrelated_writer();
#endif
    case_stdin_round_trip();
    case_combine_stderr();
    case_timeout_and_terminate();
    case_explicit_env();
    case_cwd();
    case_argv0();
    case_missing_program();
    case_platform_limits();

    if (fails == 0) {
        printf("\nALL CASES PASSED\n");
        return 0;
    }
    printf("\n%d CHECK(S) FAILED\n", fails);
    return 1;
}
