
#include "../typev.h"
#include "../tvbc.h"
#include "../tvloader.h"
#include "../tv_runtime.h"
#include "../tv_share_san.h"
#include "../tv_ffi_raw.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <assert.h>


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
    free(prog->ffi_table);
    free(prog);
}

static uint64_t run_and_get_result(tv_loaded_program* prog,
                                    uint32_t num_workers,
                                    uint8_t* exit_status) {
    tv_runtime* rt = tv_runtime_create(prog, num_workers, 4, 256);
    tv_runtime_wait(rt);

    for (uint32_t i = 0; i < rt->scheduler.num_workers; i++) {
        assert(rt->scheduler.workers[i].io.pending_io_count == 0 &&
               "pending_io_count leaked in non-IO test");
    }

    uint64_t result = rt->root_result.u64;
    if (exit_status) *exit_status = rt->root_exit_status;
    tv_runtime_destroy(rt, 0);
    return result;
}


static int test_spawn_await_scalar(void) {
    printf("\n=== Test 1: Spawn + Await (scalar) ===\n");

    tv_loaded_program* prog = create_program(2, 1, 0);

    {
        uint32_t code[] = {
            make_ad(MOV_RI, 1, 2),
            make_abc(MUL_IU_RR, 2, 0, 1),
            make_ad(MOV_RI, 3, 1),
            make_abc(ADD_IU_RR, 2, 2, 3),
            make_ad(FS_RET, 2, 1),
        };
        build_function(&prog->functions[0], NULL, 0,
                       code, sizeof(code)/sizeof(code[0]), 1, 3);
    }

    {
        uint32_t consts[] = { 0 };
        uint32_t code[] = {
            make_ad(PROC_SPAWN, 0, 1),
            make_ad(MOV_RI, 1, 21),
            make_abc(PROC_SET_ARG, 0, 1, 0),
            make_ad(PROC_START, 0, 0),
            make_abc(PROC_AWAIT, 2, 0, 3),
            make_abc(PROC_GET_RET, 2, 0, 2),
            make_ad(FS_RET, 2, 1),
        };
        build_function(&prog->functions[1], consts, 1,
                       code, sizeof(code)/sizeof(code[0]), 0, 3);
    }

    uint8_t exit_status;
    uint64_t result = run_and_get_result(prog, 1, &exit_status);
    free_program(prog);

    printf("  Root result: %lu (expected 43), exit_status: %u\n",
           (unsigned long)result, exit_status);

    if (result == 43 && exit_status == 0) {
        printf("  PASSED\n");
        return 0;
    } else {
        printf("  FAILED\n");
        return 1;
    }
}


static int test_multiple_children(void) {
    printf("\n=== Test 2: Multiple children ===\n");

    tv_loaded_program* prog = create_program(2, 1, 0);

    {
        uint32_t code[] = {
            make_ad(MOV_RI, 1, 100),
            make_abc(ADD_IU_RR, 0, 0, 1),
            make_ad(FS_RET, 0, 1),
        };
        build_function(&prog->functions[0], NULL, 0,
                       code, sizeof(code)/sizeof(code[0]), 1, 1);
    }

    {
        uint32_t consts[] = { 0 };
        uint32_t code[] = {
            make_ad(PROC_SPAWN, 0, 1),
            make_ad(MOV_RI, 10, 1),
            make_abc(PROC_SET_ARG, 0, 10, 0),
            make_ad(PROC_START, 0, 0),

            make_ad(PROC_SPAWN, 1, 1),
            make_ad(MOV_RI, 10, 2),
            make_abc(PROC_SET_ARG, 1, 10, 0),
            make_ad(PROC_START, 1, 0),

            make_ad(PROC_SPAWN, 2, 1),
            make_ad(MOV_RI, 10, 3),
            make_abc(PROC_SET_ARG, 2, 10, 0),
            make_ad(PROC_START, 2, 0),

            make_abc(PROC_AWAIT, 3, 0, 9),
            make_abc(PROC_GET_RET, 3, 0, 0),
            make_abc(PROC_AWAIT, 4, 1, 9),
            make_abc(PROC_GET_RET, 4, 1, 0),
            make_abc(PROC_AWAIT, 5, 2, 9),
            make_abc(PROC_GET_RET, 5, 2, 0),

            make_abc(ADD_IU_RR, 6, 3, 4),
            make_abc(ADD_IU_RR, 6, 6, 5),

            make_ad(FS_RET, 6, 1),
        };
        build_function(&prog->functions[1], consts, 1,
                       code, sizeof(code)/sizeof(code[0]), 0, 10);
    }

    uint8_t exit_status;
    uint64_t result = run_and_get_result(prog, 2, &exit_status);
    free_program(prog);

    printf("  Root result: %lu (expected 306), exit_status: %u\n",
           (unsigned long)result, exit_status);

    if (result == 306 && exit_status == 0) {
        printf("  PASSED\n");
        return 0;
    } else {
        printf("  FAILED\n");
        return 1;
    }
}


