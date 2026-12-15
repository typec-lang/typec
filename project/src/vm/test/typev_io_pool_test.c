
#include "../typev.h"
#include "../tvbc.h"
#include "../tvloader.h"
#include "../tv_runtime.h"
#include "../tv_io_pool.h"
#include "../tv_process.h"
#include "../tv_scheduler.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <assert.h>
#include "tv_compat.h"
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
    tv_runtime_init(&env->rt, env->prog, 256);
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


static _Atomic uint32_t test1_flag = 0;

static void test1_io_fn(tv_core* core, tv_reg* args) {
    (void)core;
    tv_sleep_us(5000);
    atomic_store_explicit(&test1_flag, 42, memory_order_release);
}

static int test_io_pool_direct_submit(void) {
    printf("\n=== Test 1: IO Pool Direct Submit ===\n");

    test_env env;
    test_env_init(&env);

    tv_io_pool* pool = tv_io_pool_init(2, &env.rt.scheduler);

    tv_process* proc = tv_process_create(&env.rt, NULL, 0);
    proc->core.scheduler = (struct tv_scheduler*)&env.rt.scheduler;
    {
        tv_packed_state_t ps_old = tv_ps_load(&proc->packed_state);
        while (1) {
            tv_packed_state_t ps_des = ps_set_state(ps_old, TV_PROC_WAITING_IO);
            if (tv_ps_cas(&proc->packed_state, &ps_old, ps_des))
                break;
        }
    }

    atomic_store_explicit(&test1_flag, 0, memory_order_relaxed);
    tv_io_pool_submit(pool, proc, test1_io_fn);

    for (int i = 0; i < 2000; i++) {
        if (atomic_load_explicit(&test1_flag, memory_order_acquire) == 42)
            break;
        tv_sleep_us(1000);
    }
    /* the callback sets the flag before the worker's wake CAS */
    for (int i = 0; i < 2000; i++) {
        if (ps_state(tv_ps_load(&proc->packed_state)) == TV_PROC_READY)
            break;
        tv_sleep_us(1000);
    }

    uint32_t flag = atomic_load_explicit(&test1_flag, memory_order_acquire);
    uint8_t state = ps_state(tv_ps_load(&proc->packed_state));

    printf("  flag = %u (expected 42)\n", flag);
    printf("  state = %u (expected READY=%u)\n", state, TV_PROC_READY);
    int failed = 0;
    if (flag != 42) { printf("  FAILED: the callback never ran\n"); failed = 1; }
    if (state != TV_PROC_READY) { printf("  FAILED: the process was not woken\n"); failed = 1; }

    tv_io_pool_shutdown(pool);
    test_env_destroy(&env);

    if (!failed) printf("  PASSED\n");
    return failed;
}


#define NUM_CONCURRENT_IO 10
static _Atomic uint32_t test2_counter = 0;

static void test2_io_fn(tv_core* core, tv_reg* args) {
    (void)core;
    tv_sleep_us(5000);
    atomic_fetch_add_explicit(&test2_counter, 1, memory_order_relaxed);
}

