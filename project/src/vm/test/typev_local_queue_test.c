
#include "../typev.h"
#include "../tvbc.h"
#include "../tvloader.h"
#include "../tv_runtime.h"
#include "../tv_scheduler.h"
#include "../tv_process.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <assert.h>
#include "tv_compat.h"
#include "tv_thread.h"
#include <stdatomic.h>


static void build_function(tv_loaded_function* fn,
                           const uint32_t* const_pool, uint16_t const_count,
                           const uint32_t* code, uint32_t code_count,
                           uint8_t num_params, uint8_t max_reg) {
    fn->name_index = 0xFFFF;
    fn->const_pool_slots = const_count;
    fn->code_size = code_count;
    fn->num_params = num_params;
    fn->num_returns = 1;
    fn->flags = 0;
    fn->max_reg = max_reg;

    uint32_t total = const_count + code_count;
    fn->memory = calloc(total, sizeof(uint32_t));
    assert(fn->memory);

    if (const_pool && const_count > 0) {
        memcpy(fn->memory, const_pool, const_count * sizeof(uint32_t));
    }
    memcpy(fn->memory + const_count, code, code_count * sizeof(uint32_t));
    fn->base = fn->memory + const_count;
}

static tv_loaded_program* create_program(uint16_t num_functions,
                                          uint16_t entry_func,
                                          uint16_t num_globals) {
    tv_loaded_program* prog = calloc(1, sizeof(tv_loaded_program));
    assert(prog);
    prog->version = TVBC_VERSION;
    prog->flags = 0;
    prog->num_strings = 0;
    prog->strings = NULL;
    prog->num_globals = num_globals;
    if (num_globals > 0) {
        prog->globals = calloc(num_globals, sizeof(tv_loaded_global));
        assert(prog->globals);
    }
    prog->num_structs = 0;
    prog->struct_shapes = NULL;
    prog->num_classes = 0;
    prog->class_shapes = NULL;
    prog->num_functions = num_functions;
    prog->functions = calloc(num_functions, sizeof(tv_loaded_function));
    assert(prog->functions);
    prog->entry_func_index = entry_func;
    prog->num_method_slots = 0;
    prog->num_method_names = 0;
    return prog;
}

static void free_program(tv_loaded_program* prog) {
    for (uint16_t i = 0; i < prog->num_functions; i++) {
        free(prog->functions[i].memory);
    }
    free(prog->functions);
    free(prog->globals);
    free(prog->strings);
    free(prog);
}

typedef struct test_env {
    tv_loaded_program* prog;
    tv_runtime         rt;
    tv_scheduler       sched;
} test_env;

static void test_env_init(test_env* env) {
    env->prog = create_program(1, 0, 0);
    uint32_t code[] = {
        make_ad(MOV_RI, 0, 0),
        make_ad(FS_RET, 0, 1),
    };
    build_function(&env->prog->functions[0], NULL, 0, code, 2, 0, 1);
    tv_runtime_init(&env->rt, env->prog, 1024);
    memset(&env->sched, 0, sizeof(env->sched));
    env->sched.runtime = (struct tv_runtime*)&env->rt;
    tv_mutex_init(&env->sched.global_mutex);
    env->rt.scheduler = env->sched;
    tv_mutex_init(&env->rt.scheduler.global_mutex);   /* the copy gets its own lock, never a copied one */
}

static void test_env_destroy(test_env* env) {
    tv_process* p = env->rt.scheduler.global_head;
    while (p) {
        tv_process* next = p->sched_next;
        tv_process_destroy(&env->rt, NULL, p);
        p = next;
    }
    tv_mutex_destroy(&env->rt.scheduler.global_mutex);
    tv_mutex_destroy(&env->sched.global_mutex);
    tv_runtime_shutdown(&env->rt);
    free_program(env->prog);
}




/* The local queue is served oldest first, and a push past the bound moves
   the oldest half to the global queue in one batch. */
