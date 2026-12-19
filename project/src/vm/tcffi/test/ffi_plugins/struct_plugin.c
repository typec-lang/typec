#include "tvapi.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* Sample: 0 i, 1 u, 2 b, 3 flag, 4 f, 5 d, 6 name, 7 data, 8 next, 9 note
 * Node:   0 value, 1 label, 2 next
 * Point:  0 x, 1 y */
enum { SAMPLE_FIELDS = 10, NODE_FIELDS = 3, POINT_FIELDS = 2 };

static uint64_t slot(const tv_struct* s, uint32_t index) {
    int ok = 0;
    return tvffi_struct_field(s, index, &ok);
}

static double slot_f64(const tv_struct* s, uint32_t index) {
    uint64_t bits = slot(s, index);
    double value;
    memcpy(&value, &bits, sizeof value);
    return value;
}

static float slot_f32(const tv_struct* s, uint32_t index) {
    uint64_t bits = slot(s, index);
    float value;
    memcpy(&value, &bits, sizeof value);
    return value;
}

static uint64_t f64_bits(double value) {
    uint64_t bits;
    memcpy(&bits, &value, sizeof bits);
    return bits;
}

static void field_i(tv_core* core, tv_reg* args) {
    (void)core;
    args[0].i64 = (int64_t)slot((const tv_struct*)args[0].ptr, 0);
}

static void field_u(tv_core* core, tv_reg* args) {
    (void)core;
    args[0].u64 = slot((const tv_struct*)args[0].ptr, 1);
}

/* The narrow slots: the value in the low byte, every other byte zero. */
static void field_narrow(tv_core* core, tv_reg* args) {
    (void)core;
    const tv_struct* s = (const tv_struct*)args[0].ptr;
    uint64_t b = slot(s, 2), flag = slot(s, 3);
    args[0].i64 = b < 256 && flag < 2 ? (int64_t)(b * 2 + flag) : -1;
}

static void field_f32(tv_core* core, tv_reg* args) {
    (void)core;
    const tv_struct* s = (const tv_struct*)args[0].ptr;
    args[0].i64 = slot(s, 4) >> 32 ? -1 : (int64_t)(slot_f32(s, 4) * 4.0f);
}

static void field_f64(tv_core* core, tv_reg* args) {
    (void)core;
    args[0].f64 = slot_f64((const tv_struct*)args[0].ptr, 5);
}

static void field_name_len(tv_core* core, tv_reg* args) {
    (void)core;
    const tv_string* name = (const tv_string*)(uintptr_t)slot((const tv_struct*)args[0].ptr, 6);
    args[0].i64 = (int64_t)name->len;
}

static void field_data_sum(tv_core* core, tv_reg* args) {
    (void)core;
    const tv_array* data = (const tv_array*)(uintptr_t)slot((const tv_struct*)args[0].ptr, 7);
    int64_t sum = 0;
    if (data->esize == 8) for (uint64_t i = 0; i < data->len; i++) sum += ((const int64_t*)data->data)[i];
    args[0].i64 = sum;
}

static void chain_len(tv_core* core, tv_reg* args) {
    (void)core;
    int64_t n = 0;
    for (const tv_struct* s = (const tv_struct*)args[0].ptr; s; s = (const tv_struct*)(uintptr_t)slot(s, 8)) n++;
    args[0].i64 = n;
}

/* first index, last index, and the two sides of the end: a miss reports 0 and reads nothing */
static void index_probe(tv_core* core, tv_reg* args) {
    (void)core;
    const tv_struct* s = (const tv_struct*)args[0].ptr;
    int ok = 2, score = 0;
    uint64_t v = tvffi_struct_field(s, 0, &ok);
    score += ok == 1 && v == 0;
    ok = 2;
    (void)tvffi_struct_field(s, SAMPLE_FIELDS - 1, &ok);
    score += ok == 1;
    ok = 2;
    v = tvffi_struct_field(s, SAMPLE_FIELDS, &ok);
    score += ok == 0 && v == 0;
    ok = 2;
    v = tvffi_struct_field(s, 0xFFFFFFFFu, &ok);
    score += ok == 0 && v == 0;
    uint64_t before = slot(s, 1);
    score += !tvffi_struct_set_field(core, (tv_struct*)args[0].ptr, SAMPLE_FIELDS, 7) && slot(s, 1) == before;
    args[0].i64 = score;
}

