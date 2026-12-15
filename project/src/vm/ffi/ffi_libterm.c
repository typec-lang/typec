
#include "tvapi.h"
#include <stdio.h>
#include <string.h>

#ifdef _WIN32

#include <windows.h>
#include <io.h>

static DWORD saved_stdin_mode = 0;
static DWORD saved_stdout_mode = 0;
static int raw_mode_active = 0;

static void ffi_term_enable_raw_mode(tv_core* core, tv_reg* args) {
    if (raw_mode_active) {
        args[0].i64 = 0;
        return;
    }
    HANDLE hin = GetStdHandle(STD_INPUT_HANDLE);
    HANDLE hout = GetStdHandle(STD_OUTPUT_HANDLE);
    if (hin == INVALID_HANDLE_VALUE || hout == INVALID_HANDLE_VALUE) {
        args[0].i64 = -1;
        return;
    }
    if (!GetConsoleMode(hin, &saved_stdin_mode) ||
        !GetConsoleMode(hout, &saved_stdout_mode)) {
        args[0].i64 = -1;
        return;
    }
    DWORD raw_in = saved_stdin_mode;
    raw_in &= ~(ENABLE_LINE_INPUT | ENABLE_ECHO_INPUT | ENABLE_PROCESSED_INPUT);
    raw_in |= ENABLE_VIRTUAL_TERMINAL_INPUT;
    DWORD raw_out = saved_stdout_mode;
    raw_out |= ENABLE_VIRTUAL_TERMINAL_PROCESSING | DISABLE_NEWLINE_AUTO_RETURN;
    if (!SetConsoleMode(hin, raw_in) || !SetConsoleMode(hout, raw_out)) {
        args[0].i64 = -1;
        return;
    }
    raw_mode_active = 1;
    args[0].i64 = 0;
}

static void ffi_term_disable_raw_mode(tv_core* core, tv_reg* args) {
    if (!raw_mode_active) {
        args[0].i64 = -1;
        return;
    }
    HANDLE hin = GetStdHandle(STD_INPUT_HANDLE);
    HANDLE hout = GetStdHandle(STD_OUTPUT_HANDLE);
    int ok = 1;
    if (!SetConsoleMode(hin, saved_stdin_mode)) ok = 0;
    if (!SetConsoleMode(hout, saved_stdout_mode)) ok = 0;
    raw_mode_active = 0;
    args[0].i64 = ok ? 0 : -1;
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

static void ffi_term_read_byte(tv_core* core, tv_reg* args) {
    HANDLE hin = GetStdHandle(STD_INPUT_HANDLE);
    INPUT_RECORD rec;
    DWORD read_count;
    for (;;) {
        if (!ReadConsoleInput(hin, &rec, 1, &read_count) || read_count == 0) {
            args[0].i64 = -1;
            return;
        }
        if (rec.EventType == KEY_EVENT && rec.Event.KeyEvent.bKeyDown) {
            char ch = rec.Event.KeyEvent.uChar.AsciiChar;
            if (ch != 0) {
                args[0].i64 = (int64_t)(uint8_t)ch;
                return;
            }
        }
    }
}

static void ffi_term_read_bytes(tv_core* core, tv_reg* args) {
    tv_array* buf = (tv_array*)(uintptr_t)args[0].ptr;
    uint32_t max = args[1].u32;

    if (!buf || max == 0) {
        args[0].i64 = -1;
        return;
    }
    if (max > buf->len) max = (uint32_t)buf->len;

    HANDLE hin = GetStdHandle(STD_INPUT_HANDLE);
    INPUT_RECORD rec;
    DWORD read_count;
    uint32_t n = 0;

    for (;;) {
        if (!ReadConsoleInput(hin, &rec, 1, &read_count) || read_count == 0) {
            args[0].i64 = -1;
            return;
        }
        if (rec.EventType == KEY_EVENT && rec.Event.KeyEvent.bKeyDown) {
            char ch = rec.Event.KeyEvent.uChar.AsciiChar;
            if (ch != 0) {
                buf->data[n++] = (uint8_t)ch;
                break;
            }
        }
    }

    while (n < max) {
        DWORD avail = 0;
        GetNumberOfConsoleInputEvents(hin, &avail);
        if (avail == 0) break;
        if (!ReadConsoleInput(hin, &rec, 1, &read_count) || read_count == 0) break;
        if (rec.EventType == KEY_EVENT && rec.Event.KeyEvent.bKeyDown) {
            char ch = rec.Event.KeyEvent.uChar.AsciiChar;
            if (ch != 0) buf->data[n++] = (uint8_t)ch;
        }
    }
    args[0].i64 = (int64_t)n;
}

static void ffi_term_read_byte_timeout(tv_core* core, tv_reg* args) {
    uint32_t timeout_ms = args[0].u32;
    if (timeout_ms > 0x7FFFFFFFu) timeout_ms = 0x7FFFFFFFu;

    HANDLE hin = GetStdHandle(STD_INPUT_HANDLE);
    DWORD result = WaitForSingleObject(hin, timeout_ms);
    if (result == WAIT_TIMEOUT) {
        args[0].i64 = -2;
        return;
    }
    if (result != WAIT_OBJECT_0) {
        args[0].i64 = -1;
        return;
    }
    INPUT_RECORD rec;
    DWORD read_count;
    if (!ReadConsoleInput(hin, &rec, 1, &read_count) || read_count == 0) {
        args[0].i64 = -1;
        return;
    }
    if (rec.EventType == KEY_EVENT && rec.Event.KeyEvent.bKeyDown) {
        char ch = rec.Event.KeyEvent.uChar.AsciiChar;
        if (ch != 0) {
            args[0].i64 = (int64_t)(uint8_t)ch;
            return;
        }
    }
    args[0].i64 = -2;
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
    uint32_t max = args[1].u32;

    if (!buf || max == 0) {
        args[0].i64 = -1;
        return;
    }
    if (max > buf->len) max = (uint32_t)buf->len;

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
    uint32_t timeout_ms = args[0].u32;
    if (timeout_ms > 0x7FFFFFFFu) timeout_ms = 0x7FFFFFFFu;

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

static int parse_cursor_position(uint32_t* row, uint32_t* col) {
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

    unsigned int r = 0, c = 0;
    if (resp[0] != '\x1b' || resp[1] != '[') return -1;
    char* p = resp + 2;
    while (*p >= '0' && *p <= '9') r = r * 10 + (unsigned int)(*p++ - '0');
    if (*p != ';') return -1;
    p++;
    while (*p >= '0' && *p <= '9') c = c * 10 + (unsigned int)(*p++ - '0');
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