static int test_local_queue(void) {
    printf("\n=== Test: the local queue is FIFO and bounded ===\n");
    test_env env;
    test_env_init(&env);

    tv_worker w;
    memset(&w, 0, sizeof(w));
    w.id = 0;
    w.scheduler = (struct tv_scheduler*)&env.rt.scheduler;
    tv_deque_init(&w.local_deque, 64);
    atomic_store_explicit(&w.runnext, NULL, memory_order_relaxed);
    atomic_store_explicit(&w.inject_head, NULL, memory_order_relaxed);
    int failures = 0;

    /* order */
    tv_process* a = tv_process_create(&env.rt, NULL, 0);
    tv_process* b = tv_process_create(&env.rt, NULL, 0);
    tv_process* c = tv_process_create(&env.rt, NULL, 0);
    tv_scheduler_push_local(&w, a);
    tv_scheduler_push_local(&w, b);
    tv_scheduler_push_local(&w, c);
    tv_process* t1 = (tv_process*)tv_scheduler_find_work(&w);
    tv_process* t2 = (tv_process*)tv_scheduler_find_work(&w);
    tv_process* t3 = (tv_process*)tv_scheduler_find_work(&w);
    if (t1 != a || t2 != b || t3 != c) {
        printf("  FAIL: the queue was not served oldest first\n");
        failures++;
    } else {
        printf("  ok   three pushes come back oldest first\n");
    }
    tv_process_destroy(&env.rt, NULL, a);
    tv_process_destroy(&env.rt, NULL, b);
    tv_process_destroy(&env.rt, NULL, c);

    /* bound and overflow */
    enum { N = 257 };
    tv_process* p[N];
    for (int i = 0; i < N; i++) p[i] = tv_process_create(&env.rt, NULL, 0);
    for (int i = 0; i < N - 1; i++) tv_scheduler_push_local(&w, p[i]);
    uint32_t before = atomic_load_explicit(&env.rt.scheduler.global_count, memory_order_relaxed);
    tv_scheduler_push_local(&w, p[N - 1]);
    uint32_t after = atomic_load_explicit(&env.rt.scheduler.global_count, memory_order_relaxed);
    int64_t depth = atomic_load_explicit(&w.local_deque.bottom, memory_order_relaxed)
                  - atomic_load_explicit(&w.local_deque.top, memory_order_relaxed);
    printf("  global before=%u after=%u local depth=%lld\n", before, after, (long long)depth);
    if (before != 0 || after != 128 || depth != 129) {
        printf("  FAIL: the push past the bound did not move the oldest half to the global queue\n");
        failures++;
    } else {
        int in_order = 1;
        tv_process* q = env.rt.scheduler.global_head;
        for (int i = 0; i < 128; i++) {
            if (q != p[i]) { in_order = 0; break; }
            q = q->sched_next;
        }
        if (!in_order || q != NULL || env.rt.scheduler.global_tail != p[127]) {
            printf("  FAIL: the global chain is not the oldest 128 in order\n");
            failures++;
        } else {
            printf("  ok   the 257th push moved the oldest 128 to the global queue, in order\n");
        }
    }
    tv_process* next_local = (tv_process*)tv_scheduler_find_work(&w);
    if (next_local != p[128]) {
        printf("  FAIL: after the overflow the next local take is not the oldest remaining entry\n");
        failures++;
    } else {
        printf("  ok   the next local take is the oldest remaining entry\n");
    }
    w.fair_tick = 1000;
    w.fair_parity = 0;
    tv_process* from_global = (tv_process*)tv_scheduler_find_work(&w);
    /* the visit took the head and, behind it, half of the 127 that remained:
       63 onto this deque, in order, leaving 64 in the global queue */
    {
        uint32_t left = atomic_load_explicit(&env.rt.scheduler.global_count, memory_order_relaxed);
        int64_t d2 = atomic_load_explicit(&w.local_deque.bottom, memory_order_relaxed)
                   - atomic_load_explicit(&w.local_deque.top, memory_order_relaxed);
        if (left != 64 || env.rt.scheduler.global_head != p[64] || d2 != 128 + 63) {
            printf("  FAIL: the global visit did not take a batch (global %u, head %s p[64], deque depth %lld)\n",
                   left, env.rt.scheduler.global_head == p[64] ? "is" : "is not", (long long)d2);
            failures++;
        } else {
            printf("  ok   the global visit took the head and 63 more onto the deque, 64 stay\n");
        }
    }
    w.fair_tick = 1000;
    w.fair_parity = 1;
    tv_process* from_global2 = (tv_process*)tv_scheduler_find_work(&w);
    if (from_global != p[0] || from_global2 != p[129]) {
        printf("  FAIL: the fairness tick did not alternate between the global queue and the deque's oldest\n");
        failures++;
    } else {
        printf("  ok   the fairness tick alternates: the global head, then the deque's oldest\n");
    }

    /* an inbox that is non-empty on every call must not keep the deque's
       oldest entry from running: the tick alternates onto it */
    {
        enum { CALLS = 140 };
        w.fair_tick = 0;
        w.fair_parity = 0;
        tv_process* inj[CALLS];
        tv_process* ret[CALLS];
        int nret = 0;
        tv_process* oldest = p[130];
        int served_at = -1;
        int calls = 0;
        for (int i = 0; i < CALLS && served_at < 0; i++) {
            inj[i] = tv_process_create(&env.rt, NULL, 0);
            tv_scheduler_submit_to_worker(&w, inj[i]);
            tv_process* got_i = (tv_process*)tv_scheduler_find_work(&w);
            if (got_i) ret[nret++] = got_i;
            if (got_i == oldest) served_at = i;
            calls = i + 1;
        }
        printf("  deque's oldest served at call %d under a busy inbox\n", served_at);
        if (served_at < 0 || served_at > 130) {
            printf("  FAIL: a busy inbox starved the deque\n");
            failures++;
        } else {
            printf("  ok   the tick reaches the deque behind a busy inbox\n");
        }
        /* every injected process is now either returned (ret), still in the
           inbox, or spilled onto the deque; each is destroyed exactly once */
        for (int k = 0; k < nret; k++) tv_process_destroy(&env.rt, NULL, ret[k]);
        tv_process* chain = (tv_process*)atomic_exchange_explicit(&w.inject_head, NULL, memory_order_acquire);
        while (chain) { tv_process* nx = chain->sched_next; chain->sched_next = NULL; tv_process_destroy(&env.rt, NULL, chain); chain = nx; }
        (void)calls; (void)inj;
    }

    /* everything back out: what find_work took, what the deque holds, and
       what the global queue holds (test_env_destroy walks the latter) */
    tv_process_destroy(&env.rt, NULL, next_local);
    tv_process_destroy(&env.rt, NULL, from_global);
    tv_process_destroy(&env.rt, NULL, from_global2);
    tv_process* rest;
    while ((rest = tv_deque_pop(&w.local_deque)) != NULL)
        tv_process_destroy(&env.rt, NULL, rest);
    tv_deque_destroy(&w.local_deque);
    test_env_destroy(&env);
    return failures;
}

