
#include "tvapi.h"
#include <stdio.h>
#include <string.h>

static uint32_t term_timeout_ms(uint64_t ms) {
    return ms > INT32_MAX ? INT32_MAX : (uint32_t)ms;
}

#ifdef _WIN32

#include <windows.h>
#include <io.h>

static SRWLOCK raw_mode_lock = SRWLOCK_INIT;
static DWORD saved_stdin_mode, saved_stdout_mode;
static int raw_mode_active, restore_stdin, restore_stdout;

static int restore_console_modes(HANDLE hin, HANDLE hout) {
    raw_mode_active = 0;
    if (restore_stdin && SetConsoleMode(hin, saved_stdin_mode)) restore_stdin = 0;
    if (restore_stdout && SetConsoleMode(hout, saved_stdout_mode)) restore_stdout = 0;
    return (restore_stdin || restore_stdout) ? -1 : 0;
}

static int enable_console_raw_mode(void) {
    if (raw_mode_active) return 0;
    if (restore_stdin || restore_stdout) return -1;

    HANDLE hin = GetStdHandle(STD_INPUT_HANDLE);
    HANDLE hout = GetStdHandle(STD_OUTPUT_HANDLE);
    if (hin == INVALID_HANDLE_VALUE || hout == INVALID_HANDLE_VALUE ||
        !GetConsoleMode(hin, &saved_stdin_mode) ||
        !GetConsoleMode(hout, &saved_stdout_mode)) return -1;

    DWORD raw_in = saved_stdin_mode;
    raw_in &= ~(ENABLE_LINE_INPUT | ENABLE_ECHO_INPUT | ENABLE_PROCESSED_INPUT);
    raw_in |= ENABLE_VIRTUAL_TERMINAL_INPUT;
    DWORD raw_out = saved_stdout_mode;
    raw_out |= ENABLE_VIRTUAL_TERMINAL_PROCESSING | DISABLE_NEWLINE_AUTO_RETURN;
    if (!SetConsoleMode(hin, raw_in)) return -1;
    restore_stdin = 1;
    if (!SetConsoleMode(hout, raw_out)) {
        restore_console_modes(hin, hout);
        return -1;
    }
    restore_stdout = 1;
    raw_mode_active = 1;
    return 0;
}

static void ffi_term_enable_raw_mode(tv_core* core, tv_reg* args) {
    AcquireSRWLockExclusive(&raw_mode_lock);
    args[0].i64 = enable_console_raw_mode();
    ReleaseSRWLockExclusive(&raw_mode_lock);
}

static void ffi_term_disable_raw_mode(tv_core* core, tv_reg* args) {
    AcquireSRWLockExclusive(&raw_mode_lock);
    args[0].i64 = (restore_stdin || restore_stdout)
        ? restore_console_modes(GetStdHandle(STD_INPUT_HANDLE), GetStdHandle(STD_OUTPUT_HANDLE))
        : -1;
    ReleaseSRWLockExclusive(&raw_mode_lock);
}

static void ffi_term_get_width(tv_core* core, tv_reg* args) {
    CONSOLE_SCREEN_BUFFER_INFO csbi;
    HANDLE hout = GetStdHandle(STD_OUTPUT_HANDLE);
    if (GetConsoleScreenBufferInfo(hout, &csbi)) {
        args[0].u64 = (uint64_t)(csbi.srWindow.Right - csbi.srWindow.Left + 1);
    } else {
        args[0].u64 = 80;
    }
}

static void ffi_term_get_height(tv_core* core, tv_reg* args) {
    CONSOLE_SCREEN_BUFFER_INFO csbi;
    HANDLE hout = GetStdHandle(STD_OUTPUT_HANDLE);
    if (GetConsoleScreenBufferInfo(hout, &csbi)) {
        args[0].u64 = (uint64_t)(csbi.srWindow.Bottom - csbi.srWindow.Top + 1);
    } else {
        args[0].u64 = 24;
    }
}

static SRWLOCK console_input_lock = SRWLOCK_INIT;
static struct {
    HANDLE source;
    WORD repeats;
    uint8_t bytes[3], size, next;
} pending_key;

