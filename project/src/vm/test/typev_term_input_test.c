#include "win_console_test.h"

static HANDLE input, waiting;
static int scripted, fail_read, fail_wait, refill;
static ULONGLONG ticks;
static unsigned waits;

static INPUT_RECORD key(WORD code, char ch, BOOL down) {
    INPUT_RECORD record = {0};
    record.EventType = KEY_EVENT;
    record.Event.KeyEvent.bKeyDown = down;
    record.Event.KeyEvent.wVirtualKeyCode = code;
    record.Event.KeyEvent.wRepeatCount = 1;
    record.Event.KeyEvent.uChar.AsciiChar = ch;
    return record;
}

static int send_records(INPUT_RECORD *records, DWORD count) {
    DWORD written;
    return WriteConsoleInputA(input, records, count, &written) && written == count;
}

static ULONGLONG WINAPI now_ms(void) {
    return scripted ? ticks : GetTickCount64();
}

static DWORD WINAPI wait_console(HANDLE handle, DWORD timeout) {
    if (fail_wait) return WAIT_FAILED;
    if (scripted) {
        if (waits >= 4 || timeout != 100 - 30 * waits) return WAIT_FAILED;
        if (++waits == 4) {
            ticks += 10;
            return WAIT_TIMEOUT;
        }
        ticks += 30;
        INPUT_RECORD up = key('Z', 'Z', FALSE);
        if (!send_records(&up, 1)) return WAIT_FAILED;
        return WaitForSingleObject(handle, 0);
    }
    if (waiting) SetEvent(waiting);
    return WaitForSingleObject(handle, timeout);
}

static BOOL WINAPI read_console(HANDLE handle, PINPUT_RECORD buffer, DWORD size, LPDWORD count) {
    if (fail_read) {
        *count = 0;
        return fail_read == 2;
    }
    BOOL ok = ReadConsoleInputA(handle, buffer, size, count);
    if (ok && refill) {
        refill = 0;
        INPUT_RECORD a = key('A', 'A', TRUE);
        if (!send_records(&a, 1)) return FALSE;
    }
    return ok;
}

#define ReadConsoleInputA read_console
#define WaitForSingleObject wait_console
#define GetTickCount64 now_ms
#include "ffi/ffi_libterm.c"
#undef GetTickCount64
#undef WaitForSingleObject
#undef ReadConsoleInputA

static int timed(uint64_t ms) {
    tv_reg args;
    args.u64 = ms;
    ffi_term_read_byte_timeout(NULL, &args);
    return (int)args.i64;
}

static int one(void) {
    tv_reg args;
    ffi_term_read_byte(NULL, &args);
    return (int)args.i64;
}

static int many(uint8_t *bytes, uint64_t len, uint64_t max) {
    tv_array array = {0};
    array.len = len;
    array.data = bytes;
    tv_reg args[2];
    args[0].ptr = (uintptr_t)&array;
    args[1].u64 = max;
    ffi_term_read_bytes(NULL, args);
    return (int)args[0].i64;
}

static void *send_later(void *arg) {
    if (WaitForSingleObject(waiting, 2000) != WAIT_OBJECT_0) return NULL;
    tv_sleep_us(40000);
    INPUT_RECORD a = key('A', 'A', TRUE);
    *(int *)arg = send_records(&a, 1);
    return NULL;
}