static int test_nested_spawn(void) {
    printf("\n=== Test 3: Nested spawn ===\n");

    tv_loaded_program* prog = create_program(3, 2, 0);

    {
        uint32_t code[] = {
            make_ad(MOV_RI, 1, 1000),
            make_abc(ADD_IU_RR, 0, 0, 1),
            make_ad(FS_RET, 0, 1),
        };
        build_function(&prog->functions[0], NULL, 0,
                       code, sizeof(code)/sizeof(code[0]), 1, 1);
    }

    {
        uint32_t consts[] = { 0 };
        uint32_t code[] = {
            make_ad(PROC_SPAWN, 1, 1),
            make_abc(PROC_SET_ARG, 1, 0, 0),
            make_ad(PROC_START, 1, 0),
            make_abc(PROC_AWAIT, 2, 1, 3),
            make_abc(PROC_GET_RET, 2, 1, 0),
            make_ad(MOV_RI, 4, 100),
            make_abc(ADD_IU_RR, 2, 2, 4),
            make_ad(FS_RET, 2, 1),
        };
        build_function(&prog->functions[1], consts, 1,
                       code, sizeof(code)/sizeof(code[0]), 1, 4);
    }

    {
        uint32_t consts[] = { 1 };
        uint32_t code[] = {
            make_ad(PROC_SPAWN, 0, 1),
            make_ad(MOV_RI, 1, 5),
            make_abc(PROC_SET_ARG, 0, 1, 0),
            make_ad(PROC_START, 0, 0),
            make_abc(PROC_AWAIT, 2, 0, 3),
            make_abc(PROC_GET_RET, 2, 0, 2),
            make_ad(FS_RET, 2, 1),
        };
        build_function(&prog->functions[2], consts, 1,
                       code, sizeof(code)/sizeof(code[0]), 0, 3);
    }

    uint8_t exit_status;
    uint64_t result = run_and_get_result(prog, 2, &exit_status);
    free_program(prog);

    printf("  Root result: %lu (expected 1105), exit_status: %u\n",
           (unsigned long)result, exit_status);

    if (result == 1105 && exit_status == 0) {
        printf("  PASSED\n");
        return 0;
    } else {
        printf("  FAILED\n");
        return 1;
    }
}


static int test_proc_self(void) {
    printf("\n=== Test 4: PROC_SELF ===\n");

    tv_loaded_program* prog = create_program(2, 1, 0);

    {
        uint32_t code[] = {
            make_ad(PROC_SELF, 0, 0),
            make_ad(FS_RET, 0, 1),
        };
        build_function(&prog->functions[0], NULL, 0,
                       code, sizeof(code)/sizeof(code[0]), 0, 0);
    }

    {
        uint32_t consts[] = { 0 };
        uint32_t code[] = {
            make_ad(PROC_SPAWN, 0, 1),
            make_ad(PROC_START, 0, 0),
            make_abc(PROC_AWAIT, 1, 0, 2),
            make_abc(PROC_GET_RET, 1, 0, 0),
            make_ad(FS_RET, 1, 1),
        };
        build_function(&prog->functions[1], consts, 1,
                       code, sizeof(code)/sizeof(code[0]), 0, 2);
    }

    uint8_t exit_status;
    uint64_t result = run_and_get_result(prog, 1, &exit_status);
    free_program(prog);

    uint32_t child_pid = (uint32_t)result;
    printf("  Child PID: %u (expected > 0), exit_status: %u\n",
           child_pid, exit_status);

    if (child_pid > 0 && exit_status == 0) {
        printf("  PASSED\n");
        return 0;
    } else {
        printf("  FAILED\n");
        return 1;
    }
}


