
#ifndef TV_PROCESS_H
#define TV_PROCESS_H

#include "tv_compat.h"
#include "tv_channel.h"
#include "tv_malloc.h"
#include "tv_scheduler.h"
#include "tv_export.h"
#include <stdint.h>
#include <stdatomic.h>
#include <stdlib.h>
#include <string.h>
#include "tv_thread.h"
#include "tv_packed_state.h"

struct tv_runtime;


/* The MSVC arm comes first because _M_X64 selected the GNU-asm branch below,
 * which cl.exe cannot parse — the old spelling was a hard break, not a
 * missing optimisation. */
static inline void tv_cpu_pause(void) {
#if defined(_MSC_VER) && !defined(__clang__)
#  if defined(_M_X64) || defined(_M_IX86)
    _mm_pause();
#  elif defined(_M_ARM64)
    __yield();
#  else
    atomic_signal_fence(memory_order_seq_cst);
#  endif
#elif defined(__x86_64__) || defined(_M_X64)
    __asm__ __volatile__("pause");
#elif defined(__aarch64__)
    __asm__ __volatile__("yield");
#else
    atomic_signal_fence(memory_order_seq_cst);
#endif
}


#define TV_ERR_NONE             0
#define TV_ERR_GENERIC          1
#define TV_ERR_DIV_BY_ZERO      2
#define TV_ERR_NULL_DEREF       3
#define TV_ERR_INDEX_OOB        4
#define TV_ERR_STACK_OVERFLOW   5
#define TV_ERR_FFI_ERROR        6
#define TV_ERR_LINK_CASCADE     7   /* internal: the code is in exit_status (a kill, or a worker's exit) */
#define TV_ERR_GLOBAL_FOREIGN   9
#define TV_ERR_OWNER_GONE      10   /* a `when` expression whose owner closed or ended before answering */
#define TV_ERR_WHEN_WAIT       11   /* a `when` body tried to wait, which an owner never does */
#define TV_ERR_NOT_OWNER       12   /* a receive or select on a mailbox by a process that does not own it */
#define TV_ERR_UNREACHABLE     13
#define TV_ERR_INVALID_CAST    14
#define TV_ERR_ARRAY_INSERT    15
#define TV_ERR_ARRAY_POP       16
#define TV_ERR_ZERO_STEP       17
#define TV_ERR_SYSTEM_LIMIT    18
#define TV_ERR_THROW          255

/* tv_process.ask_slot's null state when the answer will never come: the owner ended with the
 * body unanswered. No pid and no null state has this value. */
#define TV_ASK_FAILED 0xFFFFFFFFu


#define TV_FR_INTERIOR_MAX 8

struct tv_foreign_ref {
    void*       ptr;
    uint32_t    owner_pid;
    uint32_t    export_handle;
    uint32_t    owner_gen;
    uint32_t    export_gen;
    tv_export_control* export_control;
    uint8_t     seen;
};
_Static_assert(sizeof(struct tv_foreign_ref) == 40, "tv_foreign_ref grew");


#define TV_KILL_FATAL    0x01


#define TV_INLINE_CHAN_REFS 4

typedef struct tv_proc_chan_ref {
    struct tv_channel*        channel;
    struct tv_proc_chan_ref*   next;
} tv_proc_chan_ref;


#define TV_PROC_WRAPPER_RUNNING   0
#define TV_PROC_WRAPPER_COMPLETED 1

#define TV_PROC_STATUS_RUNNING    2

struct tv_process;
typedef struct { uint64_t pid; _Atomic uint64_t* slot; uint64_t generation; } tv_guard_reader;
typedef struct tv_guard_kid { tv_guard_reader reader; struct tv_process* proc; } tv_guard_kid;

