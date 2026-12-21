
#include "tvapi.h"
#include "vendor/yyjson/yyjson.h"
#include <stdlib.h>
#include <string.h>
#include <stdint.h>


#define JSON_DOC_MAGIC 0x4A534F4E5F444F43ULL   /* "JSON_DOC" */

typedef struct json_parse_result {
    uint64_t          magic;
    yyjson_doc*       doc;
    yyjson_read_err   err;
    bool              ok;
    yyjson_val*       pool;
    uint64_t          count;
} json_parse_result;

static void json_parse_result_dealloc(void* p) {
    json_parse_result* r = (json_parse_result*)p;
    if (!r) return;
    r->magic = 0;
    if (r->doc) yyjson_doc_free(r->doc);
    free(r);
}

static json_parse_result* resolve_doc(const tv_reg* reg) {
    tv_uobj* u;
    json_parse_result* r;
    if (!reg) return NULL;
    u = (tv_uobj*)reg->ptr;
    if (!tvffi_host->object_has_type(u, TV_OBJ_UOBJ)) return NULL;
    if (u->dealloc != json_parse_result_dealloc) return NULL;
    r = (json_parse_result*)u->ptr;
    if (!r || r->magic != JSON_DOC_MAGIC) return NULL;
    return r;
}

static yyjson_val* resolve_node(const json_parse_result* r, uint64_t idx) {
    if (!r || idx >= r->count) return NULL;
    return r->pool + idx;
}

static bool json_node_idx(const json_parse_result* r, const yyjson_val* v,
                          uint64_t* out) {
    uintptr_t base, p, off;
    uint64_t idx;
    if (!r || !r->pool || !v) return false;
    base = (uintptr_t)r->pool;
    p    = (uintptr_t)v;
    if (p < base) return false;
    off = p - base;
    if (off % sizeof(yyjson_val) != 0) return false;
    idx = (uint64_t)(off / sizeof(yyjson_val));
    if (idx >= r->count) return false;
    *out = idx;
    return true;
}

static uint64_t json_next_idx(const json_parse_result* r, const yyjson_val* v) {
    uint64_t idx;
    if (!json_node_idx(r, v, &idx)) return r->count;
    return idx;
}


static void ffi_json_parse(tv_core* core, tv_reg* args) {
    tv_string* text = (tv_string*)args[0].ptr;
    json_parse_result* res = (json_parse_result*)malloc(sizeof(*res));
    tv_uobj* u;
    if (!res) {
        args[0].ptr = (uintptr_t)NULL;
        return;
    }
    res->magic = JSON_DOC_MAGIC;
    res->doc   = NULL;
    memset(&res->err, 0, sizeof(res->err));
    res->ok    = false;
    res->pool  = NULL;
    res->count = 0;

    if (text && text->len > 0) {
        res->doc = yyjson_read_opts(
            (char*)text->data,
            (size_t)text->len,
            YYJSON_READ_NOFLAG,
            NULL,
            &res->err);
    } else {
        res->err.code = YYJSON_READ_ERROR_EMPTY_CONTENT;
        res->err.msg  = "empty input";
        res->err.pos  = 0;
    }
    res->ok = (res->doc != NULL);
    if (res->ok) {
        res->pool  = yyjson_doc_get_root(res->doc);
        res->count = (uint64_t)yyjson_doc_get_val_count(res->doc);
        if (!res->pool) res->count = 0;
    }

    u = tvffi_uobj_new(core, (uintptr_t)res, json_parse_result_dealloc);
    if (!u) {
        json_parse_result_dealloc(res);
        args[0].ptr = (uintptr_t)NULL;
        return;
    }
    args[0].ptr = (uintptr_t)u;
}

static void ffi_json_parse_ok(tv_core* core, tv_reg* args) {
    json_parse_result* r = resolve_doc(&args[0]);
    (void)core;
    args[0].u64 = (r && r->ok) ? 1ULL : 0ULL;
}

static void ffi_json_parse_error_msg(tv_core* core, tv_reg* args) {
    json_parse_result* r = resolve_doc(&args[0]);
    if (!r || r->ok || !r->err.msg) {
        args[0].ptr = (uintptr_t)NULL;
        return;
    }
    args[0].ptr = (uintptr_t)tvffi_string_new(core, r->err.msg, strlen(r->err.msg));
}

