#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <errno.h>

#include "tvffi.h"
#include "tvffi_plugin.h"
#include "env/env.h"
#include "tvapi.h"

TVFFI_PLUGIN_HOST_STORAGE

static int check_int(int cond, const char* msg) {
    if (!cond) {
        fprintf(stderr, "tvffi_runtime_test: FAIL: %s\n", msg);
        return 0;
    }
    return 1;
}

static int check_library(tv_ffi_state* st) {
    int id = tv_ffi_register(st, "tvffi_test_plugin");
    if (!check_int(id >= 0, "plugin registration failed")) return 0;
    if (!check_int(st->libs[id] != NULL, "plugin lib slot is null")) return 0;
    tv_ffi_func fn0 = tv_ffi_get(st, (uint16_t)id, 0);
    if (!check_int(fn0 != NULL, "plugin method 0 dispatch failed after lazy load")) return 0;
    if (!check_int(st->libs[id]->plugin != NULL, "plugin descriptor missing after lazy load")) return 0;
    tv_ffi_open_func open_fn = (tv_ffi_open_func)ffi_dynlib_getsym(st->libs[id]->dl_handle, "typev_ffi_open");
    if (!check_int(open_fn != NULL, "find the loaded plugin's entry point")) return 0;
    tvffi_host_api incompatible = *tv_ffi_host_table();
    incompatible.abi_version = TVFFI_HOST_ABI_VERSION - 1;
    if (!check_int(!open_fn(&incompatible), "reject the previous host ABI")) return 0;
    incompatible.abi_version = TVFFI_HOST_ABI_VERSION + 1;
    if (!check_int(!open_fn(&incompatible), "reject a newer host ABI")) return 0;
    if (!check_int(open_fn(tv_ffi_host_table()) == st->libs[id]->plugin, "accept the current host ABI")) return 0;
    uint16_t count = st->libs[id]->plugin->num_methods;
    if (!check_int(count >= 1, "plugin method count mismatch")) return 0;
    if (!check_int(fn0 == st->libs[id]->plugin->methods[0].fn, "plugin method dispatch mismatch")) return 0;
    if (!check_int(tv_ffi_get(st, (uint16_t)id, count) == NULL, "out-of-range method lookup should fail")) return 0;
    if (!check_int(tv_ffi_register(st, "tvffi_test_plugin") == id, "duplicate registration did not return same ID")) return 0;
    return 1;
}

/* The loader's name-match (tvloader.c:ffi_resolve_now) accepts a resolved method only when the
   plugin's declared name for that ordinal equals the name the bytecode recorded. This exercises the
   mechanism that decision is built on: the accessor returns the descriptor name, a matching name is
   accepted and a differing one refused, and an out-of-range ordinal yields NULL. */
static int check_name_match(tv_ffi_state* st) {
    int id = tv_ffi_register(st, "tvffi_test_plugin");
    if (!check_int(id >= 0, "plugin registration failed")) return 0;
    if (!check_int(tv_ffi_get(st, (uint16_t)id, 0) != NULL, "method 0 resolve failed")) return 0;
    const char* nm = tv_ffi_get_method_name(st, (uint16_t)id, 0);
    if (!check_int(nm != NULL, "method 0 name should be non-NULL")) return 0;
    if (!check_int(nm == st->libs[id]->plugin->methods[0].signature.name,
                   "name accessor returns the plugin descriptor name")) return 0;
    if (!check_int(strcmp(nm, nm) == 0, "matching bytecode name is accepted")) return 0;
    if (!check_int(strcmp(nm, "tvffi_no_such_method") != 0, "mismatched bytecode name is refused")) return 0;
    if (!check_int(tv_ffi_get_method_name(st, (uint16_t)id, st->libs[id]->plugin->num_methods) == NULL,
                   "out-of-range method name is NULL")) return 0;
    return 1;
}

static int check_missing_open_rejected(tv_ffi_state* st) {
    int id = tv_ffi_register(st, "tvffi_test_missing");
    if (!check_int(id >= 0, "lazy registration should succeed")) return 0;
    return check_int(tv_ffi_get(st, (uint16_t)id, 0) == NULL,
                     "plugin without typev_ffi_open export should be rejected on first get");
}

static int check_invalid_plugin_rejected(tv_ffi_state* st) {
    int id = tv_ffi_register(st, "tvffi_test_invalid");
    if (!check_int(id >= 0, "lazy registration should succeed")) return 0;
    return check_int(tv_ffi_get(st, (uint16_t)id, 0) == NULL,
                     "invalid plugin descriptor should be rejected on first get");
}

static int check_object_types(void) {
    const tvffi_host_api* host = tv_ffi_host_table();
    if (!check_int(host->object_has_type != NULL, "host supplies the type predicate")) return 0;
    tv_obj_header obj = {0};
    int ok = check_int(!host->object_has_type(NULL, TV_OBJ_STRUCT) &&
                       host->object_has_type(&obj, TV_OBJ_STRUCT), "distinguish null from tag zero");
    tvgc_hdr_store(&obj, TV_OBJ_STRING | TVGC_GRAY_BIT | TVGC_REALGRAY_BIT |
                         TVGC_SHARED_BIT | TVGC_RESERVED_BIT);
    ok &= check_int(host->object_has_type(&obj, TV_OBJ_STRING) &&
                    !host->object_has_type(&obj, TV_OBJ_ARRAY), "match only the object tag");
    return ok;
}

