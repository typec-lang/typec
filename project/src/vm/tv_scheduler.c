#if defined(__linux__) && !defined(_GNU_SOURCE)
#define _GNU_SOURCE 1
#endif

#include "env/process_env.h"
#include "tv_compat.h"
#include "tv_scheduler.h"
#include "tv_malloc.h"
#include "tv_sched_instrument.h"
#include "tv_process.h"
#include "tv_runtime.h"
#include "tv_debug.h"
#include "tvgc.h"
#include "vm_asm.h"
#include "tv_chaos.h"
#include "tv_share_san.h"
#include <stdlib.h>
#include <stdio.h>
#include <string.h>
#include <assert.h>
#include <errno.h>

/* TV_NO_ASM turns the backend off at run time; TV_ENABLE_JIT=0 means the build
 * has no backend to turn on, so the choice is not the environment's to make. */
#ifndef TV_ENABLE_JIT
#define TV_ENABLE_JIT 1
#endif

/* A thread's load for placement: what is waiting to run there (children
 * placed and not yet run, the deque) weighs sixty-four times an armed request
 * (TV_PLACE_QUEUE_WEIGHT; 4, 16 and 64 swept).
 * An armed request is a connection that may send; a queued process is work
 * owed now, and it is queued work that makes a new handler wait. Counting
 * connections alone misleads under churn: a thread with few connections
 * serves them so fast that they finish and close in milliseconds, so its
 * count stays low however many children it is sent, and it takes them all. */
static inline uint32_t sched_load(tv_worker* w) {
    int64_t b = atomic_load_explicit(&w->local_deque.bottom, memory_order_relaxed);
    int64_t t = atomic_load_explicit(&w->local_deque.top, memory_order_relaxed);
    uint32_t queued = (uint32_t)(b > t ? b - t : 0)
                    + atomic_load_explicit(&w->placed_pending, memory_order_relaxed);
    static _Atomic int cached_weight = -1;
    int weight = atomic_load_explicit(&cached_weight, memory_order_relaxed);
    if (weight < 0) {
        weight = tv_env_int("TV_PLACE_QUEUE_WEIGHT", 64);
        if (weight < 0) weight = 64;
        atomic_store_explicit(&cached_weight, weight, memory_order_relaxed);
    }
    return queued * (uint32_t)weight + atomic_load_explicit(&w->io.pending_io_count, memory_order_relaxed);
}

/* Release the placement on the chosen worker even if a thief runs the process. */
static inline void release_placement(tv_scheduler* sched, struct tv_process* proc) {
    if (!proc->placed_by_load) return;
    proc->placed_by_load = 0;
    tv_worker* t = (sched->main_worker && proc->placed_worker_id == sched->main_worker->id)
                 ? sched->main_worker
                 : (proc->placed_worker_id < sched->num_workers ? &sched->workers[proc->placed_worker_id] : NULL);
    if (t) atomic_fetch_sub_explicit(&t->placed_pending, 1, memory_order_relaxed);
}


static _Atomic int tv_use_asm = -1;
static inline int tv_should_use_asm(void) {
#if !TV_ENABLE_JIT
    return 0;
#else
    int use = atomic_load_explicit(&tv_use_asm, memory_order_relaxed);
    if (use < 0) {
        use = tv_env_first("TV_NO_ASM") != '1';
        atomic_store_explicit(&tv_use_asm, use, memory_order_relaxed);
    }
    return use;
#endif
}

static inline int tv_should_use_asm_for_core(const tv_core* core) {
    (void)core;
    return tv_should_use_asm();
}
/* With the guard, the usual engine runs, and a process that ended gives up its marks before its end
 * is published, as under the sanitizer. */
static inline int tv_guard_core_run(tv_core* core) {
#ifdef TV_TESTING
    if (tv_san_on) return tv_san_run(core);
#endif
    int status = tv_should_use_asm_for_core(core) ? tv_core_run_asm(core) : tv_guard_run_c(core);
    if (status != TV_PREEMPT && status != TV_BLOCKED) tv_san_end((tv_process*)core->owner_process, status);
    return status;
}
#define TV_CORE_RUN(core) (TV_UNLIKELY(TV_MARKS_ON) ? tv_guard_core_run((core)) \
    : tv_should_use_asm_for_core((core)) ? tv_core_run_asm((core)) : tv_core_run((core)))

#if TV_IO_HAS_KQUEUE
#include <sys/types.h>
#include <sys/event.h>
#include <sys/time.h>

#endif

#define TV_SPIN_BUDGET 512

#define TV_SPIN_HIT_THRESHOLD 2

#define TV_SPAWN_BATCH_SIZE 64

#ifdef TV_CHAOS_HOOKS
_Atomic uint64_t tv_chaos_yields;
void (*tv_chaos_probe)(int point);
static unsigned long chaos_delay_ms;
static _Atomic unsigned chaos_delays;

void tv_chaos_delay(void) {
    if (!chaos_delay_ms) return;
    tv_sleep_us(chaos_delay_ms * 1000ul);
    if (atomic_fetch_add_explicit(&chaos_delays, 1, memory_order_relaxed) == 0)
        fprintf(stderr, "chaos delay: %lu ms\n", chaos_delay_ms);
}
static void tv_chaos_report(void) {
    fprintf(stderr, "chaos yields: %llu\n",
            (unsigned long long)atomic_load_explicit(&tv_chaos_yields, memory_order_relaxed));
}
#if defined(__GNUC__) || defined(__clang__)
__attribute__((constructor)) static void tv_chaos_register(void) {
    char* delay = tv_env_get("TV_CHAOS_DELAY_MS");
    if (delay && (!strcmp(delay, "1") || !strcmp(delay, "2") || !strcmp(delay, "5")))
        chaos_delay_ms = strtoul(delay, NULL, 10);
    tv_env_free(delay);
    atexit(tv_chaos_report);
}
#endif
#endif

#define TV_FAIR_INTERVAL 64
#define TV_RUNNEXT_CAP 3
#define TV_LOCAL_QUEUE_BOUND 256

static void unpark_one(tv_scheduler* sched);

/* Checking IO after every run costs one syscall per request, which is a third
 * of the per-request total. A worker checks every TV_IO_CHECK_INTERVAL runs
 * instead, and always when it has nothing else to run, so queued operations
 * collect into one submit. */
#define TV_IO_CHECK_INTERVAL 61

static void tv_scheduler_signal_epoch(tv_scheduler* sched);
/* On the completion port an idle worker drains only in the park; see the scheduler guide. */
static inline int deque_empty(tv_worker* w) {
    return atomic_load_explicit(&w->local_deque.bottom, memory_order_relaxed)
        <= atomic_load_explicit(&w->local_deque.top, memory_order_relaxed);
}

/* The scheduler's own drains may run woken processes inline (TV_INLINE_DISPATCH);
 * any other caller of tv_io_drain gets the wake-only contract. */
static inline int sched_drain(tv_worker* w) {
    w->inline_budget = tv_inline_dispatch_budget();
    int r = tv_io_drain(w);
    w->inline_budget = 0;
    return r;
}
static inline int sched_drain_blocking(tv_worker* w, int timeout_ms) {
    w->inline_budget = tv_inline_dispatch_budget();
    int r = tv_io_drain_blocking(w, timeout_ms);
    w->inline_budget = 0;
    return r;
}

uintptr_t tv_thread_stack_limit(void) {
    size_t floor_bytes = TV_INLINE_STACK_FLOOR;
    char* env = tv_env_get("TV_INLINE_STACK_FLOOR");
    if (env && env[0]) {
        char* end = NULL;
        unsigned long long v = strtoull(env, &end, 10);
        if (end != env && v > 0) floor_bytes = (size_t)v;
    }
    tv_env_free(env);
#if defined(__APPLE__)
    pthread_t self = pthread_self();
    uint8_t* top = (uint8_t*)pthread_get_stackaddr_np(self);
    size_t size = pthread_get_stacksize_np(self);
    return (uintptr_t)(top - size) + floor_bytes;
#elif defined(_WIN32)
    ULONG_PTR low, high;
    GetCurrentThreadStackLimits(&low, &high);
    (void)high;
    return (uintptr_t)low + floor_bytes;
#elif defined(__linux__)
    pthread_attr_t attr;
    void* low = NULL;
    size_t size = 0;
    if (pthread_getattr_np(pthread_self(), &attr) != 0) return UINTPTR_MAX;
    if (pthread_attr_getstack(&attr, &low, &size) != 0) {
        pthread_attr_destroy(&attr);
        return UINTPTR_MAX;
    }
    pthread_attr_destroy(&attr);
    return (uintptr_t)low + floor_bytes;
#else
    return UINTPTR_MAX;
#endif
}

static tv_deque_array* tv_deque_array_new(size_t size,
                                          tv_deque_array* retired) {
    tv_deque_array* a = TV_ALIGNED_ALLOC(64,
        sizeof(tv_deque_array) + size * sizeof(struct tv_process*));
    if (!a) {
        fprintf(stderr, "FATAL: tv_deque_array_new: aligned_alloc failed\n");
        abort();
    }
    memset(a->buffer, 0, size * sizeof(struct tv_process*));
    atomic_store_explicit(&a->size, size, memory_order_relaxed);
    a->retired = retired;
    return a;
}

void tv_deque_init(tv_deque* dq, size_t initial_capacity) {
    atomic_store_explicit(&dq->array,
                          tv_deque_array_new(initial_capacity, NULL),
                          memory_order_relaxed);
    atomic_store_explicit(&dq->bottom, 0, memory_order_relaxed);
    atomic_store_explicit(&dq->top, 0, memory_order_relaxed);
}

void tv_deque_destroy(tv_deque* dq) {
    tv_deque_array* a = atomic_load_explicit(&dq->array, memory_order_relaxed);
    while (a) {
        tv_deque_array* retired = a->retired;
        TV_FREE(a);
        a = retired;
    }
    atomic_store_explicit(&dq->array, NULL, memory_order_relaxed);
}

static tv_deque_array* tv_deque_grow(tv_deque* dq, tv_deque_array* old) {
    size_t old_size = atomic_load_explicit(&old->size, memory_order_relaxed);
    size_t new_size = old_size * 2;
    tv_deque_array* a = tv_deque_array_new(new_size, old);

    int64_t t = atomic_load_explicit(&dq->top, memory_order_relaxed);
    int64_t b = atomic_load_explicit(&dq->bottom, memory_order_relaxed);
    for (int64_t i = t; i < b; i++) {
        atomic_store_explicit(&a->buffer[i % (int64_t)new_size],
            atomic_load_explicit(&old->buffer[i % (int64_t)old_size],
                                  memory_order_relaxed),
            memory_order_relaxed);
    }

    atomic_store_explicit(&dq->array, a, memory_order_release);
    return a;
}

void tv_deque_push(tv_deque* dq, struct tv_process* proc) {
    TV_DBG_HOT("[DBG][sched] deque_push dq=%p pid=%u\n", (void*)dq, proc->pid);
    int64_t b = atomic_load_explicit(&dq->bottom, memory_order_relaxed);
    int64_t t = atomic_load_explicit(&dq->top, memory_order_acquire);
    tv_deque_array* a = atomic_load_explicit(&dq->array, memory_order_relaxed);
    size_t cap = atomic_load_explicit(&a->size, memory_order_relaxed);

    if ((size_t)(b - t) >= cap) {
        a = tv_deque_grow(dq, a);
        cap = atomic_load_explicit(&a->size, memory_order_relaxed);
    }

    atomic_store_explicit(&a->buffer[b % (int64_t)cap], proc,
                          memory_order_relaxed);
    atomic_store_explicit(&dq->bottom, b + 1, memory_order_release);
}

struct tv_process* tv_deque_pop(tv_deque* dq) {
    int64_t b = atomic_load_explicit(&dq->bottom, memory_order_relaxed) - 1;
    tv_deque_array* a = atomic_load_explicit(&dq->array, memory_order_relaxed);
    atomic_store_explicit(&dq->bottom, b, memory_order_relaxed);
    atomic_thread_fence(memory_order_seq_cst);
    int64_t t = atomic_load_explicit(&dq->top, memory_order_relaxed);