typedef struct tv_proc_wrapper {
    tv_obj_header       header;

    tv_reg              result;
    uint8_t             result_is_ptr;
    uint8_t             result_is_null;
    uint8_t             exit_status;
    uint8_t             error_code;
    void*               error_msg;
    uint32_t            error_msg_len;

    _Atomic uint8_t     state;
    _Atomic uint8_t     await_lock;
    struct tv_process*  awaiters;

    uint32_t            pid;
    uint32_t            pid_gen;
    uint64_t            public_pid;
    uint64_t            guard_generation;
    _Atomic uint8_t     pid_ref_held;

    /* the unclamped death record for Exit: written at completion before the
       notify-delivered flag, so a post-death registration reads final data */
    uint8_t             exit_code_raw;
    uint8_t             exit_crashed;
    uint8_t             guard_pure;       /* the result holds only objects its maker made (guard) */
    uint16_t            guard_gift_gen;
    uint32_t            guard_gift;       /* the record of the result's freeze at its maker's end (guard) */
} tv_proc_wrapper;


typedef enum tv_process_state {
    TV_PROC_READY       = 0,
    TV_PROC_RUNNING     = 1,
    TV_PROC_WAITING_CHAN = 2,
    TV_PROC_WAITING_IO  = 3,
    TV_PROC_WAITING_JOIN = 4,
    TV_PROC_WAITING_FD  = 5,
    TV_PROC_DEAD        = 6,
} tv_process_state;

#include "tv_ps_transitions.h"

#define TV_PROCESS_CACHE_MAX 32

#define TV_RECYCLE_BATCH_SIZE 16

#define TV_FEAT_PUBLISHED_GLOBAL (1u << 0)
#define TV_FEAT_HAS_ADOPTED_ETS  (1u << 2)
#define TV_FEAT_HAS_FOREIGN_REFS (1u << 3)
#define TV_FEAT_RESULT_IS_PTR    (1u << 4)
#define TV_FEAT_HAS_CHAN_REFS    (1u << 6)
#define TV_FEAT_HAS_ERROR_MSG    (1u << 7)

#define TV_FEAT_PG_FP1  (TV_FEAT_RESULT_IS_PTR | TV_FEAT_HAS_ADOPTED_ETS)


#define TV_CORE_RESIDUE      1536u
#define TV_REGFILE_RESIDUE   2048u
#define TV_PROC_SLAB_BYTES   4096u
/* register slots inside the slab; a process whose frames need more grows its file (tv_regfile_grow) */
#define TV_PROC_REGFILE_SLOTS 64u
#define TV_PROC_SLAB_OFF     (TV_CORE_RESIDUE - offsetof(tv_process, core))
/* Cache-set colouring. Slabs are 4 KB-aligned, so without an offset every
 * process's hot line sits at the same address bits 6..11 and thousands of
 * them fold into the same L2/L3 sets. Each slab shifts its process and its
 * register window by a colour of 0..21 lines, taken from the slab's address;
 * the struct then still sits inside the slab's first page, which is how the
 * base is recovered from the process pointer. */
#ifndef TV_PROC_SLAB_COLOURS
#define TV_PROC_SLAB_COLOURS 22u
#endif
#define TV_PROC_SLAB_COLOUR(slab) ((size_t)(((uintptr_t)(slab) >> 12) % TV_PROC_SLAB_COLOURS) * 64u)
#define TV_PROC_SLAB_BASE(p) ((void*)((uintptr_t)(p) & ~(uintptr_t)4095u))

