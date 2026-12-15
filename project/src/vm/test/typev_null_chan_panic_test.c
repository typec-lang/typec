#include "../typev.h"
#include "../tvbc.h"
#include "../tvloader.h"
#include "../tv_runtime.h"
#include "../tv_channel.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <assert.h>
#include "tv_compat.h"

#ifdef _WIN32
#include <windows.h>
#include <io.h>
#include <process.h>
#else
#include <sys/wait.h>
#include <unistd.h>
#include <fcntl.h>
#include <signal.h>
#endif

/* Each subtest runs out of process: the VM aborts on a NULL channel, so the
 * check is on the child's death and on what it printed before dying. */
typedef void (*subtest_fn)(void);

static tv_reg dummy_value = { .u64 = 0 };

static void call_send_null(void) {
    tv_channel_send(NULL, NULL, dummy_value, 0, 0);
}
static void call_recv_null(void) {
    tv_channel_recv(NULL, NULL, 0, 0);
}
static void call_close_null(void) {
    tv_channel_close(NULL, NULL);
}

static void run_null_transport_program(const uint32_t* code,
                                       uint32_t code_count) {
    tv_loaded_program* prog = calloc(1, sizeof(tv_loaded_program));
    if (!prog) _exit(98);
    prog->version = TVBC_VERSION;
    prog->num_functions = 1;
    prog->functions = calloc(1, sizeof(tv_loaded_function));
    if (!prog->functions) _exit(98);
    prog->entry_func_index = 0;

    tv_loaded_function* fn = &prog->functions[0];
    fn->name_index = 0xFFFF;
    fn->const_pool_slots = 0;
    fn->code_size = code_count;
    fn->num_params = 0;
    fn->num_returns = 1;
    fn->max_reg = 3;
    fn->memory = calloc(code_count, sizeof(uint32_t));
    if (!fn->memory) _exit(98);
    memcpy(fn->memory, code, code_count * sizeof(uint32_t));
    fn->base = fn->memory;

    tv_runtime* rt = tv_runtime_create(prog, 1, 4, 256);
    tv_runtime_wait(rt);
}

static void call_prefixed_try_recv_null(void) {
    uint32_t code[] = {
        make_abc(MOV_ZERO, 0, 0, 0),
        make_abc(CHAN_CH_PREFIX, 1, 0, 0),
        make_abc(CHAN_TRY_RECV, 1, 0, 2),
        make_abc(EXIT, 1, 0, 0),
    };
    run_null_transport_program(code, 4);
}

static void call_prefixed_try_send_null(void) {
    uint32_t code[] = {
        make_abc(MOV_ZERO, 0, 0, 0),
        make_abc(MOV_ZERO, 1, 0, 0),
        make_abc(CHAN_CH_PREFIX, 1, 0, 0),
        make_abc(CHAN_TRY_SEND, 0, 1, 2),
        make_abc(EXIT, 1, 0, 0),
    };
    run_null_transport_program(code, 5);
}

static const struct {
    const char* label;
    const char* expected_func;
    subtest_fn  fn;
} SUBTESTS[] = {
    { "send",              "tv_channel_send",              call_send_null },
    { "recv",              "tv_channel_recv",              call_recv_null },
    { "close",             "tv_channel_close",             call_close_null },
    { "prefixed-try-recv", "CHAN_CH_PREFIX/CHAN_TRY_RECV", call_prefixed_try_recv_null },
    { "prefixed-try-send", "CHAN_CH_PREFIX/CHAN_TRY_SEND", call_prefixed_try_send_null },
};
#define NUM_SUBTESTS (int)(sizeof(SUBTESTS) / sizeof(SUBTESTS[0]))

static void err_path_for(const char* label, char* out, size_t out_size) {
#ifdef _WIN32
    char tmp[MAX_PATH];
    DWORD n = GetTempPathA((DWORD)sizeof(tmp), tmp);
    if (n == 0 || n >= sizeof(tmp)) { tmp[0] = '.'; tmp[1] = '\\'; tmp[2] = 0; }
    snprintf(out, out_size, "%snull_chan_panic_%s_%lu.err",
             tmp, label, (unsigned long)GetCurrentProcessId());
#else
    snprintf(out, out_size, "/tmp/null_chan_panic_%s_%d.err",
             label, (int)getpid());
#endif
}

#ifdef _WIN32

/* Cleared behaviour bits make abort() leave exit 3; at the default it reports
 * 0xC0000409, which a crash also reports. */
#define TV_WIN_ABORT_EXIT 3

