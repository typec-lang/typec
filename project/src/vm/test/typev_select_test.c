
#include "../typev.h"
#include "../tvbc.h"
#include "../tvloader.h"
#include "../tv_runtime.h"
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
    free(prog);
}

static uint64_t run_and_get_result(tv_loaded_program* prog,
                                    uint32_t num_workers,
                                    uint8_t* exit_status) {
    tv_runtime* rt = tv_runtime_create(prog, num_workers, 4, 256);
    tv_runtime_wait(rt);

    for (uint32_t i = 0; i < rt->scheduler.num_workers; i++) {
        assert(rt->scheduler.workers[i].io.pending_io_count == 0 &&
               "pending_io_count leaked in channel-only test");
    }

    uint64_t result = rt->root_result.u64;
    if (exit_status) *exit_status = rt->root_exit_status;
    tv_runtime_destroy(rt, 0);
    return result;
}


static int test_select_fast_path(void) {
    printf("\n=== Select Test 1: Fast path (ready channel) ===\n");

    tv_loaded_program* prog = create_program(2, 1, 0);

    {
        uint32_t code[] = {
            make_ad(MOV_RI, 1, 77),
            make_abc(CHAN_SEND, 0, 2, 1),
            make_ad(MOV_RI, 3, 0),
            make_ad(FS_RET, 3, 1),
        };
        build_function(&prog->functions[0], NULL, 0,
                       code, sizeof(code)/sizeof(code[0]), 1, 3);
    }

    {
        uint32_t consts[] = { 0 };
        uint32_t code[] = {
            make_ad(MOV_RI, 30, 2),
            make_abc(CHAN_NEW, 0, 30, 0),
            make_abc(CHAN_NEW, 1, 30, 0),

            make_ad(PROC_SPAWN, 5, 1),
            make_abc(PROC_SET_ARG_CHAN, 5, 0, 0),
            make_ad(PROC_START, 5, 0),
            make_abc(PROC_AWAIT, 6, 5, 9),

            make_ad(SELECT_BEGIN, 10, 2),
            make_abc(SELECT_ADD_RECV, 10, 0, 20),
            make_abc(SELECT_ADD_RECV, 10, 1, 21),
            make_ad(SELECT_WAIT, 10, 0),

            make_ad(MOV_RI, 25, 100),
            make_abc(MUL_IU_RR, 26, 10, 25),
            make_abc(ADD_IU_RR, 26, 26, 20),

            make_ad(CHAN_CLOSE, 0, 0),
            make_ad(CHAN_CLOSE, 1, 0),
            make_ad(FS_RET, 26, 1),
        };
        build_function(&prog->functions[1], consts, 1,
                       code, sizeof(code)/sizeof(code[0]), 0, 30);
    }

    uint8_t exit_status;
    uint64_t result = run_and_get_result(prog, 2, &exit_status);
    free_program(prog);

    printf("  Result: %lu (expected 77), exit_status: %u\n",
           (unsigned long)result, exit_status);

    if (result == 77 && exit_status == 0) {
        printf("  PASSED\n");
        return 0;
    } else {
        printf("  FAILED\n");
        return 1;
    }
}


static int test_select_slow_path(void) {
    printf("\n=== Select Test 2: Slow path (block then wake) ===\n");

    tv_loaded_program* prog = create_program(2, 1, 0);

    {
        uint32_t code[] = {
            make_ad(MOV_RI, 1, 55),
            make_abc(CHAN_SEND, 0, 2, 1),
            make_ad(MOV_RI, 3, 0),
            make_ad(FS_RET, 3, 1),
        };
        build_function(&prog->functions[0], NULL, 0,
                       code, sizeof(code)/sizeof(code[0]), 1, 3);
    }

    {
        uint32_t consts[] = { 0 };
        uint32_t code[] = {
            make_ad(MOV_RI, 30, 0),
            make_abc(CHAN_NEW, 0, 30, 0),
            make_abc(CHAN_NEW, 1, 30, 0),

            make_ad(PROC_SPAWN, 5, 1),
            make_abc(PROC_SET_ARG_CHAN, 5, 1, 0),
            make_ad(PROC_START, 5, 0),

            make_ad(SELECT_BEGIN, 10, 2),
            make_abc(SELECT_ADD_RECV, 10, 0, 20),
            make_abc(SELECT_ADD_RECV, 10, 1, 21),
            make_ad(SELECT_WAIT, 10, 0),

            make_abc(PROC_AWAIT, 6, 5, 9),

            make_ad(CHAN_CLOSE, 0, 0),
            make_ad(CHAN_CLOSE, 1, 0),

            make_ad(FS_RET, 10, 1),
        };
        build_function(&prog->functions[1], consts, 1,
                       code, sizeof(code)/sizeof(code[0]), 0, 30);
    }

    uint8_t exit_status;
    uint64_t result = run_and_get_result(prog, 2, &exit_status);
    free_program(prog);

    printf("  Winner: %lu (expected 1), exit_status: %u\n",
           (unsigned long)result, exit_status);

    if (result == 1 && exit_status == 0) {
        printf("  PASSED\n");
        return 0;
    } else {
        printf("  FAILED\n");
        return 1;
    }
}


