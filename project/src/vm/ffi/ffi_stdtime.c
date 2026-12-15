
#include "tvapi.h"
#include "../tv_ffi_raw.h"
#include "vendor/timelib/timelib.h"

#include <stdlib.h>
#include <string.h>
#if defined(_WIN32)
#  include <windows.h>
#else
#  include <pthread.h>
#endif

static const timelib_tzdb *s_tzdb = NULL;

#if defined(_WIN32)
static INIT_ONCE s_tzdb_once = INIT_ONCE_STATIC_INIT;
static BOOL CALLBACK tzdb_init_once(PINIT_ONCE o, PVOID p, PVOID *ctx) {
    (void)o; (void)p; (void)ctx;
    s_tzdb = timelib_builtin_db();
    return TRUE;
}
static const timelib_tzdb *get_tzdb(void) {
    InitOnceExecuteOnce(&s_tzdb_once, tzdb_init_once, NULL, NULL);
    return s_tzdb;
}
#else
static pthread_once_t s_tzdb_once = PTHREAD_ONCE_INIT;
static void tzdb_init_once(void) { s_tzdb = timelib_builtin_db(); }
static const timelib_tzdb *get_tzdb(void) {
    pthread_once(&s_tzdb_once, tzdb_init_once);
    return s_tzdb;
}
#endif

static void tzinfo_finalizer(void *ptr) {
    if (ptr) timelib_tzinfo_dtor((timelib_tzinfo *)ptr);
}

static const char *read_str(tv_core *core, tv_reg *args, int idx) {
    return tvffi_cstr(core, (tv_string *)(uintptr_t)args[idx].ptr);
}

static void ffi_time_tz_lookup(tv_core *core, tv_reg *args) {
    const char *name = read_str(core, args, 0);
    if (!name) { args[0].ptr = 0; return; }

    int err = 0;
    timelib_tzinfo *tzi = timelib_parse_tzfile(name, get_tzdb(), &err);
    if (!tzi) { args[0].ptr = 0; return; }

    tv_uobj *handle = tvffi_uobj_new(core, (uintptr_t)tzi, tzinfo_finalizer);
    TV_FFI_SET_PTR(core, args, 0, handle);
}

static void ffi_time_tz_valid(tv_core *core, tv_reg *args) {
    const char *name = read_str(core, args, 0);
    if (!name) { args[0].u64 = 0; return; }
    args[0].u64 = timelib_timezone_id_is_valid(name, get_tzdb()) ? 1 : 0;
}

static void ffi_time_unix_to_local(tv_core *core, tv_reg *args) {
    int64_t ts  = args[0].i64;

    tv_uobj *hdl = (tv_uobj *)(uintptr_t)args[1].ptr;
    timelib_tzinfo *tzi = hdl ? (timelib_tzinfo *)hdl->ptr : NULL;
    if (!tzi) {
        args[0].i64 = 1970; args[1].i64 = 1; args[2].i64 = 1;
        args[3].i64 = 0;    args[4].i64 = 0; args[5].i64 = 0;
        args[6].i64 = 0;
        return;
    }

    timelib_time *t = timelib_time_ctor();
    timelib_unixtime2local(t, (timelib_sll)ts);
    timelib_set_timezone(t, tzi);
    timelib_update_ts(t, tzi);

    timelib_time_offset *off = timelib_get_time_zone_info((timelib_sll)ts, tzi);
    int32_t offset = off ? off->offset : 0;
    if (off) timelib_time_offset_dtor(off);

    args[0].i64 = (int64_t)t->y;
    args[1].i64 = (int64_t)t->m;
    args[2].i64 = (int64_t)t->d;
    args[3].i64 = (int64_t)t->h;
    args[4].i64 = (int64_t)t->i;
    args[5].i64 = (int64_t)t->s;
    args[6].i64 = (int64_t)offset;

    timelib_time_dtor(t);
}

static void ffi_time_unix_to_utc(tv_core *core, tv_reg *args) {
    int64_t ts = args[0].i64;

    timelib_time *t = timelib_time_ctor();
    timelib_unixtime2gmt(t, (timelib_sll)ts);

    args[0].i64 = (int64_t)t->y;
    args[1].i64 = (int64_t)t->m;
    args[2].i64 = (int64_t)t->d;
    args[3].i64 = (int64_t)t->h;
    args[4].i64 = (int64_t)t->i;
    args[5].i64 = (int64_t)t->s;

    timelib_time_dtor(t);
}

