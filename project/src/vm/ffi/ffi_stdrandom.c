
#include "tvapi.h"
#include "../tv_ffi_raw.h"
#include "vendor/nanoid/nanoid.h"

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

static void ffi_nanoid_generate(tv_core *core, tv_reg *args) {
    int size = (int)args[0].u64;
    if (size <= 0) { args[0].ptr = 0; return; }
    set_nanoid_result(core, args, safe_generate(size));
}

static void ffi_nanoid_custom(tv_core *core, tv_reg *args) {
    tv_string *alpha = (tv_string *)(uintptr_t)args[0].ptr;
    int        size  = (int)args[1].u64;

    const char *alphabet = tvffi_cstr(core, alpha);
    if (!alphabet || alpha->len == 0 || size <= 0) {
        args[0].ptr = 0; return;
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