static int test_child_error_propagation(void) {
    printf("\n=== Test 5: Error propagation ===\n");

    tv_loaded_program* prog = create_program(2, 1, 0);

    {
        uint32_t code[] = {
            make_abc(CORRUPTION_255, 0, 0, 0),
        };
        build_function(&prog->functions[0], NULL, 0,
                       code, sizeof(code)/sizeof(code[0]), 0, 0);
    }

    {
        uint32_t consts[] = { 0 };
        uint32_t code[] = {
            make_ad(PROC_SPAWN, 0, 1),
            make_ad(PROC_START, 0, 0),
            make_abc(PROC_AWAIT, 1, 0, 2),
            make_ad(FS_RET, 2, 1),
        };
        build_function(&prog->functions[1], consts, 1,
                       code, sizeof(code)/sizeof(code[0]), 0, 2);
    }

    uint8_t exit_status;
    uint64_t result = run_and_get_result(prog, 1, &exit_status);
    free_program(prog);

    printf("  Child crash status: %lu, root exit: %u\n",
           (unsigned long)result, exit_status);

    if (result != 0 && exit_status == 0) {
        printf("  PASSED (child crash detected)\n");
        return 0;
    } else {
        printf("  FAILED\n");
        return 1;
    }
}


static int test_rapid_spawn_n(uint16_t limit, const char* tag) {
    printf("\n=== %s: Rapid spawn/die %u ===\n", tag, (unsigned)limit);

    tv_loaded_program* prog = create_program(2, 1, 0);

    {
        uint32_t code[] = {
            make_ad(FS_RET, 0, 1),
        };
        build_function(&prog->functions[0], NULL, 0,
                       code, sizeof(code)/sizeof(code[0]), 1, 0);
    }

    {
        uint32_t consts[] = { 0 };
        uint32_t code[] = {
            make_ad(MOV_RI, 0, 0),
            make_ad(MOV_RI, 1, limit),
            make_ad(MOV_RI, 2, 1),
            make_ad(MOV_RI, 3, 0),

            make_aj(FORII, 0, 8),

            make_ad(PROC_SPAWN, 4, 1),
            make_abc(PROC_SET_ARG, 4, 0, 0),
            make_ad(PROC_START, 4, 0),
            make_abc(PROC_AWAIT, 5, 4, 9),
            make_abc(PROC_GET_RET, 5, 4, 0),
            make_abc(ADD_IU_RR, 3, 3, 5),

            make_aj(FORLI, 0, -8),

            make_ad(FS_RET, 3, 1),
        };
        build_function(&prog->functions[1], consts, 1,
                       code, sizeof(code)/sizeof(code[0]), 0, 9);
    }

    uint8_t exit_status;
    uint64_t result = run_and_get_result(prog, 4, &exit_status);
    free_program(prog);

    uint64_t expected = (uint64_t)limit * (limit - 1) / 2;
    printf("  Sum: %lu (expected %lu), exit_status: %u\n",
           (unsigned long)result, (unsigned long)expected, exit_status);

    if (result == expected && exit_status == 0) {
        printf("  PASSED\n");
        return 0;
    } else {
        printf("  FAILED\n");
        return 1;
    }
}

static int test_rapid_spawn_10k(void) {
    return test_rapid_spawn_n(10000, "Test 6 (T09): Rapid spawn/die 10K");
}

static int test_rapid_spawn_fast(void) {
    return test_rapid_spawn_n(1000, "Test 6F (T09F): Rapid spawn/die 1K (fast repro)");
}