#define RACE_N 200000
#define RACE_THIEVES 3
static tv_deque race_dq;
static _Atomic int race_done;
static _Atomic uint32_t race_seen[RACE_N + 1];

static void* race_thief(void* arg) {
    (void)arg;
    while (!atomic_load_explicit(&race_done, memory_order_acquire)) {
        struct tv_process* p = tv_deque_steal(&race_dq);
        if (p) atomic_fetch_add_explicit(&race_seen[(uintptr_t)p], 1, memory_order_relaxed);
    }
    struct tv_process* p;
    while ((p = tv_deque_steal(&race_dq)) != NULL)
        atomic_fetch_add_explicit(&race_seen[(uintptr_t)p], 1, memory_order_relaxed);
    return NULL;
}

/* The owner takes from the same end as the thieves now: every entry must be
   taken exactly once by somebody. */
static int test_owner_steal_vs_thieves(void) {
    printf("\n=== Test: owner takes from the top against %d thieves ===\n", RACE_THIEVES);
    tv_deque_init(&race_dq, 64);
    atomic_store(&race_done, 0);
    for (int i = 0; i <= RACE_N; i++) atomic_store_explicit(&race_seen[i], 0, memory_order_relaxed);
    tv_thread_t th[RACE_THIEVES];
    for (int i = 0; i < RACE_THIEVES; i++) tv_thread_create(&th[i], race_thief, NULL, 0);
    for (uintptr_t v = 1; v <= RACE_N; v++) {
        tv_deque_push(&race_dq, (struct tv_process*)v);
        if ((v & 3) == 0) {
            struct tv_process* p = tv_deque_steal(&race_dq);
            if (!p) p = tv_deque_steal(&race_dq);
            if (p) atomic_fetch_add_explicit(&race_seen[(uintptr_t)p], 1, memory_order_relaxed);
        }
    }
    atomic_store_explicit(&race_done, 1, memory_order_release);
    for (int i = 0; i < RACE_THIEVES; i++) tv_thread_join(th[i], NULL);
    struct tv_process* p;
    while ((p = tv_deque_steal(&race_dq)) != NULL)
        atomic_fetch_add_explicit(&race_seen[(uintptr_t)p], 1, memory_order_relaxed);
    int missing = 0, doubled = 0;
    for (int i = 1; i <= RACE_N; i++) {
        uint32_t c = atomic_load_explicit(&race_seen[i], memory_order_relaxed);
        if (c == 0) missing++;
        else if (c > 1) doubled++;
    }
    tv_deque_destroy(&race_dq);
    printf("  missing=%d doubled=%d\n", missing, doubled);
    if (missing || doubled) {
        printf("  FAIL: an entry was lost or taken twice\n");
        return 1;
    }
    printf("  ok   every entry taken exactly once\n");
    return 0;
}