static int test_io_pool_concurrent(void) {
    printf("\n=== Test 2: IO Pool Concurrent ===\n");

    test_env env;
    test_env_init(&env);
    tv_io_pool* pool = tv_io_pool_init(4, &env.rt.scheduler);

    atomic_store_explicit(&test2_counter, 0, memory_order_relaxed);

    tv_process* procs[NUM_CONCURRENT_IO];
    for (int i = 0; i < NUM_CONCURRENT_IO; i++) {
        procs[i] = tv_process_create(&env.rt, NULL, 0);
        procs[i]->core.scheduler = (struct tv_scheduler*)&env.rt.scheduler;
        {
            tv_packed_state_t ps_old = tv_ps_load(&procs[i]->packed_state);
            while (1) {
                tv_packed_state_t ps_des = ps_set_state(ps_old, TV_PROC_WAITING_IO);
                if (tv_ps_cas(&procs[i]->packed_state, &ps_old, ps_des))
                    break;
            }
        }
        tv_io_pool_submit(pool, procs[i], test2_io_fn);
    }

    for (int attempt = 0; attempt < 3000; attempt++) {
        if (atomic_load_explicit(&test2_counter, memory_order_acquire)
                == NUM_CONCURRENT_IO)
            break;
        tv_sleep_us(1000);
    }
    /* same window as Test 1, once per process */
    for (int attempt = 0; attempt < 3000; attempt++) {
        int all_ready = 1;
        for (int i = 0; i < NUM_CONCURRENT_IO; i++) {
            if (ps_state(tv_ps_load(&procs[i]->packed_state)) != TV_PROC_READY) {
                all_ready = 0;
                break;
            }
        }
        if (all_ready) break;
        tv_sleep_us(1000);
    }

    uint32_t count = atomic_load_explicit(&test2_counter, memory_order_acquire);
    printf("  completed = %u (expected %d)\n", count, NUM_CONCURRENT_IO);
    int failed = 0;
    if (count != NUM_CONCURRENT_IO) {
        printf("  FAILED: %u callbacks ran\n", count);
        failed = 1;
    }
    for (int i = 0; i < NUM_CONCURRENT_IO; i++) {
        uint8_t st = ps_state(tv_ps_load(&procs[i]->packed_state));
        if (st != TV_PROC_READY) {
            printf("  FAILED: process %d state %u, want READY\n", i, st);
            failed = 1;
        }
    }

    tv_io_pool_shutdown(pool);
    test_env_destroy(&env);

    if (!failed) printf("  PASSED\n");
    return failed;
}


static _Atomic uint32_t test3_started = 0;

static void test3_slow_io_fn(tv_core* core, tv_reg* args) {
    (void)core;
    atomic_fetch_add_explicit(&test3_started, 1, memory_order_relaxed);
    tv_sleep_us(50000);
}

static int test_io_pool_shutdown(void) {
    printf("\n=== Test 3: IO Pool Shutdown ===\n");

    test_env env;
    test_env_init(&env);
    tv_io_pool* pool = tv_io_pool_init(2, &env.rt.scheduler);

    atomic_store_explicit(&test3_started, 0, memory_order_relaxed);

    tv_process* procs[3];
    for (int i = 0; i < 3; i++) {
        procs[i] = tv_process_create(&env.rt, NULL, 0);
        procs[i]->core.scheduler = (struct tv_scheduler*)&env.rt.scheduler;
        {
            tv_packed_state_t ps_old = tv_ps_load(&procs[i]->packed_state);
            while (1) {
                tv_packed_state_t ps_des = ps_set_state(ps_old, TV_PROC_WAITING_IO);
                if (tv_ps_cas(&procs[i]->packed_state, &ps_old, ps_des))
                    break;
            }
        }
        tv_io_pool_submit(pool, procs[i], test3_slow_io_fn);
    }

    tv_sleep_us(10000);

    tv_io_pool_shutdown(pool);

    uint32_t started = atomic_load_explicit(&test3_started,
                                             memory_order_acquire);
    printf("  IO tasks started before shutdown: %u\n", started);

    for (int i = 0; i < 3; i++) {
        uint8_t st = ps_state(tv_ps_load(&procs[i]->packed_state));
        if (st == TV_PROC_WAITING_IO) {
            tv_process_destroy(&env.rt, NULL, procs[i]);
        }
    }
    test_env_destroy(&env);

    printf("  PASSED (no hang)\n");
    return 0;
}