typedef struct tv_process {
    /* Line 0 — the scheduler's: the state word every wake and run CASes,
     * the identity the drain looks up, and the placement fields the loop
     * reads. The rest of the struct is touched by spawning, exiting,
     * channels, selects, exports and errors — not by an ordinary run.
     * core and the register file stay at the end so
     * core keeps its fixed place in the slab. */
    _Alignas(64) atomic_packed_state_t packed_state;
    uint32_t           pid;
    uint32_t           pid_gen;
    uint64_t           public_pid;
    _Atomic uint16_t   features;
    uint16_t           current_worker_id;
    uint16_t           spawn_func_idx;
    uint32_t           inline_seq;
    uint8_t            has_chan_arg;
    uint8_t            from_main_steal;
    uint8_t            main_thread_affinity;
    uint8_t  placed_by_load;      /* counted in placed_pending of placed_worker_id until its next dispatch */
    uint16_t placed_worker_id;
    uint8_t            accepting; /* most recent socket submission was an accept */
    struct tv_process* sched_next;
    _Atomic uint32_t   io_queued;
    struct tv_process* io_defer_next;
    struct tv_worker*  io_queue_worker;
    _Atomic(struct tv_channel*) blocked_channel;
    _Atomic(tv_wait_queue*)     blocked_queue;

    struct tv_process* parent;
    tv_reg             result;
    uint8_t            result_is_ptr;
    uint8_t            result_is_null;
    _Atomic uint8_t    exit_status;
    struct tv_proc_wrapper* wrapper;
    struct tv_process* await_next;
    _Atomic(struct tv_proc_wrapper*) await_on;
    uint8_t            await_reg;
    tv_export_table    export_table;
    tv_export_table**  adopted_exports;
    uint32_t           num_adopted_exports;
    uint32_t           cap_adopted_exports;
    tv_foreign_ref*    foreign_refs;
    uint32_t           num_foreign_refs;
    uint32_t           cap_foreign_refs;
    void*              foreign_ref_index;
#ifdef TV_FOREIGN_REF_LAZY_INDEX
    uint64_t           foreign_ref_scan_work;
#endif
    void*              fr_interior[TV_FR_INTERIOR_MAX];
    uint8_t            fr_interior_n;
    uint8_t            fr_retain_all;
    tv_wait_node            inline_wait_node;
    tv_select_case          inline_select_cases[4];
    tv_select_ctx           inline_select_ctx;
    tv_proc_chan_ref        inline_chan_refs[TV_INLINE_CHAN_REFS];
    uint8_t                inline_chan_ref_count;
    tv_proc_chan_ref*       chan_refs;
    struct tv_notify_node*  notify_head;
    uint8_t                 notify_delivered;
    tv_mutex_t         notify_mutex;
    uint8_t                 error_code;
    void*                   error_msg;
    uint32_t                error_msg_len;
    size_t                  cached_globals_size;
#ifdef TV_SCHED_INSTRUMENT
    uint64_t    si_enqueue_ts;
    uint64_t    si_dispatch_ts;
    uint64_t    si_total_run_ns;
    uint32_t    si_channel_ops;
    uint32_t    si_schedule_count;
    uint16_t    si_last_worker_id;
    uint8_t     si_was_stolen;
    uint32_t    si_stolen_from_worker;
    uint8_t     si_steal_outcome_logged;
#endif

    _Alignas(64) _Atomic uint32_t   child_refcount;
#define TV_CHILD_DEAD 0x80000000u
#ifdef TV_TEST_SMALL_PID_TABLE
#define TV_PID_CAPACITY 3u
#else
#define TV_PID_CAPACITY (1u << 21)
#endif
#define TV_PID_NONE UINT32_MAX  /* no internal slot, including a failed spawn */

    uint64_t           guard_generation;
    _Alignas(64) tv_core core;
    tv_regfile         regfile;
    /* The reply of a `when` expression (ASK_WAIT): one ask is outstanding at a time. `ask_dst`
     * is the register the answer goes to. The answer waits in `ask_slot` when it arrives before
     * the park (vm_asm.c, tv_op_ask_reply), as a channel slot carries a message: a scalar and its
     * null state, an object the owner exported, or a channel; or TV_ASK_FAILED in place of the
     * null state when the owner ended first. `ask_held` is 1 while the slot holds an export or a
     * channel reference not yet taken, and 2 once this process has ended: its end drops what the
     * slot holds, and an answer arriving after it drops itself. `ask_done` is the generation of
     * an answer that arrived while the asker was neither running nor parked on it: ready to
     * run, or still parked as a sender, after its send waited for room. */
    tv_channel_slot    ask_slot;
    _Atomic uint32_t   ask_done;
    _Atomic uint8_t    ask_held;
    uint8_t            ask_dst;
    /* the owner of a shared structure (SHARED_SPAWN): a body taken from its mailbox refills one resident closure
     * (vm_asm.c, tv_closure_for_image) instead of allocating one per message */
    uint8_t            serve;
    /* 1 from a take of a body from the owned mailbox until the owner comes back for the next:
     * the owner is running a body, and a body never waits. An operation that would park it
     * fails instead (TV_ERR_WHEN_WAIT), and its sends into a full mailbox do not wait for room
     * (tv_mailbox.c, tv_mb_post_overflow). */
    uint8_t            in_body;
    /* 1 while the owner sleeps in SERVE: when it runs again, SERVE reads the status register to
     * learn whether the waker handed it a body (vm_asm.c, tv_op_serve) */
    uint8_t            serve_parked;
    uint8_t            resident_cap;
    /* The mailbox this process owns, set by SHARED_SPAWN before the process starts: an owner
     * killed before its first instruction is still known. However the process ends, the mailbox is closed then, and the
     * askers it can no longer answer fail (tv_mailbox.c, tv_mb_owner_end): the one whose body was
     * running, its token in `serve_tok` from the take until the reply, and those whose bodies are
     * still in the ring. The reply of a `when` expression asks it whether more messages wait
     * (vm_asm.c, tv_op_ask_reply). Its receiver is this process's argument, so the channel
     * lives as long as this process. */
    _Atomic(struct tv_channel*) owned_mb;
    uint64_t           serve_tok;
    struct tv_closure* resident_cl;
    void*              img_scratch;   /* the image a `when` body is built in (vm_asm.c, tv_op_image_alloc) */
    void**             guard_roots;      /* what a spawn gave this process, until it is started (guard) */
    uint32_t           guard_nroots, guard_roots_cap;
    uint8_t            guard_reader;     /* it has marks to give up when it ends */
    uint8_t            guard_bare;       /* it was started without marks (guard) */
    uint8_t            guard_plain;      /* the compiler proved its result needs no walk: only its starter sees it (guard) */
    struct tv_process* guard_inplace_of; /* the parent that runs it in place and is blocked meanwhile (guard) */
    /* the children it started without marks: only this process touches the list (guard) */
    struct tv_guard_kid* guard_kids;
    uint32_t           guard_nkids, guard_kids_cap;
    _Atomic uint8_t    guard_dying;      /* it is ending and may be reading its children's records (guard) */
    /* the last gifts it made for data never given before: it gives their records back itself when
     * their reader has ended (guard, tv_share_san.c:g_recent) */
    uint8_t            guard_nrecent;
    uint64_t           guard_recent[4];
    /* the stamps (generation << 32 | slot) of the last two frozen arrays of numbers whose gifts it
     * found all open; 0: none. Erased when one of its gifts is closed (tv_share_san.c, g_num_keep) */
    uint64_t           guard_open_key[2];
} tv_process;