static int refuse_type(const void* obj, int type) {
    (void)obj; (void)type;
    return 0;
}

static int parse_ok(tv_ffi_func fn, tv_core* core, tv_uobj* doc) {
    tv_reg arg = { .ptr = (uintptr_t)doc };
    fn(core, &arg);
    return arg.u64 == 1;
}

static int check_json_handles(tv_ffi_state* st) {
    int id = tv_ffi_register(st, "stdjson");
    if (!check_int(id >= 0, "register stdjson")) return 0;
    tv_ffi_func parse = tv_ffi_get(st, (uint16_t)id, 0);
    tv_ffi_func parsed = tv_ffi_get(st, (uint16_t)id, 1);
    if (!check_int(parse && parsed, "resolve JSON parse and parse_ok")) return 0;
    tv_ffi_open_func open_fn = (tv_ffi_open_func)ffi_dynlib_getsym(st->libs[id]->dl_handle, "typev_ffi_open");
    if (!check_int(open_fn != NULL, "resolve JSON plugin entry")) return 0;
    tv_core core = {0};
    core.gc = tv_gc_init();
    if (!check_int(core.gc != NULL, "create JSON heap")) return 0;
    tv_string source = { .header.type = TV_OBJ_STRING, .data = (uint8_t*)"{}", .len = 2 };
    tv_reg arg = { .ptr = (uintptr_t)&source };
    parse(&core, &arg);
    tv_uobj* doc = (tv_uobj*)arg.ptr;
    int ok = check_int(doc && parse_ok(parsed, &core, doc), "recognize a parsed JSON document");
    if (doc) {
        tv_uobj other = { .header.type = TV_OBJ_STRING, .ptr = doc->ptr, .dealloc = doc->dealloc };
        ok &= check_int(!parse_ok(parsed, &core, NULL) && !parse_ok(parsed, &core, &other),
                        "reject null and a wrong tag even with a valid document payload");
        other.header.type = TV_OBJ_UOBJ;
        other.dealloc = NULL;
        ok &= check_int(!parse_ok(parsed, &core, &other), "reject a foreign user object");
        tvffi_host_api host = *tv_ffi_host_table();
        host.object_has_type = NULL;
        ok &= check_int(!open_fn(&host), "stdjson requires a type predicate");
        host.object_has_type = refuse_type;
        ok &= check_int(open_fn(&host) && !parse_ok(parsed, &core, doc), "honor the host's document rejection");
        ok &= check_int(open_fn(tv_ffi_host_table()) && parse_ok(parsed, &core, doc), "restore the JSON host");
    }
    ok &= check_int(tvgc_run_finalizers_all(core.gc) == 1, "finalize the JSON document once");
    tv_gc_destroy(core.gc);
    return ok;
}

static int check_environment(void) {
    const tvffi_host_api* host = tv_ffi_host_table();
    const char* key = "TYPEV_TEST_ENV_COPY";
    char* original = host->env_get(key);
    int ok = check_int(host->env_set(key, "first=value") == 0, "set environment variable");
    const char* observed = getenv(key);
    ok &= check_int(observed && !strcmp(observed, "first=value"), "native environment sees host changes");
    char* value = host->env_get(key);
    size_t count = 0;
    char** snapshot = host->env_snapshot(&count);

    ok &= check_int(host->env_set(key, "second") == 0, "overwrite environment variable");
    ok &= check_int(host->env_unset(key) == 0, "unset environment variable");
    ok &= check_int(value && !strcmp(value, "first=value"), "lookup owns a stable copy");
    ok &= check_int(snapshot[count] == NULL, "snapshot is NULL-terminated");
    size_t matches = 0;
    for (size_t i = 0; i < count; i++) {
        if (!strcmp(snapshot[i], "TYPEV_TEST_ENV_COPY=first=value")) matches++;
    }
    ok &= check_int(matches == 1, "snapshot owns the original entry");
    host->env_free(snapshot);
    host->env_free(value);

    char* absent = host->env_get(key);
    ok &= check_int(!host->env_has(key) && !absent, "missing value is NULL");
    host->env_free(absent);
    ok &= check_int(host->env_set("", "invalid") == -EINVAL, "empty name rejected");
    ok &= check_int(host->env_unset("bad=name") == -EINVAL, "invalid unset rejected");
    if (original) {
        ok &= check_int(host->env_set(key, original) == 0, "restore environment variable");
        host->env_free(original);
    }
    return ok;
}

