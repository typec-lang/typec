#include "tvapi.h"

static void invalid_plugin_noop(tv_core* core, tv_reg* args) {
    (void)core;
}

static const tvffi_plugin_method_desc k_bad_methods[] = {
    {
        .ordinal = 1,
        .reserved = 0,
        .signature = {
            .name = "bad_noop",
            .flags = 0,
            .num_args = 0,
            .num_rets = 0
        },
        .fn = invalid_plugin_noop
    }
};

static const tvffi_plugin_library_desc k_bad_lib = {
    .abi_version = TVFFI_PLUGIN_ABI_VERSION,
    .library_name = "tvffi_test_invalid",
    .num_methods = 1,
    .reserved = 0,
    .methods = k_bad_methods
};

TVFFI_PLUGIN_HOST_STORAGE

DYNLIB_EXPORT const tvffi_plugin_library_desc* typev_ffi_open(const tvffi_host_api* host) {
    TVFFI_PLUGIN_BIND_HOST(host);

    return &k_bad_lib;
}
