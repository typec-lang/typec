
#ifndef TV_RUNTIME_H
#define TV_RUNTIME_H

#include "tvloader.h"
#include "tv_process.h"
#include "tv_scheduler.h"
#include "tv_io_pool.h"
#include <stdatomic.h>

struct tv_ffi_state;

typedef struct tv_drop_hook { void* obj; struct tv_channel* ch; } tv_drop_hook;

typedef struct tv_runtime {
    tv_loaded_program* program;
    tv_pid_table       pid_table;
    tv_scheduler       scheduler;

    tv_io_pool*        io_pool;

    _Atomic uint8_t    shutdown;
    _Atomic uint32_t   live_count;       /* live processes plus at most one reserved count per running worker */
    _Atomic uint8_t    root_done;      /* the root process completed: the program ends, whatever is still live */

    /* CLOSE_ON_DROP: channels that close when an object is collected, kept by the runtime and
     * found by the object's address, so the hook follows the object into whichever heap
     * adopts it (vm_asm.c, tv_op_close_on_drop / tv_drop_hooks_fire) */
    tv_mutex_t           drop_mutex;
    struct tv_drop_hook* drop_hooks;
    uint32_t             ndrop, capdrop;
    _Atomic uint32_t     drop_count;   /* ndrop, readable without the mutex */


    uint64_t*          shared_G;
    uint16_t           shared_n_ptr_globals;

    struct tv_process* root_process;

    tv_reg             root_result;
    uint8_t            root_exit_status;
    uint8_t            root_error_code;
    uint8_t            root_result_is_ptr;

    int                user_argc;
    char**             user_argv;

    _Atomic(struct tv_pending_adopt_data*) orphan_parked;

#ifdef TV_DEBUG_STATS
    struct {
        _Atomic uint64_t processes_spawned;
        _Atomic uint64_t processes_destroyed;
        _Atomic uint64_t channels_created;
        _Atomic uint64_t channels_destroyed;
        _Atomic uint64_t force_wakes;
        _Atomic uint64_t destroy_claimed_contested;
        _Atomic uint64_t wrappers_allocated;
        _Atomic uint64_t wrappers_finalized;
        _Atomic uint64_t error_msgs_transferred;
        _Atomic uint64_t error_msgs_freed;
        _Atomic uint64_t pg_finalizer_transfers;
        _Atomic uint64_t mb_overflow_queued;   /* `when` bodies queued on a full mailbox (tv_mb_post_overflow) */
        const char*      stats_path;
    } stats;
#endif
} tv_runtime;


tv_runtime* tv_runtime_create(tv_loaded_program* prog,
                               uint32_t num_workers,
                               uint32_t max_io_threads,
                               uint32_t pid_capacity);

void tv_runtime_set_args(tv_runtime* rt, int argc, char** argv);

void tv_runtime_wait(tv_runtime* rt);

void tv_runtime_destroy(tv_runtime* rt, int quick_shutdown);

#ifdef TV_DEBUG_STATS
#define TV_STAT_INC(rt, field) \
    atomic_fetch_add_explicit(&(rt)->stats.field, 1, memory_order_relaxed)
void tv_runtime_set_stats_path(tv_runtime* rt, const char* tvbc_path);
void tv_runtime_dump_stats(tv_runtime* rt);
#else
#define TV_STAT_INC(rt, field) ((void)0)
#endif

#ifdef TV_PROC_STATS
void tv_proc_cache_stats(tv_runtime* rt, uint32_t *hit, uint32_t *miss);
void tv_spin_stats(tv_runtime* rt, uint64_t *entered, uint64_t *found,
                   uint64_t *exhausted, uint64_t *epoch_hits);
#endif

void tv_runtime_init(tv_runtime* rt, tv_loaded_program* prog,
                     uint32_t pid_capacity);
void tv_runtime_shutdown(tv_runtime* rt);

static inline tv_guard_reader tv_guard_identity(const tv_process* proc) {
    return (tv_guard_reader){ proc->public_pid, &((tv_runtime*)proc->core.runtime)->pid_table.guard_ended[proc->pid], proc->guard_generation };
}
static inline void tv_guard_trim_kids(tv_process* parent) {
    while (parent->guard_nkids) {
        tv_guard_reader r = parent->guard_kids[parent->guard_nkids - 1].reader;
        if (!tv_guard_ended_get(r.generation, r.slot)) break;
        parent->guard_nkids--;
    }
}

/* A child started without marks is listed on its parent (see tv_share_san.c, tv_san_end). */
static inline void tv_guard_bare_add(tv_process* parent, tv_process* child) {
    if (!parent || child->guard_bare) return;
    child->guard_bare = 1;
    tv_guard_trim_kids(parent);
    if (TV_UNLIKELY(parent->guard_nkids == parent->guard_kids_cap)) tv_guard_kids_grow(parent);
    parent->guard_kids[parent->guard_nkids].reader = tv_guard_identity(child);
    parent->guard_kids[parent->guard_nkids].proc = child;
    parent->guard_nkids++;
}
/* Its end, when that is all the guard has to do for it. */
static inline void tv_guard_bare_end(tv_process* child) {
    child->guard_bare = 0;
    tv_guard_ended_set(child->guard_generation, tv_guard_identity(child).slot);
    if (child->parent && TV_UNLIKELY(atomic_load(&child->parent->guard_dying))) tv_guard_bare_wait();
}

#endif
