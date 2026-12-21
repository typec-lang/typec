#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <stdio.h>
#include <stdlib.h>
#include <wchar.h>

static int fail_change, installs, removals;

static BOOL WINAPI test_console_handler(PHANDLER_ROUTINE fn, BOOL add) {
    if (add) installs++;
    else removals++;
    if (fail_change) {
        SetLastError(ERROR_ACCESS_DENIED);
        return FALSE;
    }
    return SetConsoleCtrlHandler(fn, add);
}

#define SetConsoleCtrlHandler test_console_handler
#include "ffi/ffi_stdsignal.c"
#undef SetConsoleCtrlHandler

enum { CASE_NOTIFY, CASE_IGNORE, CASE_RESET, CASE_FAILURE };

static volatile sig_atomic_t observed;

static void observe_default(int sig) {
    observed = sig;
}

static int child(int id, int mode) {
    int other = id == TV_SIG_INT ? TV_SIG_TERM : TV_SIG_INT;
    int crt = id == TV_SIG_INT ? SIGINT : SIGTERM;
    DWORD event = id == TV_SIG_INT ? CTRL_C_EVENT : CTRL_BREAK_EVENT;
    DWORD other_event = id == TV_SIG_INT ? CTRL_BREAK_EVENT : CTRL_C_EVENT;
    switch (mode) {
        case CASE_NOTIFY:
            if (do_notify(id) || do_raise(id)) return 1;
            if (do_try_poll() != id || do_try_poll() != 0) return 2;
            if (!ctrl_handler(event) || do_try_poll() != id || do_try_poll()) return 3;
            if (ctrl_handler(other_event)) return 4;
            if (id == TV_SIG_INT && (!ctrl_handler(CTRL_CLOSE_EVENT) || do_try_poll() != id)) return 5;
            if (do_notify(other) || installs != 1) return 6;
            if (do_reset(id) || removals || ctrl_handler(event)) return 7;
            if (!ctrl_handler(other_event) || do_try_poll() != other || do_try_poll()) return 8;
            if (do_reset(other) || removals != 1) return 9;
            break;
        case CASE_IGNORE:
            if (do_ignore(id) || do_raise(id) || do_try_poll()) return 10;
            if (!ctrl_handler(event) || do_try_poll()) return 11;
            if (do_notify(id) || do_raise(id) || do_try_poll() != id || do_try_poll()) return 12;
            if (do_reset(id)) return 13;
            break;
        case CASE_RESET:
            if (do_notify(id) || do_reset(id) || ctrl_handler(event)) return 14;
            if (signal(crt, observe_default) == SIG_ERR) return 15;
            if (do_raise(id) || observed != crt || do_try_poll()) return 16;
            break;
        case CASE_FAILURE:
            fail_change = 1;
            if (do_notify(id) != -EIO || do_ignore(id) != -EIO || installs != 2) return 17;
            if (ctrl_handler(event) || do_try_poll()) return 18;
            fail_change = 0;
            if (do_notify(id) || installs != 3 || do_raise(id) || do_try_poll() != id) return 19;
            fail_change = 1;
            if (do_reset(id) != -EIO || !ctrl_handler(event) || do_try_poll() != id) return 20;
            fail_change = 0;
            if (do_reset(id) || removals != 2 || ctrl_handler(event)) return 21;
            break;
        default:
            return 22;
    }
    return 0;
}

static int isolated(const wchar_t *image, int id, int mode) {
    wchar_t cmd[64];
    if (swprintf(cmd, 64, L"signal-test %d %d", id, mode) < 0) return 1;
    STARTUPINFOW startup = {0};
    startup.cb = sizeof(startup);
    startup.dwFlags = STARTF_USESHOWWINDOW;
    startup.wShowWindow = SW_HIDE;
    PROCESS_INFORMATION process = {0};
    if (!CreateProcessW(image, cmd, NULL, NULL, FALSE, CREATE_NEW_CONSOLE,
                        NULL, NULL, &startup, &process)) {
        fprintf(stderr, "signal test child creation failed (%lu)\n", GetLastError());
        return 1;
    }
    CloseHandle(process.hThread);
    DWORD code = 1;
    if (WaitForSingleObject(process.hProcess, 5000) != WAIT_OBJECT_0) {
        TerminateProcess(process.hProcess, 1);
        WaitForSingleObject(process.hProcess, 2000);
        fprintf(stderr, "signal %d case %d timed out\n", id, mode);
    } else if (!GetExitCodeProcess(process.hProcess, &code)) {
        code = 1;
    }
    CloseHandle(process.hProcess);
    printf("signal %d case %d exited %lu\n", id, mode, code);
    return code != 0;
}

int main(int argc, char **argv) {
    if (argc == 3) return child(atoi(argv[1]), atoi(argv[2]));
    wchar_t image[32768];
    DWORD size = GetModuleFileNameW(NULL, image, 32768);
    if (!size || size >= 32768) return 1;
    int failures = 0;
    for (int mode = CASE_NOTIFY; mode <= CASE_FAILURE; mode++) {
        failures += isolated(image, TV_SIG_INT, mode);
        failures += isolated(image, TV_SIG_TERM, mode);
    }
    return failures != 0;
}