static int test_release_without_await(void) {
    printf("\n=== Test 7 (T10): Drop without await ===\n");

    tv_loaded_program* prog = create_program(2, 1, 0);

    {
        uint32_t code[] = {
            make_ad(MOV_RI, 0, 99),
            make_ad(FS_RET, 0, 1),
        };
        build_function(&prog->functions[0], NULL, 0,
                       code, sizeof(code)/sizeof(code[0]), 0, 0);
    }

    {
        uint32_t consts[] = { 0 };
        uint32_t code[] = {
            make_ad(PROC_SPAWN, 0, 1),
            make_ad(PROC_START, 0, 0),
            make_ad(MOV_RI, 1, 42),
            make_ad(FS_RET, 1, 1),
        };
        build_function(&prog->functions[1], consts, 1,
                       code, sizeof(code)/sizeof(code[0]), 0, 1);
    }

    uint8_t exit_status;
    uint64_t result = run_and_get_result(prog, 2, &exit_status);
    free_program(prog);

    printf("  Result: %lu (expected 42), exit_status: %u\n",
           (unsigned long)result, exit_status);

    if (result == 42 && exit_status == 0) {
        printf("  PASSED\n");
        return 0;
    } else {
        printf("  FAILED\n");
        return 1;
    }
}


static int test_double_await(void) {
    printf("\n=== Test 8 (T11): Double await ===\n");

    tv_loaded_program* prog = create_program(2, 1, 0);

    {
        uint32_t code[] = {
            make_ad(MOV_RI, 0, 99),
            make_ad(FS_RET, 0, 1),
        };
        build_function(&prog->functions[0], NULL, 0,
                       code, sizeof(code)/sizeof(code[0]), 0, 0);
    }

    {
        uint32_t consts[] = { 0 };
        uint32_t code[] = {
            make_ad(PROC_SPAWN, 0, 1),
            make_ad(PROC_START, 0, 0),
            make_abc(PROC_AWAIT, 1, 0, 2),
            make_abc(PROC_AWAIT, 3, 0, 4),

            make_ad(MOV_RI, 5, 10),
            make_abc(MUL_IU_RR, 6, 2, 5),
            make_abc(ADD_IU_RR, 6, 6, 4),
            make_ad(FS_RET, 6, 1),
        };
        build_function(&prog->functions[1], consts, 1,
                       code, sizeof(code)/sizeof(code[0]), 0, 6);
    }

    uint8_t exit_status;
    uint64_t result = run_and_get_result(prog, 2, &exit_status);
    free_program(prog);

    printf("  Result: %lu (expected 2), exit_status: %u\n",
           (unsigned long)result, exit_status);

    if (exit_status == 0) {
        printf("  PASSED (no crash, result=%lu)\n", (unsigned long)result);
        return 0;
    } else {
        printf("  FAILED (exit_status != 0)\n");
        return 1;
    }
}


static int test_fan_out_100(void) {
    printf("\n=== Test 9 (T12): Fan-out 100 children ===\n");

    tv_loaded_program* prog = create_program(2, 1, 0);

    {
        uint32_t code[] = {
            make_ad(MOV_RI, 1, 1),
            make_abc(ADD_IU_RR, 0, 0, 1),
            make_ad(FS_RET, 0, 1),
        };
        build_function(&prog->functions[0], NULL, 0,
                       code, sizeof(code)/sizeof(code[0]), 1, 1);
    }

    {
        uint32_t consts[] = { 0 };
        uint32_t code[] = {
            make_ad(MOV_RI, 0, 0),
            make_ad(MOV_RI, 1, 100),
            make_ad(MOV_RI, 2, 1),
            make_ad(MOV_RI, 3, 0),

            make_aj(FORII, 0, 8),

            make_ad(PROC_SPAWN, 4, 1),
            make_abc(PROC_SET_ARG, 4, 0, 0),
            make_ad(PROC_START, 4, 0),
            make_abc(PROC_AWAIT, 5, 4, 9),
            make_abc(PROC_GET_RET, 5, 4, 0),
            make_abc(ADD_IU_RR, 3, 3, 5),

            make_aj(FORLI, 0, -8),

            make_ad(FS_RET, 3, 1),
        };
        build_function(&prog->functions[1], consts, 1,
                       code, sizeof(code)/sizeof(code[0]), 0, 9);
    }

    uint8_t exit_status;
    uint64_t result = run_and_get_result(prog, 4, &exit_status);
    free_program(prog);

    printf("  Sum: %lu (expected 5050), exit_status: %u\n",
           (unsigned long)result, exit_status);

    if (result == 5050 && exit_status == 0) {
        printf("  PASSED\n");
        return 0;
    } else {
        printf("  FAILED\n");
        return 1;
    }
}


