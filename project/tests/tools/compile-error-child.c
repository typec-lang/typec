#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#if defined(_WIN32)
#include <windows.h>
#include <io.h>
#include <fcntl.h>
#else
#include <signal.h>
#include <unistd.h>
#endif

/* Controlled child for testing the harness protocol, not a Type-C compiler. */
int main(int argc, char **argv) {
    if (argc != 4 || strcmp(argv[1], "_compile-error-probe") != 0) return 64;
    const char *mode = getenv("TC_COMPILE_ERROR_CASE");
    if (!mode) return 64;
    const char *newline = strcmp(mode, "crlf") == 0 ? "\r\n" : "\n";
#if defined(_WIN32)
    _setmode(_fileno(stdout), _O_BINARY);
    _setmode(_fileno(stderr), _O_BINARY);
#endif
    const char *code = strcmp(mode, "valid-021") == 0 ? "TCE09032" : "TCE09028";
    int phase = 2, modules = 1, errors = 2, records = 2;
    unsigned line = strcmp(mode, "wrong-line") == 0 ? 9 : 8;
    if (strcmp(mode, "checker") == 0) phase = 1;
    if (strcmp(mode, "image") == 0) phase = 3;
    if (strcmp(mode, "success") == 0) phase = 0;
    if (strcmp(mode, "modules") == 0) modules = 2;
    if (strcmp(mode, "zero-errors") == 0) errors = 0;
    if (strcmp(mode, "missing-error") == 0) records = 1;
    if (strcmp(mode, "extra-error") == 0) records = 3;
    if (strcmp(mode, "empty-errors") == 0) records = 0;
    if (strcmp(mode, "internal") == 0) code = "TCE900";
    if (strcmp(mode, "bad-report") == 0) puts("unrecognized report");
    printf("compile-probe %d %d %d%s", phase, modules, errors, newline);
    if (strcmp(mode, "extra-report") == 0) puts("unexpected output");
    for (int i = 0; i < records; i++) {
        if (strcmp(mode, "unlocated") == 0)
            fprintf(stderr, "%s: fixture diagnostic without a location\n", code);
        else if (strcmp(mode, "overflow-line") == 0)
            fprintf(stderr, "%s: fixture diagnostic (line 4294967296)\n", code);
        else
            fprintf(stderr, "%s: fixture diagnostic (line %u)%s", code, line, newline);
    }
    if (strcmp(mode, "stderr-junk") == 0) fputs("unrecognized failure\n", stderr);
    fflush(NULL);
    if (strcmp(mode, "nonzero") == 0) return 7;
    if (strcmp(mode, "crash") == 0) {
#if defined(_WIN32)
        ExitProcess(0xC0000005UL);
#else
        kill(getpid(), SIGKILL);
#endif
    }
    if (strcmp(mode, "timeout") == 0) {
#if defined(_WIN32)
        Sleep(65000);
#else
        sleep(65);
#endif
    }
    return 0;
}
