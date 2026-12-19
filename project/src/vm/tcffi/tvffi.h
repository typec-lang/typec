
#ifndef TVFFI_H
#define TVFFI_H

#include <stdint.h>
#include <stddef.h>

typedef struct tv_core tv_core;
typedef struct tvffi_plugin_library_desc tvffi_plugin_library_desc;

typedef union tv_reg tv_reg;
struct tvffi_host_api;

typedef void (*tv_ffi_func)(tv_core* core, tv_reg* args);

typedef const tvffi_plugin_library_desc* (*tv_ffi_open_func)(const struct tvffi_host_api* host);

typedef struct tv_ffi_lib {
    const char*    name;
    const tvffi_plugin_library_desc* plugin;
    uint16_t       num_functions;
    uint16_t       reserved;
    void*          dl_handle;
} tv_ffi_lib;

typedef struct tv_ffi_state {
    tv_ffi_lib**   libs;
    uint16_t       num_libs;
    uint16_t       cap_libs;
} tv_ffi_state;


const struct tvffi_host_api* tv_ffi_host_table(void);
tv_ffi_state*  tv_ffi_init(void);
void           tv_ffi_free(tv_ffi_state* state);

int            tv_ffi_register(tv_ffi_state* state, const char* name);

tv_ffi_func    tv_ffi_get(tv_ffi_state* state, uint16_t lib_id, uint8_t method_id);

uint8_t        tv_ffi_get_method_flags(tv_ffi_state* state, uint16_t lib_id, uint8_t method_id);
const char*    tv_ffi_get_method_name(tv_ffi_state* state, uint16_t lib_id, uint8_t method_id);

#endif