static void scale(tv_core* core, tv_reg* args) {
    tv_struct* s = (tv_struct*)args[0].ptr;
    tvffi_struct_set_field(core, s, 5, f64_bits(slot_f64(s, 5) * args[1].f64));
    tvffi_struct_set_field(core, s, 0, slot(s, 0) + 1);
}

/* A reference store, of a value a parameter holds and of one built here. */
static void rename_sample(tv_core* core, tv_reg* args) {
    tv_struct* s = (tv_struct*)args[0].ptr;
    tvffi_struct_set_field(core, s, 6, (uint64_t)args[1].ptr);
    tvffi_struct_set_field(core, s, 9, (uint64_t)(uintptr_t)tvffi_string_new(core, "native", 6));
}

static void clear_note(tv_core* core, tv_reg* args) {
    tvffi_struct_set_field(core, (tv_struct*)args[0].ptr, 9, 0);
}

#ifdef TV_GUARD_PROBE
static const tvffi_host_api* real_host;
static tvffi_host_api probe_host;
static _Thread_local const tv_struct* watched;
static _Thread_local uint64_t old_note;

static void probe_barrier(struct tv_gc* gc, void* container, void* target) {
    if (watched && container == watched && (uintptr_t)target != old_note) {
        fputs(slot(watched, 2) == old_note ? "SHARE-GUARD-PROBE: the slot is unchanged\n"
                                          : "SHARE-GUARD-PROBE: the slot was written before the check\n", stderr);
        fflush(stderr);
    }
    real_host->gc_write_barrier(gc, container, target);
}
#endif

/* Item: 0 id, 1 name, 2 note, 3 next. The new string has no other holder. */
static void store_note(tv_core* core, tv_reg* args) {
    char text[32];
    int n = snprintf(text, sizeof text, "note-%lld", (long long)args[1].i64);
    tv_struct* item = (tv_struct*)args[0].ptr;
    uint64_t value = (uint64_t)(uintptr_t)tvffi_string_new(core, text, (size_t)n);
#ifdef TV_GUARD_PROBE
    if (tvffi_host == &probe_host) {
        old_note = slot(item, 2);
        watched = item;
    }
#endif
    tvffi_struct_set_field(core, item, 2, value);
#ifdef TV_GUARD_PROBE
    watched = NULL;
#endif
}

/* An element of a struct array is the struct's object. */
static void sum_points(tv_core* core, tv_reg* args) {
    (void)core;
    const tv_array* xs = (const tv_array*)args[0].ptr;
    double sum = 0;
    for (uint64_t i = 0; i < xs->len; i++) {
        const tv_struct* p = ((tv_struct* const*)xs->data)[i];
        sum += slot_f64(p, 0) + slot_f64(p, 1);
    }
    args[0].f64 = sum;
}

/* The object's own field count bounds an index: a wider value passed as a Point has the third slot. */
static void point_fields(tv_core* core, tv_reg* args) {
    (void)core;
    args[0].i64 = ((const tv_struct*)args[0].ptr)->nfields;
}

static void make_named(tv_core* core, tv_reg* args) {
    static const uint8_t kinds[2] = { TVFFI_FIELD_VALUE, TVFFI_FIELD_STRING };
    int64_t id = args[0].i64;
    tv_struct* n = tvffi_struct_new(core, 2, kinds);
    tvffi_struct_set_field(core, n, 0, (uint64_t)id);
    tvffi_struct_set_field(core, n, 1, (uint64_t)(uintptr_t)tvffi_string_new(core, "built", 5));
    args[0].ptr = (uintptr_t)n;
}

