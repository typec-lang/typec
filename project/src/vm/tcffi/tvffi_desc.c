#include "tvffi_desc.h"

#include <stdio.h>
#include <string.h>

static void tvffi_set_err(char* errbuf, size_t errcap, const char* msg) {
    if (!errbuf || errcap == 0) return;
    snprintf(errbuf, errcap, "%s", msg ? msg : "unknown error");
}

const char* tvffi_status_string(tvffi_status status) {
    switch (status) {
        case TVFFI_STATUS_OK: return "ok";
        case TVFFI_STATUS_INVALID_ARGUMENT: return "invalid_argument";
        case TVFFI_STATUS_UNSUPPORTED: return "unsupported";
        case TVFFI_STATUS_INVALID_DESCRIPTOR: return "invalid_descriptor";
        default: return "unknown";
    }
}

tvffi_status tvffi_signature_desc_validate(const tvffi_signature_desc* sig, char* errbuf, size_t errcap) {
    if (!sig) {
        tvffi_set_err(errbuf, errcap, "signature descriptor is NULL");
        return TVFFI_STATUS_INVALID_ARGUMENT;
    }
    if (!sig->name || sig->name[0] == '\0') {
        tvffi_set_err(errbuf, errcap, "signature name is missing");
        return TVFFI_STATUS_INVALID_DESCRIPTOR;
    }
    if (errbuf && errcap) errbuf[0] = '\0';
    return TVFFI_STATUS_OK;
}