static int test_io_pool_lazy_init(void) {
    printf("\n=== Test 4: Lazy Init (zero threads at creation) ===\n");

    test_env env;
    test_env_init(&env);
    tv_io_pool* pool = tv_io_pool_init(8, &env.rt.scheduler);

    uint32_t alive = atomic_load_explicit(&pool->alive_threads,
                                           memory_order_acquire);
    printf("  alive_threads after init: %u (expected 0)\n", alive);
    assert(alive == 0);

    tv_process* proc = tv_process_create(&env.rt, NULL, 0);
    proc->core.scheduler = (struct tv_scheduler*)&env.rt.scheduler;
    {
        tv_packed_state_t ps_old = tv_ps_load(&proc->packed_state);
        while (1) {
            tv_packed_state_t ps_des = ps_set_state(ps_old, TV_PROC_WAITING_IO);
            if (tv_ps_cas(&proc->packed_state, &ps_old, ps_des))
                break;
        }
    }
    atomic_store_explicit(&test1_flag, 0, memory_order_relaxed);
    tv_io_pool_submit(pool, proc, test1_io_fn);

    for (int i = 0; i < 2000; i++) {
        if (atomic_load_explicit(&test1_flag, memory_order_acquire) == 42)
            break;
        tv_sleep_us(1000);
    }

    alive = atomic_load_explicit(&pool->alive_threads, memory_order_acquire);
    printf("  alive_threads after first submit: %u (expected >= 1)\n", alive);
    assert(alive >= 1);

    tv_io_pool_shutdown(pool);
    test_env_destroy(&env);

    printf("  PASSED\n");
    return 0;
}


static _Atomic uint32_t test5_running = 0;
static _Atomic uint32_t test5_gate = 0;

static void test5_blocking_fn(tv_core* core, tv_reg* args) {
    (void)core;
    atomic_fetch_add_explicit(&test5_running, 1, memory_order_release);
    while (!atomic_load_explicit(&test5_gate, memory_order_acquire)) {
        tv_sleep_us(1000);
    }
}

static int test_io_pool_elastic_grow(void) {
    printf("\n=== Test 5: Elastic Grow ===\n");

    test_env env;
    test_env_init(&env);
    tv_io_pool* pool = tv_io_pool_init(8, &env.rt.scheduler);

    atomic_store_explicit(&test5_running, 0, memory_order_relaxed);
    atomic_store_explicit(&test5_gate, 0, memory_order_relaxed);

    tv_process* procs[4];
    for (int i = 0; i < 4; i++) {
        procs[i] = tv_process_create(&env.rt, NULL, 0);
        procs[i]->core.scheduler = (struct tv_scheduler*)&env.rt.scheduler;
        {
            tv_packed_state_t ps_old = tv_ps_load(&procs[i]->packed_state);
            while (1) {
                tv_packed_state_t ps_des = ps_set_state(ps_old, TV_PROC_WAITING_IO);
                if (tv_ps_cas(&procs[i]->packed_state, &ps_old, ps_des))
                    break;
            }
        }
        tv_io_pool_submit(pool, procs[i], test5_blocking_fn);
        tv_sleep_us(10000);
    }

    for (int i = 0; i < 2000; i++) {
        if (atomic_load_explicit(&test5_running, memory_order_acquire) >= 4)
            break;
        tv_sleep_us(1000);
    }

    uint32_t running = atomic_load_explicit(&test5_running,
                                             memory_order_acquire);
    uint32_t alive = atomic_load_explicit(&pool->alive_threads,
                                           memory_order_acquire);
    printf("  running: %u (expected 4), alive_threads: %u (expected >= 4)\n",
           running, alive);
    assert(running == 4);
    assert(alive >= 4);

    atomic_store_explicit(&test5_gate, 1, memory_order_release);

    for (int i = 0; i < 2000; i++) {
        int all_ready = 1;
        for (int j = 0; j < 4; j++) {
            uint8_t proc_st = ps_state(tv_ps_load(&procs[j]->packed_state));
            if (proc_st != TV_PROC_READY) {
                all_ready = 0;
                break;
            }
        }
        if (all_ready) break;
        tv_sleep_us(1000);
    }

    tv_io_pool_shutdown(pool);
    test_env_destroy(&env);

    printf("  PASSED\n");
    return 0;
}