typedef struct tv_pid_entry {
    _Atomic uint32_t   redirect_to;
    _Atomic uint32_t   pin_gate;
    _Atomic(tv_process*) proc;
    _Atomic uint32_t   chain_refcount;
    _Atomic uint32_t   refcount;
    _Atomic uint64_t   io_gen;
    _Atomic(tv_process*) pending_destroy_proc;
    _Atomic uint64_t   guard_generation;
    _Atomic uint32_t   alloc_gen;
    _Atomic uint8_t    last_exit_status;
    /* Slot owner only. Little-endian donor index + 1 in the tail padding. */
    uint8_t            donor_hint[3];
} tv_pid_entry;

typedef struct tv_pid_table {
    tv_pid_entry*      entries;
    _Atomic uint64_t*  guard_ended;
    uint32_t           capacity;
    _Atomic uint32_t   next_pid;
    uint32_t*          free_list;
    _Atomic uint32_t   free_count;
    uint32_t           free_capacity;
    tv_mutex_t    free_lock;
    uint64_t           public_base;      /* zero except in boundary tests */
    uint64_t           public_rows;      /* complete generations across all slots */
    uint32_t           public_tail;      /* slots with one extra public number */
    _Atomic uint32_t   free_head;       /* free pids no worker holds: a stack linked through the entries, pid + 1, 0 = none */
} tv_pid_table;


#define TV_RECYCLE_STACK_MAX 1024

static inline tv_process* tv_worker_cache_pop(tv_worker* w) {
    if (!w) return NULL;
    if (w->process_cache) {
        tv_process* proc = w->process_cache;
        w->process_cache = proc->sched_next;
        w->cache_count--;
        proc->sched_next = NULL;
        return proc;
    }
    if (w->cache_spare) {
        tv_process* proc = w->cache_spare;
        w->cache_spare = proc->sched_next;
        proc->sched_next = NULL;
        return proc;
    }
    if (w->scheduler && atomic_load_explicit(&w->scheduler->recycle_head, memory_order_relaxed)) {
        tv_process* chain = atomic_exchange_explicit(
            &w->scheduler->recycle_head, NULL, memory_order_acquire);
        if (!chain) return NULL;
        atomic_store_explicit(&w->scheduler->recycle_count, 0, memory_order_relaxed);
        w->cache_spare = chain->sched_next;
        chain->sched_next = NULL;
        return chain;
    }
    return NULL;
}