    if (t <= b) {
        size_t cap = atomic_load_explicit(&a->size, memory_order_relaxed);
        struct tv_process* proc = atomic_load_explicit(&a->buffer[b % (int64_t)cap],
                                                        memory_order_relaxed);
        if (t == b) {
            TV_CHAOS_YIELD();
            if (!atomic_compare_exchange_strong_explicit(
                    &dq->top, &t, t + 1,
                    memory_order_seq_cst, memory_order_relaxed)) {
                proc = NULL;
            }
            atomic_store_explicit(&dq->bottom, b + 1, memory_order_relaxed);
        }
        return proc;
    }

    atomic_store_explicit(&dq->bottom, b + 1, memory_order_relaxed);
    return NULL;
}

struct tv_process* tv_deque_steal(tv_deque* dq) {
    int64_t t = atomic_load_explicit(&dq->top, memory_order_acquire);
    atomic_thread_fence(memory_order_seq_cst);
    int64_t b = atomic_load_explicit(&dq->bottom, memory_order_acquire);

    if (t >= b) return NULL;

    tv_deque_array* a = atomic_load_explicit(&dq->array, memory_order_acquire);
    size_t cap = atomic_load_explicit(&a->size, memory_order_relaxed);
    struct tv_process* proc = atomic_load_explicit(&a->buffer[t % (int64_t)cap],
                                                    memory_order_relaxed);

    TV_CHAOS_YIELD();
    if (!atomic_compare_exchange_strong_explicit(
            &dq->top, &t, t + 1,
            memory_order_seq_cst, memory_order_relaxed)) {
        return NULL;
    }
    return proc;
}

static struct tv_process* steal_route_pin(tv_scheduler* sched,
                                          tv_worker* self,
                                          struct tv_process* proc) {
    if (!proc) return NULL;
    if (proc->main_thread_affinity && sched->main_worker && self != sched->main_worker) {
        tv_scheduler_submit(sched, proc);
        return NULL;
    }
    return proc;
}

static inline __attribute__((always_inline))
void move_batch_to_global(tv_worker* worker, int64_t count, bool oldest_first) {
    tv_scheduler* sched = worker->scheduler;
    struct tv_process* head = NULL;
    struct tv_process* tail = NULL;
    uint32_t moved = 0;
    for (int64_t i = 0; i < count; i++) {
        struct tv_process* p = oldest_first ? tv_deque_steal(&worker->local_deque)
                                            : tv_deque_pop(&worker->local_deque);
        if (!p) break;
        if (p->main_thread_affinity && sched->main_worker) {
            tv_scheduler_submit(sched, p);
            continue;
        }
        p->sched_next = NULL;
        if (tail) tail->sched_next = p; else head = p;
        tail = p;
        moved++;
    }
    if (!head) return;
    tv_mutex_lock(&sched->global_mutex);
    if (sched->global_tail) sched->global_tail->sched_next = head;
    else sched->global_head = head;
    sched->global_tail = tail;
    sched->global_count += moved;
    tv_mutex_unlock(&sched->global_mutex);
    atomic_fetch_add_explicit(&sched->work_epoch, 1, memory_order_relaxed);
    unpark_one(sched);
}

static inline bool local_empty(tv_worker* worker) {
    int64_t b = atomic_load_explicit(&worker->local_deque.bottom, memory_order_relaxed);
    int64_t t = atomic_load_explicit(&worker->local_deque.top, memory_order_relaxed);
    return b - t <= 0;
}

static inline struct tv_process* local_take(tv_worker* worker) {
    struct tv_process* p;
    do {
        p = tv_deque_steal(&worker->local_deque);
    } while (!p && !local_empty(worker));
    return p;
}

bool tv_scheduler_main_drain_due(tv_worker* mw) {
    if (atomic_load_explicit(&mw->io.pending_io_count, memory_order_relaxed) == 0) return false;
    bool empty = deque_empty(mw);
    if (TV_IO_HAS_IOCP && empty) return false;
    if (TV_IO_HAS_URING) return true;
    if (++mw->io_check_tick < TV_IO_CHECK_INTERVAL && !empty) return false;
    mw->io_check_tick = 0;
    return true;
}

struct tv_process* tv_scheduler_main_take(tv_worker* mw) {
    if (!TV_IO_HAS_URING && atomic_load_explicit(&mw->io.pending_io_count, memory_order_relaxed)
            && (!TV_IO_HAS_EPOLL
                || atomic_load_explicit(&mw->scheduler->workers_started, memory_order_relaxed)
                       != TV_WORKERS_STARTED))
        return local_take(mw);
    return tv_deque_pop(&mw->local_deque);
}

void tv_scheduler_push_local(tv_worker* worker, struct tv_process* proc) {
    int64_t b = atomic_load_explicit(&worker->local_deque.bottom, memory_order_relaxed);
    int64_t t = atomic_load_explicit(&worker->local_deque.top, memory_order_relaxed);
    if (b - t >= TV_LOCAL_QUEUE_BOUND)
        move_batch_to_global(worker, TV_LOCAL_QUEUE_BOUND / 2, true);
    tv_deque_push(&worker->local_deque, proc);
}

void tv_scheduler_place_woken(tv_worker* worker, struct tv_process* proc) {
    proc = steal_route_pin(worker->scheduler, worker, proc);
    if (!proc) return;
    tv_scheduler_push_local(worker, proc);
}


static inline uint64_t xorshift64(uint64_t* state) {
    uint64_t x = *state;
    x ^= x << 13;
    x ^= x >> 7;
    x ^= x << 17;
    *state = x;
    return x;
}


/* `site` is the process's spawn_func_idx read before it ran: a process that comes back BLOCKED
 * can be woken, finish and have its struct reused by a new spawn on another thread before this
 * worker gets here. */
static void steal_profile_note(tv_scheduler* sched, uint16_t site, int status) {
    unsigned f = site & (TV_STEAL_PROFILE_SIZE - 1);
    signed char v = atomic_load_explicit(&sched->steal_profile[f],
                                          memory_order_relaxed);
    signed char nv = (status == TV_BLOCKED)
        ? (v > -TV_STEAL_PROFILE_MAX ? (signed char)(v - 1) : v)
        : (v <  TV_STEAL_PROFILE_MAX ? (signed char)(v + 1) : v);
    if (nv != v)
        atomic_store_explicit(&sched->steal_profile[f], nv, memory_order_relaxed);
}

/* A run that ended without reaching a slow safepoint did less than one step of work: its site
 * moves toward tiny. A preempted run, or a completion after more work, moves it away. Never
 * called after BLOCKED: that process may already be another thread's, and a site that blocks
 * is never tiny. */
__attribute__((noinline)) static void tiny_profile_note(tv_scheduler* sched, uint16_t site,
                                                       const struct tv_process* proc, int status) {
    if (!sched->tiny_profile) return;
    unsigned f = site & (TV_STEAL_PROFILE_SIZE - 1);
    int tiny = status != TV_PREEMPT && proc->core.timeslice == TV_DEFAULT_QUANTUM;
    signed char t = atomic_load_explicit(&sched->tiny_profile[f], memory_order_relaxed);
    signed char nt = tiny ? (t <  TV_STEAL_PROFILE_MAX ? (signed char)(t + 1) : t)
                          : (t > -TV_STEAL_PROFILE_MAX ? (signed char)(t - 1) : t);
    if (nt != t)
        atomic_store_explicit(&sched->tiny_profile[f], nt, memory_order_relaxed);
}

static int spawn_site_unseen(tv_scheduler* sched, struct tv_process* proc) {
    unsigned f = proc->spawn_func_idx & (TV_STEAL_PROFILE_SIZE - 1);
    return sched->tiny_profile
        && atomic_load_explicit(&sched->tiny_profile[f], memory_order_relaxed) == 0
        && atomic_load_explicit(&sched->steal_profile[f], memory_order_relaxed) == 0;
}

static int spawn_site_tiny(tv_scheduler* sched, struct tv_process* proc) {
    unsigned f = proc->spawn_func_idx & (TV_STEAL_PROFILE_SIZE - 1);
    return sched->tiny_profile && atomic_load_explicit(&sched->tiny_profile[f], memory_order_relaxed) > 0;
}

static int steal_profile_good(tv_scheduler* sched, struct tv_process* proc) {
    unsigned f = proc->spawn_func_idx & (TV_STEAL_PROFILE_SIZE - 1);
    return atomic_load_explicit(&sched->steal_profile[f],
                                 memory_order_relaxed) > 0;
}

bool tv_export_credits_mint(tv_scheduler* sched) {
    int32_t cur = atomic_load_explicit(&sched->export_credits,
                                        memory_order_relaxed);
    assert(cur >= -(int32_t)sched->num_workers
           && cur <= (int32_t)sched->num_workers);
    if (cur >= (int32_t)sched->num_workers) return false;
    atomic_fetch_add_explicit(&sched->export_credits, 1, memory_order_relaxed);
    return true;
}

int32_t tv_export_credits_charge(tv_scheduler* sched, int32_t amount) {
    int32_t bottom = -(int32_t)sched->num_workers;
    int32_t cur = atomic_load_explicit(&sched->export_credits,
                                        memory_order_relaxed);
    int32_t next;
    do {
        assert(cur >= bottom && cur <= (int32_t)sched->num_workers);
        if (cur <= bottom) return cur;
        next = cur - amount;
        if (next < bottom) next = bottom;
    } while (!atomic_compare_exchange_weak_explicit(
                 &sched->export_credits, &cur, next,
                 memory_order_relaxed, memory_order_relaxed));
    return next;
}

static struct tv_process* tv_global_pop(tv_scheduler* sched) {
    if (atomic_load_explicit(&sched->global_count, memory_order_relaxed) == 0)
        return NULL;
    struct tv_process* proc = NULL;
    tv_mutex_lock(&sched->global_mutex);
    if (sched->global_head) {
        proc = sched->global_head;
        sched->global_head = proc->sched_next;
        if (!sched->global_head) sched->global_tail = NULL;
        sched->global_count--;
    }
    tv_mutex_unlock(&sched->global_mutex);
    return proc;
}

/* A worker's visit to the global queue takes the head and, behind it, up to
 * half of what remains, capped at TV_GLOBAL_TAKE_MAX and by the room left on
 * the worker's own deque; the extras go onto that deque behind its current
 * entries, in queue order, so one visit per TV_FAIR_INTERVAL dispatches
 * drains a moved batch instead of leaving it one process per visit. Only
 * the first process is routed here; the extras are routed as they are
 * pushed, outside the mutex, since a pinned one goes to the main worker. */
#define TV_GLOBAL_TAKE_MAX 128
static struct tv_process* tv_global_take(tv_scheduler* sched, tv_worker* worker) {
    if (atomic_load_explicit(&sched->global_count, memory_order_relaxed) == 0)
        return NULL;
    struct tv_process* first = NULL;
    struct tv_process* extra = NULL;
    int64_t b = atomic_load_explicit(&worker->local_deque.bottom, memory_order_relaxed);
    int64_t t = atomic_load_explicit(&worker->local_deque.top, memory_order_relaxed);
    int64_t room = TV_LOCAL_QUEUE_BOUND - (b - t);
    if (room > TV_GLOBAL_TAKE_MAX) room = TV_GLOBAL_TAKE_MAX;
    tv_mutex_lock(&sched->global_mutex);
    if (sched->global_head) {
        first = sched->global_head;
        sched->global_head = first->sched_next;
        sched->global_count--;
        int64_t want = (int64_t)sched->global_count / 2;
        if (want > room) want = room;
        if (want > 0 && sched->global_head) {
            extra = sched->global_head;
            struct tv_process* last = extra;
            int64_t n = 1;
            while (n < want && last->sched_next) { last = last->sched_next; n++; }
            sched->global_head = last->sched_next;
            last->sched_next = NULL;
            sched->global_count -= (uint32_t)n;
        }
        if (!sched->global_head) sched->global_tail = NULL;
    }
    tv_mutex_unlock(&sched->global_mutex);
    if (first) first->sched_next = NULL;
    while (extra) {
        struct tv_process* next = extra->sched_next;
        extra->sched_next = NULL;
        struct tv_process* routed = steal_route_pin(sched, worker, extra);
        if (routed) tv_deque_push(&worker->local_deque, routed);
        extra = next;
    }
    return first;
}