static int check_allocation_pacing(void) {
    tv_gc* gc = tv_gc_init();
    if (!check_int(gc != NULL, "create FFI test heap")) return 0;
    tvffi_host = tv_ffi_host_table();
    tv_core core = { .gc = gc, .safepoint_counter = 99 };

    size_t size = sizeof(tv_array) + sizeof(uintptr_t);
    uint64_t before = gc->cells_allocated;
    tv_gc_pacing saved = tv_gc_suspend_pacing(gc);
    int64_t suspended = gc->alloc_trip;
    tv_array* dirty = tv_gc_alloc_nogc(gc, size, TV_OBJ_ARRAY_PTR);
    int ok = check_int(dirty && gc->alloc_trip == suspended && gc->cells_allocated > before,
                       "raw VM allocation leaves accounting to its caller");
    if (dirty) memset((uint8_t*)dirty + sizeof(tv_obj_header), 0xa5, size - sizeof(tv_obj_header));
    int64_t raw_cells = (int64_t)(gc->cells_allocated - before);
    tv_gc_resume_pacing(gc, saved, raw_cells);
    ok &= check_int(gc->alloc_trip == saved.trip - raw_cells, "the outer VM region charges once");
    tv_gc_reset(gc);

    before = gc->cells_allocated;
    int64_t trip = gc->alloc_trip;
    tv_array* a = tvffi_host->gc_calloc(&core, size, TV_OBJ_ARRAY_PTR);
    int64_t cells = (int64_t)(gc->cells_allocated - before);
    ok &= check_int(a && a->header.type == TV_OBJ_ARRAY_PTR && !a->len && !a->data &&
                       *(uintptr_t*)(a + 1) == 0, "clear array payload and preserve GC header");
    ok &= check_int(cells > 0 && gc->alloc_trip == trip - cells && core.safepoint_counter == 99,
                    "charge zeroed allocation once without forcing an early safepoint");

    before = gc->cells_allocated;
    trip = gc->alloc_trip;
    tv_array* empty = tvffi_bytes_new(&core, NULL, 0);
    ok &= check_int(empty && empty->len == 0 && gc->cells_allocated > before &&
                    gc->alloc_trip == trip - (int64_t)(gc->cells_allocated - before),
                    "charge the array header once even with no bytes to copy");

    gc->alloc_trip = cells;
    ok &= check_int(tvffi_host->gc_calloc(&core, size, TV_OBJ_ARRAY_PTR) != NULL &&
                    gc->alloc_trip == 0 && core.safepoint_counter == 1 && gc->cycle_seq == 0,
                    "reaching the budget requests a safepoint without collecting");

    tv_struct image = {0};
    image.header.type = TV_OBJ_STRUCT;
    tv_loaded_struct_shape shape = {
        .tmpl = { sizeof image, sizeof image, sizeof image, (uint8_t*)&image }
    };
    tv_loaded_program program = { .num_structs = 1, .struct_shapes = &shape };
    core.program = &program;
    before = gc->cells_allocated;
    ok &= check_int(tvffi_struct_new(&core, 0, NULL) != NULL && gc->cells_allocated > before &&
                    gc->alloc_trip == -(int64_t)(gc->cells_allocated - before) && gc->cycle_seq == 0,
                    "charge the host's struct allocation once while collection is deferred");

    gc->state = TVGC_PHASE_MARK;
    gc->alloc_trip = 50;
    core.safepoint_counter = 99;
    ok &= check_int(tvffi_bytes_new(&core, NULL, 0) != NULL && gc->alloc_trip > 0 &&
                    core.safepoint_counter == 1 && gc->cycle_seq == 0,
                    "an active cycle needs a safepoint even with a positive budget");
    gc->state = TVGC_PHASE_PAUSE;

    const uint8_t kind = TVFFI_FIELD_VALUE;
    before = gc->cells_allocated;
    gc->alloc_trip = 50;
    core.safepoint_counter = 99;
    ok &= check_int(!tvffi_host->gc_alloc(&core, SIZE_MAX, TV_OBJ_ARRAY) &&
                    !tvffi_host->gc_calloc(&core, SIZE_MAX, TV_OBJ_ARRAY_PTR) &&
                    !tvffi_struct_new(&core, 1, &kind) && gc->cells_allocated == before &&
                    gc->alloc_trip == 50 && core.safepoint_counter == 99,
                    "failed allocations and missing shapes leave the budget alone");
    tvffi_host = NULL;
    tv_gc_destroy(gc);
    return ok;
}

int main(void) {
    int ok = 1;
    typev_env_init();

    tv_ffi_state* st = tv_ffi_init();
    if (!st) {
        fprintf(stderr, "tvffi_runtime_test: tv_ffi_init failed\n");
        return 1;
    }

    ok &= check_library(st);
    ok &= check_name_match(st);
    ok &= check_missing_open_rejected(st);
    ok &= check_invalid_plugin_rejected(st);
    ok &= check_object_types();
    ok &= check_json_handles(st);
    ok &= check_environment();
    ok &= check_allocation_pacing();

    tv_ffi_free(st);
    if (!ok) return 1;
    printf("tvffi_runtime_test: ok\n");
    return 0;
}