static int test_select_all_closed(void) {
    printf("\n=== Select Test 3: Zero cases (R44 guard) ===\n");

    tv_loaded_program* prog = create_program(1, 0, 0);

    {
        uint32_t code[] = {
            make_ad(SELECT_BEGIN, 10, 0),
            make_ad(SELECT_WAIT, 10, 0),

            make_ad(MOV_RI, 11, 100),
            make_abc(ADD_IU_RR, 12, 10, 11),
            make_ad(FS_RET, 12, 1),
        };
        build_function(&prog->functions[0], NULL, 0,
                       code, sizeof(code)/sizeof(code[0]), 0, 30);
    }

    uint8_t exit_status;
    uint64_t result = run_and_get_result(prog, 1, &exit_status);
    free_program(prog);

    printf("  Result: %lu (expected 99), exit_status: %u\n",
           (unsigned long)result, exit_status);

    if (result == 99 && exit_status == 0) {
        printf("  PASSED\n");
        return 0;
    } else {
        printf("  FAILED\n");
        return 1;
    }
}


static int test_sequential_selects(void) {
    printf("\n=== Select Test 4: Sequential selects (R59+R65 epoch) ===\n");

    tv_loaded_program* prog = create_program(3, 2, 0);

    {
        uint32_t code[] = {
            make_ad(MOV_RI, 1, 11),
            make_abc(CHAN_SEND, 0, 2, 1),
            make_ad(MOV_RI, 3, 0),
            make_ad(FS_RET, 3, 1),
        };
        build_function(&prog->functions[0], NULL, 0,
                       code, sizeof(code)/sizeof(code[0]), 1, 3);
    }

    {
        uint32_t code[] = {
            make_ad(MOV_RI, 1, 22),
            make_abc(CHAN_SEND, 0, 2, 1),
            make_ad(MOV_RI, 3, 0),
            make_ad(FS_RET, 3, 1),
        };
        build_function(&prog->functions[1], NULL, 0,
                       code, sizeof(code)/sizeof(code[0]), 1, 3);
    }

    {
        uint32_t consts[] = { 1, 0 };
        uint32_t code[] = {
            make_ad(MOV_RI, 30, 2),
            make_abc(CHAN_NEW, 0, 30, 0),
            make_abc(CHAN_NEW, 1, 30, 0),

            make_ad(PROC_SPAWN, 5, 1),
            make_abc(PROC_SET_ARG_CHAN, 5, 0, 0),
            make_ad(PROC_START, 5, 0),
            make_abc(PROC_AWAIT, 6, 5, 9),

            make_ad(SELECT_BEGIN, 10, 2),
            make_abc(SELECT_ADD_RECV, 10, 0, 20),
            make_abc(SELECT_ADD_RECV, 10, 1, 21),
            make_ad(SELECT_WAIT, 10, 0),

            make_abc(MOV_RR, 25, 20, 0),

            make_ad(PROC_SPAWN, 7, 2),
            make_abc(PROC_SET_ARG_CHAN, 7, 1, 0),
            make_ad(PROC_START, 7, 0),
            make_abc(PROC_AWAIT, 8, 7, 9),

            make_ad(SELECT_BEGIN, 10, 2),
            make_abc(SELECT_ADD_RECV, 10, 0, 20),
            make_abc(SELECT_ADD_RECV, 10, 1, 21),
            make_ad(SELECT_WAIT, 10, 0),


            make_ad(MOV_RI, 26, 100),
            make_abc(MUL_IU_RR, 27, 25, 26),
            make_abc(ADD_IU_RR, 27, 27, 21),

            make_ad(CHAN_CLOSE, 0, 0),
            make_ad(CHAN_CLOSE, 1, 0),
            make_ad(FS_RET, 27, 1),
        };
        build_function(&prog->functions[2], consts, 2,
                       code, sizeof(code)/sizeof(code[0]), 0, 30);
    }

    uint8_t exit_status;
    uint64_t result = run_and_get_result(prog, 2, &exit_status);
    free_program(prog);

    printf("  Result: %lu (expected 1122), exit_status: %u\n",
           (unsigned long)result, exit_status);

    if (result == 1122 && exit_status == 0) {
        printf("  PASSED\n");
        return 0;
    } else {
        printf("  FAILED\n");
        return 1;
    }
}


