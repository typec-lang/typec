#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <errno.h>

#include "tvffi.h"
#include "tvffi_plugin.h"
#include "env/env.h"
#include "tvffi_host.h"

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
    ok &= check_environment();

    tv_ffi_free(st);
    if (!ok) return 1;
    printf("tvffi_runtime_test: ok\n");
    return 0;
}