struct tv_process* tv_scheduler_find_work(tv_worker* worker) {
    struct tv_process* proc;

    if (++worker->fair_tick >= TV_FAIR_INTERVAL) {
        worker->runnext_streak = 0;
        worker->fair_tick = 0;
        if (worker->fair_parity ^= 1) {
            proc = tv_global_take(worker->scheduler, worker);
            if (!proc) proc = local_take(worker);
        } else {
            proc = local_take(worker);
            if (!proc) proc = tv_global_take(worker->scheduler, worker);
        }
        if (proc) return proc;
    }

    proc = atomic_exchange_explicit(
        &worker->runnext, NULL, memory_order_acquire);
    if (proc) {
        worker->runnext_streak++;
        TV_DBG_HOT("[DBG][sched] find_work worker=%u RUNNEXT pid=%u\n", worker->id, proc->pid);
        return proc;
    }
    worker->runnext_streak = 0;

    if (atomic_load_explicit(&worker->inject_head, memory_order_relaxed)) {
        struct tv_process* chain = atomic_exchange_explicit(
            &worker->inject_head, NULL, memory_order_acquire);
        if (chain) {
            assert(chain->sched_next != chain);
            proc = NULL;
            TV_DBG_HOT("[DBG][sched] find_work worker=%u INJECT chain\n", worker->id);
            while (chain) {
                struct tv_process* next = chain->sched_next;
                chain->sched_next = NULL;
                if (!proc) {
                    proc = chain;
                } else {
                    tv_scheduler_push_local(worker, chain);
                }
                chain = next;
            }
            if (proc) {
                TV_DBG_HOT("[DBG][sched] find_work worker=%u INJECT pid=%u\n",
                        worker->id, proc->pid);
                return proc;
            }
        }
    }

    proc = local_take(worker);
    if (proc) {
        TV_DBG_HOT("[DBG][sched] find_work worker=%u LOCAL pid=%u\n", worker->id, proc->pid);
        return proc;
    }

    tv_scheduler* sched = worker->scheduler;
    uint32_t n = sched->num_workers;
    uint32_t self = worker->id;
    uint32_t cand = n - 1;
    if (n > 1) {
        for (uint32_t attempt = 0; attempt < n; attempt++) {
            uint64_t rng = xorshift64(&worker->seed);
            uint32_t victim = (uint32_t)tv_mulhi64(rng, cand);
            if (victim >= self) victim++;
            proc = steal_route_pin(sched, worker,
                       tv_deque_steal(&sched->workers[victim].local_deque));
            if (proc) {
                TV_DBG_HOT("[DBG][sched] find_work worker=%u STEAL from=%u pid=%u\n",
                        worker->id, victim, proc->pid);
                return proc;
            }
        }
    }

    if (sched->main_worker && worker != sched->main_worker) {
        int32_t credits = atomic_load_explicit(&sched->export_credits,
                                                memory_order_relaxed);
        int open = credits >= 0
                && atomic_load_explicit(&sched->main_backlog_open, memory_order_relaxed);
        if (credits > 0 || open) {
            struct tv_process* raw_main =
                tv_deque_steal(&sched->main_worker->local_deque);
            if (!raw_main && open) {
                /* a lost race is not an empty queue: try again while it holds anything, and
                 * only an empty one sends the workers back to credits */
                tv_worker* mw_open = sched->main_worker;
                while (!raw_main && !local_empty(mw_open))
                    raw_main = tv_deque_steal(&mw_open->local_deque);
                if (!raw_main)
                    atomic_store_explicit(&sched->main_backlog_open, 0, memory_order_relaxed);
            }
            proc = steal_route_pin(sched, worker, raw_main);
#ifdef TV_SCHED_INSTRUMENT
            if (sched->si_inst) {
                int64_t mb = atomic_load_explicit(
                    &sched->main_worker->local_deque.bottom,
                    memory_order_relaxed);
                int64_t mt = atomic_load_explicit(
                    &sched->main_worker->local_deque.top,
                    memory_order_relaxed);
                uint64_t dwell_ns = 0;
                uint32_t prior_chan_ops = 0;
                uint8_t  sched_count_log = 0;
                if (proc) {
                    uint64_t now_ts = tv_now_ns();
                    dwell_ns = (proc->si_enqueue_ts > 0 && now_ts > proc->si_enqueue_ts)
                        ? now_ts - proc->si_enqueue_ts : 0;
                    prior_chan_ops = proc->si_channel_ops;
                    sched_count_log = (uint8_t)(proc->si_schedule_count > 255
                        ? 255 : proc->si_schedule_count);
                }
                tv_sched_event ev = {0};
                ev.ts = tv_now_ns();
                ev.ev_type = TV_SI_EV_STEAL_CHECK;
                ev.worker_id = worker->id;
                ev.pid = proc ? proc->pid : 0;
                ev.data_u64_0 = dwell_ns;
                ev.data_u32_0 = (uint32_t)(mb - mt > 0 ? mb - mt : 0);
                ev.data_u32_1 = prior_chan_ops;
                ev.data_u8_0 = proc ? TV_SI_STEAL_YES
                    : (raw_main ? TV_SI_STEAL_BOUNCED : TV_SI_STEAL_FAILED);
                ev.data_u8_1 = sched_count_log;
                tv_si_ring_push(&sched->si_inst->rings[worker->si_ring_idx], &ev);
            }
#endif
            if (proc) {
                int32_t left = open ? credits : tv_export_credits_charge(sched, 1);
                (void)left;
                TV_DBG_HOT("[DBG][sched] find_work worker=%u STEAL from=main pid=%u credits=%d\n",
                        worker->id, proc->pid, left);
                proc->from_main_steal = 1;
#ifdef TV_SCHED_INSTRUMENT
                proc->si_was_stolen = 1;
                proc->si_stolen_from_worker = sched->main_worker->id;
                proc->si_steal_outcome_logged = 0;
#endif
                return proc;
            }
        }
    }

    proc = tv_global_take(sched, worker);
    if (proc) {
        TV_DBG_HOT("[DBG][sched] find_work worker=%u GLOBAL pid=%u\n", worker->id, proc->pid);
        return proc;
    }

    return NULL;
}

bool tv_scheduler_worker_may_sleep(tv_worker* worker) {
    tv_scheduler* sched = worker->scheduler;
    return !atomic_load_explicit(&worker->inject_head, memory_order_seq_cst)
        && !atomic_load_explicit(&sched->shutdown, memory_order_seq_cst)
        && atomic_load_explicit(&sched->global_count, memory_order_seq_cst) == 0
        && local_empty(worker)
        && !atomic_load_explicit(&worker->runnext, memory_order_relaxed);
}

static void park(tv_worker* worker) {
    tv_scheduler* sched = worker->scheduler;
    TV_DBG_HOT("[DBG][sched] park ENTER worker=%u\n", worker->id);

    tv_io_flush(worker);

    atomic_fetch_add_explicit(&sched->parked_count, 1, memory_order_seq_cst);

    atomic_store_explicit(&worker->park_word, TV_PARK_PARKED, memory_order_seq_cst);

    int should_sleep = tv_scheduler_worker_may_sleep(worker);

    if (should_sleep && worker == sched->main_worker) {
        tv_runtime* rt_park = (tv_runtime*)sched->runtime;
        if (rt_park && (atomic_load_explicit(&rt_park->live_count,
                                              memory_order_acquire) == 0
                        || atomic_load_explicit(&rt_park->root_done,
                                                memory_order_acquire))) {
            should_sleep = 0;
        }
    }

    if (should_sleep) {
#if TV_IO_HAS_IOCP
        if (worker->io.pending_io_count > 0) {
            sched_drain_blocking(worker, TV_IO_PARK_TIMEOUT_MS);
        } else {
            tv_futex_wait(&worker->park_word, TV_PARK_PARKED, 0);
        }
#elif TV_IO_HAS_URING
        if (worker->io.pending_io_count > 0) {
            /* Wait for a completion, at most the park tick, and no longer
             * than the nearest sleep deadline on this ring. */
            long wait_ns = TV_IO_PARK_TIMEOUT_MS * 1000000L;
            uint64_t dl = tv_io_next_deadline_ns(worker);
            if (dl) wait_ns = tv_io_timer_wait_ns(tv_now_ns(), dl, wait_ns);
            int ret = 0;
            if (wait_ns > 0) {
                struct __kernel_timespec ts = {0, wait_ns};
                struct io_uring_cqe* cqe;
                ret = io_uring_wait_cqe_timeout(&worker->io.ring, &cqe, &ts);
            }
            if (ret == 0 || dl) {
                sched_drain(worker);
            }
        } else {
            tv_futex_wait(&worker->park_word, TV_PARK_PARKED, 0);
        }
#elif TV_IO_HAS_KQUEUE || TV_IO_HAS_EPOLL
        if (worker->io.pending_io_count > 0) {
            sched_drain_blocking(worker, TV_IO_PARK_TIMEOUT_MS);
        } else {
            tv_futex_wait(&worker->park_word, TV_PARK_PARKED, 0);
        }
#else
        tv_futex_wait(&worker->park_word, TV_PARK_PARKED, 0);
#endif
    } else {
        atomic_store_explicit(&worker->park_word, TV_PARK_AWAKE, memory_order_release);
    }

    atomic_store_explicit(&worker->park_word, TV_PARK_AWAKE, memory_order_release);
    atomic_fetch_sub_explicit(&sched->parked_count, 1, memory_order_relaxed);

    TV_DBG_HOT("[DBG][sched] park EXIT worker=%u\n", worker->id);
}

static void unpark_one(tv_scheduler* sched) {
    TV_DBG("[DBG][sched] unpark_one spinning=%u parked=%u\n",
            atomic_load_explicit(&sched->spinning_count, memory_order_relaxed),
            atomic_load_explicit(&sched->parked_count, memory_order_relaxed));
    if (atomic_load_explicit(&sched->spinning_count,
                              memory_order_seq_cst) > 0) {
        return;
    }

    if (atomic_load_explicit(&sched->parked_count,
                              memory_order_seq_cst) == 0) {
        return;
    }

    uint32_t start = atomic_fetch_add_explicit(&sched->wake_idx, 1,
                                                memory_order_relaxed);
    for (uint32_t i = 0; i < sched->num_workers; i++) {
        uint32_t idx = (start + i) % sched->num_workers;
        if (atomic_load_explicit(&sched->workers[idx].park_word,
                                  memory_order_seq_cst) == TV_PARK_PARKED) {
            tv_worker_wake(&sched->workers[idx]);
            return;
        }
    }
}

static struct tv_process* spin_for_work(tv_worker* worker) {
    tv_scheduler* sched = worker->scheduler;

    uint32_t cur = atomic_load_explicit(&sched->spinning_count,
                                         memory_order_relaxed);
    if (cur >= sched->max_spinners) {
        worker->last_spin_epoch = atomic_load_explicit(
            &sched->work_epoch, memory_order_relaxed);
        return NULL;
    }

    if (!atomic_compare_exchange_weak_explicit(
            &sched->spinning_count, &cur, cur + 1,
            memory_order_acquire, memory_order_relaxed)) {
        worker->last_spin_epoch = atomic_load_explicit(
            &sched->work_epoch, memory_order_relaxed);
        return NULL;
    }

#ifdef TV_PROC_STATS
    worker->spin_entered++;
#endif

    uint64_t local_epoch = atomic_load_explicit(&sched->work_epoch,
                                                 memory_order_relaxed);
    worker->last_spin_epoch = local_epoch;
    struct tv_process* proc = NULL;

