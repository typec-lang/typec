
#include "tvffi.h"
#include "tv_malloc.h"
#include "tvffi_plugin.h"
#include "tvffi_host.h"
#include "env/process_env.h"
#include "typev.h"
#include "tvgc.h"
#include "tv_io_platform.h"
#include "dynlib/dynlib.h"
#include <stdlib.h>
#include <string.h>
#include <stdio.h>


static int tvffi_grow_lib_array(tv_ffi_state* state) {
    tv_ffi_lib** new_libs;
    uint16_t new_cap;

    if (!state) return -1;
    if (state->num_libs < state->cap_libs) return 0;

    new_cap = (state->cap_libs == 0) ? 8 : (uint16_t)(state->cap_libs * 2);
    new_libs = TV_REALLOC(state->libs, new_cap * sizeof(tv_ffi_lib*));
    if (!new_libs) return -1;

    state->libs = new_libs;
    state->cap_libs = new_cap;
    return 0;
}

tv_ffi_state* tv_ffi_init(void) {
    tv_ffi_state* state = TV_CALLOC(1, sizeof(tv_ffi_state));
    if (!state) return NULL;

    state->cap_libs = 8;
    state->libs = TV_CALLOC(state->cap_libs, sizeof(tv_ffi_lib*));
    if (!state->libs) {
        TV_FREE(state);
        return NULL;
    }
    state->num_libs = 0;

    return state;
}

void tv_ffi_free(tv_ffi_state* state) {
    if (!state) return;

    for (uint16_t i = 0; i < state->num_libs; i++) {
        tv_ffi_lib* lib = state->libs[i];
        if (lib) {
            free((void*)lib->name);
            TV_FREE(lib);
        }
    }
    TV_FREE(state->libs);
    TV_FREE(state);
}

int tv_ffi_register(tv_ffi_state* state, const char* name) {
    if (!state || !name || name[0] == '\0') return -1;

    for (uint16_t i = 0; i < state->num_libs; i++) {
        if (state->libs[i] && strcmp(state->libs[i]->name, name) == 0) {
            return (int)i;
        }
    }

    tv_ffi_lib* lib = TV_CALLOC(1, sizeof(tv_ffi_lib));
    if (!lib) return -1;
    lib->name = strdup(name);
    if (!lib->name) {
        TV_FREE(lib);
        return -1;
    }

    if (tvffi_grow_lib_array(state) != 0) {
        free((void*)lib->name);
        TV_FREE(lib);
        return -1;
    }

    int id = (int)state->num_libs;
    state->libs[state->num_libs++] = lib;
    return id;
}

const tvffi_host_api* tv_ffi_host_table(void) {
    static const tvffi_host_api host = {
        .abi_version = TVFFI_HOST_ABI_VERSION,
        .gc_alloc_nogc = tv_gc_alloc_nogc,
        .gc_calloc_nogc = tv_gc_calloc_nogc,
        .gc_register_finalizer = tvgc_register_finalizer,
        .io_release_bufring_array = tv_io_release_bufring_array,
        .io_attach = tv_io_attach,
        .fail = tv_ffi_fail,
        .struct_new = tv_ffi_struct_new,
        .gc_write_barrier = tv_gc_write_barrier_ptr_fn,
        .env_get = tv_env_get,
        .env_has = tv_env_has,
        .env_set = tv_env_set,
        .env_unset = tv_env_unset,
        .env_snapshot = tv_env_snapshot,
        .env_free = tv_env_free,
    };
    return &host;
}

static int tvffi_ensure_loaded(tv_ffi_lib* lib) {
    if (lib->dl_handle) return 0;

    TV_LibraryHandle handle = ffi_dynlib_load(lib->name);
    if (!handle) {
        fprintf(stderr, "tvffi: failed to load library '%s'\n", lib->name);
        return -1;
    }

    tv_ffi_open_func open_fn = (tv_ffi_open_func)ffi_dynlib_getsym(handle, "typev_ffi_open");
    if (!open_fn) {
        fprintf(stderr, "tvffi: library '%s' missing required typev_ffi_open export\n", lib->name);
        ffi_dynlib_unload(handle);
        return -1;
    }

    const tvffi_plugin_library_desc* desc = open_fn(tv_ffi_host_table());
    if (!desc) {
        fprintf(stderr, "tvffi: library '%s' refused the host interface "
                        "(built against a different TVFFI_HOST_ABI_VERSION?)\n",
                lib->name);
        ffi_dynlib_unload(handle);
        return -1;
    }
    char errbuf[256];
    errbuf[0] = '\0';
    tvffi_status st = tvffi_plugin_validate_library(desc, errbuf, sizeof(errbuf));
    if (st != TVFFI_STATUS_OK) {
        fprintf(stderr, "tvffi: library '%s' has invalid typev_ffi_open descriptor (%s: %s)\n",
                lib->name, tvffi_status_string(st), errbuf[0] ? errbuf : "no details");
        ffi_dynlib_unload(handle);
        return -1;
    }
    if (desc->num_methods == 0) {
        fprintf(stderr, "tvffi: library '%s' descriptor has no methods\n", lib->name);
        ffi_dynlib_unload(handle);
        return -1;
    }
    if (strcmp(desc->library_name, lib->name) != 0) {
        fprintf(stderr, "tvffi: library '%s' descriptor name mismatch ('%s')\n",
                lib->name, desc->library_name);
        ffi_dynlib_unload(handle);
        return -1;
    }

    lib->dl_handle = handle;
    lib->plugin = desc;
    lib->num_functions = desc->num_methods;
    return 0;
}

tv_ffi_func tv_ffi_get(tv_ffi_state* state, uint16_t lib_id, uint8_t method_id) {
    if (!state) return NULL;
    if (lib_id >= state->num_libs) return NULL;

    tv_ffi_lib* lib = state->libs[lib_id];
    if (!lib) return NULL;

    if (!lib->dl_handle) {
        if (tvffi_ensure_loaded(lib) != 0) return NULL;
    }

    if (method_id >= lib->num_functions) return NULL;
    if (!lib->plugin || !lib->plugin->methods) return NULL;
    return lib->plugin->methods[method_id].fn;
}

uint8_t tv_ffi_get_method_flags(tv_ffi_state* state, uint16_t lib_id, uint8_t method_id) {
    if (!state) return 0;
    if (lib_id >= state->num_libs) return 0;

    tv_ffi_lib* lib = state->libs[lib_id];
    if (!lib) return 0;

    if (!lib->dl_handle) {
        if (tvffi_ensure_loaded(lib) != 0) return 0;
    }

    if (method_id >= lib->num_functions) return 0;
    if (!lib->plugin || !lib->plugin->methods) return 0;
    return lib->plugin->methods[method_id].signature.flags;
}

const char* tv_ffi_get_method_name(tv_ffi_state* state, uint16_t lib_id, uint8_t method_id) {
    if (!state) return NULL;
    if (lib_id >= state->num_libs) return NULL;

    tv_ffi_lib* lib = state->libs[lib_id];
    if (!lib) return NULL;

    if (!lib->dl_handle) {
        if (tvffi_ensure_loaded(lib) != 0) return NULL;
    }

    if (method_id >= lib->num_functions) return NULL;
    if (!lib->plugin || !lib->plugin->methods) return NULL;
    return lib->plugin->methods[method_id].signature.name;
}
