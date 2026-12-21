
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
    struct tv_process*  cache_spare;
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
    uint8_t             spawn_nested;    /* set while a spawner runs a child it could not queue */
    uint8_t             live_credit;     /* one counted slot held until this dispatch returns */
    uint8_t             moved_queued;    /* main only: a child worth moving sits on this queue */
    /* Count placements awaiting dispatch alongside armed requests so a
     * burst of connections does not all land on the same thread. */
    _Atomic uint32_t    placed_pending;
    uint64_t            place_rng;        /* xorshift state for the placement's second choice */

#ifdef TV_IO_DRAIN_STATS
    uint8_t             ds_on;
    uint64_t            ds_last_t0, ds_last_t1, ds_report_ns;
    uint32_t            ds_drains, ds_empty, ds_cqes, ds_cap, ds_max_cqes;
    uint32_t            ds_inline, ds_normal, ds_loop_runs, ds_inline_runs;
    uint32_t            ds_runs_since, ds_max_runs;
    uint32_t            ds_gc_n, ds_gc_max_us, ds_gc_max_at_ms, ds_gc_cycles;
    uint32_t            ds_dur[16], ds_gap[16], ds_int[16], ds_runs[16], ds_gc[16];
    uint32_t            ds_run[16], ds_kern[16];
    uint32_t            ds_run_max_us, ds_run_max_pid, ds_run_max_fn, ds_run_max_at_ms;
    uint32_t            ds_kern_max_us, ds_kern_max_sqes, ds_kern_max_at_ms;
#endif

    uintptr_t           stack_limit;

    tv_io_backend       io;
    _Atomic uint8_t     io_ready;
    _Atomic uint8_t     io_init_failed;

#ifdef TV_SCHED_INSTRUMENT
    uint32_t            si_ring_idx;
#endif
    uint32_t            pid_mag_n;       /* free pids only this worker hands out */
    _Atomic uint32_t    pid_spare;       /* a chain of free pids taken whole from the table: pid + 1, 0 = none, UINT32_MAX = being moved */
    uint32_t            pid_mag[64];
} tv_worker;

#ifdef TV_IO_DRAIN_STATS
struct tv_core;
tv_worker* tv_ds_worker(struct tv_core* core);
void tv_ds_note_gc(tv_worker* w, uint64_t t0, uint64_t t1);
void tv_ds_note_gc_cycle(tv_worker* w);
void tv_ds_note_run(tv_worker* w, uint64_t t0, uint64_t t1, uint32_t pid, uint32_t fn);
#endif

struct tv_process* tv_scheduler_find_work(tv_worker* worker);
void tv_scheduler_push_local(tv_worker* worker, struct tv_process* proc);
bool tv_scheduler_worker_may_sleep(tv_worker* worker);


#define TV_DEFAULT_QUANTUM 10000

/** Define this on machines with few cores: a connection handler placed on the
 *  accepting thread stays there instead of being moved to another thread when
 *  the thread's queue is full. Keeps connections evenly split between threads.
 *  This applies to socket handlers on every backend. */
// #define TV_PLACED_KEEP_LOCAL


enum { TV_WORKERS_NONE = 0, TV_WORKERS_STARTED = 1, TV_WORKERS_CLOSED = 2, TV_WORKERS_STARTING = 3 };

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
    _Atomic uint64_t* io_sites; /* two bits per entry function, see TV_SITE_SOCKET */
    _Atomic signed char* tiny_profile;   /* per spawn site, > 0: its children end within one safepoint step */
    _Atomic uint8_t     main_backlog_open;   /* main holds a deep queue of children worth moving: taking one costs no credit */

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

/* Timing buckets may collide. I/O observations last for the runtime, so use
 * the exact entry index. Keep socket and timer evidence independent even
 * when two workers publish observations for the same function. */
enum { TV_SITE_SOCKET = 1u, TV_SITE_TIMER = 2u, TV_SITES_PER_WORD = 32u };

static inline unsigned tv_scheduler_io_site(const tv_scheduler* sched, uint16_t site) {
    if (!sched->io_sites) return 0;
    uint64_t bits = atomic_load_explicit(&sched->io_sites[site / TV_SITES_PER_WORD],
                                          memory_order_relaxed);
    return (unsigned)(bits >> (2u * (site % TV_SITES_PER_WORD))) & 3u;
}

static inline void tv_scheduler_note_io(tv_scheduler* sched, uint16_t site, unsigned kind) {
    if (!sched || !sched->io_sites || (tv_scheduler_io_site(sched, site) & kind)) return;
    atomic_fetch_or_explicit(&sched->io_sites[site / TV_SITES_PER_WORD],
                             (uint64_t)kind << (2u * (site % TV_SITES_PER_WORD)),
                             memory_order_relaxed);
}

#define TV_INLINE_STACK_FLOOR (128u * 1024u)

uintptr_t tv_thread_stack_limit(void);

void tv_scheduler_start_workers(tv_scheduler* sched);
void tv_scheduler_init(tv_scheduler* sched, struct tv_runtime* rt,
                        uint32_t num_workers);
void tv_scheduler_destroy(tv_scheduler* sched);

void tv_scheduler_submit(tv_scheduler* sched, struct tv_process* proc);

/* Queues a woken process on this worker, or on main if it is pinned there. */
void tv_scheduler_place_woken(tv_worker* worker, struct tv_process* proc);
struct tv_process* tv_scheduler_main_take(tv_worker* mw);
bool tv_scheduler_main_drain_due(tv_worker* mw);


void tv_scheduler_submit_local_spawn(tv_worker* worker, struct tv_process* proc);

void tv_scheduler_submit_to_worker(tv_worker* target, struct tv_process* proc);

bool tv_scheduler_handoff_local(tv_worker* worker, struct tv_process* proc);

/* The woken process runs next on this worker, whoever woke it: what handoff_local does after
 * its serving and socket placement rules. True when other work waits on the local deque. */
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