    for (int budget = TV_SPIN_BUDGET; budget > 0; budget--) {
        uint64_t current = atomic_load_explicit(&sched->work_epoch,
                                                 memory_order_relaxed);
        if (current != local_epoch) {
            local_epoch = current;
#ifdef TV_PROC_STATS
            worker->spin_epoch_hits++;
#endif
            proc = tv_scheduler_find_work(worker);
            if (proc) break;
        }

        if ((budget & 31) == 0 && worker->io.pending_io_count > 0 && !TV_IO_HAS_IOCP) {
            sched_drain(worker);
#if TV_IO_HAS_URING
            proc = worker->io_hot_proc;
            if (proc) { worker->io_hot_proc = NULL; break; }
#endif
            proc = local_take(worker);
            if (proc) break;
        }

/* MSVC defines neither __aarch64__ nor __x86_64__, so both arms below would
 * vanish and the spin would have no hint at all. tv_cpu_pause carries the
 * per-compiler spelling; the counts match the arms it replaces. */
#if defined(_MSC_VER) && !defined(__clang__)
#  if defined(_M_ARM64)
        for (int _yp = 0; _yp < 32; _yp++) tv_cpu_pause();
#  else
        tv_cpu_pause();
#  endif
#elif defined(__aarch64__)
        for (int _yp = 0; _yp < 32; _yp++)
            __asm__ volatile("yield" ::: "memory");
#elif defined(__x86_64__)
        __asm__ volatile("pause" ::: "memory");
#endif
    }

    if (!proc) {
        proc = tv_scheduler_find_work(worker);
    }

#ifdef TV_PROC_STATS
    if (proc) worker->spin_found_work++;
    else      worker->spin_exhausted++;
#endif

    atomic_fetch_sub_explicit(&sched->spinning_count, 1,
                               memory_order_seq_cst);
    return proc;
}

/* more is waiting where a stolen process came from, and thieves are still welcome: wake the next */
__attribute__((cold, noinline)) static void main_steal_chain(tv_scheduler* sched) {
    tv_worker* mw = sched->main_worker;
    if (!mw) return;
    int32_t cr = atomic_load_explicit(&sched->export_credits, memory_order_relaxed);
    if (cr <= 0 && !(cr == 0 && atomic_load_explicit(&sched->main_backlog_open, memory_order_relaxed))) return;
    int64_t sb = atomic_load_explicit(&mw->local_deque.bottom, memory_order_relaxed);
    int64_t st = atomic_load_explicit(&mw->local_deque.top, memory_order_relaxed);
    if (sb - st > 0) unpark_one(sched);
}

/* Called on every return from the outer interpreter, including a park.
 * The parent may already have resumed and exited on a different worker. */
static inline void flush_live_credit(tv_worker* worker) {
    if (!worker->live_credit) return;
    worker->live_credit = 0;
    tv_scheduler* sched = worker->scheduler;
    tv_runtime* rt = (tv_runtime*)sched->runtime;
    if (atomic_fetch_sub_explicit(&rt->live_count, 1, memory_order_release) == 1
            && sched->main_worker && sched->main_worker != worker)
        tv_worker_wake(sched->main_worker);
}

static void* worker_thread(void* arg) {
    tv_worker* worker = (tv_worker*)arg;
    tv_scheduler* sched = worker->scheduler;

    worker->stack_limit = tv_thread_stack_limit();

    int io_rc = tv_io_backend_init(&worker->io, worker->id);
    if (io_rc != 0) {
        atomic_store_explicit(&worker->io_init_failed, 1, memory_order_release);
    } else {
        atomic_store_explicit(&worker->io_ready, 1, memory_order_release);
    }

    tv_mutex_lock(&sched->init_mutex);
    if (atomic_fetch_sub_explicit(&sched->init_pending, 1,
                                    memory_order_acq_rel) == 1)
        tv_cond_signal(&sched->init_cond);
    tv_mutex_unlock(&sched->init_mutex);

    if (io_rc != 0) {
        return NULL;
    }

    while (!atomic_load_explicit(&sched->shutdown, memory_order_acquire)) {
        struct tv_process* proc;
#if TV_IO_HAS_URING
        proc = worker->io_hot_proc;
        if (proc) {
            worker->io_hot_proc = NULL;
            goto dispatch;
        }
#endif
        proc = tv_scheduler_find_work(worker);
        if (!proc) {
            {
                int skip_spin = worker->io.pending_io_count > 0
                    && __builtin_popcount(worker->spin_hits) < TV_SPIN_HIT_THRESHOLD;
                if (!skip_spin) {
                    proc = spin_for_work(worker);
                } else {
                    worker->last_spin_epoch = atomic_load_explicit(
                        &sched->work_epoch, memory_order_relaxed);
                }
                worker->spin_hits = (worker->spin_hits << 1) | (proc != NULL);
            }
            if (!proc) {
                if (worker->io.pending_io_count > 0 && !TV_IO_HAS_IOCP) {
                    sched_drain(worker);
#if TV_IO_HAS_URING
                    proc = worker->io_hot_proc;
                    if (proc) {
                        worker->io_hot_proc = NULL;
                        worker->dekker_retries = 0;
                        goto dispatch;
                    }
#endif
                    proc = local_take(worker);
                    if (proc) {
                        worker->dekker_retries = 0;
                        goto dispatch;
                    }
                }

                atomic_thread_fence(memory_order_seq_cst);
                uint64_t recheck = atomic_load_explicit(
                    &sched->work_epoch, memory_order_relaxed);
                if (recheck != worker->last_spin_epoch
                    && ++worker->dekker_retries < 3)
                    continue;
                worker->dekker_retries = 0;
                park(worker);
                continue;
            }
        }

dispatch:
        TV_DBG_HOT("[DBG][sched] worker=%u RUN pid=%u state=%u\n",
                worker->id, proc->pid,
                ps_state(tv_ps_load(&proc->packed_state)));
        assert(!(proc->main_thread_affinity && sched->main_worker));
        uint8_t was_main_steal = proc->from_main_steal;
        if (was_main_steal) proc->from_main_steal = 0;
        if (TV_UNLIKELY(was_main_steal)) main_steal_chain(sched);
        tv_ps_dispatch(&proc->packed_state);
        proc->core.timeslice = TV_DEFAULT_QUANTUM;
        proc->core.safepoint_counter = TV_GC_STEP_INTERVAL;
        proc->core.current_worker = (struct tv_worker*)worker;
        proc->core.scheduler = (struct tv_scheduler*)sched;
        proc->current_worker_id = (uint16_t)worker->id;

#ifdef TV_SCHED_INSTRUMENT
        {
            uint64_t dispatch_ts = tv_now_ns();
            proc->si_dispatch_ts = dispatch_ts;
            uint16_t prev_worker = proc->si_last_worker_id;
            proc->si_schedule_count++;
            proc->si_last_worker_id = (uint16_t)worker->id;

            if (sched->si_inst) {
                tv_sched_event ev = {0};
                ev.ts = dispatch_ts;
                ev.ev_type = TV_SI_EV_DISPATCH;
                ev.worker_id = worker->id;
                ev.pid = proc->pid;
                ev.data_u64_0 = dispatch_ts;
                ev.data_u32_0 = proc->si_schedule_count;
                ev.data_u32_1 = prev_worker;
                ev.data_u8_0 = proc->has_chan_arg;
                ev.data_u8_1 = proc->si_was_stolen;
                tv_si_ring_push(&sched->si_inst->rings[worker->si_ring_idx], &ev);
            }
        }
#endif

        release_placement(sched, proc);
    worker->running = proc;
    uint16_t site = proc->spawn_func_idx;          /* read before the run (steal_profile_note) */
    tv_gc_pace_if_due(&proc->core);                /* a collection a receive made due */
    int status = TV_CORE_RUN(&proc->core);
    flush_live_credit(worker);
    worker->running = NULL;
        TV_DBG_HOT("[DBG][sched] worker=%u DONE pid=%u status=%d\n",
                worker->id, proc->pid, status);
#ifdef TV_IO_DRAIN_STATS
        if (worker->ds_on) { worker->ds_loop_runs++; worker->ds_runs_since++; }
#endif

        if (++worker->io_check_tick >= TV_IO_CHECK_INTERVAL
                || deque_empty(worker)) {
            worker->io_check_tick = 0;
            if (worker->io.pending_io_count > 0
                    && !(TV_IO_HAS_IOCP && deque_empty(worker))) {
                /* On io_uring this submits the queued SQEs in the same call. */
                sched_drain(worker);
            } else {
                tv_io_flush(worker);
            }
        }
#if TV_IO_HAS_IOCP
        if (worker->io.timer_n) tv_io_fire_timers(worker);
#endif

#ifdef TV_SCHED_INSTRUMENT
        if (sched->si_inst) {
            uint64_t now = tv_now_ns();
            uint64_t segment_ns = (now > proc->si_dispatch_ts)
                ? now - proc->si_dispatch_ts : 0;
            proc->si_total_run_ns += segment_ns;

            uint8_t outcome;
            switch (status) {
            case TV_PREEMPT: outcome = TV_SI_OUTCOME_PREEMPT;   break;
            case TV_BLOCKED: outcome = TV_SI_OUTCOME_BLOCKED;   break;
            case 0:          outcome = TV_SI_OUTCOME_COMPLETED; break;
            default:         outcome = TV_SI_OUTCOME_ERROR;     break;
            }

            tv_sched_event ev = {0};
            ev.ts = now;
            ev.ev_type = TV_SI_EV_RUN_OUTCOME;
            ev.worker_id = worker->id;
            ev.pid = proc->pid;
            ev.data_u64_0 = segment_ns;
            ev.data_u64_1 = (uint64_t)proc->si_channel_ops;
            ev.data_u8_0 = outcome;
            tv_si_ring_push(&sched->si_inst->rings[worker->si_ring_idx], &ev);

            if (proc->si_was_stolen && !proc->si_steal_outcome_logged) {
                proc->si_steal_outcome_logged = 1;
                tv_sched_event sev = {0};
                sev.ts = now;
                sev.ev_type = TV_SI_EV_STEAL_OUTCOME;
                sev.worker_id = worker->id;
                sev.pid = proc->pid;
                sev.data_u64_0 = segment_ns;
                sev.data_u64_1 = (uint64_t)proc->si_channel_ops;
                sev.data_u32_0 = proc->si_stolen_from_worker;
                sev.data_u8_0 = outcome;
                tv_si_ring_push(&sched->si_inst->rings[worker->si_ring_idx], &sev);
            }

            if (status != TV_PREEMPT && status != TV_BLOCKED) {
                tv_sched_event eev = {0};
                eev.ts = now;
                eev.ev_type = TV_SI_EV_PROC_EXIT;
                eev.worker_id = worker->id;
                eev.pid = proc->pid;
                eev.data_u64_0 = proc->si_total_run_ns;
                eev.data_u32_0 = proc->si_schedule_count;
                eev.data_u8_0 = proc->si_was_stolen;
                tv_si_ring_push(&sched->si_inst->rings[worker->si_ring_idx], &eev);
            }
        }
#endif

        steal_profile_note(sched, site, status);
        if (TV_UNLIKELY(status != TV_BLOCKED)) tiny_profile_note(sched, site, proc, status);

        if (was_main_steal && status == TV_BLOCKED) {
            tv_export_credits_charge(sched, 2);
        }

        switch (status) {
        case TV_PREEMPT:
            tv_ps_preempt(&proc->packed_state);
            tv_scheduler_push_local(worker, proc);
            {
                int64_t pre_b = atomic_load_explicit(
                    &worker->local_deque.bottom, memory_order_relaxed);
                int64_t pre_t = atomic_load_explicit(
                    &worker->local_deque.top, memory_order_relaxed);
                if (pre_b - pre_t > 1) {
                    tv_scheduler_signal_epoch(sched);
                }
            }
            break;

        case TV_BLOCKED:
            {
                int64_t blk_b = atomic_load_explicit(
                    &worker->local_deque.bottom, memory_order_relaxed);
                int64_t blk_t = atomic_load_explicit(
                    &worker->local_deque.top, memory_order_relaxed);
                if (blk_b - blk_t > 0) {
                    tv_scheduler_signal_epoch(sched);
                }
            }
            break;

        default: {
            handle_completion(proc, status);
            tv_runtime* rt_w = (tv_runtime*)sched->runtime;
            uint32_t prev_live = atomic_fetch_sub_explicit(
                &rt_w->live_count, 1, memory_order_release);
            if (prev_live == 1 || atomic_load_explicit(&rt_w->root_done, memory_order_acquire)) {
                {                                       /* the last process, or main itself: end the run */
                    tv_worker* mw_done = sched->main_worker;
                    if (mw_done) {
                        tv_worker_wake(mw_done);
                    }
                }
            }
            break;
        }
        }
    }

    tv_tl_select_cache_drain();
    tv_io_backend_leave_thread(&worker->io);
    return NULL;
}