enum { CONSOLE_EMPTY = -2, CONSOLE_SKIP = -3 };

static int take_console_byte(HANDLE hin, DWORD* poll_budget) {
    if (!pending_key.repeats || pending_key.source != hin) {
        DWORD available, count;
        if (!GetNumberOfConsoleInputEvents(hin, &available)) return -1;
        if (!available) return CONSOLE_EMPTY;
        if (poll_budget && !*poll_budget) *poll_budget = available;
        INPUT_RECORD rec;
        if (!ReadConsoleInputA(hin, &rec, 1, &count) || !count) return -1;
        if (rec.EventType != KEY_EVENT || !rec.Event.KeyEvent.bKeyDown) return CONSOLE_SKIP;
        KEY_EVENT_RECORD* key = &rec.Event.KeyEvent;
        if (key->uChar.AsciiChar) {
            pending_key.bytes[0] = (uint8_t)key->uChar.AsciiChar;
            pending_key.size = 1;
        } else {
            uint8_t code;
            switch (key->wVirtualKeyCode) {
                case VK_UP:    code = 'A'; break;
                case VK_DOWN:  code = 'B'; break;
                case VK_RIGHT: code = 'C'; break;
                case VK_LEFT:  code = 'D'; break;
                default: return CONSOLE_SKIP;
            }
            pending_key.bytes[0] = 27;
            pending_key.bytes[1] = '[';
            pending_key.bytes[2] = code;
            pending_key.size = 3;
        }
        pending_key.source = hin;
        pending_key.repeats = key->wRepeatCount ? key->wRepeatCount : 1;
        pending_key.next = 0;
    }
    int byte = pending_key.bytes[pending_key.next++];
    if (pending_key.next == pending_key.size) {
        pending_key.next = 0;
        pending_key.repeats--;
    }
    return byte;
}

static int console_byte(HANDLE hin, DWORD timeout) {
    ULONGLONG start = timeout && timeout != INFINITE ? GetTickCount64() : 0;
    DWORD poll_budget = 0;
    for (;;) {
        AcquireSRWLockExclusive(&console_input_lock);
        int byte = take_console_byte(hin, timeout ? NULL : &poll_budget);
        ReleaseSRWLockExclusive(&console_input_lock);
        if (byte != CONSOLE_EMPTY && byte != CONSOLE_SKIP) return byte;
        if (!timeout) {
            if (byte == CONSOLE_EMPTY || --poll_budget == 0) return -2;
            continue;
        }
        DWORD remaining = timeout;
        if (timeout != INFINITE) {
            ULONGLONG elapsed = GetTickCount64() - start;
            if (elapsed >= timeout) return -2;
            remaining -= (DWORD)elapsed;
        }
        if (byte == CONSOLE_SKIP) continue;
        DWORD result = WaitForSingleObject(hin, remaining);
        if (result != WAIT_OBJECT_0) return result == WAIT_TIMEOUT ? -2 : -1;
    }
}

static void ffi_term_read_byte(tv_core* core, tv_reg* args) {
    args[0].i64 = console_byte(GetStdHandle(STD_INPUT_HANDLE), INFINITE);
}

static void ffi_term_read_bytes(tv_core* core, tv_reg* args) {
    tv_array* buf = (tv_array*)(uintptr_t)args[0].ptr;
    if (!buf) {
        args[0].i64 = -1;
        return;
    }
    uint64_t want = args[1].u64;
    if (want > buf->len) want = buf->len;
    if (want == 0) {
        args[0].i64 = 0;
        return;
    }
    uint32_t max = want > UINT32_MAX ? UINT32_MAX : (uint32_t)want;

    HANDLE hin = GetStdHandle(STD_INPUT_HANDLE);
    uint32_t n = 0;
    while (n < max) {
        int byte = console_byte(hin, n ? 0 : INFINITE);
        if (byte < 0) break;
        buf->data[n++] = (uint8_t)byte;
    }
    args[0].i64 = n ? (int64_t)n : -1;
}

static void ffi_term_read_byte_timeout(tv_core* core, tv_reg* args) {
    uint32_t timeout_ms = term_timeout_ms(args[0].u64);
    args[0].i64 = console_byte(GetStdHandle(STD_INPUT_HANDLE), timeout_ms);
}