static int timeouts(void) {
    ULONGLONG start = GetTickCount64();
    CHECK(timed(0) == -2 && GetTickCount64() - start < 500);
    start = GetTickCount64();
    CHECK(timed(50) == -2 && GetTickCount64() - start >= 30);

    const uint64_t delays[] = {500, UINT64_C(2147483648), UINT64_C(4294967296), UINT64_MAX};
    for (unsigned i = 0; i < 4; i++) {
        CHECK(term_timeout_ms(delays[i]) == (i ? INT32_MAX : 500));
        waiting = CreateEventW(NULL, TRUE, FALSE, NULL);
        CHECK(waiting);
        tv_thread_t writer;
        int sent = 0;
        CHECK(!tv_thread_create(&writer, send_later, &sent, 0));
        int result = timed(delays[i]);
        tv_thread_join(writer, NULL);
        CloseHandle(waiting);
        waiting = NULL;
        CHECK(sent && result == 65 && timed(0) == -2);
    }

    INPUT_RECORD records[] = {{0}, key('A', 'A', FALSE), key(VK_SHIFT, 0, TRUE), key('A', 'A', TRUE)};
    records[0].EventType = WINDOW_BUFFER_SIZE_EVENT;
    records[0].Event.WindowBufferSizeEvent.dwSize.X = 80;
    records[0].Event.WindowBufferSizeEvent.dwSize.Y = 24;
    CHECK(send_records(records, 4) && timed(500) == 65);
    CHECK(send_records(records, 4) && timed(0) == 65);
    CHECK(send_records(records, 3) && timed(0) == -2);
    start = GetTickCount64();
    CHECK(send_records(records, 3) && timed(50) == -2 && GetTickCount64() - start >= 30);

    refill = 1;
    CHECK(send_records(&records[1], 1) && timed(0) == -2 && timed(0) == 65);
    scripted = 1;
    CHECK(timed(100) == -2 && waits == 4 && ticks == 100);
    scripted = 0;
    fail_wait = 1;
    CHECK(timed(500) == -1);
    fail_wait = 0;
    CHECK(send_records(&records[3], 1));
    fail_read = 1;
    CHECK(timed(500) == -1);
    fail_read = 2;
    CHECK(timed(0) == -1);
    fail_read = 0;
    CHECK(timed(0) == 65 && timed(0) == -2);
    return 0;
}

static int arrows(void) {
    INPUT_RECORD records[] = {key(VK_UP, 0, TRUE), key(VK_DOWN, 0, TRUE),
                              key(VK_RIGHT, 0, TRUE), key(VK_LEFT, 0, TRUE), key('B', 'B', TRUE)};
    uint8_t bytes[14];
    memset(bytes, 0xff, sizeof(bytes));
    CHECK(send_records(records, 5));
    CHECK(many(bytes, 0, UINT64_MAX) == 0 && many(bytes, 14, 0) == 0);
    CHECK(many(bytes + 1, 12, UINT64_MAX) == 12);
    CHECK(bytes[0] == 0xff && bytes[13] == 0xff);
    CHECK(!memcmp(bytes + 1, "\x1b[A\x1b[B\x1b[C\x1b[D", 12));
    CHECK(timed(0) == 'B' && timed(0) == -2);

    CHECK(send_records(records, 2));
    CHECK(many(bytes, 1, 8) == 1 && bytes[0] == 27);
    CHECK(timed(0) == '[' && one() == 'A');
    CHECK(many(bytes, 8, 2) == 2 && bytes[0] == 27 && bytes[1] == '[');
    CHECK(many(bytes, 8, 8) == 1 && bytes[0] == 'B');
    records[3].Event.KeyEvent.wRepeatCount = 2;
    CHECK(send_records(&records[3], 1) && many(bytes, 8, 8) == 6);
    CHECK(!memcmp(bytes, "\x1b[D\x1b[D", 6) && timed(0) == -2);
    return 0;
}

static int redirected(void) {
    HANDLE reader, writer;
    DWORD size;
    uint8_t byte = 0;
    INPUT_RECORD up = key(VK_UP, 0, TRUE);
    CHECK(send_records(&up, 1) && timed(0) == 27);
    CHECK(CreatePipe(&reader, &writer, NULL, 0));
    CHECK(WriteFile(writer, "R", 1, &size, NULL) && size == 1);
    CHECK(SetStdHandle(STD_INPUT_HANDLE, reader));
    CHECK(timed(0) == -1 && timed(500) == -1 && one() == -1);
    CHECK(many(&byte, 1, 1) == -1 && many(&byte, 0, 1) == 0);
    CHECK(SetStdHandle(STD_INPUT_HANDLE, input));
    CloseHandle(writer);
    CHECK(ReadFile(reader, &byte, 1, &size, NULL) && size == 1 && byte == 'R');
    CloseHandle(reader);
    CHECK(timed(0) == '[' && timed(0) == 'A' && timed(0) == -2);
    return 0;
}

static int exercise(void) {
    input = GetStdHandle(STD_INPUT_HANDLE);
    DWORD mode;
    CHECK(GetConsoleMode(input, &mode) && FlushConsoleInputBuffer(input));
    int rc = timeouts();
    if (!rc) rc = arrows();
    if (!rc) rc = redirected();
    return rc;
}

int main(int argc, char **argv) {
    return run_console_test(argc, argv, exercise);
}