/* Only the completion-based backends route a sleep through the pool, and
   the sleeper wakes only if the pool pushes a completion the worker then drains. */
#if TV_IO_HAS_KQUEUE || TV_IO_HAS_IOCP
static int test_io_pool_sleep_wakes(void) {
    printf("\n=== Test 6: Pool Sleep Wakes The Sleeper ===\n");

    test_env env;
    test_env_init(&env);

    tv_worker w;
    memset(&w, 0, sizeof(w));
    w.id = 0;
    w.scheduler = (struct tv_scheduler*)&env.rt.scheduler;
    if (tv_io_backend_init(&w.io, 0) != 0) {
        printf("  FAIL: tv_io_backend_init\n");
        test_env_destroy(&env);
        return 1;
    }

    tv_io_pool* pool = tv_io_pool_init(2, &env.rt.scheduler);

    tv_process* proc = tv_process_create(&env.rt, NULL, 0);
    proc->core.scheduler = (struct tv_scheduler*)&env.rt.scheduler;
    {
        tv_packed_state_t ps_old = tv_ps_load(&proc->packed_state);
        while (1) {
            tv_packed_state_t ps_des = ps_set_state(ps_old, TV_PROC_WAITING_FD);
            if (tv_ps_cas(&proc->packed_state, &ps_old, ps_des)) break;
        }
    }

    tv_pid_entry* pe = &env.rt.pid_table.entries[proc->pid];
    uint64_t gen = atomic_fetch_add_explicit(&pe->io_gen, 1,
                                             memory_order_release) + 1;
    uint64_t token = ((uint64_t)(uint32_t)gen << 32) | (uint64_t)proc->pid;
    tv_pid_ref_inc(&env.rt.pid_table, proc->pid);

    int rc = tv_io_pool_submit_file(pool, TV_IO_OP_SLEEP,
                                    TV_IO_RES_NONE, TV_IO_RES_NONE,
                                    -1, NULL, 0, 20 /* ms */,
                                    token, &w, (struct tv_runtime*)&env.rt,
                                    proc->pid, gen);

    int failures = 0;
    if (rc < 0) {
        printf("  FAIL: submit returned %d\n", rc);
        failures++;
    } else {
        /* The claim is that nothing is pushed, so the completion list
           is the thing to watch; draining it needs a whole live scheduler. */
        tv_io_file_completion* fc = NULL;
#if TV_IO_HAS_IOCP
        /* The completion port receives it as a packet instead of a list entry. */
        {
            DWORD n = 0; ULONG_PTR key = 0; LPOVERLAPPED ov = NULL;
            if (GetQueuedCompletionStatus(w.io.iocp, &n, &key, &ov, 4000)
                    && key == TV_IO_IOCP_KEY_FILE)
                fc = (tv_io_file_completion*)ov;
        }
#else
        for (int i = 0; i < 400; i++) {
            fc = atomic_load_explicit(&w.io.file_completions,
                                      memory_order_acquire);
            if (fc) break;
            tv_sleep_us(10000);
        }
#endif
        if (!fc) {
            printf("  FAIL: no completion was pushed for the sleep\n");
            failures++;
        } else if (fc->io_token != token) {
            printf("  FAIL: completion token %llu, expected %llu\n",
                   (unsigned long long)fc->io_token,
                   (unsigned long long)token);
            failures++;
        } else {
            printf("  ok   the sleep pushed a completion carrying its token\n");
        }
    }

    tv_io_pool_shutdown(pool);
    tv_io_backend_destroy(&w.io);
    test_env_destroy(&env);
    return failures;
}
#endif