int tv_inline_dispatch_budget(void) {
    static _Atomic int cached = -1;
    int v = atomic_load_explicit(&cached, memory_order_relaxed);
    if (v < 0) {
        char* e = tv_env_get("TV_INLINE_DISPATCH");
        if (!e || !e[0]) v = TV_IO_DRAIN_BATCH;
        else if (e[0] == '0') v = 0;
        else {
            char* end = NULL;
            long n = strtol(e, &end, 10);
            v = (end && *end == '\0' && n > 0 && n < 100000) ? (int)n : TV_IO_DRAIN_BATCH;
        }
        tv_env_free(e);
        atomic_store_explicit(&cached, v, memory_order_relaxed);
    }
    return v;
}

/* Runs one READY process on this worker's thread for one quantum, as the
 * loop's dispatch would, and disposes of it by its status. The drain calls it
 * with no process running, so nothing here checks IO. */
void tv_scheduler_run_inline(tv_worker* worker, struct tv_process* proc) {
#ifdef TV_IO_DRAIN_STATS
    const bool collect_stats = worker->ds_on;
    uint64_t ds_t0;
    uint32_t ds_pid, ds_fn;
    if (collect_stats) {
        ds_t0 = tv_now_ns();
        ds_pid = proc->pid;
        ds_fn = proc->core.current_func_idx;
    }
#endif
    tv_scheduler* sched = worker->scheduler;
    assert(!(proc->main_thread_affinity && sched->main_worker
             && worker != sched->main_worker));
    proc->from_main_steal = 0;
    tv_ps_dispatch(&proc->packed_state);
    proc->core.timeslice = TV_DEFAULT_QUANTUM;
    proc->core.safepoint_counter = TV_GC_STEP_INTERVAL;
    proc->core.current_worker = (struct tv_worker*)worker;
    proc->core.scheduler = (struct tv_scheduler*)sched;
    proc->current_worker_id = (uint16_t)worker->id;

    worker->in_inline_run = 1;
    release_placement(sched, proc);
    worker->running = proc;
    uint16_t site = proc->spawn_func_idx;          /* read before the run (steal_profile_note) */
    tv_gc_pace_if_due(&proc->core);                /* a collection a receive made due */
    int status = TV_CORE_RUN(&proc->core);
    flush_live_credit(worker);
    worker->running = NULL;
    worker->in_inline_run = 0;
#ifdef TV_IO_DRAIN_STATS
    if (collect_stats) tv_ds_note_run(worker, ds_t0, tv_now_ns(), ds_pid, ds_fn);
#endif
    steal_profile_note(sched, site, status);
        if (TV_UNLIKELY(status != TV_BLOCKED)) tiny_profile_note(sched, site, proc, status);

    switch (status) {
    case TV_PREEMPT: {
        tv_ps_preempt(&proc->packed_state);
        tv_scheduler_push_local(worker, proc);
        break;
    }
    case TV_BLOCKED:
        break;
    default: {
        handle_completion(proc, status);
        tv_runtime* rt_w = (tv_runtime*)sched->runtime;
        uint32_t prev_live = atomic_fetch_sub_explicit(
            &rt_w->live_count, 1, memory_order_release);
        if ((prev_live == 1 || atomic_load_explicit(&rt_w->root_done, memory_order_acquire)) && sched->main_worker)
            tv_worker_wake(sched->main_worker);
        break;
    }
    }
}

void tv_scheduler_init(tv_scheduler* sched, struct tv_runtime* rt,
                        uint32_t num_workers) {
    tv_san_init();
    sched->runtime = rt;
    sched->num_workers = num_workers;
    sched->main_worker = NULL;
    sched->workers_joined = 0;
    sched->io_sites = TV_CALLOC((UINT16_MAX + 1u) / TV_SITES_PER_WORD, sizeof *sched->io_sites);
    if (!sched->io_sites) abort();
    sched->tiny_profile = TV_CALLOC(TV_STEAL_PROFILE_SIZE, 1);
    if (!sched->tiny_profile) { fprintf(stderr, "FATAL: tv_scheduler_init: calloc failed\n"); abort(); }
    atomic_store_explicit(&sched->export_credits, 0, memory_order_relaxed);
    atomic_store_explicit(&sched->shutdown, 0, memory_order_relaxed);
    atomic_store_explicit(&sched->parked_count, 0, memory_order_relaxed);
    atomic_store_explicit(&sched->wake_idx, 0, memory_order_relaxed);

    atomic_store_explicit(&sched->spinning_count, 0, memory_order_relaxed);
    sched->max_spinners = num_workers > 1 ? num_workers / 2 : 0;
    atomic_store_explicit(&sched->work_epoch, 0, memory_order_relaxed);

    atomic_store_explicit(&sched->recycle_head, NULL, memory_order_relaxed);
    atomic_store_explicit(&sched->recycle_count, 0, memory_order_relaxed);

    sched->global_head = NULL;
    sched->global_tail = NULL;
    sched->global_count = 0;
    tv_mutex_init(&sched->global_mutex);

    tv_mutex_init(&sched->init_mutex);
    tv_cond_init(&sched->init_cond);
    atomic_store_explicit(&sched->init_pending, num_workers,
                           memory_order_relaxed);
    atomic_store_explicit(&sched->workers_started, 0, memory_order_relaxed);

    size_t alloc_size = (num_workers * sizeof(tv_worker) + 63) & ~(size_t)63;
    sched->workers = TV_ALIGNED_ALLOC(64, alloc_size);
    if (!sched->workers) {
        fprintf(stderr, "FATAL: tv_scheduler_init: aligned_alloc failed\n");
        abort();
    }
    memset(sched->workers, 0, alloc_size);

    for (uint32_t i = 0; i < num_workers; i++) {
        tv_worker* w = &sched->workers[i];
        w->id = i;
        w->scheduler = sched;
        atomic_store_explicit(&w->runnext, NULL, memory_order_relaxed);
        atomic_store_explicit(&w->inject_head, NULL, memory_order_relaxed);
        atomic_store_explicit(&w->park_word, TV_PARK_AWAKE, memory_order_relaxed);
        w->process_cache = NULL;
        w->cache_spare = NULL;
        w->cache_count = 0;
        w->seed = (uint64_t)(i + 1) * 0x9E3779B97F4A7C15ULL;

        tv_deque_init(&w->local_deque, TV_LOCAL_QUEUE_BOUND);

        atomic_store_explicit(&w->io_ready, 0, memory_order_relaxed);
        atomic_store_explicit(&w->io_init_failed, 0, memory_order_relaxed);
    }

#ifdef TV_SCHED_INSTRUMENT
    {
        tv_sched_inst* inst = (tv_sched_inst*)TV_CALLOC(1, sizeof(tv_sched_inst));
        if (inst) tv_si_init(inst, num_workers);
        if (inst && !inst->rings) { TV_FREE(inst); inst = NULL; }
        sched->si_inst = inst;
        for (uint32_t i = 0; i < num_workers; i++) {
            sched->workers[i].si_ring_idx = i;
        }
    }
#endif
}

void tv_scheduler_start_workers(tv_scheduler* sched) {
    uint32_t num_workers = sched->num_workers;
    uint32_t unstarted = TV_WORKERS_NONE;
    if (!atomic_compare_exchange_strong_explicit(&sched->workers_started, &unstarted, TV_WORKERS_STARTING,
                                                 memory_order_acq_rel, memory_order_acquire))
        return;
    uint32_t spawned = 0;
    for (uint32_t i = 0; i < num_workers; i++) {
        int rc = tv_thread_create(&sched->workers[i].thread,
                                  worker_thread, &sched->workers[i], 0);
        if (rc != 0) {
            fprintf(stderr,
                    "FATAL: tv_scheduler_init: thread create for worker %u "
                    "failed: %s (errno=%d)\n",
                    i, strerror(rc), rc);
            atomic_store_explicit(&sched->shutdown, 1, memory_order_release);
            uint32_t unspawned = num_workers - spawned;
            if (unspawned > 0) {
                atomic_fetch_sub_explicit(&sched->init_pending, unspawned,
                                            memory_order_acq_rel);
            }
            tv_mutex_lock(&sched->init_mutex);
            while (atomic_load_explicit(&sched->init_pending,
                                         memory_order_acquire) != 0) {
                tv_cond_wait(&sched->init_cond, &sched->init_mutex);
            }
            tv_mutex_unlock(&sched->init_mutex);
            for (uint32_t j = 0; j < spawned; j++) {
                if (atomic_load_explicit(&sched->workers[j].io_ready,
                                          memory_order_acquire)) {
                    tv_worker_wake(&sched->workers[j]);
                }
            }
            for (uint32_t j = 0; j < spawned; j++) {
                tv_thread_join(sched->workers[j].thread, NULL);
            }
            exit(1);
        }
        spawned++;
    }

    tv_mutex_lock(&sched->init_mutex);
    while (atomic_load_explicit(&sched->init_pending,
                                 memory_order_acquire) != 0) {
        tv_cond_wait(&sched->init_cond, &sched->init_mutex);
    }
    tv_mutex_unlock(&sched->init_mutex);

    for (uint32_t i = 0; i < num_workers; i++) {
        tv_worker* w = &sched->workers[i];
        if (atomic_load_explicit(&w->io_init_failed,
                                  memory_order_acquire)) {
            fprintf(stderr, "FATAL: worker %u IO backend init failed\n", i);
            exit(1);
        }
    }

    tv_cond_destroy(&sched->init_cond);
    tv_mutex_destroy(&sched->init_mutex);
    atomic_store_explicit(&sched->workers_started, TV_WORKERS_STARTED, memory_order_release);
}

static void tv_scheduler_quiesce_workers(tv_scheduler* sched) {
    if (sched->workers_joined) return;
    uint32_t state = TV_WORKERS_NONE;
    if (!atomic_compare_exchange_strong_explicit(&sched->workers_started, &state, TV_WORKERS_CLOSED,
                                                 memory_order_acq_rel, memory_order_acquire)) {
        while (state == TV_WORKERS_STARTING) {
            tv_thread_yield();
            state = atomic_load_explicit(&sched->workers_started, memory_order_acquire);
        }
    }
    if (state == TV_WORKERS_STARTED) {
        atomic_store_explicit(&sched->shutdown, 1, memory_order_release);
        for (uint32_t i = 0; i < sched->num_workers; i++)
            tv_worker_wake(&sched->workers[i]);
        for (uint32_t i = 0; i < sched->num_workers; i++)
            tv_thread_join(sched->workers[i].thread, NULL);
    }
    sched->workers_joined = 1;
}

static void finalize_forget(tv_pid_table* pt, struct tv_process* p) {
    tv_pid_table_forget(pt, p);
    tv_process_finalize_struct(NULL, NULL, p, NULL);
}

static void finalize_drain_deque(tv_pid_table* pt, tv_deque* dq) {
    struct tv_process* p;
    while ((p = tv_deque_pop(dq)) != NULL)
        finalize_forget(pt, p);
}

static void finalize_drain_inbox(tv_pid_table* pt, tv_worker* w) {
    struct tv_process* chain = atomic_exchange_explicit(
        &w->inject_head, NULL, memory_order_acquire);
    while (chain) {
        struct tv_process* next = chain->sched_next;
        finalize_forget(pt, chain);
        chain = next;
    }
}