static void ffi_time_local_to_unix(tv_core *core, tv_reg *args) {
    int64_t y   = args[0].i64;
    int64_t m   = args[1].i64;
    int64_t d   = args[2].i64;
    int64_t h   = args[3].i64;
    int64_t min = args[4].i64;
    int64_t s   = args[5].i64;
    tv_uobj *hdl = (tv_uobj *)(uintptr_t)args[6].ptr;
    timelib_tzinfo *tzi = hdl ? (timelib_tzinfo *)hdl->ptr : NULL;
    if (!tzi) {
        args[0].i64 = 0;
        args[1].i64 = -1;
        return;
    }

    timelib_time *t = timelib_time_ctor();
    t->y = (timelib_sll)y;
    t->m = (timelib_sll)m;
    t->d = (timelib_sll)d;
    t->h = (timelib_sll)h;
    t->i = (timelib_sll)min;
    t->s = (timelib_sll)s;
    t->us = 0;
    timelib_set_timezone(t, tzi);
    timelib_update_ts(t, tzi);

    int err = (t->dst == -1) ? -2 : 0;

    args[0].i64 = (int64_t)t->sse;
    args[1].i64 = (int64_t)err;

    timelib_time_dtor(t);
}

static void ffi_time_parse_iso8601(tv_core *core, tv_reg *args) {
    const char *str = read_str(core, args, 0);
    if (!str) {
        args[0].i64 = 0; args[1].i64 = 0; args[2].i64 = 0;
        return;
    }

    timelib_error_container *errors = NULL;
    timelib_time *t = timelib_parse_from_format(
        "Y-m-d\\TH:i:sP", str, strlen(str),
        &errors, get_tzdb(), timelib_parse_tzfile);

    if (!t || (errors && errors->error_count > 0)) {
        if (t) timelib_time_dtor(t);
        if (errors) timelib_error_container_dtor(errors);
        args[0].i64 = 0; args[1].i64 = 0; args[2].i64 = 0;
        return;
    }
    if (errors) timelib_error_container_dtor(errors);

    timelib_update_ts(t, NULL);

    args[0].i64 = (int64_t)t->sse;
    args[1].i64 = (int64_t)t->z;
    args[2].i64 = 1;

    timelib_time_dtor(t);
}

static void ffi_time_diff_days(tv_core *core, tv_reg *args) {
    int64_t ts1 = args[0].i64;
    int64_t ts2 = args[1].i64;

    timelib_time *t1 = timelib_time_ctor();
    timelib_time *t2 = timelib_time_ctor();
    timelib_unixtime2gmt(t1, (timelib_sll)ts1);
    timelib_unixtime2gmt(t2, (timelib_sll)ts2);

    int days = timelib_diff_days(t1, t2);

    timelib_time_dtor(t1);
    timelib_time_dtor(t2);

    args[0].i64 = (int64_t)days;
}



static const tvffi_plugin_method_desc k_methods[] = {
    { 0, 0, { "time_tz_lookup",      0, 1, 1 }, ffi_time_tz_lookup      },
    { 1, 0, { "time_tz_valid",       0, 1, 1 }, ffi_time_tz_valid       },
    { 2, 0, { "time_unix_to_local",  0, 2, 7 }, ffi_time_unix_to_local  },
    { 3, 0, { "time_unix_to_utc",    0, 1, 6 }, ffi_time_unix_to_utc    },
    { 4, 0, { "time_local_to_unix",  0, 7, 2 }, ffi_time_local_to_unix  },
    { 5, 0, { "time_parse_iso8601",  0, 1, 3 }, ffi_time_parse_iso8601  },
    { 6, 0, { "time_diff_days",      0, 2, 1 }, ffi_time_diff_days      },
};

static const tvffi_plugin_library_desc k_lib = {
    .abi_version  = TVFFI_PLUGIN_ABI_VERSION,
    .library_name = "stdtime",
    .num_methods  = 7,
    .reserved     = 0,
    .methods      = k_methods,
};

TVFFI_PLUGIN_HOST_STORAGE

DYNLIB_EXPORT const tvffi_plugin_library_desc* typev_ffi_open(const tvffi_host_api* host) {
    TVFFI_PLUGIN_BIND_HOST(host);

    return &k_lib;
}