#if TV_IO_HAS_KQUEUE || TV_IO_HAS_IOCP || TV_IO_HAS_EPOLL
static int test_stale_completion_stays_parked(void) {
    printf("\n=== Test 7: A Stale Completion Leaves The Process Parked ===\n");

    test_env env;
    test_env_init(&env);

    tv_worker w;
    memset(&w, 0, sizeof(w));
    w.id = 0;
    w.scheduler = (struct tv_scheduler*)&env.rt.scheduler;
    if (tv_io_backend_init(&w.io, 0) != 0) {
        printf("  FAIL: tv_io_backend_init\n");
        test_env_destroy(&env);
        return 1;
    }

    tv_io_pool* pool = tv_io_pool_init(2, &env.rt.scheduler);

    tv_process* proc = tv_process_create(&env.rt, NULL, 0);
    proc->core.scheduler = (struct tv_scheduler*)&env.rt.scheduler;
    proc->core.ffi_base = 0;

    tv_pid_entry* pe = &env.rt.pid_table.entries[proc->pid];
    uint64_t gen = atomic_fetch_add_explicit(&pe->io_gen, 1,
                                             memory_order_release) + 1;
    uint64_t token = ((uint64_t)(uint32_t)gen << 32) | (uint64_t)proc->pid;
    tv_pid_ref_inc(&env.rt.pid_table, proc->pid);

    tv_ps_dispatch(&proc->packed_state);
    if (!tv_ps_park_on(&proc->packed_state, TV_PROC_WAITING_FD,
                       (uintptr_t)(uint32_t)gen, true)) {
        printf("  FAIL: the park refused\n");
        test_env_destroy(&env);
        return 1;
    }

    int rc = tv_io_pool_submit_file(pool, TV_IO_OP_SLEEP,
                                    TV_IO_RES_NONE, TV_IO_RES_NONE,
                                    -1, NULL, 0, 5 /* ms */,
                                    token, &w, (struct tv_runtime*)&env.rt,
                                    proc->pid, gen);
    int failures = 0;
    if (rc < 0) {
        printf("  FAIL: submit returned %d\n", rc);
        failures++;
    } else {
        /* A newer submission for this pid would bump the generation and park
           the process on the new value; the word is moved the same way here. */
        atomic_fetch_add_explicit(&pe->io_gen, 1, memory_order_release);
        tv_ps_set_token(&proc->packed_state, (uintptr_t)(uint32_t)(gen + 1));

        tv_sleep_us(60000);
        int woken = tv_io_drain(&w);
        uint8_t st = ps_state(tv_ps_load(&proc->packed_state));
        if (woken != 0 || st != TV_PROC_WAITING_FD) {
            printf("  FAIL: stale completion woke the process (woken=%d state=%u)\n",
                   woken, (unsigned)st);
            failures++;
        } else {
            printf("  ok   the stale completion left the process parked\n");
        }
    }

    tv_io_pool_shutdown(pool);
    tv_io_backend_destroy(&w.io);
    test_env_destroy(&env);
    return failures;
}
#endif

int main(void) {
    setvbuf(stdout, NULL, _IONBF, 0);
    printf("=== Type-V IO Pool Tests ===\n");

    int failures = 0;
    failures += test_io_pool_direct_submit();
    failures += test_io_pool_concurrent();
    failures += test_io_pool_shutdown();
    failures += test_io_pool_lazy_init();
    failures += test_io_pool_elastic_grow();
#if TV_IO_HAS_KQUEUE || TV_IO_HAS_IOCP
    failures += test_io_pool_sleep_wakes();
#else
    printf("\n=== Test 6: skipped — this backend does not route sleep "
           "through the pool ===\n");
#endif
#if TV_IO_HAS_KQUEUE || TV_IO_HAS_IOCP || TV_IO_HAS_EPOLL
    failures += test_stale_completion_stays_parked();
#else
    printf("\n=== Test 7: skipped — this backend has no pool completion list ===\n");
#endif

    printf("\n=== IO Pool Tests: %s ===\n",
           failures ? "SOME FAILED" : "ALL PASSED");
    return failures;
}
