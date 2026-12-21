#ifndef TV_EXPORT_H
#define TV_EXPORT_H

#include "tv_compat.h"
#include "tv_thread.h"
#include "tv_malloc.h"
#include <stdint.h>
#include <stdatomic.h>

#define TV_EXPORT_PAGE_SIZE 4096u
#define TV_EXPORT_GROUP_SIZE 32u
#define TV_EXPORT_GROUPS (TV_EXPORT_PAGE_SIZE / TV_EXPORT_GROUP_SIZE)
#define TV_EXPORT_HANDLE_NONE 0u

static inline uint32_t tv_export_handle_make(uint16_t col, uint16_t slot) {
    return ((uint32_t)col << 16) | slot;
}
static inline uint16_t tv_export_handle_col(uint32_t handle) { return handle >> 16; }
static inline uint16_t tv_export_handle_slot(uint32_t handle) { return handle & 0xffffu; }

typedef struct tv_export_collection {
    _Atomic uint64_t available[TV_EXPORT_GROUPS / 64];
    _Atomic uint64_t states[TV_EXPORT_GROUPS];
    _Atomic uint8_t published[TV_EXPORT_GROUPS];
    void* ptrs[TV_EXPORT_PAGE_SIZE];
} tv_export_collection;

typedef struct tv_export_release_item {
    uint32_t handle;
    uint32_t generation;
} tv_export_release_item;

typedef struct tv_export_dir {
    struct tv_export_dir* next_stale;
    uint32_t cap;
    _Atomic uint32_t n;
    _Atomic(tv_export_collection*) c[];
} tv_export_dir;

struct tv_export_table;
typedef struct tv_export_control {
    tv_fastlock_t lock;
    _Atomic uint32_t refcount;
    _Atomic(struct tv_export_table*) current_table;
    _Atomic(tv_export_dir*) dir;
    tv_export_dir* stale_dirs;
} tv_export_control;

typedef struct tv_export_table {
    tv_export_control* control;
    uint32_t active_col;
    uint16_t active_group;
    uint16_t next_slot;
    uint32_t lease_credits;
} tv_export_table;

static inline tv_export_dir* tv_export_dir_get(tv_export_table* t) {
    return t->control ? atomic_load_explicit(&t->control->dir, memory_order_acquire) : NULL;
}
static inline uint32_t tv_export_dir_count(tv_export_dir* d) {
    return d ? atomic_load_explicit(&d->n, memory_order_acquire) : 0;
}
static inline tv_export_collection* tv_export_dir_col(tv_export_dir* d, uint32_t i) {
    return atomic_load_explicit(&d->c[i], memory_order_acquire);
}
static inline uint32_t tv_export_published_mask(uint32_t n) {
    return n == TV_EXPORT_GROUP_SIZE ? UINT32_MAX : ((UINT32_C(1) << n) - 1);
}

tv_export_control* tv_export_control_create(tv_export_table* table);
/* Only the owning process allocates slots. Until its first export there
 * is no handle or lease to publish, and no lock or directory is needed. */
static inline void tv_export_table_init_lazy(tv_export_table* t) {
    t->control = NULL;
    t->active_col = 0;
    t->active_group = UINT16_MAX;
    t->next_slot = TV_EXPORT_GROUP_SIZE;
    t->lease_credits = 0;
}

static inline void tv_export_table_init(tv_export_table* t) {
    tv_export_table_init_lazy(t);
    t->control = tv_export_control_create(t);
}

void tv_export_table_destroy(tv_export_table* t);
void tv_export_table_move_from(tv_export_table* dst, tv_export_table* src);
uint32_t tv_export_alloc(tv_export_table* t, void* ptr);
void tv_export_clear(tv_export_table* t, uint32_t handle);
void tv_export_release(tv_export_table* t, uint32_t handle, uint32_t generation);
void tv_export_release_control(tv_export_control* control, uint32_t handle, uint32_t generation);
void tv_export_release_batch_control(tv_export_control* control,
                                     const tv_export_release_item* items, uint32_t count);
uint32_t tv_export_handle_generation(tv_export_table* t, uint32_t handle);
tv_export_control* tv_export_capture_lease(tv_export_table* t, uint32_t handle, uint32_t* generation);
tv_export_control* tv_export_capture_owner_lease(tv_export_table* t, uint32_t handle, uint32_t* generation);
tv_export_control* tv_export_control_acquire(tv_export_table* t);
void tv_export_control_release(tv_export_control* control);
void tv_export_control_release_many(tv_export_control* control, uint32_t count);
void tv_export_mark_roots(tv_export_table* t, void (*mark_fn)(void*, void*), void* gc);
uint32_t tv_export_live_count(tv_export_table* t);
int tv_export_table_is_empty(tv_export_table* t);

#endif
