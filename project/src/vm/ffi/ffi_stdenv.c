
#include "tvapi.h"
#include "../tv_ffi_raw.h"
#include "../tv_runtime.h"
#include <stdlib.h>
#include <string.h>
#include <errno.h>

static const char* read_str(tv_core* core, tv_reg* args, int idx) {
    return tvffi_cstr(core, (tv_string*)(uintptr_t)args[idx].ptr);
}

static void ffi_env_get(tv_core* core, tv_reg* args) {
    const char* name = read_str(core, args, 0);
    if (!name) {
        tv_string* empty = tvffi_string_new(core, "", 0);
        TV_FFI_SET_PTR(core, args, 0, empty);
        return;
    }

    const char* val = getenv(name);
    if (val) {
        tv_string* str = tvffi_string_new_lossy(core, val, strlen(val));
        TV_FFI_SET_PTR(core, args, 0, str);
    } else {
        tv_string* empty = tvffi_string_new(core, "", 0);
        TV_FFI_SET_PTR(core, args, 0, empty);
    }
}

static void ffi_env_set(tv_core* core, tv_reg* args) {
    const char* name  = read_str(core, args, 0);
    const char* value = read_str(core, args, 1);
    if (!name || !value) {
        args[0].i64 = (int64_t)-EINVAL;
        return;
    }

#ifdef _WIN32
    /* _putenv_s, not SetEnvironmentVariableA: the Win32 call writes the process
       environment block, and getenv below reads the CRT own copy. The two are
       not synchronised, so set-then-get returned nothing. */
    int rc = _putenv_s(name, value);
#else
    int rc = setenv(name, value, 1);
#endif
    args[0].i64 = (int64_t)(int32_t)(rc < 0 ? -errno : 0);
}

static void ffi_env_unset(tv_core* core, tv_reg* args) {
    const char* name = read_str(core, args, 0);
    if (!name) {
        args[0].i64 = (int64_t)-EINVAL;
        return;
    }

#ifdef _WIN32
    /* An empty value removes the variable, which is what the CRT documents and
       what getenv then reports. Same reason as env.set. */
    int rc = _putenv_s(name, "");
#else
    int rc = unsetenv(name);
#endif
    args[0].i64 = (int64_t)(int32_t)(rc < 0 ? -errno : 0);
}

static void ffi_env_has(tv_core* core, tv_reg* args) {
    const char* name = read_str(core, args, 0);
    if (!name) { args[0].i64 = 0; return; }

    args[0].i64 = getenv(name) ? 1 : 0;
}

static void ffi_env_get_args(tv_core* core, tv_reg* args) {
    tv_runtime* rt = (tv_runtime*)core->runtime;
    int argc = rt ? rt->user_argc : 0;
    char** argv = rt ? rt->user_argv : NULL;
    if (argc <= 0 || !argv) argc = 0;

    size_t data_size = (size_t)argc * sizeof(uintptr_t);
    size_t total = sizeof(tv_array) + data_size;
    tv_array* arr = (tv_array*)tvffi_host->gc_calloc_nogc(core->gc, total, TV_OBJ_ARRAY_PTR);
    if (!arr) {
        args[0].ptr = 0;
        return;
    }
    arr->len = (uint64_t)argc;
    arr->cap = (uint64_t)argc;
    arr->isptr = 1;
    arr->esize = sizeof(uintptr_t);
    arr->data = (uint8_t*)(arr + 1);

    uintptr_t* elems = (uintptr_t*)arr->data;
    for (int i = 0; i < argc; i++) {
        size_t len = strlen(argv[i]);
        tv_string* str = tvffi_string_new_lossy(core, argv[i], len);
        elems[i] = (uintptr_t)str;
    }

    TV_FFI_SET_PTR(core, args, 0, arr);
}


static const tvffi_plugin_method_desc k_methods[] = {
    { 0, 0, { "env_get",   0, 1, 1 }, ffi_env_get },
    { 1, 0, { "env_set",   0, 2, 1 }, ffi_env_set },
    { 2, 0, { "env_unset", 0, 1, 1 }, ffi_env_unset },
    { 3, 0, { "env_has",   0, 1, 1 }, ffi_env_has },
    { 4, 0, { "get_args",  0, 0, 1 }, ffi_env_get_args },
};

static const tvffi_plugin_library_desc k_lib = {
    .abi_version = TVFFI_PLUGIN_ABI_VERSION,
    .library_name = "stdenv",
    .num_methods = 5,
    .reserved = 0,
    .methods = k_methods
};

TVFFI_PLUGIN_HOST_STORAGE

DYNLIB_EXPORT const tvffi_plugin_library_desc* typev_ffi_open(const tvffi_host_api* host) {
    TVFFI_PLUGIN_BIND_HOST(host);

    return &k_lib;
}
