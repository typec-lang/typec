
#ifndef TVFFI_HOST_H
#define TVFFI_HOST_H

/* The host vtable: the VM internals a plugin is allowed to reach.
 *
 * On POSIX a plugin leaves these symbols unresolved and dlopen binds them
 * against the host executable. Windows has no equivalent — every symbol in a
 * DLL resolves at link time — and the obvious fix, linking the executable's
 * import library, is poisoned here because this tree has two plugin hosts: a
 * plugin linked against typev.lib but loaded by typec.exe would map a second
 * copy of the VM into the process, with two collectors and two schedulers,
 * failing as corruption rather than as a link error.
 *
 * So the host hands its internals over at open time instead. Each plugin DLL
 * then links standalone with no host imports at all, which is also an honest
 * statement of what a plugin may touch: this struct is the whole surface.
 *
 * Most plugins never name these functions. They reach them through the inline
 * constructors in tvapi.h (tv_make_string, tv_make_array, tv_make_uobj), which
 * is why eleven of fifteen plugins fail to link on Windows rather than the four
 * that mention a symbol by name. */

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

struct tv_gc;
struct tv_worker;
struct tv_array;
struct tv_core;
struct tv_struct;

/* Bumped whenever this struct changes shape. A plugin built against an older
 * host refuses to load rather than calling through a moved slot. */
#define TVFFI_HOST_ABI_VERSION 6u

/* One per field of a struct a binding builds. */
enum { TVFFI_FIELD_VALUE, TVFFI_FIELD_STRING, TVFFI_FIELD_REF };

typedef struct tvffi_host_api {
    uint32_t abi_version;
    uint32_t reserved;

    /* The VM internals a plugin may reach, and the only ones. */
    void* (*gc_alloc_nogc)(struct tv_gc* gc, size_t size, int type);
    void* (*gc_calloc_nogc)(struct tv_gc* gc, size_t size, int type);
    int   (*gc_register_finalizer)(struct tv_gc* gc, void* obj);
    void  (*io_release_bufring_array)(struct tv_worker* worker,
                                      struct tv_array* arr);
    int   (*io_attach)(intptr_t fd);
    void  (*fail)(struct tv_core* core, uint8_t code, const char* msg);
    struct tv_struct* (*struct_new)(struct tv_core* core, uint32_t nfields, const uint8_t* kinds);
    void  (*gc_write_barrier)(struct tv_gc* gc, void* container, void* target);

    /* env_get returns NULL on a miss. Release each value or whole snapshot
     * with env_free, including when the plugin uses a different allocator. */
    char* (*env_get)(const char* name);
    int   (*env_has)(const char* name);
    int   (*env_set)(const char* name, const char* value);
    int   (*env_unset)(const char* name);
    char** (*env_snapshot)(size_t* count);
    void  (*env_free)(void* copy);
} tvffi_host_api;

/* Each plugin DLL holds one of these, set by its typev_ffi_open before any
 * method can run. tvapi.h's inline constructors read it, which is why it has to
 * exist even in plugins that never name a host symbol themselves.
 *
 * TVFFI_PLUGIN_HOST_STORAGE goes once in the plugin's own translation unit,
 * beside typev_ffi_open. */
extern const tvffi_host_api* tvffi_host;

#define TVFFI_PLUGIN_HOST_STORAGE const tvffi_host_api* tvffi_host = NULL;

/* Every plugin's typev_ffi_open starts with this: refuse a host that is absent
 * or of another vintage, rather than calling through a slot that has moved. */
#define TVFFI_PLUGIN_BIND_HOST(host)                                          \
    do {                                                                      \
        if (!(host) || (host)->abi_version != TVFFI_HOST_ABI_VERSION)         \
            return NULL;                                                      \
        tvffi_host = (host);                                                  \
    } while (0)

#ifdef __cplusplus
}
#endif

#endif /* TVFFI_HOST_H */