static void ffi_json_parse_error_pos(tv_core* core, tv_reg* args) {
    json_parse_result* r = resolve_doc(&args[0]);
    (void)core;
    if (!r || r->ok) {
        args[0].u64 = 0;
        args[1].u64 = 0;
        return;
    }
    args[0].u64 = (uint64_t)r->err.pos;
    args[1].u64 = 1;
}

static void ffi_json_root(tv_core* core, tv_reg* args) {
    json_parse_result* r = resolve_doc(&args[0]);
    (void)core;
    if (!r || !r->ok || r->count == 0) {
        args[0].u64 = 0;
        args[1].u64 = 0;
        return;
    }
    args[0].u64 = 0;
    args[1].u64 = 1;
}


static void ffi_json_kind(tv_core* core, tv_reg* args) {
    json_parse_result* r = resolve_doc(&args[0]);
    yyjson_val* v = resolve_node(r, args[1].u64);
    int code;
    (void)core;
    if (!v)                       code = -1;
    else if (yyjson_is_null(v))   code = 0;
    else if (yyjson_is_bool(v))   code = 1;
    else if (yyjson_is_uint(v))   code = 2;
    else if (yyjson_is_sint(v))   code = 3;
    else if (yyjson_is_real(v))   code = 4;
    else if (yyjson_is_str(v))    code = 5;
    else if (yyjson_is_arr(v))    code = 6;
    else if (yyjson_is_obj(v))    code = 7;
    else                          code = -1;
    args[0].i64 = (int64_t)code;
}


static void ffi_json_as_bool(tv_core* core, tv_reg* args) {
    json_parse_result* r = resolve_doc(&args[0]);
    yyjson_val* v = resolve_node(r, args[1].u64);
    (void)core;
    if (!yyjson_is_bool(v)) {
        args[0].u64 = 0;
        args[1].u64 = 0;
        return;
    }
    args[0].u64 = yyjson_get_bool(v) ? 1ULL : 0ULL;
    args[1].u64 = 1;
}

static void ffi_json_as_uint(tv_core* core, tv_reg* args) {
    json_parse_result* r = resolve_doc(&args[0]);
    yyjson_val* v = resolve_node(r, args[1].u64);
    (void)core;
    if (!yyjson_is_uint(v)) {
        args[0].u64 = 0;
        args[1].u64 = 0;
        return;
    }
    args[0].u64 = yyjson_get_uint(v);
    args[1].u64 = 1;
}

static void ffi_json_as_sint(tv_core* core, tv_reg* args) {
    json_parse_result* r = resolve_doc(&args[0]);
    yyjson_val* v = resolve_node(r, args[1].u64);
    (void)core;
    if (!yyjson_is_sint(v)) {
        args[0].i64 = 0;
        args[1].u64 = 0;
        return;
    }
    args[0].i64 = (int64_t)yyjson_get_sint(v);
    args[1].u64 = 1;
}

static void ffi_json_as_real(tv_core* core, tv_reg* args) {
    json_parse_result* r = resolve_doc(&args[0]);
    yyjson_val* v = resolve_node(r, args[1].u64);
    (void)core;
    if (!yyjson_is_real(v)) {
        args[0].u64 = 0;
        args[1].u64 = 0;
        return;
    }
    args[0].f64 = yyjson_get_real(v);
    args[1].u64 = 1;
}

static void ffi_json_as_string(tv_core* core, tv_reg* args) {
    json_parse_result* r = resolve_doc(&args[0]);
    yyjson_val* v = resolve_node(r, args[1].u64);
    const char* s;
    if (!yyjson_is_str(v)) {
        args[0].ptr = (uintptr_t)NULL;
        return;
    }
    s = yyjson_get_str(v);
    args[0].ptr = (uintptr_t)tvffi_string_new(core, s ? s : "",
                                              s ? yyjson_get_len(v) : 0);
}