static int test_child_outlives_parent(void) {
    printf("\n=== Test 10 (T13): Child outlives parent ===\n");

    tv_loaded_program* prog = create_program(2, 1, 0);

    {
        uint32_t code[] = {
            make_ad(MOV_RI, 0, 0),
            make_ad(MOV_RI, 1, 1000),
            make_ad(MOV_RI, 2, 1),
            make_aj(FORII, 0, 2),
            make_ad(MOV_RI, 3, 0),
            make_aj(FORLI, 0, -2),
            make_ad(MOV_RI, 4, 99),
            make_ad(FS_RET, 4, 1),
        };
        build_function(&prog->functions[0], NULL, 0,
                       code, sizeof(code)/sizeof(code[0]), 0, 4);
    }

    {
        uint32_t consts[] = { 0 };
        uint32_t code[] = {
            make_ad(PROC_SPAWN, 0, 1),
            make_ad(PROC_START, 0, 0),
            make_ad(MOV_RI, 1, 42),
            make_ad(FS_RET, 1, 1),
        };
        build_function(&prog->functions[1], consts, 1,
                       code, sizeof(code)/sizeof(code[0]), 0, 1);
    }

    uint8_t exit_status;
    uint64_t result = run_and_get_result(prog, 2, &exit_status);
    free_program(prog);

    printf("  Result: %lu (expected 42), exit_status: %u\n",
           (unsigned long)result, exit_status);

    if (result == 42 && exit_status == 0) {
        printf("  PASSED\n");
        return 0;
    } else {
        printf("  FAILED\n");
        return 1;
    }
}


/* An immediate child can donate its count to the next start. A yielding
 * child keeps its own count. The parent must flush any unused reservation
 * on preemption and on exit, including when there are no other workers. */
static int test_nested_live_count(void) {
    tv_loaded_program* prog = create_program(3, 2, 0);
    uint32_t fast[] = { make_ad(MOV_RI, 0, 42), make_ad(FS_RET, 0, 1) };
    uint32_t slow[] = { make_ad(PROC_YIELD, 0, 0), make_ad(MOV_RI, 0, 42),
                        make_ad(FS_RET, 0, 1) };
    uint32_t constants[] = { 1, 0 };  /* indexed backwards from code */
    uint32_t root[] = {
        make_ad(PROC_SPAWN, 0, 1), make_ad(PROC_START, 0, 1),
        make_ad(PROC_SPAWN, 0, 1), make_ad(PROC_START, 0, 1),
        make_ad(PROC_YIELD, 0, 0),
        make_ad(PROC_SPAWN, 0, 1), make_ad(PROC_START, 0, 1),
        make_ad(PROC_SPAWN, 1, 2), make_ad(PROC_START, 1, 0),
        make_abc(PROC_AWAIT, 2, 1, 3), make_abc(PROC_GET_RET, 2, 1, 2),
        make_ad(PROC_SPAWN, 0, 1), make_ad(PROC_START, 0, 1),
        make_ad(FS_RET, 2, 1)
    };
    build_function(&prog->functions[0], NULL, 0, fast, 2, 0, 1);
    build_function(&prog->functions[1], NULL, 0, slow, 3, 0, 1);
    build_function(&prog->functions[2], constants, 2, root, sizeof(root)/sizeof(root[0]), 0, 3);
    tv_runtime* rt = tv_runtime_create(prog, 0, 0, 256);
    tv_runtime_wait(rt);
    uint32_t live = atomic_load(&rt->live_count);
    int failed = rt->root_exit_status || rt->root_result.u64 != 42 || live != 0;
    if (failed) fprintf(stderr, "nested spawn accounting: result=%llu live=%u\n",
                        (unsigned long long)rt->root_result.u64, live);
    tv_runtime_destroy(rt, 0);
    free_program(prog);
    return failed;
}

/* Observe actual interpreter transitions. A queued child can still run on
 * the main thread, so thread IDs and elapsed time cannot identify nesting.
 * Only the sanitizer case can run concurrently. The guard snapshot is
 * used exclusively by the zero-worker shared-array case. */