static int test_select_send_case(void) {
    printf("\n=== Select Test 5 (T22): Select with send case ===\n");

    tv_loaded_program* prog = create_program(1, 0, 0);

    {
        uint32_t code[] = {
            make_ad(MOV_RI, 20, 2),
            make_abc(CHAN_NEW, 0, 20, 0),

            make_ad(MOV_RI, 1, 42),

            make_ad(SELECT_BEGIN, 10, 1),
            make_abc(SELECT_ADD_SEND, 10, 0, 1),
            make_ad(SELECT_WAIT, 10, 0),

            make_abc(CHAN_RECV, 2, 0, 3),

            make_ad(MOV_RI, 15, 100),
            make_abc(MUL_IU_RR, 16, 10, 15),
            make_abc(ADD_IU_RR, 16, 16, 2),

            make_ad(CHAN_CLOSE, 0, 0),
            make_ad(FS_RET, 16, 1),
        };
        build_function(&prog->functions[0], NULL, 0,
                       code, sizeof(code)/sizeof(code[0]), 0, 20);
    }

    uint8_t exit_status;
    uint64_t result = run_and_get_result(prog, 1, &exit_status);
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


static int test_select_mixed_send_recv(void) {
    printf("\n=== Select Test 6 (T23): Mixed send + recv ===\n");

    tv_loaded_program* prog = create_program(1, 0, 0);

    {
        uint32_t code[] = {
            make_ad(MOV_RI, 25, 2),
            make_abc(CHAN_NEW, 0, 25, 0),
            make_abc(CHAN_NEW, 1, 25, 0),

            make_ad(MOV_RI, 2, 55),

            make_ad(SELECT_BEGIN, 10, 2),
            make_abc(SELECT_ADD_RECV, 10, 0, 20),
            make_abc(SELECT_ADD_SEND, 10, 1, 2),
            make_ad(SELECT_WAIT, 10, 0),

            make_abc(CHAN_RECV, 3, 1, 4),

            make_ad(MOV_RI, 15, 100),
            make_abc(MUL_IU_RR, 16, 10, 15),
            make_abc(ADD_IU_RR, 16, 16, 3),

            make_ad(CHAN_CLOSE, 0, 0),
            make_ad(CHAN_CLOSE, 1, 0),
            make_ad(FS_RET, 16, 1),
        };
        build_function(&prog->functions[0], NULL, 0,
                       code, sizeof(code)/sizeof(code[0]), 0, 25);
    }

    uint8_t exit_status;
    uint64_t result = run_and_get_result(prog, 1, &exit_status);
    free_program(prog);

    printf("  Result: %lu (expected 155), exit_status: %u\n",
           (unsigned long)result, exit_status);

    if (result == 155 && exit_status == 0) {
        printf("  PASSED\n");
        return 0;
    } else {
        printf("  FAILED\n");
        return 1;
    }
}


static int test_select_more_than_4_cases(void) {
    printf("\n=== Select Test 7 (T24): Select >4 cases ===\n");

    tv_loaded_program* prog = create_program(2, 1, 0);

    {
        uint32_t code[] = {
            make_ad(MOV_RI, 1, 88),
            make_abc(CHAN_SEND, 0, 2, 1),
            make_ad(MOV_RI, 3, 0),
            make_ad(FS_RET, 3, 1),
        };
        build_function(&prog->functions[0], NULL, 0,
                       code, sizeof(code)/sizeof(code[0]), 1, 3);
    }

    {
        uint32_t consts[] = { 0 };
        uint32_t code[] = {
            make_ad(MOV_RI, 30, 2),
            make_abc(CHAN_NEW, 0, 30, 0),
            make_abc(CHAN_NEW, 1, 30, 0),
            make_abc(CHAN_NEW, 2, 30, 0),
            make_abc(CHAN_NEW, 3, 30, 0),
            make_abc(CHAN_NEW, 4, 30, 0),
            make_abc(CHAN_NEW, 5, 30, 0),

            make_ad(PROC_SPAWN, 6, 1),
            make_abc(PROC_SET_ARG_CHAN, 6, 5, 0),
            make_ad(PROC_START, 6, 0),
            make_abc(PROC_AWAIT, 7, 6, 29),

            make_ad(SELECT_BEGIN, 10, 6),
            make_abc(SELECT_ADD_RECV, 10, 0, 20),
            make_abc(SELECT_ADD_RECV, 10, 1, 21),
            make_abc(SELECT_ADD_RECV, 10, 2, 22),
            make_abc(SELECT_ADD_RECV, 10, 3, 23),
            make_abc(SELECT_ADD_RECV, 10, 4, 24),
            make_abc(SELECT_ADD_RECV, 10, 5, 25),
            make_ad(SELECT_WAIT, 10, 0),

            make_ad(MOV_RI, 15, 100),
            make_abc(MUL_IU_RR, 16, 10, 15),
            make_abc(ADD_IU_RR, 16, 16, 25),

            make_ad(CHAN_CLOSE, 0, 0),
            make_ad(CHAN_CLOSE, 1, 0),
            make_ad(CHAN_CLOSE, 2, 0),
            make_ad(CHAN_CLOSE, 3, 0),
            make_ad(CHAN_CLOSE, 4, 0),
            make_ad(CHAN_CLOSE, 5, 0),

            make_ad(FS_RET, 16, 1),
        };
        build_function(&prog->functions[1], consts, 1,
                       code, sizeof(code)/sizeof(code[0]), 0, 30);
    }

    uint8_t exit_status;
    uint64_t result = run_and_get_result(prog, 2, &exit_status);
    free_program(prog);

    printf("  Result: %lu (expected 588), exit_status: %u\n",
           (unsigned long)result, exit_status);

    if (result == 588 && exit_status == 0) {
        printf("  PASSED\n");
        return 0;
    } else {
        printf("  FAILED\n");
        return 1;
    }
}


static int test_select_partial_closed(void) {
    printf("\n=== Select Test 8 (T26): Select partial closed ===\n");

    tv_loaded_program* prog = create_program(3, 2, 0);

    {
        uint32_t code[] = {
            make_ad(MOV_RI, 1, 66),
            make_abc(CHAN_SEND, 0, 2, 1),
            make_ad(MOV_RI, 3, 0),
            make_ad(FS_RET, 3, 1),
        };
        build_function(&prog->functions[0], NULL, 0,
                       code, sizeof(code)/sizeof(code[0]), 1, 3);
    }

    {
        uint32_t code[] = {
            make_ad(CHAN_CLOSE, 0, 0),
            make_ad(MOV_RI, 1, 0),
            make_ad(FS_RET, 1, 1),
        };
        build_function(&prog->functions[1], NULL, 0,
                       code, sizeof(code)/sizeof(code[0]), 1, 1);
    }

    {
        uint32_t consts[] = { 1, 0 };
        uint32_t code[] = {
            make_ad(MOV_RI, 25, 2),
            make_abc(CHAN_NEW, 0, 25, 0),
            make_abc(CHAN_NEW, 1, 25, 0),
            make_abc(CHAN_NEW, 2, 25, 0),

            make_ad(PROC_SPAWN, 5, 2),
            make_abc(PROC_SET_ARG_CHAN, 5, 0, 0),
            make_ad(PROC_START, 5, 0),
            make_abc(PROC_AWAIT, 6, 5, 29),

            make_ad(PROC_SPAWN, 5, 1),
            make_abc(PROC_SET_ARG_CHAN, 5, 2, 0),
            make_ad(PROC_START, 5, 0),
            make_abc(PROC_AWAIT, 6, 5, 29),

            make_ad(SELECT_BEGIN, 10, 3),
            make_abc(SELECT_ADD_RECV, 10, 0, 20),
            make_abc(SELECT_ADD_RECV, 10, 1, 21),
            make_abc(SELECT_ADD_RECV, 10, 2, 22),
            make_ad(SELECT_WAIT, 10, 0),

            make_ad(MOV_RI, 15, 100),
            make_abc(MUL_IU_RR, 16, 10, 15),
            make_abc(ADD_IU_RR, 16, 16, 22),

            make_ad(CHAN_CLOSE, 1, 0),
            make_ad(CHAN_CLOSE, 2, 0),
            make_ad(FS_RET, 16, 1),
        };
        build_function(&prog->functions[2], consts, 2,
                       code, sizeof(code)/sizeof(code[0]), 0, 29);
    }

    uint8_t exit_status;
    uint64_t result = run_and_get_result(prog, 2, &exit_status);
    free_program(prog);

    printf("  Result: %lu (expected 266), exit_status: %u\n",
           (unsigned long)result, exit_status);

    if (result == 266 && exit_status == 0) {
        printf("  PASSED\n");
        return 0;
    } else {
        printf("  FAILED\n");
        return 1;
    }
}


int main(void) {
    printf("============================================\n");
    printf("   Type-V Select Integration Tests\n");
    printf("============================================\n");

    int failures = 0;

    failures += test_select_fast_path();
    failures += test_select_slow_path();
    failures += test_select_all_closed();
    failures += test_sequential_selects();
    failures += test_select_send_case();
    failures += test_select_mixed_send_recv();
    failures += test_select_more_than_4_cases();
    failures += test_select_partial_closed();

#ifdef TV_TESTING
    extern void tv_core_debug_dump_counters(void);
    tv_core_debug_dump_counters();
#endif

    printf("\n============================================\n");
    if (failures == 0) {
        printf("All select tests PASSED!\n");
    } else {
        printf("%d select test(s) FAILED!\n", failures);
    }
    printf("============================================\n");

    return failures;
}
