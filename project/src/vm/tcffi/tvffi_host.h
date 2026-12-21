
#ifndef TVFFI_HOST_H
#define TVFFI_HOST_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

struct tv_array;
struct tv_core;
struct tv_struct;

#define TVFFI_HOST_ABI_VERSION 8u

/* One per field of a struct a binding builds. */
enum { TVFFI_FIELD_VALUE, TVFFI_FIELD_STRING, TVFFI_FIELD_REF };

typedef struct tvffi_host_api {
    uint32_t abi_version;
    uint32_t reserved;

    void* (*gc_alloc)(struct tv_core* core, size_t size, int type);
    void* (*gc_calloc)(struct tv_core* core, size_t size, int type);
    int   (*gc_register_finalizer)(struct tv_core* core, void* obj);
    void  (*gc_write_barrier)(struct tv_core* core, void* container, void* target);
    struct tv_struct* (*struct_new)(struct tv_core* core, uint32_t nfields, const uint8_t* kinds);
    void  (*fail)(struct tv_core* core, uint8_t code, const char* msg);

    int   (*io_attach)(intptr_t fd);
    void  (*io_fd_stream)(int fd);
    int   (*io_fd_is_stream)(int fd);
    void  (*io_fd_closed)(struct tv_core* core, int fd);
    int   (*io_has_bufring)(struct tv_core* core);
    void  (*io_release_bufring_array)(struct tv_core* core, struct tv_array* arr);

    /* env_get returns NULL on a miss. Release each value or whole snapshot
     * with env_free, including when the plugin uses a different allocator. */
    char* (*env_get)(const char* name);
    int   (*env_has)(const char* name);
    int   (*env_set)(const char* name, const char* value);
    int   (*env_unset)(const char* name);
    char** (*env_snapshot)(size_t* count);
    void  (*env_free)(void* copy);

    int   (*object_has_type)(const void* obj, int type);
} tvffi_host_api;

extern const tvffi_host_api* tvffi_host;

#define TVFFI_PLUGIN_HOST_STORAGE const tvffi_host_api* tvffi_host = NULL;

#define TVFFI_PLUGIN_BIND_HOST_IF(host, ready)                                \
    do {                                                                      \
        if (!(host) || (host)->abi_version != TVFFI_HOST_ABI_VERSION ||       \
            !(ready))                                                         \
            return NULL;                                                      \
        tvffi_host = (host);                                                  \
    } while (0)

#define TVFFI_PLUGIN_BIND_HOST(host) TVFFI_PLUGIN_BIND_HOST_IF(host, 1)

#ifdef __cplusplus
}
#endif

#endif /* TVFFI_HOST_H */