enum spawn_case { FIRST, TINY, QUEUED, BLOCK, QUANTUM, SHARED, SANITIZED };
static struct spawn_probe {
    _Atomic int entry, resumed;
    int at_parent, workers, guard_live, guard_done;
    tv_guard_reader reader;
} probe;

enum { NESTED = 1, OUTSIDE = 2 };

static void child_entry(tv_core* core, tv_reg* args) {
    (void)args;
    tv_process* child = core->owner_process;
    if (tv_guard_on && child->guard_reader) probe.reader = tv_guard_identity(child);
    atomic_store(&probe.entry, core->current_worker->spawn_nested ? NESTED : OUTSIDE);
}

static void parent_after_start(tv_core* core, tv_reg* args) {
    (void)args;
    probe.workers = atomic_load(&core->current_worker->scheduler->workers_started);
    probe.at_parent = atomic_load(&probe.entry);
    if (atomic_load(&probe.resumed)) probe.at_parent = -1;
    if (tv_guard_on && probe.reader.slot)
        probe.guard_live = !tv_guard_ended_get(probe.reader.generation, probe.reader.slot);
}

static void child_resumed(tv_core* core, tv_reg* args) {
    (void)args;
    atomic_store(&probe.resumed, core->current_worker->spawn_nested ? NESTED : OUTSIDE);
}

static void parent_after_await(tv_core* core, tv_reg* args) {
    (void)core;
    (void)args;
    if (tv_guard_on && probe.reader.slot)
        probe.guard_done = tv_guard_ended_get(probe.reader.generation, probe.reader.slot);
}