static int test_own_queue_keeps_worker_awake(void) {
    printf("\n=== Test: a worker does not sleep with work in its own queue ===\n");
    test_env env;
    test_env_init(&env);

    tv_worker w;
    memset(&w, 0, sizeof(w));
    w.id = 0;
    w.scheduler = (struct tv_scheduler*)&env.rt.scheduler;
    tv_deque_init(&w.local_deque, 64);
    atomic_store_explicit(&w.runnext, NULL, memory_order_relaxed);
    atomic_store_explicit(&w.inject_head, NULL, memory_order_relaxed);
    int failures = 0;

    if (!tv_scheduler_worker_may_sleep(&w)) {
        printf("  FAIL: an idle worker with every queue empty may not sleep\n");
        failures++;
    }
    tv_process* a = tv_process_create(&env.rt, NULL, 0);
    tv_scheduler_push_local(&w, a);
    if (tv_scheduler_worker_may_sleep(&w)) {
        printf("  FAIL: the worker may sleep with a process in its own queue\n");
        failures++;
    }
    tv_process* got = (tv_process*)tv_scheduler_find_work(&w);
    if (got != a || !tv_scheduler_worker_may_sleep(&w)) {
        printf("  FAIL: after the search took the process the worker should be free to sleep\n");
        failures++;
    }
    if (failures == 0)
        printf("  ok   the own queue keeps the worker awake until the search empties it\n");

    tv_process_destroy(&env.rt, NULL, a);
    tv_deque_destroy(&w.local_deque);
    test_env_destroy(&env);
    return failures;
}

static int test_real_worker_queue_does_not_grow(void) {
    printf("\n=== Test: a real worker's queue keeps its starting size under the bounded push ===\n");
    test_env env;
    test_env_init(&env);

    tv_scheduler s;
    tv_scheduler_init(&s, (struct tv_runtime*)&env.rt, 1);
    tv_worker* w = &s.workers[0];
    tv_deque_array* first = atomic_load_explicit(&w->local_deque.array, memory_order_relaxed);
    size_t slots = atomic_load_explicit(&first->size, memory_order_relaxed);

    enum { PUSHES = 900 };
    static tv_process* p[PUSHES];
    int64_t deepest = 0;
    for (int i = 0; i < PUSHES; i++) {
        p[i] = tv_process_create(&env.rt, NULL, 0);
        tv_scheduler_push_local(w, p[i]);
        int64_t depth = atomic_load_explicit(&w->local_deque.bottom, memory_order_relaxed)
                      - atomic_load_explicit(&w->local_deque.top, memory_order_relaxed);
        if (depth > deepest) deepest = depth;
    }
    tv_deque_array* last = atomic_load_explicit(&w->local_deque.array, memory_order_relaxed);
    uint32_t moved = atomic_load_explicit(&s.global_count, memory_order_relaxed);
    printf("  slots=%zu deepest=%lld moved to the global queue=%u\n",
           slots, (long long)deepest, moved);

    int failures = 0;
    if (slots != 256 || last != first || deepest > (int64_t)slots || moved == 0) {
        printf("  FAIL: the queue does not start at the bound, or grew, or went deeper than its slots, or never overflowed\n");
        failures++;
    } else {
        printf("  ok   %d pushes, the array was never replaced\n", (int)PUSHES);
    }

    while (tv_deque_pop(&w->local_deque)) { }
    s.global_head = NULL;
    s.global_tail = NULL;
    s.global_count = 0;
    for (int i = 0; i < PUSHES; i++) tv_process_destroy(&env.rt, NULL, p[i]);
    tv_scheduler_destroy(&s);
    test_env_destroy(&env);
    return failures;
}

