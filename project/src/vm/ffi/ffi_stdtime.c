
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

static int64_t days_from_civil(int64_t y, int64_t m, int64_t d) {
    y -= m <= 2;
    int64_t era = (y >= 0 ? y : y - 399) / 400;
    int64_t yoe = y - era * 400;
    int64_t doy = (153 * (m + (m > 2 ? -3 : 9)) + 2) / 5 + d - 1;
    int64_t doe = yoe * 365 + yoe / 4 - yoe / 100 + doy;
    return era * 146097 + doe - 719468;
}

static int64_t days_in_month(int64_t y, int64_t m) {
    static const int64_t dim[12] = { 31, 28, 31, 30, 31, 30, 31, 31, 30, 31, 30, 31 };
    if (m == 2 && ((y % 4 == 0 && y % 100 != 0) || y % 400 == 0)) return 29;
    return dim[m - 1];
}

static int civil_fields_valid(int64_t y, int64_t m, int64_t d, int64_t h, int64_t min, int64_t s) {
    if (y < -1000000 || y > 1000000 || m < 1 || m > 12) return 0;
    if (d < 1 || d > days_in_month(y, m)) return 0;
    return h >= 0 && h <= 23 && min >= 0 && min <= 59 && s >= 0 && s <= 59;
}

static int64_t offset_at(timelib_tzinfo *tzi, int64_t ts) {
    timelib_time *t = timelib_time_ctor();
    timelib_set_timezone(t, tzi);
    timelib_unixtime2local(t, (timelib_sll)ts);
    int64_t z = (int64_t)t->z;
    timelib_time_dtor(t);
    return z;
}

static int read_digits(const char *s, int n, int64_t *out) {
    int64_t v = 0;
    for (int i = 0; i < n; i++) {
        if (s[i] < '0' || s[i] > '9') return 0;
        v = v * 10 + (s[i] - '0');
    }
    *out = v;
    return 1;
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
    /* Local conversion dispatches on the zone type and sets z for this instant. */
    timelib_set_timezone(t, tzi);
    timelib_unixtime2local(t, (timelib_sll)ts);

    args[0].i64 = (int64_t)t->y;
    args[1].i64 = (int64_t)t->m;
    args[2].i64 = (int64_t)t->d;
    args[3].i64 = (int64_t)t->h;
    args[4].i64 = (int64_t)t->i;
    args[5].i64 = (int64_t)t->s;
    args[6].i64 = (int64_t)t->z;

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

    if (!civil_fields_valid(y, m, d, h, min, s)) {
        args[0].i64 = 0;
        args[1].i64 = -4;
        return;
    }

    int64_t local = days_from_civil(y, m, d) * 86400 + h * 3600 + min * 60 + s;
    int64_t candidates[3] = {
        offset_at(tzi, local - 86400), offset_at(tzi, local), offset_at(tzi, local + 86400)
    };
    int64_t found[3];
    int nfound = 0;
    for (int i = 0; i < 3; i++) {
        int seen = 0;
        for (int j = 0; j < i; j++) if (candidates[j] == candidates[i]) seen = 1;
        if (seen) continue;
        int64_t ts = local - candidates[i];
        if (offset_at(tzi, ts) == candidates[i]) found[nfound++] = ts;
    }

    if (nfound == 0) {
        args[0].i64 = local - candidates[0];
        args[1].i64 = -3;
        return;
    }
    int64_t earliest = found[0];
    for (int i = 1; i < nfound; i++) if (found[i] < earliest) earliest = found[i];
    args[0].i64 = earliest;
    args[1].i64 = nfound > 1 ? -2 : 0;
}

static void ffi_time_parse_iso8601(tv_core *core, tv_reg *args) {
    const tv_string *text = (const tv_string *)(uintptr_t)args[0].ptr;
    args[0].i64 = 0; args[1].i64 = 0; args[2].i64 = 0;
    (void)core;
    if (!text || !text->data || (text->len != 20 && text->len != 25)) return;
    const char *p = (const char *)text->data;
    int64_t y, m, d, h, min, sec, oh = 0, om = 0;
    if (!read_digits(p, 4, &y) || p[4] != '-' || !read_digits(p + 5, 2, &m) || p[7] != '-' ||
        !read_digits(p + 8, 2, &d) || (p[10] != 'T' && p[10] != 't') ||
        !read_digits(p + 11, 2, &h) || p[13] != ':' || !read_digits(p + 14, 2, &min) ||
        p[16] != ':' || !read_digits(p + 17, 2, &sec))
        return;
    int64_t sign = 0;
    if (text->len == 20) {
        if (p[19] != 'Z' && p[19] != 'z') return;
    } else {
        if (p[19] != '+' && p[19] != '-') return;
        sign = p[19] == '+' ? 1 : -1;
        if (!read_digits(p + 20, 2, &oh) || p[22] != ':' || !read_digits(p + 23, 2, &om)) return;
        if (oh > 23 || om > 59) return;
    }
    if (!civil_fields_valid(y, m, d, h, min, sec)) return;
    int64_t offset = sign * (oh * 3600 + om * 60);
    args[0].i64 = days_from_civil(y, m, d) * 86400 + h * 3600 + min * 60 + sec - offset;
    args[1].i64 = offset;
    args[2].i64 = 1;
}

static void ffi_time_diff_days(tv_core *core, tv_reg *args) {
    int64_t ts1 = args[0].i64;
    int64_t ts2 = args[1].i64;
    (void)core;
    int64_t days = ts2 / 86400 - ts1 / 86400;
    int64_t rem = ts2 % 86400 - ts1 % 86400;
    if (days > 0 && rem < 0) { days--; rem += 86400; }
    else if (days < 0 && rem > 0) { days++; rem -= 86400; }
    args[0].i64 = days + rem / 86400;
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