static void ffi_term_is_tty_stdout(tv_core* core, tv_reg* args) {
    HANDLE hout = GetStdHandle(STD_OUTPUT_HANDLE);
    DWORD mode;
    args[0].i64 = GetConsoleMode(hout, &mode) ? 1 : 0;
}

static void ffi_term_is_tty_stdin(tv_core* core, tv_reg* args) {
    HANDLE hin = GetStdHandle(STD_INPUT_HANDLE);
    DWORD mode;
    args[0].i64 = GetConsoleMode(hin, &mode) ? 1 : 0;
}

static void ffi_term_get_cursor_row(tv_core* core, tv_reg* args) {
    CONSOLE_SCREEN_BUFFER_INFO csbi;
    HANDLE hout = GetStdHandle(STD_OUTPUT_HANDLE);
    if (GetConsoleScreenBufferInfo(hout, &csbi)) {
        args[0].u64 = (uint64_t)(csbi.dwCursorPosition.Y + 1);
    } else {
        args[0].u64 = 0;
    }
}

static void ffi_term_get_cursor_col(tv_core* core, tv_reg* args) {
    CONSOLE_SCREEN_BUFFER_INFO csbi;
    HANDLE hout = GetStdHandle(STD_OUTPUT_HANDLE);
    if (GetConsoleScreenBufferInfo(hout, &csbi)) {
        args[0].u64 = (uint64_t)(csbi.dwCursorPosition.X + 1);
    } else {
        args[0].u64 = 0;
    }
}

#else

#include <termios.h>
#include <unistd.h>
#include <sys/ioctl.h>
#include <poll.h>
#include <pthread.h>

static struct termios saved_termios;
static int raw_mode_active = 0;
static pthread_mutex_t raw_mode_mu = PTHREAD_MUTEX_INITIALIZER;

static void ffi_term_enable_raw_mode(tv_core* core, tv_reg* args) {
    pthread_mutex_lock(&raw_mode_mu);
    if (raw_mode_active) {
        pthread_mutex_unlock(&raw_mode_mu);
        args[0].i64 = 0;
        return;
    }
    if (tcgetattr(STDIN_FILENO, &saved_termios) == -1) {
        pthread_mutex_unlock(&raw_mode_mu);
        args[0].i64 = -1;
        return;
    }
    struct termios raw = saved_termios;
    raw.c_iflag &= ~(BRKINT | ICRNL | INPCK | ISTRIP | IXON);
    raw.c_oflag &= ~(OPOST);
    raw.c_cflag |= (CS8);
    raw.c_lflag &= ~(ECHO | ICANON | IEXTEN | ISIG);
    raw.c_cc[VMIN] = 1;
    raw.c_cc[VTIME] = 0;
    if (tcsetattr(STDIN_FILENO, TCSAFLUSH, &raw) == -1) {
        pthread_mutex_unlock(&raw_mode_mu);
        args[0].i64 = -1;
        return;
    }
    raw_mode_active = 1;
    pthread_mutex_unlock(&raw_mode_mu);
    args[0].i64 = 0;
}

static void ffi_term_disable_raw_mode(tv_core* core, tv_reg* args) {
    pthread_mutex_lock(&raw_mode_mu);
    if (!raw_mode_active) {
        pthread_mutex_unlock(&raw_mode_mu);
        args[0].i64 = -1;
        return;
    }
    if (tcsetattr(STDIN_FILENO, TCSAFLUSH, &saved_termios) == -1) {
        pthread_mutex_unlock(&raw_mode_mu);
        args[0].i64 = -1;
        return;
    }
    raw_mode_active = 0;
    pthread_mutex_unlock(&raw_mode_mu);
    args[0].i64 = 0;
}

static void ffi_term_get_width(tv_core* core, tv_reg* args) {
    struct winsize ws;
    if (ioctl(STDOUT_FILENO, TIOCGWINSZ, &ws) == 0 && ws.ws_col > 0) {
        args[0].u64 = (uint64_t)ws.ws_col;
    } else {
        args[0].u64 = 80;
    }
}

