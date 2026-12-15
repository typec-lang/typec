
#include "tvapi.h"
#include "../tv_ffi_raw.h"
#include "../tcffi/tvffi_desc.h"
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

#define READ_LINE_INIT_CAP  256u
#define READ_LINE_MAX_CAP   (64u * 1024u * 1024u)

static void ffi_stdio_read_line(tv_core *core, tv_reg *args) {
    size_t cap = READ_LINE_INIT_CAP;
    size_t len = 0;
    char  *buf = (char *)malloc(cap);
    if (!buf) goto eof;

    for (;;) {
        int ch = fgetc(stdin);
        if (ch == EOF) break;
        if (ch == '\n') {
            if (len > 0 && buf[len - 1] == '\r') len--;
            break;
        }
        buf[len++] = (char)ch;
        if (len == cap - 1) {
            if (cap >= READ_LINE_MAX_CAP) break;
            size_t new_cap = cap * 2;
            if (new_cap > READ_LINE_MAX_CAP) new_cap = READ_LINE_MAX_CAP;
            char *tmp = (char *)realloc(buf, new_cap);
            if (!tmp) break;
            buf = tmp;
            cap = new_cap;
        }
    }

    {
        tv_string *str = tvffi_string_new_lossy(core, buf, len);
        free(buf);
        TV_FFI_SET_PTR(core, args, 0, str);
        return;
    }

eof:
    if (buf) free(buf);
    {
        tv_string *empty = tvffi_string_new(core, "", 0);
        TV_FFI_SET_PTR(core, args, 0, empty);
    }
}


static const tvffi_plugin_method_desc k_methods[] = {
    { 0, 0, { "print_str",    0,                       1, 0 }, ffi_stdio_print_str      },
    { 1, 0, { "println_str",  0,                       1, 0 }, ffi_stdio_println_str     },
    { 2, 0, { "eprint_str",   0,                       1, 0 }, ffi_stdio_eprint_str      },
    { 3, 0, { "eprintln_str", 0,                       1, 0 }, ffi_stdio_eprintln_str    },
    { 4, 0, { "flush",        0,                       0, 0 }, ffi_stdio_flush           },
    { 5, 0, { "flush_stderr", 0,                       0, 0 }, ffi_stdio_flush_stderr    },
    { 6, 0, { "read_line",    TVFFI_SIG_FLAG_BLOCKING, 0, 1 }, ffi_stdio_read_line       },
};

static const tvffi_plugin_library_desc k_lib = {
    .abi_version  = TVFFI_PLUGIN_ABI_VERSION,
    .library_name = "stdio",
    .num_methods  = 7,
    .reserved     = 0,
    .methods      = k_methods,
};

TVFFI_PLUGIN_HOST_STORAGE

DYNLIB_EXPORT const tvffi_plugin_library_desc* typev_ffi_open(const tvffi_host_api* host) {
    TVFFI_PLUGIN_BIND_HOST(host);

    return &k_lib;
}