static int main_flush_case(uint8_t has_chan_arg) {
    test_env env;
    test_env_init(&env);
    tv_scheduler* sched = &env.rt.scheduler;

    tv_worker w;
    memset(&w, 0, sizeof(w));
    w.id = 0;
    w.scheduler = (struct tv_scheduler*)sched;
    tv_deque_init(&w.local_deque, 64);
    atomic_store_explicit(&w.runnext, NULL, memory_order_relaxed);
    atomic_store_explicit(&w.inject_head, NULL, memory_order_relaxed);
    sched->main_worker = &w;

    enum { N = 64 };
    tv_process* p[N];
    for (int i = 0; i < N; i++) {
        p[i] = tv_process_create(&env.rt, NULL, 0);
        p[i]->has_chan_arg = has_chan_arg;
    }
    for (int i = 0; i < N - 1; i++) tv_scheduler_submit_local_spawn(&w, p[i]);
    uint32_t before = atomic_load_explicit(&sched->global_count, memory_order_relaxed);
    tv_scheduler_submit_local_spawn(&w, p[N - 1]);
    uint32_t after = atomic_load_explicit(&sched->global_count, memory_order_relaxed);
    int64_t depth = atomic_load_explicit(&w.local_deque.bottom, memory_order_relaxed)
                  - atomic_load_explicit(&w.local_deque.top, memory_order_relaxed);

    int failures = 0;
    tv_process* oldest = (tv_process*)tv_deque_steal(&w.local_deque);
    if (before != 0 || after != 0 || depth != N || oldest != p[0]) {
        printf("  FAIL: chan_arg=%u: 64 spawns did not stay on the spawner's queue (before=%u after=%u depth=%lld)\n",
               has_chan_arg, before, after, (long long)depth);
        failures++;
    } else {
        printf("  ok   chan_arg=%u: 64 spawns stay on the spawner's queue, oldest on top, none in the global queue\n",
               has_chan_arg);
    }

    while (tv_deque_pop(&w.local_deque)) { }
    sched->global_head = NULL;
    sched->global_tail = NULL;
    sched->global_count = 0;
    sched->main_worker = NULL;
    for (int i = 0; i < N; i++) tv_process_destroy(&env.rt, NULL, p[i]);
    tv_deque_destroy(&w.local_deque);
    test_env_destroy(&env);
    return failures;
}

static int test_main_worker_spawn_flush(void) {
    printf("\n=== Test: the main worker's spawns stay on its own queue below the bound ===\n");
    return main_flush_case(0) + main_flush_case(1);
}

/* 300 handlers placed by load on the one thread there is. The default build
   moves a batch of 128 to the global queue at the bound; a build with
   TV_PLACED_KEEP_LOCAL keeps all of them on the thread. */
static int test_placed_on_own_thread(void) {
    printf("\n=== Test: handlers placed on the spawning thread, at the bound ===\n");
    test_env env;
    test_env_init(&env);
    tv_scheduler* sched = &env.rt.scheduler;

    tv_worker w;
    memset(&w, 0, sizeof(w));
    w.id = 0;
    w.scheduler = (struct tv_scheduler*)sched;
    tv_deque_init(&w.local_deque, 256);
    atomic_store_explicit(&w.runnext, NULL, memory_order_relaxed);
    atomic_store_explicit(&w.inject_head, NULL, memory_order_relaxed);
    w.in_inline_run = 1;
    sched->workers = &w;
    sched->num_workers = 1;

    enum { N = 300 };
    static tv_process* p[N];
    int all_placed = 1;
    for (int i = 0; i < N; i++) {
        p[i] = tv_process_create(&env.rt, NULL, 0);
        tv_scheduler_submit_local_spawn(&w, p[i]);
        if (!p[i]->placed_by_load || p[i]->placed_worker_id != 0) all_placed = 0;
    }
    uint32_t moved = atomic_load_explicit(&sched->global_count, memory_order_relaxed);
    int64_t depth = atomic_load_explicit(&w.local_deque.bottom, memory_order_relaxed)
                  - atomic_load_explicit(&w.local_deque.top, memory_order_relaxed);
#ifdef TV_PLACED_KEEP_LOCAL
    const uint32_t want_moved = 0;
    const int64_t want_depth = N;
#else
    const uint32_t want_moved = 128;
    const int64_t want_depth = N - 128;
#endif

    int failures = 0;
    if (!all_placed || moved != want_moved || depth != want_depth) {
        printf("  FAIL: placed=%d moved=%u (want %u) depth=%lld (want %lld)\n",
               all_placed, moved, want_moved, (long long)depth, (long long)want_depth);
        failures++;
    } else {
        printf("  ok   %d placed, %u moved to the global queue, %lld left on the thread\n",
               (int)N, moved, (long long)depth);
    }

    while (tv_deque_pop(&w.local_deque)) { }
    sched->global_head = NULL;
    sched->global_tail = NULL;
    sched->global_count = 0;
    sched->workers = NULL;
    sched->num_workers = 0;
    for (int i = 0; i < N; i++) tv_process_destroy(&env.rt, NULL, p[i]);
    tv_deque_destroy(&w.local_deque);
    test_env_destroy(&env);
    return failures;
}

#define OVF_N 20000
#define OVF_THIEVES 3
static tv_deque* ovf_dq;
static _Atomic int ovf_done;
static _Atomic uint32_t ovf_seen[OVF_N];

