#ifndef TV_WIN_CONSOLE_TEST_H
#define TV_WIN_CONSOLE_TEST_H

#include <stdio.h>
#include <string.h>
#include "tv_thread.h"

#define CHECK(expr) do { if (!(expr)) return __LINE__; } while (0)

static int run_console_test(int argc, char **argv, int (*test)(void)) {
    if (argc == 2 && !strcmp(argv[1], "--private-console")) {
        DWORD pid;
        CHECK(GetConsoleProcessList(&pid, 1) == 1 && pid == GetCurrentProcessId());
        return test();
    }
    wchar_t image[32768], cmd[] = L"term-test --private-console";
    DWORD size = GetModuleFileNameW(NULL, image, 32768);
    CHECK(size && size < 32768);
    STARTUPINFOW startup = {0};
    startup.cb = sizeof(startup);
    startup.dwFlags = STARTF_USESHOWWINDOW;
    startup.wShowWindow = SW_HIDE;
    PROCESS_INFORMATION process = {0};
    if (!CreateProcessW(image, cmd, NULL, NULL, FALSE, CREATE_NEW_CONSOLE,
                        NULL, NULL, &startup, &process)) {
        fprintf(stderr, "private console unavailable (%lu)\n", GetLastError());
        return 1;
    }
    CloseHandle(process.hThread);
    DWORD code = 1;
    if (WaitForSingleObject(process.hProcess, 10000) != WAIT_OBJECT_0) {
        TerminateProcess(process.hProcess, 1);
        WaitForSingleObject(process.hProcess, 2000);
        fprintf(stderr, "private console test timed out\n");
    } else if (!GetExitCodeProcess(process.hProcess, &code)) {
        code = 1;
    }
    CloseHandle(process.hProcess);
    if (code) fprintf(stderr, "private console check failed at line or exit code %lu\n", code);
    return code != 0;
}

#endif