static void ffi_term_get_height(tv_core* core, tv_reg* args) {
    struct winsize ws;
    if (ioctl(STDOUT_FILENO, TIOCGWINSZ, &ws) == 0 && ws.ws_row > 0) {
        args[0].u64 = (uint64_t)ws.ws_row;
    } else {
        args[0].u64 = 24;
    }
}

static void ffi_term_read_byte(tv_core* core, tv_reg* args) {
    uint8_t byte;
    ssize_t n = read(STDIN_FILENO, &byte, 1);
    if (n == 1) {
        args[0].i64 = (int64_t)byte;
    } else {
        args[0].i64 = -1;
    }
}

static void ffi_term_read_bytes(tv_core* core, tv_reg* args) {
    tv_array* buf = (tv_array*)(uintptr_t)args[0].ptr;
    if (!buf) {
        args[0].i64 = -1;
        return;
    }
    uint64_t want = args[1].u64;
    if (want > buf->len) want = buf->len;
    if (want == 0) {
        args[0].i64 = 0;
        return;
    }
    uint32_t max = want > UINT32_MAX ? UINT32_MAX : (uint32_t)want;

    uint8_t first;
    ssize_t n = read(STDIN_FILENO, &first, 1);
    if (n != 1) {
        args[0].i64 = -1;
        return;
    }
    buf->data[0] = first;
    uint32_t total = 1;

    while (total < max) {
        struct pollfd pfd = { .fd = STDIN_FILENO, .events = POLLIN };
        int ready = poll(&pfd, 1, 0);
        if (ready <= 0) break;
        n = read(STDIN_FILENO, buf->data + total, max - total);
        if (n <= 0) break;
        total += (uint32_t)n;
    }
    args[0].i64 = (int64_t)total;
}

static void ffi_term_read_byte_timeout(tv_core* core, tv_reg* args) {
    uint32_t timeout_ms = term_timeout_ms(args[0].u64);

    struct pollfd pfd = { .fd = STDIN_FILENO, .events = POLLIN };
    int ready = poll(&pfd, 1, (int)timeout_ms);
    if (ready == 0) {
        args[0].i64 = -2;
        return;
    }
    if (ready < 0) {
        args[0].i64 = -1;
        return;
    }
    uint8_t byte;
    ssize_t n = read(STDIN_FILENO, &byte, 1);
    if (n == 1) {
        args[0].i64 = (int64_t)byte;
    } else {
        args[0].i64 = -1;
    }
}

static void ffi_term_is_tty_stdout(tv_core* core, tv_reg* args) {
    args[0].i64 = isatty(STDOUT_FILENO) ? 1 : 0;
}

static void ffi_term_is_tty_stdin(tv_core* core, tv_reg* args) {
    args[0].i64 = isatty(STDIN_FILENO) ? 1 : 0;
}

static int parse_cursor_coordinate(const char** cursor, char delimiter, uint32_t* result) {
    const char* p = *cursor;
    uint32_t value = 0;
    while (*p >= '0' && *p <= '9') {
        uint32_t digit = (uint32_t)(*p++ - '0');
        if (value > (UINT32_MAX - digit) / 10u) return -1;
        value = value * 10u + digit;
    }
    if (value == 0 || *p != delimiter) return -1;
    *cursor = p + 1;
    *result = value;
    return 0;
}

static int parse_cursor_position(uint32_t* row, uint32_t* col) {
    pthread_mutex_lock(&raw_mode_mu);
    int raw = raw_mode_active;
    pthread_mutex_unlock(&raw_mode_mu);
    if (!raw || !isatty(STDIN_FILENO) || !isatty(STDOUT_FILENO)) return -1;
    if (write(STDOUT_FILENO, "\x1b[6n", 4) != 4) return -1;

    char resp[32];
    unsigned int i = 0;
    while (i < sizeof(resp) - 1) {
        uint8_t ch;
        struct pollfd pfd = { .fd = STDIN_FILENO, .events = POLLIN };
        int ready = poll(&pfd, 1, 100);
        if (ready <= 0) return -1;
        if (read(STDIN_FILENO, &ch, 1) != 1) return -1;
        resp[i++] = (char)ch;
        if (ch == 'R') break;
    }
    resp[i] = '\0';

    if (resp[0] != '\x1b' || resp[1] != '[') return -1;
    const char* p = resp + 2;
    uint32_t r, c;
    if (parse_cursor_coordinate(&p, ';', &r) != 0 ||
        parse_cursor_coordinate(&p, 'R', &c) != 0) return -1;
    *row = r;
    *col = c;
    return 0;
}

