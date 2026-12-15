#ifndef TVFFI_PLUGIN_H
#define TVFFI_PLUGIN_H

#include <stddef.h>
#include <stdint.h>

#include "tvffi.h"
#include "tvffi_desc.h"

#ifdef __cplusplus
extern "C" {
#endif

#define TVFFI_PLUGIN_ABI_VERSION 3u

typedef tv_ffi_func tvffi_plugin_call_fn;

typedef struct tvffi_plugin_method_desc {
    uint16_t ordinal;
    uint16_t reserved;
    tvffi_signature_desc signature;
    tvffi_plugin_call_fn fn;
} tvffi_plugin_method_desc;

struct tvffi_plugin_library_desc {
    uint32_t abi_version;
    const char* library_name;
    uint16_t num_methods;
    uint16_t reserved;
    const tvffi_plugin_method_desc* methods;
};

tvffi_status tvffi_plugin_validate_library(const tvffi_plugin_library_desc* lib,
                                           char* errbuf,
                                           size_t errcap);

#ifdef __cplusplus
}
#endif

#endif