static void* ovf_thief(void* arg) {
    (void)arg;
    while (!atomic_load_explicit(&ovf_done, memory_order_acquire)) {
        tv_process* p = (tv_process*)tv_deque_steal(ovf_dq);
        if (p) atomic_fetch_add_explicit(&ovf_seen[p->pid], 1, memory_order_relaxed);
    }
    return NULL;
}

static int test_bounded_push_against_thieves(void) {
    printf("\n=== Test: the bounded push against %d thieves ===\n", OVF_THIEVES);
    test_env env;
    test_env_init(&env);

    tv_scheduler s;
    tv_scheduler_init(&s, (struct tv_runtime*)&env.rt, 1);
    tv_worker* w = &s.workers[0];
    tv_deque_array* first = atomic_load_explicit(&w->local_deque.array, memory_order_relaxed);

#if defined(_WIN32)
    tv_process* procs = _aligned_malloc((size_t)OVF_N * sizeof(tv_process), 64);
#else
    tv_process* procs = aligned_alloc(64, (size_t)OVF_N * sizeof(tv_process));
#endif
    assert(procs);
    memset(procs, 0, (size_t)OVF_N * sizeof(tv_process));
    for (int i = 0; i < OVF_N; i++) {
        procs[i].pid = (uint32_t)i;
        atomic_store_explicit(&ovf_seen[i], 0, memory_order_relaxed);
    }

    enum { PREFILL = 256 };
    for (int i = 0; i <= PREFILL; i++) tv_scheduler_push_local(w, &procs[i]);

    ovf_dq = &w->local_deque;
    atomic_store(&ovf_done, 0);
    tv_thread_t th[OVF_THIEVES];
    for (int i = 0; i < OVF_THIEVES; i++) tv_thread_create(&th[i], ovf_thief, NULL, 0);

    int64_t deepest = 0;
    for (int i = PREFILL + 1; i < OVF_N; i++) {
        tv_scheduler_push_local(w, &procs[i]);
        int64_t depth = atomic_load_explicit(&w->local_deque.bottom, memory_order_relaxed)
                      - atomic_load_explicit(&w->local_deque.top, memory_order_relaxed);
        if (depth > deepest) deepest = depth;
    }
    atomic_store_explicit(&ovf_done, 1, memory_order_release);
    for (int i = 0; i < OVF_THIEVES; i++) tv_thread_join(th[i], NULL);

    tv_process* p;
    while ((p = (tv_process*)tv_deque_steal(&w->local_deque)) != NULL)
        atomic_fetch_add_explicit(&ovf_seen[p->pid], 1, memory_order_relaxed);
    uint32_t in_global = 0;
    for (p = s.global_head; p; p = p->sched_next) {
        atomic_fetch_add_explicit(&ovf_seen[p->pid], 1, memory_order_relaxed);
        in_global++;
    }
    uint32_t counted = atomic_load_explicit(&s.global_count, memory_order_relaxed);
    tv_deque_array* last = atomic_load_explicit(&w->local_deque.array, memory_order_relaxed);

    int missing = 0, doubled = 0;
    for (int i = 0; i < OVF_N; i++) {
        uint32_t c = atomic_load_explicit(&ovf_seen[i], memory_order_relaxed);
        if (c == 0) missing++;
        else if (c > 1) doubled++;
    }
    printf("  missing=%d doubled=%d deepest=%lld moved to the global queue=%u (%s a multiple of 128)\n",
           missing, doubled, (long long)deepest, in_global,
           in_global % 128 == 0 ? "is" : "is not");

    int failures = 0;
    if (missing || doubled) {
        printf("  FAIL: a process was lost or taken twice\n");
        failures++;
    }
    if (deepest > 256 || last != first) {
        printf("  FAIL: the queue went past the bound or grew\n");
        failures++;
    }
    if (in_global == 0 || in_global != counted) {
        printf("  FAIL: no move happened, or the global count does not match its chain\n");
        failures++;
    }
    if (failures == 0)
        printf("  ok   every process taken exactly once, the queue never past the bound\n");

    s.global_head = NULL;
    s.global_tail = NULL;
    s.global_count = 0;
    tv_scheduler_destroy(&s);
#if defined(_WIN32)
    _aligned_free(procs);
#else
    free(procs);
#endif
    test_env_destroy(&env);
    return failures;
}

/* A short probe taught the scheduler "tiny", then a real handler waited on
 * a socket. A new handler with a channel must be offered to the idle worker. */