static void ffi_json_obj_get(tv_core* core, tv_reg* args) {
    json_parse_result* r = resolve_doc(&args[0]);
    yyjson_val* obj = resolve_node(r, args[1].u64);
    tv_string* key = (tv_string*)args[2].ptr;
    yyjson_val* v;
    uint64_t idx;
    (void)core;
    if (!yyjson_is_obj(obj) || !key) {
        args[0].u64 = 0;
        args[1].u64 = 0;
        return;
    }
    v = yyjson_obj_getn(obj, (const char*)key->data, (size_t)key->len);
    if (!v || !json_node_idx(r, v, &idx)) {
        args[0].u64 = 0;
        args[1].u64 = 0;
        return;
    }
    args[0].u64 = idx;
    args[1].u64 = 1;
}

static void ffi_json_arr_get(tv_core* core, tv_reg* args) {
    json_parse_result* r = resolve_doc(&args[0]);
    yyjson_val* arr = resolve_node(r, args[1].u64);
    int64_t i = args[2].i64;
    yyjson_val* v;
    uint64_t idx;
    (void)core;
    if (!yyjson_is_arr(arr) || i < 0) {
        args[0].u64 = 0;
        args[1].u64 = 0;
        return;
    }
    v = yyjson_arr_get(arr, (size_t)i);
    if (!v || !json_node_idx(r, v, &idx)) {
        args[0].u64 = 0;
        args[1].u64 = 0;
        return;
    }
    args[0].u64 = idx;
    args[1].u64 = 1;
}

static void ffi_json_node_size(tv_core* core, tv_reg* args) {
    json_parse_result* r = resolve_doc(&args[0]);
    yyjson_val* v = resolve_node(r, args[1].u64);
    (void)core;
    if (yyjson_is_arr(v)) {
        args[0].i64 = (int64_t)yyjson_arr_size(v);
        args[1].u64 = 1;
        return;
    }
    if (yyjson_is_obj(v)) {
        args[0].i64 = (int64_t)yyjson_obj_size(v);
        args[1].u64 = 1;
        return;
    }
    args[0].i64 = 0;
    args[1].u64 = 0;
}


static void ffi_json_iter_begin(tv_core* core, tv_reg* args) {
    json_parse_result* r = resolve_doc(&args[0]);
    uint64_t ci = args[1].u64;
    yyjson_val* ctn = resolve_node(r, ci);
    size_t len;
    bool flat;
    (void)core;
    if (!ctn || !yyjson_is_ctn(ctn)) {
        args[0].u64 = 0;
        args[1].u64 = 0;
        args[2].u64 = 0;
        args[3].u64 = 0;
        return;
    }
    if (yyjson_is_arr(ctn)) {
        len  = yyjson_arr_size(ctn);
        flat = unsafe_yyjson_arr_is_flat(ctn);
    } else {
        len  = yyjson_obj_size(ctn);
        flat = false;
    }
    if (len == 0) {
        args[0].u64 = 0;
        args[1].u64 = 0;
        args[2].u64 = flat ? 1ULL : 0ULL;
        args[3].u64 = 1;
        return;
    }
    if (ci + 1 >= r->count) {
        args[0].u64 = 0;
        args[1].u64 = 0;
        args[2].u64 = 0;
        args[3].u64 = 0;
        return;
    }
    args[0].u64 = ci + 1;
    args[1].u64 = (uint64_t)len;
    args[2].u64 = flat ? 1ULL : 0ULL;
    args[3].u64 = 1;
}

static void ffi_json_obj_iter_step(tv_core* core, tv_reg* args) {
    json_parse_result* r = resolve_doc(&args[0]);
    yyjson_val* key = resolve_node(r, args[1].u64);
    yyjson_val* val;
    uint64_t vidx, nidx;
    const char* ks;
    tv_string* kstr;

    if (!key || !yyjson_is_str(key)) {
        args[0].ptr = (uintptr_t)NULL;
        args[1].u64 = 0;
        args[2].u64 = 0;
        args[3].u64 = 0;
        return;
    }
    val = yyjson_obj_iter_get_val(key);
    if (!json_node_idx(r, val, &vidx)) {
        args[0].ptr = (uintptr_t)NULL;
        args[1].u64 = 0;
        args[2].u64 = 0;
        args[3].u64 = 0;
        return;
    }
    nidx = json_next_idx(r, unsafe_yyjson_get_next(val));

    ks   = yyjson_get_str(key);
    kstr = tvffi_string_new(core, ks ? ks : "", ks ? yyjson_get_len(key) : 0);
    if (!kstr) {
        args[0].ptr = (uintptr_t)NULL;
        args[1].u64 = 0;
        args[2].u64 = 0;
        args[3].u64 = 0;
        return;
    }
    args[0].ptr = (uintptr_t)kstr;
    args[1].u64 = vidx;
    args[2].u64 = nidx;
    args[3].u64 = 1;
}