static inline int tv_worker_cache_push(tv_worker* w, tv_process* proc) {
    if (!w) return 0;
    if (w->cache_count < TV_PROCESS_CACHE_MAX) {
        proc->sched_next = w->process_cache;
        w->process_cache = proc;
        w->cache_count++;
        return 1;
    }
    if (w->scheduler) {
        uint32_t cnt = atomic_load_explicit(&w->scheduler->recycle_count,
                                             memory_order_relaxed);
        if (cnt < TV_RECYCLE_STACK_MAX) {
            uint32_t to_flush = TV_RECYCLE_BATCH_SIZE;
            if (to_flush > w->cache_count) to_flush = w->cache_count;

            tv_process* flush_head = w->process_cache;
            tv_process* flush_tail = flush_head;
            for (uint32_t i = 1; i < to_flush; i++) {
                flush_tail = flush_tail->sched_next;
            }
            w->process_cache = flush_tail->sched_next;
            w->cache_count -= to_flush;

            tv_process* old_head = atomic_load_explicit(
                &w->scheduler->recycle_head, memory_order_relaxed);
            do {
                flush_tail->sched_next = old_head;
            } while (!atomic_compare_exchange_weak_explicit(
                &w->scheduler->recycle_head, &old_head, flush_head,
                memory_order_release, memory_order_relaxed));
            atomic_fetch_add_explicit(&w->scheduler->recycle_count, to_flush,
                                       memory_order_relaxed);

            proc->sched_next = w->process_cache;
            w->process_cache = proc;
            w->cache_count++;
            return 1;
        }
    }
    return 0;
}


tv_process* tv_process_create(struct tv_runtime* rt, tv_process* parent,
                               uint32_t func_idx);
tv_process* tv_process_create_from_base(struct tv_runtime* rt,
                                         tv_process* parent,
                                         uint16_t func_index);
void        tv_process_finalize_struct(struct tv_runtime* rt,
                                       struct tv_worker* worker,
                                       tv_process* proc,
                                       void* root_frame);

void        tv_process_destroy(struct tv_runtime* rt, struct tv_worker* worker,
                               tv_process* proc);


void tv_proc_chan_add(tv_process* proc, struct tv_channel* ch);
void tv_proc_chan_release_all(tv_process* proc, struct tv_runtime* rt);
void tv_proc_chan_detach(tv_process* proc, tv_proc_chan_ref** into);
void tv_proc_chan_take(tv_process* proc, tv_proc_chan_ref* list);
void tv_chan_refs_release(tv_proc_chan_ref* list, struct tv_runtime* rt);


typedef struct tv_notify_node {
    struct tv_notify_node* next;
    struct tv_channel*     tx;
} tv_notify_node;

/* the 55-bit pid, the code above it, the crashed bit on top */
#define TV_PUBLIC_PID_LIMIT (UINT64_C(1) << 55)
#define TV_EXIT_PACK(pid, code, crashed) \
    (((uint64_t)(pid) & (TV_PUBLIC_PID_LIMIT - 1)) | ((uint64_t)(uint8_t)(code) << 55) | \
     ((uint64_t)((crashed) ? 1 : 0) << 63))

int  tv_proc_notify(tv_process* self, tv_proc_wrapper* w,
                    struct tv_channel* tx, struct tv_runtime* rt);
void tv_notify_deliver_all(tv_process* proc, struct tv_runtime* rt);
void tv_notify_abandon_all(tv_process* proc, struct tv_runtime* rt);


#ifndef TV_PG_SKIP_PRUNE_THRESHOLD
#define TV_PG_SKIP_PRUNE_THRESHOLD 4
#endif

#ifdef TV_PG_TRACE
int tv_pg_trace_enabled(void);
#endif

tv_pending_adopt_data* tv_pg_detach_for_adoption(tv_gc* gc);