static int test_socket_after_probe(void) {
    test_env env;
    test_env_init(&env);
    tv_scheduler* s = &env.rt.scheduler;
    tv_worker workers[2] = {0};
    _Atomic uint64_t bits[TV_STEAL_PROFILE_SIZE / TV_SITES_PER_WORD + 1] = {0};
    _Atomic signed char tiny[TV_STEAL_PROFILE_SIZE] = {0};
    s->io_sites = bits;
    s->tiny_profile = tiny;
    s->workers = workers;
    s->num_workers = 2;
    for (int i = 0; i < 2; i++) {
        workers[i].id = i;
        workers[i].scheduler = s;
        tv_deque_init(&workers[i].local_deque, 256);
    }
    workers[0].place_rng = 1; /* the next draw selects worker 1 */
    atomic_store(&workers[0].io.pending_io_count, 1);
    atomic_store(&tiny[0], 1);
    tv_process* sender = tv_process_create(&env.rt, NULL, 0);
    tv_process* receiver = tv_process_create(&env.rt, NULL, 0);
    receiver->has_chan_arg = 1;
    workers[0].running = sender;

    /* With the same channel and queue depths, an ordinary sender keeps its
     * receiver local. An accept loop spreads the cold pool before socket use. */
    tv_scheduler_handoff_local(&workers[0], receiver);
    int failed = atomic_exchange(&workers[0].runnext, NULL) != receiver ||
                 receiver->placed_by_load || sender->accepting;
    sender->accepting = 1;
    tv_scheduler_handoff_local(&workers[0], receiver);
    if (atomic_exchange(&workers[1].inject_head, NULL) != receiver ||
        atomic_load(&workers[1].placed_pending) != 1 ||
        !receiver->placed_by_load || receiver->placed_worker_id != 1)
        failed = 1;
    printf("  %s  only the accept loop spreads the cold channel pool\n", failed ? "FAIL" : "ok");
    workers[0].running = NULL;
    atomic_store(&workers[1].placed_pending, 0);
    tv_process_destroy(&env.rt, NULL, receiver);
    tv_process_destroy(&env.rt, NULL, sender);

    workers[0].place_rng = 1;
    /* The timer flag must override a previous tiny result for spawn, without
     * making this entry function eligible for socket-only handoffs. */
    tv_scheduler_note_io(s, 0, TV_SITE_TIMER);
    tv_process* timer = tv_process_create(&env.rt, NULL, 0);
    tv_process* acceptor = tv_process_create(&env.rt, NULL, 0);
    acceptor->accepting = 1;
    workers[0].running = acceptor;
    tv_scheduler_handoff_local(&workers[0], timer);
    if (atomic_exchange(&workers[0].runnext, NULL) != timer || timer->placed_by_load)
        failed = 1;
    workers[0].running = NULL;
    tv_process_destroy(&env.rt, NULL, acceptor);
    timer->has_chan_arg = 1;
    tv_scheduler_submit_local_spawn(&workers[0], timer);
    if (atomic_exchange(&workers[1].inject_head, NULL) != timer ||
        atomic_exchange(&workers[1].placed_pending, 0) != 1)
        failed = 1;
    tv_process_destroy(&env.rt, NULL, timer);
    printf("  %s  timer overrides tiny spawn without a socket handoff\n", failed ? "FAIL" : "ok");

    workers[0].place_rng = 1;
    tv_scheduler_note_io(s, 0, TV_SITE_SOCKET);
    tv_scheduler_note_io(s, 31, TV_SITE_TIMER);
    if (tv_scheduler_io_site(s, 0) != (TV_SITE_SOCKET | TV_SITE_TIMER) ||
        tv_scheduler_io_site(s, 31) != TV_SITE_TIMER || tv_scheduler_io_site(s, 32))
        failed = 1;
    tv_process* child = tv_process_create(&env.rt, NULL, 0);
    child->has_chan_arg = 1;
    tv_scheduler_submit_local_spawn(&workers[0], child);
    failed |= atomic_exchange(&workers[1].inject_head, NULL) != child ||
                 atomic_load(&workers[1].placed_pending) != 1 ||
                 tv_scheduler_io_site(s, TV_STEAL_PROFILE_SIZE);
    printf("  %s  socket handler with a channel after a tiny probe\n", failed ? "FAIL" : "ok");
    for (int i = 0; i < 2; i++) tv_deque_destroy(&workers[i].local_deque);
    s->workers = NULL;
    s->num_workers = 0;
    s->io_sites = NULL;
    s->tiny_profile = NULL;
    tv_process_destroy(&env.rt, NULL, child);
    test_env_destroy(&env);
    return failed;
}

