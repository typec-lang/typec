
#ifndef TV_SCHEDULER_H
#define TV_SCHEDULER_H

#include "tv_io_platform.h"
#include "tv_futex.h"
#include <stdbool.h>
#include <stdint.h>
#include <stdatomic.h>
#include "tv_thread.h"

struct tv_process;
struct tv_runtime;
struct tv_sched_inst;


typedef struct tv_deque_array {
    _Atomic size_t          size;
    struct tv_deque_array*  retired;
    _Alignas(64)
    struct tv_process* _Atomic buffer[];
} tv_deque_array;

typedef struct tv_deque {
    _Atomic(tv_deque_array*) array;
    _Alignas(64)
    _Atomic int64_t      bottom;
    _Alignas(64)
    _Atomic int64_t      top;
} tv_deque;

#define TV_STEAL_PROFILE_SIZE 1024
#define TV_STEAL_PROFILE_MAX  8

void tv_deque_init(tv_deque* dq, size_t initial_capacity);
void tv_deque_destroy(tv_deque* dq);
void tv_deque_push(tv_deque* dq, struct tv_process* proc);
struct tv_process* tv_deque_pop(tv_deque* dq);
struct tv_process* tv_deque_steal(tv_deque* dq);


typedef struct tv_worker {
    _Alignas(64)
    tv_thread_t         thread;
    uint32_t            id;
    tv_deque            local_deque;
    struct tv_scheduler* scheduler;
    uint64_t            seed;

    _Alignas(64)
    _Atomic(struct tv_process*) inject_head;

    _Alignas(64)
    _Atomic(struct tv_process*) runnext;

    _Alignas(64)
    _Atomic uint32_t    park_word;

    struct tv_process*  process_cache;
    uint32_t            cache_count;
    struct tv_process*  running;        /* the process this worker is running now, else NULL */

#if TV_IO_HAS_URING
    struct tv_process*  io_hot_proc;
#endif

    uint8_t             spin_hits;
#ifdef TV_PROC_STATS
    uint32_t            proc_cache_hit;
    uint32_t            proc_cache_miss;
    uint64_t            spin_entered;
    uint64_t            spin_found_work;
    uint64_t            spin_exhausted;
    uint64_t            spin_epoch_hits;
#endif

    uint32_t            spawn_burst_count;

    uint64_t            last_spin_epoch;

    uint32_t            dekker_retries;

    uint32_t            fair_tick;
    uint8_t             fair_parity;
    uint8_t             runnext_streak;

    /* Counts runs since the last IO check; see TV_IO_CHECK_INTERVAL. */
    uint32_t            io_check_tick;

    /* TV_INLINE_DISPATCH: how many woken processes the drain may run itself.
     * The scheduler sets it around its own drain calls and clears it after, so
     * a drain driven by anything else keeps the wake-only contract. */
    int                 inline_budget;
    uint32_t            drain_seq;
    uint8_t             in_inline_run;   /* set while a drain runs a process inline */
    /* Children placed here by load that have not yet been taken from the
     * inbox: counted with the ring's armed requests when choosing a thread,
     * so a burst of placements does not all land on the same one. */
    _Atomic uint32_t    placed_pending;
    uint64_t            place_rng;        /* xorshift state for the placement's second choice */

    /* TV_DRAIN_STATS=<secs>: per-worker drain timing and counts, printed at
     * that interval (experiment; off unless set). Histogram buckets are the
     * edges in tv_io.c. */
    uint8_t             ds_on;
    uint64_t            ds_last_t0, ds_last_t1, ds_report_ns;
    uint32_t            ds_drains, ds_empty, ds_cqes, ds_cap, ds_max_cqes;
    uint32_t            ds_inline, ds_normal, ds_loop_runs, ds_inline_runs;
    uint32_t            ds_runs_since, ds_max_runs;
    uint32_t            ds_gc_n, ds_gc_max_us, ds_gc_max_at_ms, ds_gc_cycles;
    uint32_t            ds_dur[16], ds_gap[16], ds_int[16], ds_runs[16], ds_gc[16];
    /* single inline runs, and the kernel call (submit + get events) per drain */
    uint32_t            ds_run[16], ds_kern[16], ds_run_n;
    /* The single longest inline run and kernel call of the window: what it
     * was and when, since the histograms cannot say. */
    uint32_t            ds_run_max_us, ds_run_max_pid, ds_run_max_fn, ds_run_max_at_ms;
    uint32_t            ds_kern_max_us, ds_kern_max_sqes, ds_kern_max_at_ms;

    uintptr_t           stack_limit;

    tv_io_backend       io;
    _Atomic uint8_t     io_ready;
    _Atomic uint8_t     io_init_failed;

#ifdef TV_SCHED_INSTRUMENT
    uint32_t            si_ring_idx;
#endif
} tv_worker;