void tv_pg_signal_adoption(tv_process* child, tv_process* parent,
                            tv_pending_adopt_data* pdata);

void tv_pg_mark_for_foreign_ref_classification(tv_process* proc);

tv_pending_adopt_data* tv_pg_full(tv_process* proc, tv_process* parent);

void tv_pg_merge_adopt_packages(tv_pending_adopt_data* dest,
                                 tv_pending_adopt_data* src,
                                 struct tv_runtime* rt);

void tv_pg_destroy_adopt_package(tv_pending_adopt_data* pdata,
                                  struct tv_runtime* rt);

typedef struct {
    tv_process* waiter;
    uint8_t     flags;
} tv_deliver_result_info;

tv_deliver_result_info tv_deliver_result(tv_process* proc, tv_process* parent);
void tv_await_leave(tv_process* proc);

void tv_proc_settle_exit(tv_process* proc, int crashed);
void tv_proc_detach_error_message(tv_process* proc);
void handle_completion(tv_process* proc, int run_status);

void tv_process_release_parent(struct tv_runtime* rt, struct tv_worker* worker,
                                tv_process* parent);



void        tv_pid_table_init(tv_pid_table* table, uint32_t capacity);
void        tv_pid_table_destroy(tv_pid_table* table);
void        tv_process_free_owned(tv_process* proc);
tv_proc_wrapper* tv_proc_table_full(tv_core* core);

/* Returns TV_PID_NONE on exhaustion. Process creation then returns NULL. */
uint32_t    tv_pid_table_alloc(tv_pid_table* table, tv_process* proc);
uint32_t    tv_pid_table_alloc_w(tv_pid_table* table, tv_process* proc, struct tv_worker* worker);

tv_process* tv_pid_table_get_ref(tv_pid_table* table, uint32_t pid);

static inline int tv_pid_recycled(tv_pid_table* table, uint32_t pid,
                                  uint32_t gen) {
    return pid < table->capacity &&
           atomic_load_explicit(&table->entries[pid].alloc_gen,
                                memory_order_acquire) != gen;
}
void        tv_pid_table_on_death(tv_pid_table* table, uint32_t dead_pid,
                                  uint32_t parent_pid, uint32_t parent_gen,
                                  uint8_t exit_status);
void        tv_pid_entry_maybe_recycle(tv_pid_table* table, uint32_t pid);
enum { TV_PROBE_RECYCLE_READ_DEAD = 1, TV_PROBE_RECYCLE_CLAIMED = 2 };
void        tv_pid_table_forget(tv_pid_table* table, struct tv_process* proc);

static inline tv_process* tv_pid_lookup_exact_live(tv_pid_table* table,
                                                     uint32_t pid) {
    if (pid >= table->capacity) return NULL;
    tv_pid_entry* pe = &table->entries[pid];
    uint32_t redir = atomic_load_explicit(&pe->redirect_to,
                                            memory_order_acquire);
    if (redir != pid) return NULL;
    tv_process* p = atomic_load_explicit(&pe->proc, memory_order_relaxed);
    if (!p) return NULL;
    if (atomic_load_explicit(&pe->redirect_to, memory_order_acquire) != pid)
        return NULL;
    return p;
}

static inline tv_export_table* tv_export_table_for_owner(
        tv_pid_table* table, uint32_t owner_pid, uint32_t owner_gen) {
    if (tv_pid_recycled(table, owner_pid, owner_gen)) return NULL;
    tv_process* o = tv_pid_lookup_exact_live(table, owner_pid);
    if (!o) return NULL;
    if (tv_pid_recycled(table, owner_pid, owner_gen)) return NULL;
    return &o->export_table;
}

/* a `when` body would wait: the owner's run error (vm_asm.c) */
void tv_set_body_wait_error(tv_process* p, const char* what);
/* a mailbox has one consumer, its owner: anyone else's receive or select is a run error (vm_asm.c) */
void tv_set_not_owner_error(tv_process* p, const char* what);
/* a lightweight message could not be copied into its packet (vm_asm.c) */
void tv_set_message_copy_error(tv_process* p);
/* a message builder's capture is not a lightweight value (vm_asm.c) */
void tv_set_capture_copy_error(tv_process* p);