static int spawn_child(const char* label, const char* err_path) {
    char exe[MAX_PATH];
    if (GetModuleFileNameA(NULL, exe, (DWORD)sizeof(exe)) == 0) {
        fprintf(stderr, "[%s] FAIL: GetModuleFileName failed (%lu)\n",
                label, (unsigned long)GetLastError());
        return -1;
    }

    SECURITY_ATTRIBUTES sa = { sizeof(sa), NULL, TRUE };
    HANDLE herr = CreateFileA(err_path, GENERIC_WRITE,
                              FILE_SHARE_READ | FILE_SHARE_WRITE, &sa,
                              CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, NULL);
    if (herr == INVALID_HANDLE_VALUE) {
        fprintf(stderr, "[%s] FAIL: could not create %s (%lu)\n",
                label, err_path, (unsigned long)GetLastError());
        return -1;
    }

    char cmdline[MAX_PATH + 64];
    snprintf(cmdline, sizeof(cmdline), "\"%s\" %s", exe, label);

    STARTUPINFOA si = { sizeof(si) };
    si.dwFlags    = STARTF_USESTDHANDLES;
    si.hStdInput  = GetStdHandle(STD_INPUT_HANDLE);
    si.hStdOutput = GetStdHandle(STD_OUTPUT_HANDLE);
    si.hStdError  = herr;

    PROCESS_INFORMATION pi;
    BOOL ok = CreateProcessA(exe, cmdline, NULL, NULL, TRUE,
                             CREATE_NO_WINDOW, NULL, NULL, &si, &pi);
    DWORD spawn_err = GetLastError();
    CloseHandle(herr);
    if (!ok) {
        fprintf(stderr, "[%s] FAIL: CreateProcess failed (%lu)\n",
                label, (unsigned long)spawn_err);
        return -1;
    }

    WaitForSingleObject(pi.hProcess, INFINITE);
    DWORD code = 0;
    if (!GetExitCodeProcess(pi.hProcess, &code)) code = 0xFFFFFFFFu;
    CloseHandle(pi.hThread);
    CloseHandle(pi.hProcess);
    return (int)code;
}

static int child_died_by_abort(const char* label, const char* err_path) {
    int code = spawn_child(label, err_path);
    if (code < 0) return 1;
    if (code != TV_WIN_ABORT_EXIT) {
        fprintf(stderr, "[%s] FAIL: expected abort (exit %d), got exit %d "
                "(0x%08X)\n", label, TV_WIN_ABORT_EXIT, code, (unsigned)code);
        return 1;
    }
    return 0;
}

#else

static int child_died_by_abort(const char* label, const char* err_path) {
    int idx = -1;
    for (int i = 0; i < NUM_SUBTESTS; i++)
        if (strcmp(SUBTESTS[i].label, label) == 0) { idx = i; break; }
    if (idx < 0) return 1;

    pid_t pid = fork();
    if (pid == 0) {
        int fd = open(err_path, O_WRONLY | O_CREAT | O_TRUNC, 0644);
        if (fd < 0) _exit(99);
        dup2(fd, STDERR_FILENO);
        close(fd);
        SUBTESTS[idx].fn();
        _exit(100);
    }

    int status = 0;
    if (waitpid(pid, &status, 0) < 0) {
        fprintf(stderr, "[%s] FAIL: waitpid failed\n", label);
        return 1;
    }
    if (!WIFSIGNALED(status) || WTERMSIG(status) != SIGABRT) {
        fprintf(stderr, "[%s] FAIL: expected SIGABRT, got status=0x%x "
                "(WIFEXITED=%d WIFSIGNALED=%d signal=%d exit=%d)\n",
                label, status,
                WIFEXITED(status), WIFSIGNALED(status),
                WIFSIGNALED(status) ? WTERMSIG(status) : -1,
                WIFEXITED(status) ? WEXITSTATUS(status) : -1);
        return 1;
    }
    return 0;
}

#endif

static int run_subtest(const char* label, const char* expected_func) {
    char err_path[512];
    err_path_for(label, err_path, sizeof(err_path));

    if (child_died_by_abort(label, err_path) != 0) {
        remove(err_path);
        return 1;
    }

    FILE* f = fopen(err_path, "r");
    if (!f) {
        fprintf(stderr, "[%s] FAIL: could not open captured stderr\n", label);
        remove(err_path);
        return 1;
    }
    char line[512];
    int found = 0;
    while (fgets(line, sizeof(line), f)) {
        if (strstr(line, "FATAL:") &&
            strstr(line, expected_func) &&
            strstr(line, "NULL channel handle (typec invariant violated)")) {
            found = 1;
            break;
        }
    }
    fclose(f);

    if (!found) {
        fprintf(stderr, "[%s] FAIL: expected FATAL line with %s not found\n",
                label, expected_func);
        remove(err_path);
        return 1;
    }

    remove(err_path);
    fprintf(stderr, "[%s] PASS\n", label);
    return 0;
}

int main(int argc, char** argv) {
    setvbuf(stderr, NULL, _IONBF, 0);

    /* Child mode: the parent re-runs this binary with a subtest label. */
    if (argc == 2) {
        for (int i = 0; i < NUM_SUBTESTS; i++) {
            if (strcmp(SUBTESTS[i].label, argv[1]) != 0) continue;
#ifdef _WIN32
            _set_abort_behavior(0, _WRITE_ABORT_MSG | _CALL_REPORTFAULT);
            SetErrorMode(SEM_FAILCRITICALERRORS | SEM_NOGPFAULTERRORBOX);
#endif
            SUBTESTS[i].fn();
            return 100;
        }
        fprintf(stderr, "unknown subtest %s\n", argv[1]);
        return 97;
    }

    int fails = 0;
    for (int i = 0; i < NUM_SUBTESTS; i++)
        fails += run_subtest(SUBTESTS[i].label, SUBTESTS[i].expected_func);

    if (fails == 0) {
        fprintf(stderr, "ALL %d SUBTESTS PASSED\n", NUM_SUBTESTS);
        return 0;
    }
    fprintf(stderr, "%d SUBTEST(S) FAILED\n", fails);
    return 1;
}