struct tv_process* tv_scheduler_find_work(tv_worker* worker);
void tv_scheduler_push_local(tv_worker* worker, struct tv_process* proc);
bool tv_scheduler_worker_may_sleep(tv_worker* worker);


#define TV_DEFAULT_QUANTUM 10000

/** Define this on machines with few cores: a connection handler placed on the
 *  accepting thread stays there instead of being moved to another thread when
 *  the thread's queue is full. Keeps connections evenly split between threads.
 *  Only io_uring places handlers this way; elsewhere the define changes nothing. */
// #define TV_PLACED_KEEP_LOCAL


typedef struct tv_scheduler {
    tv_worker*          workers;
    uint32_t            num_workers;
    _Atomic uint8_t     shutdown;

    struct tv_process*  global_head;
    struct tv_process*  global_tail;
    _Atomic uint32_t    global_count;
    tv_mutex_t     global_mutex;

    _Atomic uint32_t    parked_count;

    _Atomic uint32_t    wake_idx;

    _Alignas(64)
    _Atomic uint32_t    spinning_count;
    uint32_t            max_spinners;

    _Alignas(64)
    _Atomic uint64_t    work_epoch;

    _Atomic(struct tv_process*) recycle_head;
    _Atomic uint32_t            recycle_count;

    tv_worker*          main_worker;

    struct tv_runtime*  runtime;

    _Atomic int32_t     export_credits;
    _Atomic signed char steal_profile[TV_STEAL_PROFILE_SIZE];

    tv_mutex_t     init_mutex;
    tv_cond_t      init_cond;
    _Atomic uint32_t    init_pending;

    _Atomic uint32_t    workers_started;

    uint8_t             workers_joined;

#ifdef TV_PROC_STATS
    uint32_t            main_proc_cache_hit;
    uint32_t            main_proc_cache_miss;
#endif

#ifdef TV_SCHED_INSTRUMENT
    struct tv_sched_inst* si_inst;
#endif
} tv_scheduler;


#define TV_INLINE_STACK_FLOOR (128u * 1024u)

uintptr_t tv_thread_stack_limit(void);

void tv_scheduler_start_workers(tv_scheduler* sched);
void tv_scheduler_init(tv_scheduler* sched, struct tv_runtime* rt,
                        uint32_t num_workers);
void tv_scheduler_destroy(tv_scheduler* sched);

void tv_scheduler_submit(tv_scheduler* sched, struct tv_process* proc);

/* Queues a woken process on this worker, or on main if it is pinned there. */
void tv_scheduler_place_woken(tv_worker* worker, struct tv_process* proc);


void tv_scheduler_submit_local_spawn(tv_worker* worker, struct tv_process* proc);

void tv_scheduler_submit_to_worker(tv_worker* target, struct tv_process* proc);

bool tv_scheduler_handoff_local(tv_worker* worker, struct tv_process* proc);

/* The woken process runs next on this worker, whoever woke it: what handoff_local does after
 * its rule for serving processes. True when other work waits on the local deque. */
bool tv_scheduler_run_next(tv_worker* worker, struct tv_process* proc);

/* The woken process goes back to the worker it last ran on; when that is this worker, onto
 * this worker's deque, where an idle worker can take it, not into runnext. True when the
 * caller should notify idle workers. */
bool tv_scheduler_send_home(tv_worker* worker, struct tv_process* proc);

void tv_scheduler_notify_work(tv_scheduler* sched);

int32_t tv_export_credits_charge(tv_scheduler* sched, int32_t amount);
bool tv_export_credits_mint(tv_scheduler* sched);

void tv_scheduler_wait(tv_scheduler* sched);

#endif