static void ffi_json_arr_iter_step(tv_core* core, tv_reg* args) {
    json_parse_result* r = resolve_doc(&args[0]);
    uint64_t ci = args[1].u64;
    yyjson_val* v = resolve_node(r, ci);
    (void)core;
    if (!v) {
        args[0].u64 = 0;
        args[1].u64 = 0;
        args[2].u64 = 0;
        return;
    }
    args[0].u64 = ci;
    args[1].u64 = json_next_idx(r, unsafe_yyjson_get_next(v));
    args[2].u64 = 1;
}


static void ffi_json_serialize(tv_core* core, tv_reg* args) {
    json_parse_result* r = resolve_doc(&args[0]);
    yyjson_val* v = resolve_node(r, args[1].u64);
    bool pretty = (args[2].u64 != 0);
    yyjson_write_flag flg;
    size_t len = 0;
    char* json;
    if (!v) {
        args[0].ptr = (uintptr_t)NULL;
        return;
    }
    flg  = pretty ? YYJSON_WRITE_PRETTY : YYJSON_WRITE_NOFLAG;
    json = yyjson_val_write_opts(v, flg, NULL, &len, NULL);
    if (!json) {
        args[0].ptr = (uintptr_t)NULL;
        return;
    }
    args[0].ptr = (uintptr_t)tvffi_string_new(core, json, len);
    free(json);
}



static const tvffi_plugin_method_desc k_methods[] = {
    {  0, 0, { "parse",           0, 1, 1 }, ffi_json_parse },
    {  1, 0, { "parse_ok",        0, 1, 1 }, ffi_json_parse_ok },
    {  2, 0, { "parse_error_msg", 0, 1, 1 }, ffi_json_parse_error_msg },
    {  3, 0, { "parse_error_pos", 0, 1, 2 }, ffi_json_parse_error_pos },
    {  4, 0, { "root",            0, 1, 2 }, ffi_json_root },
    {  5, 0, { "kind",            0, 2, 1 }, ffi_json_kind },
    {  6, 0, { "as_bool",         0, 2, 2 }, ffi_json_as_bool },
    {  7, 0, { "as_uint",         0, 2, 2 }, ffi_json_as_uint },
    {  8, 0, { "as_sint",         0, 2, 2 }, ffi_json_as_sint },
    {  9, 0, { "as_real",         0, 2, 2 }, ffi_json_as_real },
    { 10, 0, { "as_string",       0, 2, 1 }, ffi_json_as_string },
    { 11, 0, { "obj_get",         0, 3, 2 }, ffi_json_obj_get },
    { 12, 0, { "arr_get",         0, 3, 2 }, ffi_json_arr_get },
    { 13, 0, { "node_size",       0, 2, 2 }, ffi_json_node_size },
    { 14, 0, { "iter_begin",      0, 2, 4 }, ffi_json_iter_begin },
    { 15, 0, { "obj_iter_step",   0, 2, 4 }, ffi_json_obj_iter_step },
    { 16, 0, { "arr_iter_step",   0, 2, 3 }, ffi_json_arr_iter_step },
    { 17, 0, { "serialize",       0, 3, 1 }, ffi_json_serialize },
};

static const tvffi_plugin_library_desc k_lib = {
    .abi_version  = TVFFI_PLUGIN_ABI_VERSION,
    .library_name = "stdjson",
    .num_methods  = sizeof(k_methods) / sizeof(k_methods[0]),
    .reserved     = 0,
    .methods      = k_methods
};

TVFFI_PLUGIN_HOST_STORAGE

DYNLIB_EXPORT const tvffi_plugin_library_desc* typev_ffi_open(const tvffi_host_api* host) {
    TVFFI_PLUGIN_BIND_HOST_IF(host, host->object_has_type);

    return &k_lib;
}
