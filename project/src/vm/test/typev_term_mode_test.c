#include "win_console_test.h"

static LONG fail_a, fail_b;
static volatile LONG writes, writing, overlap;

static BOOL WINAPI set_mode(HANDLE handle, DWORD mode) {
    LONG call = InterlockedIncrement(&writes);
    if (call == fail_a || call == fail_b) {
        SetLastError(ERROR_ACCESS_DENIED);
        return FALSE;
    }
    if (InterlockedIncrement(&writing) != 1) InterlockedExchange(&overlap, 1);
    tv_sleep_us(2000);
    BOOL result = SetConsoleMode(handle, mode);
    InterlockedDecrement(&writing);
    return result;
}

#define SetConsoleMode set_mode
#include "ffi/ffi_libterm.c"
#undef SetConsoleMode

static void failures(LONG a, LONG b) {
    writes = 0;
    fail_a = a;
    fail_b = b;
}

static int change(int enable) {
    tv_reg result;
    if (enable) ffi_term_enable_raw_mode(NULL, &result);
    else ffi_term_disable_raw_mode(NULL, &result);
    return (int)result.i64;
}

static int modes(DWORD input, DWORD output) {
    DWORD in, out;
    return GetConsoleMode(GetStdHandle(STD_INPUT_HANDLE), &in) && in == input &&
           GetConsoleMode(GetStdHandle(STD_OUTPUT_HANDLE), &out) && out == output;
}

enum { WORKERS = 8 };
static tv_mutex_t lock = TV_MUTEX_INIT;
static tv_cond_t go;
static int ready;

static void *toggle(void *arg) {
    int *request = arg;
    tv_mutex_lock(&lock);
    if (++ready == WORKERS) tv_cond_broadcast(&go);
    while (ready != WORKERS) tv_cond_wait(&go, &lock);
    tv_mutex_unlock(&lock);
    *request = change(*request);
    return NULL;
}

static int concurrent_changes(int enable) {
    tv_thread_t workers[WORKERS];
    int results[WORKERS];
    ready = 0;
    failures(0, 0);
    for (int i = 0; i < WORKERS; i++) {
        results[i] = enable;
        if (tv_thread_create(&workers[i], toggle, &results[i], 0)) _Exit(__LINE__);
    }
    for (int i = 0; i < WORKERS; i++) tv_thread_join(workers[i], NULL);
    int success = 0;
    for (int i = 0; i < WORKERS; i++) {
        CHECK(results[i] == 0 || results[i] == -1);
        success += results[i] == 0;
    }
    CHECK(success == (enable ? WORKERS : 1));
    CHECK(writes == 2 && !overlap);
    return 0;
}

static int exercise(void) {
    DWORD input, output;
    CHECK(GetConsoleMode(GetStdHandle(STD_INPUT_HANDLE), &input));
    CHECK(GetConsoleMode(GetStdHandle(STD_OUTPUT_HANDLE), &output));
    DWORD raw_in = (input & ~(ENABLE_LINE_INPUT | ENABLE_ECHO_INPUT | ENABLE_PROCESSED_INPUT))
                   | ENABLE_VIRTUAL_TERMINAL_INPUT;
    DWORD raw_out = output | ENABLE_VIRTUAL_TERMINAL_PROCESSING | DISABLE_NEWLINE_AUTO_RETURN;
    if (input == raw_in) {
        input |= ENABLE_LINE_INPUT | ENABLE_ECHO_INPUT | ENABLE_PROCESSED_INPUT;
        CHECK(SetConsoleMode(GetStdHandle(STD_INPUT_HANDLE), input));
    }
    if (output == raw_out) {
        output &= ~DISABLE_NEWLINE_AUTO_RETURN;
        CHECK(SetConsoleMode(GetStdHandle(STD_OUTPUT_HANDLE), output));
    }
    CHECK(modes(input, output));

    CHECK(change(1) == 0 && modes(raw_in, raw_out));
    CHECK(change(1) == 0 && modes(raw_in, raw_out));
    CHECK(change(0) == 0 && modes(input, output));
    CHECK(change(0) == -1 && modes(input, output) && writes == 4);

    failures(1, 0);
    CHECK(change(1) == -1 && modes(input, output) && writes == 1);
    CHECK(change(0) == -1 && modes(input, output));
    failures(2, 0);
    CHECK(change(1) == -1 && modes(input, output) && writes == 3);
    CHECK(change(0) == -1 && modes(input, output));
    failures(2, 3);
    CHECK(change(1) == -1 && modes(raw_in, output));
    CHECK(change(1) == -1 && writes == 3);
    CHECK(change(0) == 0 && modes(input, output) && writes == 4);

    for (int fail = 1; fail <= 3; fail++) {
        failures(0, 0);
        CHECK(change(1) == 0 && modes(raw_in, raw_out));
        failures(fail & 1, fail & 2);
        CHECK(change(0) == -1 && writes == 2);
        CHECK(modes((fail & 1) ? raw_in : input, (fail & 2) ? raw_out : output));
        CHECK(change(1) == -1 && writes == 2);
        CHECK(change(0) == 0 && modes(input, output));
        CHECK(writes == (fail == 3 ? 4 : 3));
        CHECK(change(0) == -1 && modes(input, output));
    }

    tv_cond_init(&go);
    int rc = concurrent_changes(1);
    if (rc) return rc;
    CHECK(modes(raw_in, raw_out));
    rc = concurrent_changes(0);
    if (rc) return rc;
    CHECK(modes(input, output));
    tv_cond_destroy(&go);
    return 0;
}

int main(int argc, char **argv) {
    return run_console_test(argc, argv, exercise);
}