static int spawn_path(enum spawn_case which, const char* name) {
    const int shared = which == SHARED;
    const int blocked = which == BLOCK || shared;
    const int sanitized = which == SANITIZED;
    const int queued = which == QUEUED || sanitized;
    /* A channel argument avoids starting workers for ordinary placement.
     * This makes the sanitizer's eager startup observable independently. */
    const int workers = sanitized || which == TINY || which == FIRST;
    tv_loaded_program* prog = create_program(2, 1, 0);
    prog->ffi_table = calloc(4, sizeof(tv_ffi_entry));
    prog->ffi_table_count = 4;
    prog->ffi_table[0].fn = child_entry;
    prog->ffi_table[1].fn = parent_after_start;
    prog->ffi_table[2].fn = child_resumed;
    prog->ffi_table[3].fn = parent_after_await;

    uint32_t child[16], parent[24], constants[] = {0};
    unsigned n = 0;
    child[n++] = make_ad(FFI_CALL_D, 8, 0);
    if (blocked) {
        child[n++] = make_abc(CHAN_RECV, 2, 0, 3);
        child[n++] = make_ad(FFI_CALL_D, 8, 2);
        if (shared) {
            child[n++] = make_ad(MOV_RI, 3, 0);
            child[n++] = make_abc(ARRAY_GET_N_R, 2, 1, 3);
        }
    } else if (which == QUANTUM) {
        /* Real backedge safepoints, no explicit yield or blocking op. */
        child[n++] = make_ad(MOV_RI, 2, 0);
        child[n++] = make_ad(MOV_RI, 3, 1);
        child[n++] = make_ad(MOV_RI, 4, 25000);
        child[n++] = make_abc(ADD_IU_RR, 2, 2, 3);
        child[n++] = make_abc(LT_I, 2, 4, 0);
        child[n++] = make_aj(JMP, 0, 1);
        child[n++] = make_aj(JMP, 0, -4);
        child[n++] = make_ad(FFI_CALL_D, 8, 2);
    } else {
        child[n++] = make_ad(MOV_RI, 2, 42);
    }
    child[n++] = make_ad(FS_RET, 2, 1);
    build_function(&prog->functions[0], NULL, 0, child, n, shared ? 2 : 1, 9);

    n = 0;
    parent[n++] = make_ad(MOV_RI, 1, 0);
    parent[n++] = make_abc(CHAN_NEW, 0, 1, 0);
    if (shared) {
        parent[n++] = make_ad(MOV_RI, 6, 1);
        parent[n++] = make_abc(ARRAY_ALLOC, 7, 6, 16);
        parent[n++] = make_ad(MOV_RI, 6, 73);
        parent[n++] = make_abc(ARRAY_SET_N_RR, 7, 1, 6);
    }
    parent[n++] = make_ad(PROC_SPAWN, 2, 1);
    parent[n++] = make_abc(PROC_SET_ARG_CHAN, 2, 0, 0);
    if (shared) parent[n++] = make_abc(PROC_SET_ARG_PTR, 2, 7, 1);
    parent[n++] = make_ad(PROC_START, 2, 0);
    parent[n++] = make_ad(FFI_CALL_D, 8, 1);
    if (blocked) {
        parent[n++] = make_ad(MOV_RI, 3, 42);
        parent[n++] = make_abc(CHAN_SEND, 0, 6, 3);
    }
    parent[n++] = make_abc(PROC_AWAIT, 4, 2, 5);
    parent[n++] = make_abc(PROC_GET_RET, 4, 2, 4);
    if (shared) parent[n++] = make_ad(FFI_CALL_D, 8, 3);
    parent[n++] = make_ad(FS_RET, 4, 1);
    build_function(&prog->functions[1], constants, 1, parent, n, 0, 9);

    probe = (struct spawn_probe){0};
    tv_runtime* rt = tv_runtime_create(prog, workers, 0, 256);
    if (which != FIRST) atomic_store(&rt->scheduler.tiny_profile[0], which == QUEUED ? -1 : 1);
    tv_runtime_wait(rt);
    int ok = !!TV_SAN_ON == sanitized && rt->root_exit_status == 0
        && rt->root_result.u64 == (which == QUANTUM ? 25000u : shared ? 73u : 42u)
        && probe.entry == (queued ? OUTSIDE : NESTED)
        && (sanitized || probe.at_parent == (queued ? 0 : NESTED))
        && (!workers || probe.workers == (sanitized ? TV_WORKERS_STARTED : TV_WORKERS_NONE))
        && probe.resumed == (blocked || which == QUANTUM ? OUTSIDE : 0)
        && (!shared || (probe.guard_live && probe.guard_done));
    printf("Spawn %s: %s (entry=%d parent=%d resume=%d workers=%d guard=%d/%d result=%llu)\n",
           name, ok ? "PASS" : "FAIL", probe.entry, probe.at_parent, probe.resumed,
           probe.workers, probe.guard_live, probe.guard_done, (unsigned long long)rt->root_result.u64);
    tv_runtime_destroy(rt, 0);
    free_program(prog);
    return !ok;
}

int main(int argc, char** argv) {
    if (argc == 2 && !strcmp(argv[1], "--sanitized-spawn"))
        return spawn_path(SANITIZED, "sanitizer");
    if (argc == 2 && !strcmp(argv[1], "--spawn-paths")) {
        int failed = spawn_path(FIRST, "unseen");
        failed += spawn_path(TINY, "tiny");
        failed += spawn_path(QUEUED, "queued control");
        failed += spawn_path(BLOCK, "channel");
        failed += spawn_path(QUANTUM, "preemption");
        failed += spawn_path(SHARED, "shared array");
        return failed != 0;
    }
    printf("============================================\n");
    printf("   Type-V Concurrency Integration Tests\n");
    printf("============================================\n");

    if (getenv("TV_RUN_T09")) {
        return test_rapid_spawn_10k();
    }
    if (getenv("TV_RUN_T09_FAST")) {
        return test_rapid_spawn_fast();
    }

    int failures = 0;

    failures += test_nested_live_count();
    failures += test_spawn_await_scalar();
    failures += test_multiple_children();
    failures += test_nested_spawn();
    failures += test_proc_self();
    failures += test_child_error_propagation();
    failures += test_rapid_spawn_10k();
    failures += test_release_without_await();
    failures += test_double_await();
    failures += test_fan_out_100();
    failures += test_child_outlives_parent();

    printf("\n============================================\n");
    if (failures == 0) {
        printf("All tests PASSED!\n");
    } else {
        printf("%d test(s) FAILED!\n", failures);
    }
    printf("============================================\n");

    return failures;
}
