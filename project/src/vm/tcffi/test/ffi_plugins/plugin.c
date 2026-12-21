#include "tvapi.h"
#include "tv_thread.h"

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

static tv_once_t gate_once = TV_ONCE_INIT;
static tv_mutex_t gate_lock = TV_MUTEX_INIT;
static tv_cond_t gate_cond;
static uint64_t gate_epoch, gate_waiting;

static void gate_init(void) {
    tv_cond_init(&gate_cond);
}

static void plugin_gate_wait(tv_core* core, tv_reg* args) {
    (void)core;
    tv_once(&gate_once, gate_init);
    tv_mutex_lock(&gate_lock);
    uint64_t epoch = args[0].u64;
    gate_waiting++;
    while (epoch == gate_epoch) {
        if (tv_cond_timedwait_ms(&gate_cond, &gate_lock, 30000) != 0) break;
    }
    gate_waiting--;
    args[0].u64 = epoch != gate_epoch;
    tv_mutex_unlock(&gate_lock);
}

static void plugin_gate_status(tv_core* core, tv_reg* args) {
    (void)core;
    tv_once(&gate_once, gate_init);
    tv_mutex_lock(&gate_lock);
    if (args[0].u64) {
        gate_epoch++;
        tv_cond_broadcast(&gate_cond);
    }
    args[0].u64 = gate_waiting;
    args[1].u64 = gate_epoch;
    tv_mutex_unlock(&gate_lock);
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
    },
    { 5, 0, { "gate_wait", TVFFI_SIG_FLAG_BLOCKING, 1, 1 }, plugin_gate_wait },
    { 6, 0, { "gate_status", 0, 1, 2 }, plugin_gate_status }
};

static const tvffi_plugin_library_desc k_lib = {
    .abi_version = TVFFI_PLUGIN_ABI_VERSION,
    .library_name = "tvffi_test_plugin",
    .num_methods = 7,
    .reserved = 0,
    .methods = k_methods
};

TVFFI_PLUGIN_HOST_STORAGE

DYNLIB_EXPORT const tvffi_plugin_library_desc* typev_ffi_open(const tvffi_host_api* host) {
    TVFFI_PLUGIN_BIND_HOST(host);

    return &k_lib;
}