static int test_main_take_order(void) {
    printf("\n=== Test: the main worker's take from its own queue ===\n");
    test_env env;
    test_env_init(&env);
    tv_worker mw;
    memset(&mw, 0, sizeof(mw));
    mw.scheduler = (struct tv_scheduler*)&env.rt.scheduler;
    tv_deque_init(&mw.local_deque, 64);
    tv_process* p[4];
    for (int i = 0; i < 4; i++) {
        p[i] = tv_process_create(&env.rt, NULL, 0);
        tv_deque_push(&mw.local_deque, p[i]);
    }
    int failed = tv_scheduler_main_take(&mw) != p[3];
    printf("  %s  newest first while the backend holds no I/O request\n", failed ? "FAIL" : "ok");
    atomic_store(&mw.io.pending_io_count, 1);
    tv_process* alone = TV_IO_HAS_URING ? p[2] : p[0];
    int single = tv_scheduler_main_take(&mw) == alone;
    printf("  %s  %s first while it holds one and no worker thread runs\n", single ? "ok" : "FAIL",
           TV_IO_HAS_URING ? "newest" : "oldest");
    int newest = TV_IO_HAS_URING || TV_IO_HAS_EPOLL;
    tv_process* left[2] = { TV_IO_HAS_URING ? p[0] : p[1], TV_IO_HAS_URING ? p[1] : p[2] };
    atomic_store(&env.rt.scheduler.workers_started, TV_WORKERS_STARTED);
    int held = tv_scheduler_main_take(&mw) == left[newest ? 1 : 0]
            && tv_scheduler_main_take(&mw) == left[newest ? 0 : 1]
            && tv_scheduler_main_take(&mw) == NULL;
    atomic_store(&env.rt.scheduler.workers_started, TV_WORKERS_NONE);
    printf("  %s  %s first while it holds one and the worker threads run\n", held ? "ok" : "FAIL",
           newest ? "newest" : "oldest");
    held = held && single;
    atomic_store(&mw.io.pending_io_count, 0);
    tv_deque_destroy(&mw.local_deque);
    for (int i = 0; i < 4; i++) tv_process_destroy(&env.rt, NULL, p[i]);
    test_env_destroy(&env);
    return failed + !held;
}

static int test_main_drain_tick(void) {
    printf("\n=== Test: the main worker's drain tick ===\n");
    test_env env;
    test_env_init(&env);
    tv_worker mw;
    memset(&mw, 0, sizeof(mw));
    mw.scheduler = (struct tv_scheduler*)&env.rt.scheduler;
    tv_deque_init(&mw.local_deque, 64);
    tv_process* p = tv_process_create(&env.rt, NULL, 0);

    int idle = tv_scheduler_main_drain_due(&mw);
    atomic_store(&mw.io.pending_io_count, 1);
    int empty = tv_scheduler_main_drain_due(&mw);
    tv_deque_push(&mw.local_deque, p);
    int first = tv_scheduler_main_drain_due(&mw);
    int runs = 1;
    while (runs < 4096 && !tv_scheduler_main_drain_due(&mw)) runs++;
    int again = tv_scheduler_main_drain_due(&mw);
    int period = TV_IO_HAS_URING ? first && runs == 1 && again
                                 : !first && runs >= 2 && runs < 4096 && !again;
    int failed = idle || empty != !TV_IO_HAS_IOCP || !period;
    printf("  %s  no drain without a request, one with an empty queue, one per %d runs with a full one\n",
           failed ? "FAIL" : "ok", TV_IO_HAS_URING ? 1 : runs + 1);

    atomic_store(&mw.io.pending_io_count, 0);
    tv_deque_pop(&mw.local_deque);
    tv_deque_destroy(&mw.local_deque);
    tv_process_destroy(&env.rt, NULL, p);
    test_env_destroy(&env);
    return failed;
}

int main(void) {
    setvbuf(stdout, NULL, _IONBF, 0);
    printf("=== Type-V local queue Tests ===\n");
    int failures = test_local_queue();
    failures += test_owner_steal_vs_thieves();
    failures += test_own_queue_keeps_worker_awake();
    failures += test_real_worker_queue_does_not_grow();
    failures += test_main_worker_spawn_flush();
    failures += test_placed_on_own_thread();
    failures += test_socket_after_probe();
    failures += test_main_take_order();
    failures += test_main_drain_tick();
    failures += test_bounded_push_against_thieves();
    printf("\n=== local queue Tests: %s ===\n", failures ? "SOME FAILED" : "ALL PASSED");
    return failures;
}