void tv_scheduler_destroy(tv_scheduler* sched) {
    tv_scheduler_quiesce_workers(sched);

#ifdef TV_SCHED_INSTRUMENT
    if (sched->si_inst) {
        tv_si_flush(sched->si_inst);
        tv_si_destroy(sched->si_inst);
        TV_FREE(sched->si_inst);
        sched->si_inst = NULL;
    }
#endif

    if (atomic_load_explicit(&sched->workers_started, memory_order_acquire) != TV_WORKERS_STARTED) {
        tv_cond_destroy(&sched->init_cond);
        tv_mutex_destroy(&sched->init_mutex);
    }

    tv_tl_select_cache_drain();

    tv_pid_table* pt = sched->runtime
        ? &((tv_runtime*)sched->runtime)->pid_table : NULL;

    {
        struct tv_process* p = atomic_load_explicit(&sched->recycle_head,
                                                     memory_order_acquire);
        while (p) {
            struct tv_process* next = p->sched_next;
            finalize_forget(pt, p);
            p = next;
        }
        atomic_store_explicit(&sched->recycle_head, NULL, memory_order_relaxed);
    }

    {
        struct tv_process* p = sched->global_head;
        while (p) {
            struct tv_process* next = p->sched_next;
            finalize_forget(pt, p);
            p = next;
        }
        sched->global_head = NULL;
        sched->global_tail = NULL;
        sched->global_count = 0;
    }

    for (uint32_t i = 0; i < sched->num_workers; i++) {
        tv_worker* w = &sched->workers[i];
        {
            struct tv_process* rn = atomic_load_explicit(&w->runnext,
                                                          memory_order_relaxed);
            if (rn) {
                finalize_forget(pt, rn);
                atomic_store_explicit(&w->runnext, NULL, memory_order_relaxed);
            }
        }
#if TV_IO_HAS_URING
        if (w->io_hot_proc) {
            struct tv_process* hp = w->io_hot_proc;
            finalize_forget(pt, hp);
            w->io_hot_proc = NULL;
        }
#endif
        while (w->process_cache) {
            struct tv_process* p = w->process_cache;
            w->process_cache = p->sched_next;
            finalize_forget(pt, p);
        }
        while (w->cache_spare) {
            struct tv_process* p = w->cache_spare;
            w->cache_spare = p->sched_next;
            finalize_forget(pt, p);
        }
        finalize_drain_inbox(pt, w);
        finalize_drain_deque(pt, &w->local_deque);
        tv_deque_destroy(&w->local_deque);
        if (atomic_load_explicit(&sched->workers_started, memory_order_acquire) == TV_WORKERS_STARTED)
            tv_io_backend_destroy(&w->io);
    }
    TV_FREE(sched->workers);
    tv_mutex_destroy(&sched->global_mutex);
    TV_FREE(sched->io_sites);
    sched->io_sites = NULL;
    TV_FREE(sched->tiny_profile);
    sched->tiny_profile = NULL;
}

static inline bool handoff_others_waiting(tv_worker* worker, tv_scheduler* sched) {
    int64_t b = atomic_load_explicit(&worker->local_deque.bottom, memory_order_relaxed);
    int64_t t = atomic_load_explicit(&worker->local_deque.top, memory_order_relaxed);
    if (b - t > 0) return true;
    if (atomic_load_explicit(&worker->inject_head, memory_order_relaxed)) return true;
    return atomic_load_explicit(&sched->global_count, memory_order_relaxed) != 0;
}

/* the worker with this id: a worker thread, or the main worker (its id is num_workers) */
static inline tv_worker* worker_by_id(tv_scheduler* sched, uint16_t id) {
    if (sched->main_worker && id == sched->main_worker->id) return sched->main_worker;
    return id < sched->num_workers ? &sched->workers[id] : NULL;
}

static inline int workers_needed(tv_scheduler* sched);

static int placement_enabled(void) {
    static _Atomic int cached_place_by_load = -1;
    int place_by_load = atomic_load_explicit(&cached_place_by_load, memory_order_relaxed);
    if (place_by_load < 0) {
        place_by_load = tv_env_int("TV_PLACE_BY_LOAD", 1) != 0;
        atomic_store_explicit(&cached_place_by_load, place_by_load, memory_order_relaxed);
    }
    return place_by_load;
}

/* Account for a placement until dispatch, including a parked receiver that
 * is about to start serving its next connection. */
static tv_worker* place_by_load(tv_worker* worker, struct tv_process* proc, bool timer_only) {
    tv_scheduler* sched = worker->scheduler;
    if (worker == sched->main_worker) workers_needed(sched);   /* a worker in a drain proves they run */
    /* Socket handlers prefer their caller when loads tie. For timers, a
     * busy spawner would lose nearly every comparison, effectively leaving
     * just one random choice. Sample two distinct queues in that case. */
    uint64_t x = worker->place_rng ? worker->place_rng : ((uint64_t)worker->id + 1) * 0x9E3779B97F4A7C15ull;
    xorshift64(&x);
    worker->place_rng = x;
    uint32_t nthreads = sched->num_workers + (sched->main_worker ? 1u : 0u);
    uint32_t pick = (uint32_t)(x % nthreads);
    tv_worker* other = (pick < sched->num_workers) ? &sched->workers[pick] : sched->main_worker;
    tv_worker* best = worker;
    if (timer_only && nthreads > 1) {
        uint32_t second = (uint32_t)(x >> 32) % (nthreads - 1);
        if (second >= pick) ++second;
        best = worker_by_id(sched, (uint16_t)second);
    }
    if (other && other != best && sched_load(other) < sched_load(best)) best = other;
    proc->placed_by_load = 1;
    proc->placed_worker_id = (uint16_t)best->id;
    atomic_fetch_add_explicit(&best->placed_pending, 1, memory_order_relaxed);
    return best;
}

bool tv_scheduler_handoff_local(tv_worker* worker, struct tv_process* proc) {
    tv_scheduler* sched = worker->scheduler;

    if (proc->main_thread_affinity && worker != sched->main_worker) {
        tv_scheduler_submit(sched, proc);
        return false;
    }

    /* A serving process (the owner of a shared structure, SHARED_SPAWN) goes back to the
     * worker it last ran on, and a process it wakes (a sender it drained) goes back to its
     * own. On the waker's queue the owner would hop across its senders' threads, or the
     * senders would all converge onto the owner's thread. */
    if (proc->serve || (worker->running && worker->running->serve)) {
        tv_worker* home = worker_by_id(sched, proc->current_worker_id);
        if (home && home != worker) {
            tv_scheduler_submit_to_worker(home, proc);
            return false;
        }
    } else if (worker->running && worker->running->accepting &&
               !proc->main_thread_affinity && sched->num_workers &&
               (proc->has_chan_arg || (tv_scheduler_io_site(sched, proc->spawn_func_idx) & TV_SITE_SOCKET)) &&
               placement_enabled()) {
        /* A pre-spawned pool can be asleep on its channel before any member
         * submits socket I/O. Spread the accept loop's handoffs now, before
         * each receiver registers its socket wait on the current thread. */
        tv_worker* best = place_by_load(worker, proc, false);
        if (best != worker) {
            tv_scheduler_submit_to_worker(best, proc);
            return false;
        }
    }
    /* Until workers start, a local ping-pong can skip a deque push and pop.
     * Only the outer main dispatch consumes this slot. Never fill it from
     * an inline completion, nested spawn, or an active I/O workload. */
    if (worker == sched->main_worker && worker->running && !worker->in_inline_run
            && !worker->spawn_nested && local_empty(worker)
            && atomic_load_explicit(&sched->workers_started, memory_order_relaxed) == TV_WORKERS_NONE
            && !atomic_load_explicit(&worker->io.pending_io_count, memory_order_relaxed)
            && !atomic_load_explicit(&worker->runnext, memory_order_relaxed)) {
        atomic_store_explicit(&worker->runnext, proc, memory_order_relaxed);
        return false;
    }
    return tv_scheduler_run_next(worker, proc);
}

bool tv_scheduler_send_home(tv_worker* worker, struct tv_process* proc) {
    tv_scheduler* sched = worker->scheduler;

    if (proc->main_thread_affinity && worker != sched->main_worker) {
        tv_scheduler_submit(sched, proc);
        return false;
    }
    tv_worker* home = worker_by_id(sched, proc->current_worker_id);
    if (home && home != worker) {
        tv_scheduler_submit_to_worker(home, proc);
        return false;
    }
    if (worker == sched->main_worker) {
        tv_deque_push(&worker->local_deque, proc);
        return false;
    }
    tv_scheduler_push_local(worker, proc);
    return true;
}

bool tv_scheduler_run_next(tv_worker* worker, struct tv_process* proc) {
    tv_scheduler* sched = worker->scheduler;

    if (proc->main_thread_affinity && worker != sched->main_worker) {
        tv_scheduler_submit(sched, proc);
        return false;
    }

    if (worker == sched->main_worker) {
        tv_deque_push(&worker->local_deque, proc);
        return false;
    }

    if (worker->runnext_streak >= TV_RUNNEXT_CAP && handoff_others_waiting(worker, sched)) {
        tv_scheduler_push_local(worker, proc);
        worker->fair_tick = TV_FAIR_INTERVAL;
    } else {
        struct tv_process* old = atomic_exchange_explicit(
            &worker->runnext, proc, memory_order_release);
        if (old) {
            tv_scheduler_push_local(worker, old);
        }
    }

    int64_t b = atomic_load_explicit(&worker->local_deque.bottom,
                                      memory_order_relaxed);
    int64_t t = atomic_load_explicit(&worker->local_deque.top,
                                      memory_order_relaxed);
    return (b - t) > 0;
}

void tv_scheduler_notify_work(tv_scheduler* sched) {
    atomic_fetch_add_explicit(&sched->work_epoch, 1, memory_order_relaxed);
    unpark_one(sched);
}

static void tv_scheduler_signal_epoch(tv_scheduler* sched) {
    atomic_fetch_add_explicit(&sched->work_epoch, 1, memory_order_relaxed);
    atomic_thread_fence(memory_order_seq_cst);
    uint32_t spinners = atomic_load_explicit(&sched->spinning_count,
                                              memory_order_relaxed);
    if (spinners == 0)
        unpark_one(sched);
}

/* The worker threads start the first time work is offered to one. A program whose children all
 * run on their spawner never starts them. Returns 1 when this call started them. */
static inline int workers_needed(tv_scheduler* sched) {
    if (!TV_UNLIKELY(!atomic_load_explicit(&sched->workers_started, memory_order_relaxed))) return 0;
    if (sched->num_workers == 0) return 0;
    tv_scheduler_start_workers(sched);
    return 1;
}

void tv_scheduler_submit(tv_scheduler* sched, struct tv_process* proc) {
    if (!sched) return;
    TV_DBG_HOT("[DBG][sched] submit pid=%u state=%u\n",
            proc->pid,
            ps_state(tv_ps_load(&proc->packed_state)));

    tv_worker* mw = sched->main_worker;
    if (proc->main_thread_affinity && mw) {
        struct tv_process* old = atomic_load_explicit(
            &mw->inject_head, memory_order_relaxed);
        do {
            proc->sched_next = old;
        } while (!atomic_compare_exchange_weak_explicit(
            &mw->inject_head, &old, proc,
            memory_order_release, memory_order_relaxed));
        tv_worker_wake(mw);
        return;
    }

    /* the global queue is the workers' to take from: a process sent there needs them running */
    workers_needed(sched);

    proc->sched_next = NULL;
    tv_mutex_lock(&sched->global_mutex);
    if (sched->global_tail) {
        sched->global_tail->sched_next = proc;
    } else {
        sched->global_head = proc;
    }
    sched->global_tail = proc;
    sched->global_count++;
    tv_mutex_unlock(&sched->global_mutex);

    atomic_fetch_add_explicit(&sched->work_epoch, 1, memory_order_relaxed);
    unpark_one(sched);

    if (sched->num_workers == 0 && mw &&
        atomic_load_explicit(&mw->park_word,
                              memory_order_seq_cst) == TV_PARK_PARKED) {
        tv_worker_wake(mw);
    }
}


static int spawn_tunable(const char* name, int dflt, _Atomic int* cache) {
    int v = atomic_load_explicit(cache, memory_order_relaxed);
    if (v < 0) {
        v = tv_env_int(name, dflt);
        if (v < 1) v = dflt;
        atomic_store_explicit(cache, v, memory_order_relaxed);
    }
    return v;
}

