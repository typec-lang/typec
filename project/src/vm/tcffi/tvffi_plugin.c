#include "tvffi_plugin.h"

#include <stdio.h>
#include <string.h>

static void set_err(char* errbuf, size_t errcap, const char* msg) {
    if (!errbuf || errcap == 0) return;
    snprintf(errbuf, errcap, "%s", msg ? msg : "unknown error");
}

tvffi_status tvffi_plugin_validate_library(const tvffi_plugin_library_desc* lib,
                                              char* errbuf,
                                              size_t errcap) {
    uint16_t i;
    uint16_t expected_ordinal = 0;
    if (!lib) {
        set_err(errbuf, errcap, "plugin library descriptor is NULL");
        return TVFFI_STATUS_INVALID_ARGUMENT;
    }
    if (lib->abi_version != TVFFI_PLUGIN_ABI_VERSION) {
        set_err(errbuf, errcap, "plugin ABI version mismatch");
        return TVFFI_STATUS_INVALID_DESCRIPTOR;
    }
    if (!lib->library_name || lib->library_name[0] == '\0') {
        set_err(errbuf, errcap, "plugin library_name is missing");
        return TVFFI_STATUS_INVALID_DESCRIPTOR;
    }
    if (lib->num_methods > 0 && !lib->methods) {
        set_err(errbuf, errcap, "plugin methods pointer is NULL but num_methods > 0");
        return TVFFI_STATUS_INVALID_DESCRIPTOR;
    }
    if (lib->num_methods > 256u) {
        set_err(errbuf, errcap, "plugin exposes >256 methods (current Type-V FFI_CALL limit)");
        return TVFFI_STATUS_UNSUPPORTED;
    }
    for (i = 0; i < lib->num_methods; i++) {
        const tvffi_plugin_method_desc* m = &lib->methods[i];
        tvffi_status st;
        char sig_err[128];
        if (m->ordinal != expected_ordinal) {
            set_err(errbuf, errcap, "plugin method ordinals must be contiguous and sorted");
            return TVFFI_STATUS_INVALID_DESCRIPTOR;
        }
        if (!m->fn) {
            set_err(errbuf, errcap, "plugin method function pointer is NULL");
            return TVFFI_STATUS_INVALID_DESCRIPTOR;
        }
        sig_err[0] = '\0';
        st = tvffi_signature_desc_validate(&m->signature, sig_err, sizeof(sig_err));
        if (st != TVFFI_STATUS_OK) {
            set_err(errbuf, errcap, sig_err[0] ? sig_err : "invalid plugin method signature");
            return st;
        }
        expected_ordinal++;
    }
    if (errbuf && errcap) errbuf[0] = '\0';
    return TVFFI_STATUS_OK;
}
