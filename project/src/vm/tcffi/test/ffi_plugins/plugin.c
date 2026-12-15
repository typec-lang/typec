#include "tvapi.h"

static void plugin_noop(tv_core* core, tv_reg* args) {
    (void)core;
    (void)args;
}

/* An integer-backed opaque handle whose value the test chooses, zero included. */
static void plugin_make_handle(tv_core* core, tv_reg* args) {
    (void)core;
    args[0].u64 = args[0].u64;
}

/* Pointer-opaque wrappers over two fixed addresses: a fresh wrapper each call, so two results of
 * fixed_ptr are different wrappers holding the same native pointer. */
static int k_fixed_target, k_other_target;

static void plugin_fixed_ptr(tv_core* core, tv_reg* args) {
    args[0].ptr = (uintptr_t)tvffi_uobj_new(core, (uintptr_t)&k_fixed_target, NULL);
}

static void plugin_other_ptr(tv_core* core, tv_reg* args) {
    args[0].ptr = (uintptr_t)tvffi_uobj_new(core, (uintptr_t)&k_other_target, NULL);
}

static void plugin_null_ptr(tv_core* core, tv_reg* args) {
    (void)core;
    args[0].ptr = 0;
}

static const tvffi_plugin_method_desc k_methods[] = {
    {
        .ordinal = 0,
        .reserved = 0,
        .signature = {
            .name = "noop",
            .flags = 0,
            .num_args = 0,
            .num_rets = 0
        },
        .fn = plugin_noop
    },
    {
        .ordinal = 1,
        .reserved = 0,
        .signature = {
            .name = "make_handle",
            .flags = 0,
            .num_args = 1,
            .num_rets = 1
        },
        .fn = plugin_make_handle
    },
    {
        .ordinal = 2,
        .reserved = 0,
        .signature = { .name = "fixed_ptr", .flags = 0, .num_args = 0, .num_rets = 1 },
        .fn = plugin_fixed_ptr
    },
    {
        .ordinal = 3,
        .reserved = 0,
        .signature = { .name = "other_ptr", .flags = 0, .num_args = 0, .num_rets = 1 },
        .fn = plugin_other_ptr
    },
    {
        .ordinal = 4,
        .reserved = 0,
        .signature = { .name = "null_ptr", .flags = 0, .num_args = 0, .num_rets = 1 },
        .fn = plugin_null_ptr
    }
};

static const tvffi_plugin_library_desc k_lib = {
    .abi_version = TVFFI_PLUGIN_ABI_VERSION,
    .library_name = "tvffi_test_plugin",
    .num_methods = 5,
    .reserved = 0,
    .methods = k_methods
};

TVFFI_PLUGIN_HOST_STORAGE

DYNLIB_EXPORT const tvffi_plugin_library_desc* typev_ffi_open(const tvffi_host_api* host) {
    TVFFI_PLUGIN_BIND_HOST(host);

    return &k_lib;
}