static void spawn_run_nested(tv_worker* worker, struct tv_process* proc) {
    tv_scheduler* sched = worker->scheduler;
    struct tv_process* outer = worker->running;
    proc->from_main_steal = 0;
    tv_ps_dispatch(&proc->packed_state);
    proc->core.timeslice = TV_DEFAULT_QUANTUM;
    proc->core.safepoint_counter = TV_GC_STEP_INTERVAL;
    proc->core.current_worker = (struct tv_worker*)worker;
    proc->core.scheduler = (struct tv_scheduler*)sched;
    proc->current_worker_id = (uint16_t)worker->id;

    worker->spawn_nested = 1;
    release_placement(sched, proc);
    worker->running = proc;
    uint16_t site = proc->spawn_func_idx;
    tv_gc_pace_if_due(&proc->core);
    int status = TV_CORE_RUN(&proc->core);
    worker->running = outer;
    worker->spawn_nested = 0;
    steal_profile_note(sched, site, status);
        if (TV_UNLIKELY(status != TV_BLOCKED)) tiny_profile_note(sched, site, proc, status);

    switch (status) {
    case TV_PREEMPT:
        tv_ps_preempt(&proc->packed_state);
        tv_scheduler_push_local(worker, proc);
        break;
    case TV_BLOCKED:
        break;
    default: {
        handle_completion(proc, status);
        tv_runtime* rt_w = (tv_runtime*)sched->runtime;
        /* Only a completed nested run can donate its count. Programs
         * with pointer globals need exact counts for the sharing guard. */
        if (outer && !worker->live_credit && !rt_w->program->n_ptr_globals && !TV_SAN_ON)
            worker->live_credit = 1;
        else
            atomic_fetch_sub_explicit(&rt_w->live_count, 1, memory_order_release);
        break;
    }
    }
}

/* The spawner's own queue takes the child. A worker that is awake steals it from there; one is
 * woken each time the queue grows by another TV_SPAWN_WAKE_DEPTH; at TV_SPAWN_INLINE_BOUND the
 * spawner runs the child itself, so a spawn storm holds at most that many queued children. */
static inline int spawn_can_nest(tv_worker* worker, struct tv_process* proc) {
    tv_scheduler* sched = worker->scheduler;
    return !worker->spawn_nested && !worker->in_inline_run && !TV_UNLIKELY(TV_SAN_ON)
        && !(proc->main_thread_affinity && sched->main_worker && worker != sched->main_worker);
}

/* main's queue this deep in children worth moving is open to every worker without a credit */
#define TV_MAIN_OPEN_DEPTH 32
static int spawn_queue_or_run(tv_worker* worker, struct tv_process* proc, int mint, int wake, int movable) {
    static _Atomic int c_bound = -1;
    int bound = spawn_tunable("TV_SPAWN_INLINE_BOUND", 256, &c_bound);
    tv_scheduler* sched = worker->scheduler;
    int64_t b = atomic_load_explicit(&worker->local_deque.bottom, memory_order_relaxed);
    int64_t t = atomic_load_explicit(&worker->local_deque.top, memory_order_relaxed);
    int64_t depth = b - t;
    if (depth >= bound && spawn_can_nest(worker, proc)) {
        /* a full queue is surplus by proof: every thief may take from it, and one more is woken */
        if (movable) {
            if (worker == sched->main_worker)
                while (tv_export_credits_mint(sched)) { }
            tv_scheduler_signal_epoch(sched);
        }
        spawn_run_nested(worker, proc);
        return 1;
    }
    if (depth >= bound) return 0;
    TV_SI(proc->si_enqueue_ts = tv_now_ns());
    tv_deque_push(&worker->local_deque, proc);
    for (int k = 0; k < mint; k++) if (!tv_export_credits_mint(sched)) break;
    if (movable) {
        worker->moved_queued = 1;
        if (worker == sched->main_worker && depth + 1 >= TV_MAIN_OPEN_DEPTH
                && !atomic_load_explicit(&sched->main_backlog_open, memory_order_relaxed))
            atomic_store_explicit(&sched->main_backlog_open, 1, memory_order_relaxed);
    }
    if (wake && depth + 1 >= wake) tv_scheduler_signal_epoch(sched);
    return 1;
}

void tv_scheduler_submit_local_spawn(tv_worker* worker,
                                      struct tv_process* proc) {
    tv_scheduler* sched = worker->scheduler;
    if (TV_UNLIKELY(TV_SAN_ON)) workers_needed(sched);

    /* The first socket or timer wait chooses the worker that handles its
     * completion. Place known sites before the tiny and queue-depth rules,
     * even if a short probe finished without waiting or a channel is passed. */
    unsigned io = tv_scheduler_io_site(sched, proc->spawn_func_idx);
    if (placement_enabled() && sched->num_workers > 0 &&
            (io || (worker->in_inline_run && !proc->has_chan_arg))) {
        tv_worker* best = place_by_load(worker, proc, io == TV_SITE_TIMER);
        if (best != worker) {
            tv_scheduler_submit_to_worker(best, proc);
        } else {
#ifdef TV_PLACED_KEEP_LOCAL
            /* no bound check: the batch it moves would undo the placement */
            tv_deque_push(&worker->local_deque, proc);
#else
            tv_scheduler_push_local(worker, proc);
#endif
        }
        return;
    }

    /* A site whose children end within one safepoint step costs less to run than to move: the
     * spawner runs the child now, on the struct it just built. So does the first child of a site
     * never seen: its one run, to its end, its first block or its quantum, tells which kind the
     * site is before anything is queued or any thread is asked for. */
    if ((spawn_site_tiny(sched, proc) || spawn_site_unseen(sched, proc)) && spawn_can_nest(worker, proc)) {
        spawn_run_nested(worker, proc);
        return;
    }

    if (worker == sched->main_worker) {
        int good = steal_profile_good(sched, proc);
        int fresh = (good || !proc->has_chan_arg) ? workers_needed(sched) : 0;
        int idle = fresh
                || atomic_load_explicit(&sched->parked_count, memory_order_relaxed) > 0
                || atomic_load_explicit(&sched->spinning_count, memory_order_relaxed) > 0;
        if (!proc->has_chan_arg && !good) {
            /* A site not yet known to compute, or known to block at once: a parked worker takes
             * the child directly. At startup this spreads a program's long-lived loops (accept
             * loops) over the threads. */
            if (atomic_load_explicit(&sched->parked_count, memory_order_relaxed) > 0
                    && (worker->spawn_burst_count < sched->num_workers
                        || atomic_load_explicit(&sched->global_count, memory_order_relaxed) == 0)) {
                uint32_t start = atomic_fetch_add_explicit(&sched->wake_idx, 1, memory_order_relaxed);
                for (uint32_t k = 0; k < sched->num_workers; k++) {
                    tv_worker* cand = &sched->workers[(start + k) % sched->num_workers];
                    if (atomic_load_explicit(&cand->park_word, memory_order_seq_cst) == TV_PARK_PARKED) {
                        worker->spawn_burst_count++;
                        tv_scheduler_submit_to_worker(cand, proc);
                        return;
                    }
                }
            }
            worker->spawn_burst_count++;
        }
        /* A child of a site not known to compute, spawned while a worker has nothing to do, is
         * offered to that worker with its whole price paid: the credit the take costs and the
         * two a first run that blocks costs. The gate stays where it was, and the next such
         * child is offered the same way. */
        int offer = !good && idle && !proc->has_chan_arg;
        if (spawn_queue_or_run(worker, proc, good ? 1 : offer ? 3 : 0, (good || offer) ? 1 : 0, good))
            return;
        tv_deque_push(&worker->local_deque, proc);
        int64_t b = atomic_load_explicit(&worker->local_deque.bottom,
                                          memory_order_relaxed);
        int64_t t = atomic_load_explicit(&worker->local_deque.top,
                                          memory_order_relaxed);
        int64_t depth = b - t;
        if (depth >= TV_SPAWN_BATCH_SIZE)
            move_batch_to_global(worker, depth / 2, false);
        return;
    }

    if (spawn_queue_or_run(worker, proc, 0, 2, 0)) return;
    tv_scheduler_push_local(worker, proc);

    int64_t b = atomic_load_explicit(&worker->local_deque.bottom,
                                      memory_order_relaxed);
    int64_t t = atomic_load_explicit(&worker->local_deque.top,
                                      memory_order_relaxed);
    if (b - t > 1) {
        atomic_fetch_add_explicit(&worker->scheduler->work_epoch, 1,
                                   memory_order_relaxed);
        unpark_one(worker->scheduler);
    }
}

void tv_scheduler_submit_to_worker(tv_worker* target, struct tv_process* proc) {
    TV_DBG_HOT("[DBG][sched] submit_to_worker target=%u pid=%u\n", target->id, proc->pid);
    {
        /* a worker's inbox is read by that worker alone: it has to be running */
        tv_scheduler* ts = target->scheduler;
        if (ts && ts->main_worker && target != ts->main_worker) workers_needed(ts);
    }

    struct tv_process* old = atomic_load_explicit(
        &target->inject_head, memory_order_relaxed);
    do {
        proc->sched_next = old;
    } while (!atomic_compare_exchange_weak_explicit(
        &target->inject_head, &old, proc,
        memory_order_seq_cst, memory_order_seq_cst));

    if (atomic_load_explicit(&target->park_word, memory_order_seq_cst) == TV_PARK_PARKED) {
        tv_worker_wake(target);
    }
}

static struct tv_process* main_take_inbox(tv_worker* mw) {
    struct tv_process* chain = atomic_exchange_explicit(
        &mw->inject_head, NULL, memory_order_acquire);
    if (!chain) return NULL;
    assert(chain->sched_next != chain);
    struct tv_process* rev = NULL;
    while (chain) {
        struct tv_process* next = chain->sched_next;
        chain->sched_next = rev;
        rev = chain;
        chain = next;
    }
    struct tv_process* chosen = rev;
    for (struct tv_process* prev = rev; prev->sched_next; prev = prev->sched_next) {
        if (prev->sched_next->main_thread_affinity) {
            chosen = prev->sched_next;
            prev->sched_next = chosen->sched_next;
            break;
        }
    }
    if (chosen == rev) rev = rev->sched_next;
    chosen->sched_next = NULL;
    while (rev) {
        struct tv_process* next = rev->sched_next;
        rev->sched_next = NULL;
        tv_deque_push(&mw->local_deque, rev);
        rev = next;
    }
    return chosen;
}

static struct tv_process* main_recover(tv_worker* mw) {
    struct tv_process* taken = NULL;
    if (atomic_load_explicit(&mw->inject_head, memory_order_relaxed))
        taken = main_take_inbox(mw);
#if TV_IO_HAS_URING
    struct tv_process* hot = mw->io_hot_proc;
    if (hot) {
        mw->io_hot_proc = NULL;
        if (taken && taken->main_thread_affinity) {
            tv_deque_push(&mw->local_deque, hot);
            return taken;
        }
        if (taken) tv_deque_push(&mw->local_deque, taken);
        return hot;
    }
#endif
    return taken;
}

/* main just spent a run on real work (preempted, or ended after more than one safepoint step)
 * and more waits on its queue: the workers are needed, and that queue is theirs to take from. */
__attribute__((cold, noinline)) static void main_after_work(tv_scheduler* sched, tv_worker* mw,
                                                           const struct tv_process* proc, int status) {
    if (sched->num_workers == 0) return;
    if (status != TV_PREEMPT && proc->core.timeslice == TV_DEFAULT_QUANTUM) return;
    int64_t qb = atomic_load_explicit(&mw->local_deque.bottom, memory_order_relaxed);
    int64_t qt = atomic_load_explicit(&mw->local_deque.top, memory_order_relaxed);
    int64_t backlog = qb - qt;
    if (backlog <= 0) return;
    if (!workers_needed(sched) && mw->moved_queued) return;
    mw->moved_queued = 1;
    for (int64_t k = 0; k < backlog && k < (int64_t)sched->num_workers; k++)
        if (!tv_export_credits_mint(sched)) break;
    tv_scheduler_signal_epoch(sched);
}

/* main is about to spend a run on a process that computes while children worth moving wait
 * behind it: that backlog is open to the workers */
