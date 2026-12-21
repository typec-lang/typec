
#include "tvapi.h"
#include "../tv_ffi_raw.h"
#include "../tv_runtime.h"
#include <string.h>

static const char* read_str(tv_core* core, tv_reg* args, int idx) {
    return tvffi_cstr(core, (tv_string*)(uintptr_t)args[idx].ptr);
}

static void ffi_env_get(tv_core* core, tv_reg* args) {
    char* value = tvffi_host->env_get(read_str(core, args, 0));
    tv_string* result = value ? tvffi_string_new_lossy(core, value, strlen(value)) : NULL;
    int lost = value && !result;
    tvffi_host->env_free(value);
    if (lost) {
        tvffi_host->fail(core, TV_ERR_FFI_ERROR, "env_get: out of memory for the value");
        return;
    }
    TV_FFI_SET_PTR(core, args, 0, result);
}

static void ffi_env_set(tv_core* core, tv_reg* args) {
    const char* name = read_str(core, args, 0);
    const char* value = read_str(core, args, 1);
    args[0].i64 = tvffi_host->env_set(name, value);
}

static void ffi_env_unset(tv_core* core, tv_reg* args) {
    args[0].i64 = tvffi_host->env_unset(read_str(core, args, 0));
}

static void ffi_env_has(tv_core* core, tv_reg* args) {
    args[0].i64 = tvffi_host->env_has(read_str(core, args, 0));
}

static void copy_strings(tv_core* core, tv_reg* args, char** argv, size_t argc,
                         const char* oom) {
    size_t data_size = (size_t)argc * sizeof(uintptr_t);
    size_t total = sizeof(tv_array) + data_size;
    tv_array* arr = (tv_array*)tvffi_host->gc_calloc(core, total, TV_OBJ_ARRAY_PTR);
    if (!arr) {
        tvffi_host->fail(core, TV_ERR_FFI_ERROR, oom);
        return;
    }
    arr->len = (uint64_t)argc;
    arr->cap = (uint64_t)argc;
    arr->isptr = 1;
    arr->esize = sizeof(uintptr_t);
    arr->data = (uint8_t*)(arr + 1);

    uintptr_t* elems = (uintptr_t*)arr->data;
    for (size_t i = 0; i < argc; i++) {
        size_t len = strlen(argv[i]);
        tv_string* str = tvffi_string_new_lossy(core, argv[i], len);
        if (!str) {
            tvffi_host->fail(core, TV_ERR_FFI_ERROR, oom);
            return;
        }
        elems[i] = (uintptr_t)str;
    }

    TV_FFI_SET_PTR(core, args, 0, arr);
}

static void ffi_env_get_args(tv_core* core, tv_reg* args) {
    tv_runtime* rt = (tv_runtime*)core->runtime;
    int argc = rt ? rt->user_argc : 0;
    char** argv = rt ? rt->user_argv : NULL;
    if (argc <= 0 || !argv) argc = 0;

    copy_strings(core, args, argv, (size_t)argc, "get_args: out of memory for the arguments");
}

static void ffi_env_all(tv_core* core, tv_reg* args) {
    size_t count;
    char** entries = tvffi_host->env_snapshot(&count);
    copy_strings(core, args, entries, count, "env_all: out of memory for the snapshot");
    tvffi_host->env_free(entries);
}

static const tvffi_plugin_method_desc k_methods[] = {
    { 0, 0, { "env_get",   0, 1, 1 }, ffi_env_get },
    { 1, 0, { "env_set",   0, 2, 1 }, ffi_env_set },
    { 2, 0, { "env_unset", 0, 1, 1 }, ffi_env_unset },
    { 3, 0, { "env_has",   0, 1, 1 }, ffi_env_has },
    { 4, 0, { "get_args",  0, 0, 1 }, ffi_env_get_args },
    { 5, 0, { "env_all",   0, 0, 1 }, ffi_env_all },
};

static const tvffi_plugin_library_desc k_lib = {
    .abi_version = TVFFI_PLUGIN_ABI_VERSION,
    .library_name = "stdenv",
    .num_methods = 6,
    .reserved = 0,
    .methods = k_methods
};

TVFFI_PLUGIN_HOST_STORAGE

DYNLIB_EXPORT const tvffi_plugin_library_desc* typev_ffi_open(const tvffi_host_api* host) {
    TVFFI_PLUGIN_BIND_HOST(host);

    return &k_lib;
}