static void make_point(tv_core* core, tv_reg* args) {
    static const uint8_t kinds[POINT_FIELDS] = { TVFFI_FIELD_VALUE, TVFFI_FIELD_VALUE };
    double x = args[0].f64, y = args[1].f64;
    tv_struct* p = tvffi_struct_new(core, POINT_FIELDS, kinds);
    tvffi_struct_set_field(core, p, 0, f64_bits(x));
    tvffi_struct_set_field(core, p, 1, f64_bits(y));
    args[0].ptr = (uintptr_t)p;
}

static tv_struct* node_chain(tv_core* core, int64_t depth) {
    static const uint8_t kinds[NODE_FIELDS] = { TVFFI_FIELD_VALUE, TVFFI_FIELD_STRING, TVFFI_FIELD_REF };
    tv_struct* next = NULL;
    for (int64_t i = 1; i <= depth; i++) {
        tv_struct* n = tvffi_struct_new(core, NODE_FIELDS, kinds);
        tvffi_struct_set_field(core, n, 0, (uint64_t)i);
        tvffi_struct_set_field(core, n, 1, (uint64_t)(uintptr_t)tvffi_string_new(core, "node", 4));
        tvffi_struct_set_field(core, n, 2, (uint64_t)(uintptr_t)next);
        next = n;
    }
    return next;
}

static void make_chain(tv_core* core, tv_reg* args) {
    args[0].ptr = (uintptr_t)node_chain(core, args[0].i64);
}

static void make_pair(tv_core* core, tv_reg* args) {
    int64_t depth = args[0].i64;
    args[0].ptr = (uintptr_t)node_chain(core, depth);
    args[1].i64 = depth * 2;
}

static void shape_missing(tv_core* core, tv_reg* args) {
    static const uint8_t kinds[200] = { TVFFI_FIELD_VALUE };
    args[0].i64 = tvffi_struct_new(core, 200, kinds) == NULL;
}

#define METHOD(i, nm, fn_, nargs, nrets) \
    { .ordinal = i, .reserved = 0, .signature = { .name = nm, .flags = 0, .num_args = nargs, .num_rets = nrets }, .fn = fn_ }

static const tvffi_plugin_method_desc k_methods[] = {
    METHOD(0, "store_note", store_note, 2, 0),
    METHOD(1, "make_chain", make_chain, 1, 1),
    METHOD(2, "make_named", make_named, 1, 1),
    METHOD(3, "sum_points", sum_points, 1, 1),
    METHOD(4, "point_fields", point_fields, 1, 1),
    METHOD(5, "field_i", field_i, 1, 1),
    METHOD(6, "field_u", field_u, 1, 1),
    METHOD(7, "field_narrow", field_narrow, 1, 1),
    METHOD(8, "field_f32", field_f32, 1, 1),
    METHOD(9, "field_f64", field_f64, 1, 1),
    METHOD(10, "field_name_len", field_name_len, 1, 1),
    METHOD(11, "field_data_sum", field_data_sum, 1, 1),
    METHOD(12, "chain_len", chain_len, 1, 1),
    METHOD(13, "index_probe", index_probe, 1, 1),
    METHOD(14, "scale", scale, 2, 0),
    METHOD(15, "rename_sample", rename_sample, 2, 0),
    METHOD(16, "clear_note", clear_note, 1, 0),
    METHOD(17, "make_point", make_point, 2, 1),
    METHOD(18, "make_pair", make_pair, 1, 2),
    METHOD(19, "shape_missing", shape_missing, 0, 1),
};

static const tvffi_plugin_library_desc k_lib = {
    .abi_version = TVFFI_PLUGIN_ABI_VERSION,
    .library_name = "tvffi_test_struct",
    .num_methods = sizeof k_methods / sizeof k_methods[0],
    .reserved = 0,
    .methods = k_methods
};

TVFFI_PLUGIN_HOST_STORAGE

DYNLIB_EXPORT const tvffi_plugin_library_desc* typev_ffi_open(const tvffi_host_api* host) {
    TVFFI_PLUGIN_BIND_HOST(host);
#ifdef TV_GUARD_PROBE
    if (getenv("TV_SHARE_GUARD_PROBE")) {
        real_host = host;
        probe_host = *host;
        probe_host.gc_write_barrier = probe_barrier;
        tvffi_host = &probe_host;
    }
#endif
    return &k_lib;
}