__attribute__((cold, noinline)) static void main_open_backlog(tv_scheduler* sched, tv_worker* mw, struct tv_process* proc) {
    int64_t qb = atomic_load_explicit(&mw->local_deque.bottom, memory_order_relaxed);
    int64_t qt = atomic_load_explicit(&mw->local_deque.top, memory_order_relaxed);
    int64_t backlog = qb - qt;
    if (backlog <= 0) {
        mw->moved_queued = 0;
        atomic_store_explicit(&sched->main_backlog_open, 0, memory_order_relaxed);
        return;
    }
    if (sched->num_workers == 0 || !steal_profile_good(sched, proc)) return;
    if (backlog >= TV_MAIN_OPEN_DEPTH
            && !atomic_load_explicit(&sched->main_backlog_open, memory_order_relaxed))
        atomic_store_explicit(&sched->main_backlog_open, 1, memory_order_relaxed);
    for (int64_t k = 0; k < backlog && k < (int64_t)sched->num_workers; k++)
        if (!tv_export_credits_mint(sched)) break;
    tv_scheduler_signal_epoch(sched);
}

#ifdef TV_TESTING
static void san_grace(tv_scheduler* sched, tv_worker* mw, tv_runtime* rt) {
    unsigned long us = tv_san_delay_us();
    if (!us || atomic_load_explicit(&rt->live_count, memory_order_acquire) == 0) return;
    int64_t b = atomic_load_explicit(&mw->local_deque.bottom, memory_order_relaxed);
    int64_t t = atomic_load_explicit(&mw->local_deque.top, memory_order_relaxed);
    if (b > t) move_batch_to_global(mw, b - t, true);
    tv_scheduler_notify_work(sched);
    tv_sleep_us(us);
}
#endif

void tv_scheduler_wait(tv_scheduler* sched) {
    tv_runtime* rt = (tv_runtime*)sched->runtime;
    tv_process* root = rt->root_process;

    tv_worker main_w;
    memset(&main_w, 0, sizeof(main_w));
    main_w.id = sched->num_workers;
    main_w.scheduler = sched;
    main_w.stack_limit = tv_thread_stack_limit();
    atomic_store_explicit(&main_w.inject_head, NULL, memory_order_relaxed);
    atomic_store_explicit(&main_w.park_word, TV_PARK_AWAKE, memory_order_relaxed);
    main_w.process_cache = NULL;
    main_w.cache_spare = NULL;
    main_w.cache_count = 0;
    main_w.spawn_burst_count = 0;
    tv_deque_init(&main_w.local_deque, 64);
    if (tv_io_backend_init(&main_w.io, main_w.id) != 0) {
        fprintf(stderr,
                "FATAL: tv_scheduler_wait: main_worker IO backend init failed\n");
        exit(1);
    }

    sched->main_worker = &main_w;
#ifdef TV_SCHED_INSTRUMENT
    main_w.si_ring_idx = sched->num_workers;
#endif

    tv_process* proc = root;
    for (;;) {
        while (!proc) {
            main_w.spawn_burst_count = 0;

            proc = main_recover(&main_w);
            if (proc) break;

            if (++main_w.fair_tick >= TV_FAIR_INTERVAL) {
                main_w.fair_tick = 0;
                proc = tv_deque_steal(&main_w.local_deque);
                if (!proc) proc = tv_global_pop(sched);
                if (proc) break;
            }

            proc = tv_scheduler_main_take(&main_w);
            if (proc) break;

            proc = tv_global_pop(sched);
            if (proc) break;

            if (atomic_load_explicit(&rt->live_count,
                                      memory_order_acquire) == 0
                || atomic_load_explicit(&rt->root_done, memory_order_acquire)) {
                goto done;                      /* nothing left, or main returned */
            }

            park(&main_w);
        }

        if (atomic_load_explicit(&rt->root_done, memory_order_acquire)) {
            /* main returned while this worker still had a process in hand (a child that never
             * stops, with nothing else to run): hand it to the teardown's drain and end the run */
            tv_scheduler_push_local(&main_w, proc);
            goto done;
        }

        TV_DBG_HOT("[DBG][sched] main_w RUN pid=%u state=%u\n",
                proc->pid,
                ps_state(tv_ps_load(&proc->packed_state)));
        if (TV_UNLIKELY(main_w.moved_queued)) main_open_backlog(sched, &main_w, proc);
        tv_ps_dispatch(&proc->packed_state);
        proc->core.timeslice = TV_DEFAULT_QUANTUM;
        proc->core.safepoint_counter = TV_GC_STEP_INTERVAL;
        proc->core.current_worker = (struct tv_worker*)&main_w;
        proc->core.scheduler = (struct tv_scheduler*)sched;
        proc->current_worker_id = (uint16_t)main_w.id;

#ifdef TV_SCHED_INSTRUMENT
        {
            uint64_t mw_dispatch_ts = tv_now_ns();
            proc->si_dispatch_ts = mw_dispatch_ts;
            uint16_t mw_prev_worker = proc->si_last_worker_id;
            proc->si_schedule_count++;
            proc->si_last_worker_id = (uint16_t)main_w.id;

            if (sched->si_inst) {
                tv_sched_event ev = {0};
                ev.ts = mw_dispatch_ts;
                ev.ev_type = TV_SI_EV_DISPATCH;
                ev.worker_id = main_w.id;
                ev.pid = proc->pid;
                ev.data_u64_0 = mw_dispatch_ts;
                ev.data_u32_0 = proc->si_schedule_count;
                ev.data_u32_1 = mw_prev_worker;
                ev.data_u8_0 = proc->has_chan_arg;
                ev.data_u8_1 = proc->si_was_stolen;
                tv_si_ring_push(&sched->si_inst->rings[main_w.si_ring_idx], &ev);
            }
        }
#endif

        release_placement(sched, proc);
    main_w.running = proc;
    uint16_t site = proc->spawn_func_idx;          /* read before the run (steal_profile_note) */
    tv_gc_pace_if_due(&proc->core);                /* a collection a receive made due */
    int status = TV_CORE_RUN(&proc->core);
    flush_live_credit(&main_w);
    main_w.running = NULL;
        TV_DBG_HOT("[DBG][sched] main_w DONE pid=%u status=%d\n", proc->pid, status);

        /* Resolve the slot before preemption can rotate past it or main
         * can exit. A direct transfer counts as a normal fairness tick.
         * The slot is private to this thread, even when workers start. */
        tv_process* next = atomic_load_explicit(&main_w.runnext, memory_order_relaxed);
        if (next) {
            atomic_store_explicit(&main_w.runnext, NULL, memory_order_relaxed);
            if (status != TV_BLOCKED || !local_empty(&main_w)
                    || atomic_load_explicit(&sched->workers_started, memory_order_relaxed)
                    || atomic_load_explicit(&main_w.inject_head, memory_order_relaxed)
                    || atomic_load_explicit(&main_w.io.pending_io_count, memory_order_relaxed)
                    || main_w.fair_tick + 1 >= TV_FAIR_INTERVAL) {
                tv_deque_push(&main_w.local_deque, next);
                next = NULL;
            } else {
                main_w.spawn_burst_count = 0;
                main_w.fair_tick++;
            }
        }
        tv_io_flush(&main_w);

        if (tv_scheduler_main_drain_due(&main_w)) sched_drain(&main_w);
#if TV_IO_HAS_IOCP
        if (main_w.io.timer_n) tv_io_fire_timers(&main_w);
#endif

#ifdef TV_SCHED_INSTRUMENT
        if (sched->si_inst) {
            uint64_t mw_now = tv_now_ns();
            uint64_t mw_seg = (mw_now > proc->si_dispatch_ts)
                ? mw_now - proc->si_dispatch_ts : 0;
            proc->si_total_run_ns += mw_seg;

            uint8_t mw_outcome;
            switch (status) {
            case TV_PREEMPT: mw_outcome = TV_SI_OUTCOME_PREEMPT;   break;
            case TV_BLOCKED: mw_outcome = TV_SI_OUTCOME_BLOCKED;   break;
            case 0:          mw_outcome = TV_SI_OUTCOME_COMPLETED; break;
            default:         mw_outcome = TV_SI_OUTCOME_ERROR;     break;
            }

            tv_sched_event mev = {0};
            mev.ts = mw_now;
            mev.ev_type = TV_SI_EV_RUN_OUTCOME;
            mev.worker_id = main_w.id;
            mev.pid = proc->pid;
            mev.data_u64_0 = mw_seg;
            mev.data_u64_1 = (uint64_t)proc->si_channel_ops;
            mev.data_u8_0 = mw_outcome;
            tv_si_ring_push(&sched->si_inst->rings[main_w.si_ring_idx], &mev);

            if (status != TV_PREEMPT && status != TV_BLOCKED) {
                tv_sched_event eev = {0};
                eev.ts = mw_now;
                eev.ev_type = TV_SI_EV_PROC_EXIT;
                eev.worker_id = main_w.id;
                eev.pid = proc->pid;
                eev.data_u64_0 = proc->si_total_run_ns;
                eev.data_u32_0 = proc->si_schedule_count;
                eev.data_u8_0 = proc->si_was_stolen;
                tv_si_ring_push(&sched->si_inst->rings[main_w.si_ring_idx], &eev);
            }
        }
#endif

        steal_profile_note(sched, site, status);
        if (TV_UNLIKELY(status != TV_BLOCKED)) {
            tiny_profile_note(sched, site, proc, status);
            main_after_work(sched, &main_w, proc, status);
        }

        switch (status) {
        case TV_PREEMPT: {
            tv_ps_preempt(&proc->packed_state);

            struct tv_process* taken = main_recover(&main_w);

            /* Fairness tick: the main worker's rotation never re-enters the
               search where the global queue is drained, so global work would
               starve behind perpetually-preempting local work. Serve one global
               process every TV_FAIR_INTERVAL preempts. */
            if (!taken && ++main_w.fair_tick >= TV_FAIR_INTERVAL) {
                main_w.fair_tick = 0;
                taken = tv_global_pop(sched);
            }

            {
                int64_t ec_b = atomic_load_explicit(&main_w.local_deque.bottom,
                                                     memory_order_relaxed);
                int64_t ec_t = atomic_load_explicit(&main_w.local_deque.top,
                                                     memory_order_relaxed);
                if (ec_b - ec_t > 0 && tv_export_credits_mint(sched)
                    && atomic_load_explicit(&sched->parked_count,
                                            memory_order_relaxed) > 0) {
                    unpark_one(sched);
                }
            }

            if (taken) {
                tv_deque_push(&main_w.local_deque, proc);
                proc = taken;
                continue;
            }

            int64_t b = atomic_load_explicit(&main_w.local_deque.bottom,
                                              memory_order_relaxed);
            int64_t t = atomic_load_explicit(&main_w.local_deque.top,
                                              memory_order_relaxed);
            if (b - t > 0) {
                tv_deque_push(&main_w.local_deque, proc);
                proc = tv_deque_steal(&main_w.local_deque);
                if (!proc) {
                    proc = tv_deque_pop(&main_w.local_deque);
                }
            }
            continue;
        }

        case TV_BLOCKED:
            proc = next;
            continue;

        default:
            handle_completion(proc, status);
            atomic_fetch_sub_explicit(&rt->live_count, 1, memory_order_release);
            proc = NULL;
            continue;
        }
    }

done:
    TV_SAN_CHECK(san_grace(sched, &main_w, rt));
#ifdef TV_PROC_STATS
    sched->main_proc_cache_hit = main_w.proc_cache_hit;
    sched->main_proc_cache_miss = main_w.proc_cache_miss;
#endif
    /* the workers first: with main's return ending the program, children may still be
     * running on them and submitting to the pool; the pool goes once they have stopped */
    tv_scheduler_quiesce_workers(sched);
    {
        tv_runtime* rt_done = (tv_runtime*)sched->runtime;
        if (rt_done && rt_done->io_pool) {
            tv_io_pool_shutdown(rt_done->io_pool);
            rt_done->io_pool = NULL;
        }
    }

    sched->main_worker = NULL;

    while (main_w.process_cache) {
        struct tv_process* p = main_w.process_cache;
        main_w.process_cache = p->sched_next;
        finalize_forget(&rt->pid_table, p);
    }
    while (main_w.cache_spare) {
        struct tv_process* p = main_w.cache_spare;
        main_w.cache_spare = p->sched_next;
        finalize_forget(&rt->pid_table, p);
    }
    finalize_drain_inbox(&rt->pid_table, &main_w);
    finalize_drain_deque(&rt->pid_table, &main_w.local_deque);
    tv_tl_select_cache_drain();
    tv_deque_destroy(&main_w.local_deque);
    tv_io_backend_destroy(&main_w.io);
}
