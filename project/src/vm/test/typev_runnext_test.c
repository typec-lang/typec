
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



/* The runnext slot hands off at most TV_RUNNEXT_CAP times in a row: the
   fourth hand-off lands on the deque and the next take is the deque's oldest
   entry, so a pair that keeps handing off cannot starve a third process. */
static int test_runnext_cap(void) {
    printf("\n=== Test: runnext hands off at most three times in a row ===\n");
    test_env env;
    test_env_init(&env);

    tv_worker w;
    memset(&w, 0, sizeof(w));
    w.id = 0;
    w.scheduler = (struct tv_scheduler*)&env.rt.scheduler;
    tv_deque_init(&w.local_deque, 64);
    atomic_store_explicit(&w.runnext, NULL, memory_order_relaxed);
    atomic_store_explicit(&w.inject_head, NULL, memory_order_relaxed);

    tv_process* a = tv_process_create(&env.rt, NULL, 0);
    tv_process* b = tv_process_create(&env.rt, NULL, 0);
    tv_process* c = tv_process_create(&env.rt, NULL, 0);
    int failures = 0;

    tv_deque_push(&w.local_deque, c);

    tv_process* order[6] = {a, b, a, b, a, b};
    tv_process* got[6];
    int capped_in_slot = 0;
    for (int i = 0; i < 6; i++) {
        tv_scheduler_handoff_local(&w, order[i]);
        if (i == 3 && atomic_load_explicit(&w.runnext, memory_order_relaxed) != NULL)
            capped_in_slot = 1;
        got[i] = (tv_process*)tv_scheduler_find_work(&w);
    }
    const char* name[] = {"a", "b", "c"};
    #define NM(p) ((p) == a ? name[0] : (p) == b ? name[1] : (p) == c ? name[2] : "?")
    printf("  takes: %s %s %s %s %s %s\n", NM(got[0]), NM(got[1]), NM(got[2]),
           NM(got[3]), NM(got[4]), NM(got[5]));

    if (got[0] != a || got[1] != b || got[2] != a) {
        printf("  FAIL: the first three hand-offs did not run from the slot\n");
        failures++;
    }
    if (got[3] != c) {
        printf("  FAIL: the fourth take was not the deque's oldest entry\n");
        failures++;
    }
    if (capped_in_slot) {
        printf("  FAIL: the capped hand-off went into the slot\n");
        failures++;
    }
    if (got[4] != a || got[5] != b) {
        printf("  FAIL: the slot did not resume after the oldest entry ran\n");
        failures++;
    }
    tv_process* left = tv_deque_pop(&w.local_deque);
    if (left != b || tv_deque_pop(&w.local_deque) != NULL) {
        printf("  FAIL: the deque should hold exactly the displaced process\n");
        failures++;
    }
    if (failures == 0)
        printf("  ok   three from the slot, the oldest deque entry, then the slot again\n");

    /* An empty slot resets the streak: two takes, one search that finds the
       slot empty, then three more hand-offs must all run from the slot while
       a third process waits on the deque. */
    w.runnext_streak = 0;
    w.fair_tick = 0;
    tv_deque_push(&w.local_deque, c);
    tv_scheduler_handoff_local(&w, a);
    (void)tv_scheduler_find_work(&w);
    tv_scheduler_handoff_local(&w, b);
    (void)tv_scheduler_find_work(&w);
    tv_process* from_deque = (tv_process*)tv_scheduler_find_work(&w);
    tv_deque_push(&w.local_deque, c);
    tv_process* after[3];
    tv_process* order2[3] = {a, b, a};
    for (int i = 0; i < 3; i++) {
        tv_scheduler_handoff_local(&w, order2[i]);
        after[i] = (tv_process*)tv_scheduler_find_work(&w);
    }
    if (from_deque != c || after[0] != a || after[1] != b || after[2] != a) {
        printf("  FAIL: an empty slot did not reset the streak (%s %s %s %s)\n",
               NM(from_deque), NM(after[0]), NM(after[1]), NM(after[2]));
        failures++;
    } else {
        printf("  ok   an empty slot resets the streak\n");
    }
    while (tv_deque_pop(&w.local_deque) != NULL) { }

    /* A pair alone on the worker is never capped: nothing waits, so every
       hand-off keeps going through the slot and no peer is woken. */
    {
        tv_process* alone[8];
        int in_slot = 1;
        w.runnext_streak = 0;
        w.fair_tick = 0;
        for (int i = 0; i < 8; i++) {
            bool surplus = tv_scheduler_handoff_local(&w, (i & 1) ? b : a);
            if (surplus) in_slot = 0;
            alone[i] = (tv_process*)tv_scheduler_find_work(&w);
            if (alone[i] != ((i & 1) ? b : a)) in_slot = 0;
        }
        if (!in_slot || tv_deque_pop(&w.local_deque) != NULL) {
            printf("  FAIL: a pair alone on the worker was capped or reported surplus\n");
            failures++;
        } else {
            printf("  ok   a pair alone on the worker stays in the slot\n");
        }
    }

    /* With a process in the global queue, the forced tick may serve it first;
       the deque's oldest entry still runs within two forced ticks. */
    {
        w.runnext_streak = 0;
        w.fair_tick = 0;
        tv_process* d = tv_process_create(&env.rt, NULL, 0);
        tv_scheduler_submit((tv_scheduler*)&env.rt.scheduler, d);
        tv_deque_push(&w.local_deque, c);
        int c_at = -1, d_at = -1;
        for (int i = 0; i < 12; i++) {
            tv_scheduler_handoff_local(&w, (i & 1) ? b : a);
            tv_process* got_i = (tv_process*)tv_scheduler_find_work(&w);
            if (got_i == c && c_at < 0) c_at = i;
            if (got_i == d && d_at < 0) d_at = i;
        }
        printf("  global process ran at take %d, deque's oldest at take %d\n", d_at, c_at);
        if (d_at < 0 || c_at < 0 || c_at > 9) {
            printf("  FAIL: the deque's oldest entry did not run within two forced ticks\n");
            failures++;
        } else {
            printf("  ok   the deque's oldest entry ran within two forced ticks\n");
        }
        while (tv_deque_pop(&w.local_deque) != NULL) { }
        (void)atomic_exchange_explicit(&w.runnext, NULL, memory_order_relaxed);
        /* pop d out of the global queue if no tick served it, so its destroy
           below does not wait on the queue's reference */
        for (int k = 0; k < 8 && d_at < 0; k++) {
            w.fair_tick = 1000;
            if (tv_scheduler_find_work(&w) == d) d_at = 100;
        }
        tv_process_destroy(&env.rt, NULL, d);
    }

    (void)atomic_exchange_explicit(&w.runnext, NULL, memory_order_relaxed);
    tv_process_destroy(&env.rt, NULL, a);
    tv_process_destroy(&env.rt, NULL, b);
    tv_process_destroy(&env.rt, NULL, c);
    tv_deque_destroy(&w.local_deque);
    test_env_destroy(&env);
    return failures;
}

