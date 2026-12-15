
#ifndef TVAPI_H
#define TVAPI_H

#include "typev.h"
#include "tcffi/tvffi.h"
#include "tcffi/tvffi_plugin.h"
#include "tcffi/tvffi_host.h"
#include "tvobj.h"
#include "tv_process.h"
#include "tv_utf8.h"
#include "dynlib/dynlib.h"
#include "tv_io_platform.h"

#include <string.h>
#include <stdint.h>
#include <stddef.h>

#ifndef TVFFI_API
#define TVFFI_API
#endif

#ifdef __cplusplus
extern "C" {
#endif


TVFFI_API static inline tv_string* tvffi_string_new(tv_core* core, const void* bytes, size_t len) {
    size_t total = sizeof(tv_string) + len + 1;
    tv_string* str = (tv_string*)tvffi_host->gc_alloc_nogc(core->gc, total, TV_OBJ_STRING);
    if (!str) return NULL;
    str->len = (uint64_t)len;
    str->char_count = (len && bytes)
        ? tv_utf8_codepoint_count((const uint8_t*)bytes, len) : 0;
    str->data = (uint8_t*)(str + 1);
    if (len && bytes) memcpy(str->data, bytes, len);
    str->data[len] = '\0';
    return str;
}

/* Text from an outside source: ill-formed UTF-8 is repaired, one U+FFFD per maximal subpart. */
TVFFI_API static inline tv_string* tvffi_string_new_lossy(tv_core* core, const void* bytes, size_t len) {
    if (!len || !bytes || tv_utf8_is_valid((const uint8_t*)bytes, len)) return tvffi_string_new(core, bytes, len);
    uint64_t out_len = tv_utf8_repair_len((const uint8_t*)bytes, len);
    size_t total = sizeof(tv_string) + (size_t)out_len + 1;
    tv_string* str = (tv_string*)tvffi_host->gc_alloc_nogc(core->gc, total, TV_OBJ_STRING);
    if (!str) return NULL;
    str->data = (uint8_t*)(str + 1);
    str->len = tv_utf8_repair_into(str->data, (const uint8_t*)bytes, len);
    str->char_count = tv_utf8_codepoint_count(str->data, str->len);
    str->data[str->len] = '\0';
    return str;
}

TVFFI_API static inline tv_array* tvffi_bytes_new(tv_core* core, const void* bytes, size_t len) {
    size_t total = sizeof(tv_array) + len;
    tv_array* arr = (tv_array*)tvffi_host->gc_alloc_nogc(core->gc, total, TV_OBJ_ARRAY);
    if (!arr) return NULL;
    arr->len = (uint64_t)len;
    arr->cap = (uint64_t)len;
    arr->isptr = 0;
    arr->esize = 1;
    arr->ext_flags = 0;
    arr->nullbm = NULL;
    arr->data = (uint8_t*)(arr + 1);
    if (len && bytes) memcpy(arr->data, bytes, len);
    return arr;
}

TVFFI_API static inline tv_uobj* tvffi_uobj_new(tv_core* core, uintptr_t ptr, void (*dealloc)(void*)) {
    tv_uobj* u = (tv_uobj*)tvffi_host->gc_alloc_nogc(core->gc, sizeof(tv_uobj), TV_OBJ_UOBJ);
    if (!u) return NULL;
    u->ptr = ptr;
    u->dealloc = dealloc;
    if (TV_UNLIKELY(!tvffi_host->gc_register_finalizer(core->gc, u)))
        return NULL;
    return u;
}

TVFFI_API static inline uint64_t tvffi_struct_field(const tv_struct* obj, uint32_t index, int* ok) {
    if (TV_UNLIKELY(index >= obj->nfields)) {
        *ok = 0;
        return 0;
    }
    *ok = 1;
    return obj->data[index];
}

TVFFI_API static inline int tvffi_struct_set_field(tv_core* core, tv_struct* obj, uint32_t index, uint64_t bits) {
    if (TV_UNLIKELY(index >= obj->nfields)) return 0;
    if ((obj->ptrbm[index >> 3] >> (index & 7)) & 1)
        tvffi_host->gc_write_barrier(core->gc, obj, (void*)(uintptr_t)bits);
    obj->data[index] = bits;
    return 1;
}

TVFFI_API static inline tv_struct* tvffi_struct_new(tv_core* core, uint32_t nfields, const uint8_t* kinds) {
    return tvffi_host->struct_new(core, nfields, kinds);
}

TVFFI_API static inline const char* tvffi_cstr(tv_core* core, const tv_string* s) {
    if (!s || !s->data) return NULL;
    if (TV_UNLIKELY(s->len && memchr(s->data, 0, s->len))) {
        tvffi_host->fail(core, TV_ERR_FFI_ERROR,
                         "string with an embedded NUL passed to a NUL-terminated API");
        return NULL;
    }
    return (const char*)s->data;
}

/* Every socket a plugin creates goes through this before its first IO request. */
TVFFI_API static inline int tvffi_io_attach(intptr_t fd) {
    return tvffi_host->io_attach(fd);
}

TVFFI_API static inline void tvffi_io_submit_request(
    tv_core*  core,
    uint8_t   op,
    int       fd,
    void*     buf,
    uint32_t  len,
    uint64_t  offset,
    uint8_t   result_type,
    uint8_t   fd_kind
) {
    core->io_req.op          = op;
    core->io_req.fd          = fd;
    core->io_req.buf         = buf;
    core->io_req.len         = len;
    core->io_req.buf2        = NULL;
    core->io_req.len2        = 0;
    core->io_req.offset      = offset;
    core->io_req.result_type = result_type;
    core->io_req.status_type = 0xFF;
    core->io_req.fd_kind     = fd_kind;
    core->io_request_pending = 1;
}

TVFFI_API static inline void tvffi_io_submit_requestv(
    tv_core*  core,
    uint8_t   op,
    int       fd,
    void*     buf1,
    uint32_t  len1,
    void*     buf2,
    uint32_t  len2,
    uint64_t  offset,
    uint8_t   result_type,
    uint8_t   fd_kind
) {
    core->io_req.op          = op;
    core->io_req.fd          = fd;
    core->io_req.buf         = buf1;
    core->io_req.len         = len1;
    core->io_req.buf2        = buf2;
    core->io_req.len2        = len2;
    core->io_req.offset      = offset;
    core->io_req.result_type = result_type;
    core->io_req.status_type = 0xFF;
    core->io_req.fd_kind     = fd_kind;
    core->io_request_pending = 1;
}


TVFFI_API static inline void tvffi_io_submit_connect(
    tv_core*  core,
    int       fd,
    uint32_t  ip,
    uint16_t  port,
    uint8_t   fd_kind
) {
    struct sockaddr_in* addr = (struct sockaddr_in*)&core->io_req.addr;
    memset(addr, 0, sizeof(*addr));
    addr->sin_family      = AF_INET;
    addr->sin_addr.s_addr = htonl(ip);
    addr->sin_port        = htons(port);
    core->io_req.op          = TV_IO_OP_CONNECT;
    core->io_req.fd          = fd;
    core->io_req.buf         = NULL;
    core->io_req.len         = 0;
    core->io_req.offset      = 0;
    core->io_req.result_type = TV_IO_RES_I32;
    core->io_req.status_type = 0xFF;
    core->io_req.fd_kind     = fd_kind;
    core->io_request_pending = 1;
}

#ifdef __cplusplus
}
#endif

#endif
