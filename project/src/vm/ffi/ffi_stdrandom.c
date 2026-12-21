
#include "tvapi.h"
#include "../tv_ffi_raw.h"
#include "vendor/nanoid/nanoid.h"

#include <limits.h>
#include <stdlib.h>
#include <string.h>

static void set_nanoid_result(tv_core *core, tv_reg *args, char *id) {
    if (!id) {
        args[0].ptr = 0;
        return;
    }
    size_t len = strlen(id);
    tv_string *str = tvffi_string_new(core, id, len);
    free(id);
    TV_FFI_SET_PTR(core, args, 0, str);
}

static void ffi_nanoid_simple(tv_core *core, tv_reg *args) {
    set_nanoid_result(core, args, safe_simple());
}

static int read_size(uint64_t requested, int *size) {
    if (requested == 0 || requested > (uint64_t)INT_MAX) return 0;
    *size = (int)requested;
    return 1;
}

static int read_alphabet(const tv_string *alpha, char out[129]) {
    if (!alpha || !alpha->data || alpha->len == 0 || alpha->len > 128) return 0;
    unsigned char seen[128] = {0};
    for (uint64_t i = 0; i < alpha->len; i++) {
        unsigned char c = alpha->data[i];
        if (c == 0 || c >= 0x80 || seen[c]) return 0;
        seen[c] = 1;
        out[i] = (char)c;
    }
    out[alpha->len] = '\0';
    return 1;
}

static void ffi_nanoid_generate(tv_core *core, tv_reg *args) {
    int size;
    if (!read_size(args[0].u64, &size)) { args[0].ptr = 0; return; }
    set_nanoid_result(core, args, safe_generate(size));
}

static void ffi_nanoid_custom(tv_core *core, tv_reg *args) {
    const tv_string *alpha = (const tv_string *)(uintptr_t)args[0].ptr;
    char alphabet[129];
    int size;
    if (!read_size(args[1].u64, &size) || !read_alphabet(alpha, alphabet)) {
        args[0].ptr = 0;
        return;
    }
    set_nanoid_result(core, args, safe_custom(alphabet, size));
}


static const tvffi_plugin_method_desc k_methods[] = {
    { 0, 0, { "nanoid_simple",   0, 0, 1 }, ffi_nanoid_simple   },
    { 1, 0, { "nanoid_generate", 0, 1, 1 }, ffi_nanoid_generate },
    { 2, 0, { "nanoid_custom",   0, 2, 1 }, ffi_nanoid_custom   },
};

static const tvffi_plugin_library_desc k_lib = {
    .abi_version  = TVFFI_PLUGIN_ABI_VERSION,
    .library_name = "stdrandom",
    .num_methods  = 3,
    .reserved     = 0,
    .methods      = k_methods,
};

TVFFI_PLUGIN_HOST_STORAGE

DYNLIB_EXPORT const tvffi_plugin_library_desc* typev_ffi_open(const tvffi_host_api* host) {
    TVFFI_PLUGIN_BIND_HOST(host);

    return &k_lib;
}