void tv_foreign_ref_add(tv_process* proc, void* ptr,
                         uint32_t owner_pid,
                         uint32_t export_handle);
void tv_foreign_ref_add_lease(tv_process* proc, void* ptr,
                              uint32_t owner_pid,
                              uint32_t export_handle,
                              uint32_t export_generation,
                              tv_export_control* export_control);

void tv_foreign_ref_adopt(tv_process* proc, const tv_foreign_ref* refs,
                           uint32_t n);

static inline int tv_foreign_ref_mark_seen(tv_process* proc, void* ptr);

/* a reached pointer into another heap that matches no recorded root: the arena it lies in */
void tv_foreign_ref_interior_note(tv_process* proc, void* ptr);
void tv_foreign_ref_interior_reset(tv_process* proc);
/* an unseen reference into a heap one of those arenas belongs to counts as seen */
void tv_foreign_ref_retain_interior(tv_process* proc);

void tv_foreign_ref_sweep(tv_process* proc, struct tv_runtime* rt);
void tv_foreign_ref_cleanup_on_death(tv_process* proc,
                                      tv_process* parent,
                                      struct tv_runtime* rt,
                                      tv_pending_adopt_data* pdata);

#define TVFR_INDEX_THRESHOLD 16

typedef struct tv_foreign_ref_index {
    void**    keys;
    uint32_t* slots;
    uint32_t  capacity;
    uint32_t  count;
} tv_foreign_ref_index;

int  tv_foreign_ref_index_insert(tv_foreign_ref_index* ix, void* key,
                                 uint32_t slot);
void tv_foreign_ref_index_rebuild(tv_process* proc);
void tv_foreign_ref_index_free(tv_process* proc);
void tv_foreign_ref_index_build(tv_process* proc);

static inline uint32_t tv_foreign_ref_hash(void* ptr, uint32_t mask) {
    uint64_t h = (uint64_t)(uintptr_t)ptr;
    h = (h ^ (h >> 16)) * 0x45d9f3b;
    h = (h ^ (h >> 16));
    return (uint32_t)h & mask;
}

static inline int tv_foreign_ref_mark_seen(tv_process* proc, void* ptr) {
#ifdef TV_FOREIGN_REF_LAZY_INDEX
    uint64_t budget = (uint64_t)proc->num_foreign_refs * 4;
    if (!proc->foreign_ref_index && proc->num_foreign_refs > TVFR_INDEX_THRESHOLD &&
        proc->foreign_ref_scan_work >= budget)
        tv_foreign_ref_index_build(proc);
#endif
    tv_foreign_ref_index* ix = (tv_foreign_ref_index*)proc->foreign_ref_index;
    if (ix) {
        uint32_t mask = ix->capacity - 1;
        uint32_t h = tv_foreign_ref_hash(ptr, mask);
        while (ix->keys[h]) {
            if (ix->keys[h] == ptr) {
                proc->foreign_refs[ix->slots[h]].seen = 1;
                return 1;
            }
            h = (h + 1) & mask;
        }
        return 0;
    }
    uint32_t scanned = 0;
    int found = 0;
    for (uint32_t i = 0; i < proc->num_foreign_refs; i++) {
        scanned++;
        if (proc->foreign_refs[i].ptr == ptr) {
            proc->foreign_refs[i].seen = 1;
            found = 1;
            break;
        }
    }
#ifdef TV_FOREIGN_REF_LAZY_INDEX
    if (proc->num_foreign_refs > TVFR_INDEX_THRESHOLD) {
        uint64_t work = proc->foreign_ref_scan_work + scanned;
        proc->foreign_ref_scan_work = work < budget ? work : budget;
    }
#else
    (void)scanned;
#endif
    return found;
}


static inline void tv_pid_ref_inc(tv_pid_table* table, uint32_t pid) {
    if (pid < table->capacity) {
        atomic_fetch_add_explicit(&table->entries[pid].refcount, 1,
                                   memory_order_relaxed);
    }
}

void tv_pid_ref_dec(struct tv_runtime* rt, uint32_t pid);
void tv_pid_ref_dec_w(struct tv_runtime* rt, uint32_t pid,
                      struct tv_worker* worker);

#include "tv_share_san.h"

#endif
