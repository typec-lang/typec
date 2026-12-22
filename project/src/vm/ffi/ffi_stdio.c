
#include "tvapi.h"
#include "../tv_utf8.h"
#include "../tv_ffi_raw.h"
#include "../tcffi/tvffi_desc.h"
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static void write_str(FILE *out, const tv_string *str) {
    if (str && str->data && str->len)
        fwrite(str->data, 1, str->len, out);
}

static void ffi_stdio_print_str(tv_core *core, tv_reg *args) {
    write_str(stdout, (tv_string *)(uintptr_t)args[0].ptr);
}

static void ffi_stdio_println_str(tv_core *core, tv_reg *args) {
    write_str(stdout, (tv_string *)(uintptr_t)args[0].ptr);
    fputc('\n', stdout);
}

static void ffi_stdio_eprint_str(tv_core *core, tv_reg *args) {
    write_str(stderr, (tv_string *)(uintptr_t)args[0].ptr);
}

static void ffi_stdio_eprintln_str(tv_core *core, tv_reg *args) {
    write_str(stderr, (tv_string *)(uintptr_t)args[0].ptr);
    fputc('\n', stderr);
}

static void ffi_stdio_flush(tv_core *core, tv_reg *args) {
    (void)core; (void)args;
    fflush(stdout);
}

static void ffi_stdio_flush_stderr(tv_core *core, tv_reg *args) {
    (void)core; (void)args;
    fflush(stderr);
}

#if defined(_WIN32)
#define STDIN_LOCK()      _lock_file(stdin)
#define STDIN_UNLOCK()    _unlock_file(stdin)
#define STDIN_GETC()      _getc_nolock(stdin)
#define STDIN_UNGETC(c)   _ungetc_nolock((c), stdin)
#else
#define STDIN_LOCK()      flockfile(stdin)
#define STDIN_UNLOCK()    funlockfile(stdin)
#define STDIN_GETC()      getc_unlocked(stdin)
#define STDIN_UNGETC(c)   ungetc((c), stdin)
#endif

#define READ_LINE_STACK_CAP 256u
#define READ_LINE_MAX_CAP   (64u * 1024u * 1024u)

static size_t incomplete_suffix(const char *buf, size_t len) {
    for (size_t n = 1; n <= 3 && n <= len; ++n) {
        uint8_t c = (uint8_t)buf[len - n];
        if ((c & 0xC0) == 0x80) continue;
        if (c < 0xC2 || c > 0xF4) return 0;
        return (size_t)tv_utf8_seq_len(c) > n ? n : 0;
    }
    return 0;
}

static int stdin_error(void) {
    int code = errno;
    if (!ferror(stdin)) return 0;
    clearerr(stdin);
    return code ? -code : -EIO;
}

static int read_line(tv_core *core, tv_reg *args) {
    static char pending[3];
    static size_t pending_len;
    char   stack_buf[READ_LINE_STACK_CAP];
    char  *buf = stack_buf;
    size_t cap = READ_LINE_STACK_CAP;
    size_t len = 0;
    int    any = 0;
    int    error = 0;

    STDIN_LOCK();
    errno = 0;
    if (pending_len) {
        memcpy(buf, pending, pending_len);
        len = pending_len;
        pending_len = 0;
        any = 1;
    }
    for (;;) {
        int ch = STDIN_GETC();
        if (ch == EOF) {
            error = stdin_error();
            break;
        }
        any = 1;
        if (ch == '\n') {
            if (len > 0 && buf[len - 1] == '\r') len--;
            break;
        }
        buf[len++] = (char)ch;
        if (len == cap) {
            if (cap < READ_LINE_MAX_CAP) {
                size_t new_cap = cap * 2 > READ_LINE_MAX_CAP ? READ_LINE_MAX_CAP : cap * 2;
                char *tmp = buf == stack_buf ? (char *)malloc(new_cap) : (char *)realloc(buf, new_cap);
                if (tmp) {
                    if (buf == stack_buf) memcpy(tmp, stack_buf, len);
                    buf = tmp;
                    cap = new_cap;
                    continue;
                }
            }
            int next = STDIN_GETC();
            if (next == EOF) {
                error = stdin_error();
            } else if (next == '\n') {
                if (buf[len - 1] == '\r') len--;
            } else if (next == '\r') {
                int after = STDIN_GETC();
                if (after != '\n') {
                    pending[0] = '\r';
                    pending_len = 1;
                    if (after == EOF) error = stdin_error();
                    else if (STDIN_UNGETC(after) == EOF) error = -EIO;
                }
            } else {
                if ((next & 0xC0) == 0x80) {
                    pending_len = incomplete_suffix(buf, len);
                    len -= pending_len;
                    memcpy(pending, buf + len, pending_len);
                }
                if (STDIN_UNGETC(next) == EOF) error = -EIO;
            }
            break;
        }
    }
    if (error) pending_len = 0;
    STDIN_UNLOCK();

    tv_string *str = any && !error ? tvffi_string_new_lossy(core, buf, len) : NULL;
    if (buf != stack_buf) free(buf);
    TV_FFI_SET_PTR(core, args, 0, str);
    if (error) return error;
    if (any && !str) {
        tvffi_host->fail(core, TV_ERR_FFI_ERROR, "read_line: out of memory for the line");
        return -ENOMEM;
    }
    return 0;
}

static void ffi_stdio_read_line(tv_core *core, tv_reg *args) {
    (void)read_line(core, args);
}

static void ffi_stdio_read_line_checked(tv_core *core, tv_reg *args) {
    int error = read_line(core, args);
    args[1].i64 = error;
}

static const tvffi_plugin_method_desc k_methods[] = {
    { 0, 0, { "print_str",    0,                       1, 0 }, ffi_stdio_print_str      },
    { 1, 0, { "println_str",  0,                       1, 0 }, ffi_stdio_println_str     },
    { 2, 0, { "eprint_str",   0,                       1, 0 }, ffi_stdio_eprint_str      },
    { 3, 0, { "eprintln_str", 0,                       1, 0 }, ffi_stdio_eprintln_str    },
    { 4, 0, { "flush",        0,                       0, 0 }, ffi_stdio_flush           },
    { 5, 0, { "flush_stderr", 0,                       0, 0 }, ffi_stdio_flush_stderr    },
    { 6, 0, { "read_line",    TVFFI_SIG_FLAG_BLOCKING, 0, 1 }, ffi_stdio_read_line       },
    { 7, 0, { "read_line_checked", TVFFI_SIG_FLAG_BLOCKING, 0, 2 }, ffi_stdio_read_line_checked },
};

static const tvffi_plugin_library_desc k_lib = {
    .abi_version  = TVFFI_PLUGIN_ABI_VERSION,
    .library_name = "stdio",
    .num_methods  = 8,
    .reserved     = 0,
    .methods      = k_methods,
};

TVFFI_PLUGIN_HOST_STORAGE

DYNLIB_EXPORT const tvffi_plugin_library_desc* typev_ffi_open(const tvffi_host_api* host) {
    TVFFI_PLUGIN_BIND_HOST(host);

    return &k_lib;
}