/* A worker never sleeps with a process in its own hand-off slot: a drain
   that runs a process inline can hand another one to this worker's slot
   with nothing else queued, and nobody else will ever take it. */
static int test_no_sleep_with_runnext(void) {
    printf("\n=== Test: a worker does not sleep with a process in its slot ===\n");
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
    tv_scheduler_handoff_local(&w, a);
    if (tv_scheduler_worker_may_sleep(&w)) {
        printf("  FAIL: the worker may sleep with a process in its hand-off slot\n");
        failures++;
    }
    tv_process* got = (tv_process*)tv_scheduler_find_work(&w);
    if (got != a || !tv_scheduler_worker_may_sleep(&w)) {
        printf("  FAIL: after the search took the slot the worker should be free to sleep\n");
        failures++;
    }
    if (failures == 0)
        printf("  ok   the slot keeps the worker awake until the search takes it\n");

    tv_process_destroy(&env.rt, NULL, a);
    tv_deque_destroy(&w.local_deque);
    test_env_destroy(&env);
    return failures;
}

int main(void) {
    setvbuf(stdout, NULL, _IONBF, 0);
    printf("=== Type-V runnext Tests ===\n");
    int failures = test_runnext_cap();
    failures += test_no_sleep_with_runnext();
    printf("\n=== runnext Tests: %s ===\n", failures ? "SOME FAILED" : "ALL PASSED");
    return failures;
}
