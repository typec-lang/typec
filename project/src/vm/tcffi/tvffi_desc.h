#ifndef TVFFI_DESC_H
#define TVFFI_DESC_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef enum tvffi_status {
    TVFFI_STATUS_OK = 0,
    TVFFI_STATUS_INVALID_ARGUMENT = 1,
    TVFFI_STATUS_UNSUPPORTED = 6,
    TVFFI_STATUS_INVALID_DESCRIPTOR = 7
} tvffi_status;

const char* tvffi_status_string(tvffi_status status);

typedef struct tvffi_signature_desc {
    const char* name;
    uint8_t flags;
    uint8_t num_args;
    uint8_t num_rets;
} tvffi_signature_desc;

#define TVFFI_SIG_FLAG_BLOCKING    0x04u

tvffi_status tvffi_signature_desc_validate(const tvffi_signature_desc* sig, char* errbuf, size_t errcap);

#ifdef __cplusplus
}
#endif

#endif