static void ffi_term_get_cursor_row(tv_core* core, tv_reg* args) {
    uint32_t row = 0, col = 0;
    if (parse_cursor_position(&row, &col) == 0) {
        args[0].u64 = (uint64_t)row;
    } else {
        args[0].u64 = 0;
    }
}

static void ffi_term_get_cursor_col(tv_core* core, tv_reg* args) {
    uint32_t row = 0, col = 0;
    if (parse_cursor_position(&row, &col) == 0) {
        args[0].u64 = (uint64_t)col;
    } else {
        args[0].u64 = 0;
    }
}

#endif


#define LIBTERM_NUM_FUNCTIONS 11

static tv_ffi_func libterm_functions[LIBTERM_NUM_FUNCTIONS] = {
    ffi_term_enable_raw_mode,
    ffi_term_disable_raw_mode,
    ffi_term_get_width,
    ffi_term_get_height,
    ffi_term_read_byte,
    ffi_term_read_bytes,
    ffi_term_read_byte_timeout,
    ffi_term_is_tty_stdout,
    ffi_term_is_tty_stdin,
    ffi_term_get_cursor_row,
    ffi_term_get_cursor_col,
};

static const char* libterm_method_names[LIBTERM_NUM_FUNCTIONS] = {
    "enable_raw_mode",
    "disable_raw_mode",
    "get_width",
    "get_height",
    "read_byte",
    "read_bytes",
    "read_byte_timeout",
    "is_tty_stdout",
    "is_tty_stdin",
    "get_cursor_row",
    "get_cursor_col",
};

static const uint8_t libterm_method_flags[LIBTERM_NUM_FUNCTIONS] = {
    0,                        /* enable_raw_mode */
    0,                        /* disable_raw_mode */
    0,                        /* get_width */
    0,                        /* get_height */
    TVFFI_SIG_FLAG_BLOCKING,  /* read_byte */
    TVFFI_SIG_FLAG_BLOCKING,  /* read_bytes */
    TVFFI_SIG_FLAG_BLOCKING,  /* read_byte_timeout */
    0,                        /* is_tty_stdout */
    0,                        /* is_tty_stdin */
    0,                        /* get_cursor_row */
    0,                        /* get_cursor_col */
};

static tvffi_plugin_method_desc libterm_methods[LIBTERM_NUM_FUNCTIONS];
static tvffi_plugin_library_desc libterm_lib;
static uint8_t libterm_plugin_init_done = 0;

static void libterm_init_plugin_descriptor(void) {
    uint16_t i;
    if (libterm_plugin_init_done) return;

    for (i = 0; i < (uint16_t)LIBTERM_NUM_FUNCTIONS; i++) {
        tvffi_plugin_method_desc* m = &libterm_methods[i];
        m->ordinal = i;
        m->reserved = 0;
        m->signature.name = libterm_method_names[i];
        m->signature.flags = libterm_method_flags[i];
        m->signature.num_args = 0;
        m->signature.num_rets = 0;
        m->fn = libterm_functions[i];
    }

    libterm_lib.abi_version = TVFFI_PLUGIN_ABI_VERSION;
    libterm_lib.library_name = "term";
    libterm_lib.num_methods = (uint16_t)LIBTERM_NUM_FUNCTIONS;
    libterm_lib.reserved = 0;
    libterm_lib.methods = libterm_methods;
    libterm_plugin_init_done = 1;
}

TVFFI_PLUGIN_HOST_STORAGE

DYNLIB_EXPORT const tvffi_plugin_library_desc* typev_ffi_open(const tvffi_host_api* host) {
    TVFFI_PLUGIN_BIND_HOST(host);

    libterm_init_plugin_descriptor();
    return &libterm_lib;
}
