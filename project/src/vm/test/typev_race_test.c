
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
    uint64_t result = rt->root_result.u64;
    if (exit_status) *exit_status = rt->root_exit_status;
    tv_runtime_destroy(rt, 0);
    return result;
}

static int test_stale_node_cleanup(void) {
    printf("\n=== Race Test 1: Stale select node cleanup (A_STALE_CLEANUP) [50 iter] ===\n");

    int failures = 0;
    for (int iter = 0; iter < 50; iter++) {
        tv_loaded_program* prog = create_program(5, 4, 0);

        {
            uint32_t code[] = {
                make_ad(MOV_RI, 1, 10),
                make_abc(CHAN_SEND, 0, 2, 1),
                make_ad(MOV_RI, 3, 0),
                make_ad(FS_RET, 3, 1),
            };
            build_function(&prog->functions[0], NULL, 0,
                           code, sizeof(code)/sizeof(code[0]), 1, 3);
        }

        {
            uint32_t code[] = {
                make_ad(SELECT_BEGIN, 10, 2),
                make_abc(SELECT_ADD_RECV, 10, 0, 20),
                make_abc(SELECT_ADD_RECV, 10, 1, 21),
                make_ad(SELECT_WAIT, 10, 0),
                make_ad(MOV_RI, 15, 100),
                make_abc(MUL_IU_RR, 16, 10, 15),
                make_abc(ADD_IU_RR, 17, 16, 20),
                make_ad(FS_RET, 17, 1),
            };
            build_function(&prog->functions[1], NULL, 0,
                           code, sizeof(code)/sizeof(code[0]), 2, 21);
        }

        {
            uint32_t code[] = {
                make_ad(MOV_RI, 1, 20),
                make_abc(CHAN_SEND, 0, 2, 1),
                make_ad(MOV_RI, 3, 0),
                make_ad(FS_RET, 3, 1),
            };
            build_function(&prog->functions[2], NULL, 0,
                           code, sizeof(code)/sizeof(code[0]), 1, 3);
        }

        {
            uint32_t code[] = {
                make_abc(CHAN_RECV, 1, 0, 2),
                make_ad(FS_RET, 1, 1),
            };
            build_function(&prog->functions[3], NULL, 0,
                           code, sizeof(code)/sizeof(code[0]), 1, 2);
        }

        {
            uint32_t consts[] = { 3, 2, 1, 0 };
            uint32_t code[] = {
                make_ad(MOV_RI, 30, 0),
                make_abc(CHAN_NEW, 0, 30, 0),
                make_abc(CHAN_NEW, 1, 30, 0),

                make_ad(PROC_SPAWN, 10, 2),
                make_abc(PROC_SET_ARG_CHAN, 10, 0, 0),
                make_abc(PROC_SET_ARG_CHAN, 10, 1, 1),
                make_ad(PROC_START, 10, 0),

                make_ad(PROC_SPAWN, 11, 1),
                make_abc(PROC_SET_ARG_CHAN, 11, 0, 0),
                make_ad(PROC_START, 11, 0),

                make_abc(PROC_AWAIT, 20, 10, 40),
                make_abc(PROC_AWAIT, 20, 11, 40),

                make_ad(PROC_SPAWN, 12, 3),
                make_abc(PROC_SET_ARG_CHAN, 12, 1, 0),
                make_ad(PROC_START, 12, 0),

                make_ad(PROC_SPAWN, 13, 4),
                make_abc(PROC_SET_ARG_CHAN, 13, 1, 0),
                make_ad(PROC_START, 13, 0),

                make_abc(PROC_AWAIT, 20, 12, 40),
                make_abc(PROC_AWAIT, 20, 13, 40),

                make_abc(PROC_GET_RET, 25, 13, 1),

                make_ad(CHAN_CLOSE, 0, 0),
                make_ad(CHAN_CLOSE, 1, 0),

                make_ad(FS_RET, 25, 1),
            };
            build_function(&prog->functions[4], consts, 4,
                           code, sizeof(code)/sizeof(code[0]), 0, 40);
        }

        uint8_t exit_status;
        uint64_t result = run_and_get_result(prog, 4, &exit_status);
        free_program(prog);

        if (result != 20 || exit_status != 0) {
            printf("  iter %d FAILED: result=%lu exit=%u (expected 20)\n",
                   iter, (unsigned long)result, exit_status);
            failures++;
        }
    }

    if (failures == 0) {
        printf("  PASSED (50/50)\n");
        return 0;
    } else {
        printf("  FAILED (%d/50 failed)\n", failures);
        return 1;
    }
}

static int test_select_multi_sender_race(void) {
    printf("\n=== Race Test 2: Select multi-sender winner CAS race (A_SEND_HANDOFF_SEL) [100 iter] ===\n");

    int failures = 0;
    for (int iter = 0; iter < 100; iter++) {
        tv_loaded_program* prog = create_program(3, 2, 0);

        {
            uint32_t code[] = {
                make_abc(CHAN_SEND, 0, 2, 1),
                make_ad(MOV_RI, 3, 0),
                make_ad(FS_RET, 3, 1),
            };
            build_function(&prog->functions[0], NULL, 0,
                           code, sizeof(code)/sizeof(code[0]), 2, 3);
        }

        {
            uint32_t code[] = {
                make_ad(SELECT_BEGIN, 10, 4),
                make_abc(SELECT_ADD_RECV, 10, 0, 20),
                make_abc(SELECT_ADD_RECV, 10, 1, 21),
                make_abc(SELECT_ADD_RECV, 10, 2, 22),
                make_abc(SELECT_ADD_RECV, 10, 3, 23),
                make_ad(SELECT_WAIT, 10, 0),
                make_ad(FS_RET, 10, 1),
            };
            build_function(&prog->functions[1], NULL, 0,
                           code, sizeof(code)/sizeof(code[0]), 4, 23);
        }

        {
            uint32_t consts[] = { 1, 0 };
            uint32_t code[] = {
                make_ad(MOV_RI, 40, 0),
                make_abc(CHAN_NEW, 0, 40, 0),
                make_abc(CHAN_NEW, 1, 40, 0),
                make_abc(CHAN_NEW, 2, 40, 0),
                make_abc(CHAN_NEW, 3, 40, 0),

                make_ad(PROC_SPAWN, 10, 2),
                make_abc(PROC_SET_ARG_CHAN, 10, 0, 0),
                make_abc(PROC_SET_ARG_CHAN, 10, 1, 1),
                make_abc(PROC_SET_ARG_CHAN, 10, 2, 2),
                make_abc(PROC_SET_ARG_CHAN, 10, 3, 3),
                make_ad(PROC_START, 10, 0),

                make_ad(PROC_SPAWN, 11, 1),
                make_abc(PROC_SET_ARG_CHAN, 11, 0, 0),
                make_ad(MOV_RI, 41, 10),
                make_abc(PROC_SET_ARG, 11, 41, 1),
                make_ad(PROC_START, 11, 0),

                make_ad(PROC_SPAWN, 12, 1),
                make_abc(PROC_SET_ARG_CHAN, 12, 1, 0),
                make_ad(MOV_RI, 42, 11),
                make_abc(PROC_SET_ARG, 12, 42, 1),
                make_ad(PROC_START, 12, 0),

                make_ad(PROC_SPAWN, 13, 1),
                make_abc(PROC_SET_ARG_CHAN, 13, 2, 0),
                make_ad(MOV_RI, 43, 12),
                make_abc(PROC_SET_ARG, 13, 43, 1),
                make_ad(PROC_START, 13, 0),

                make_ad(PROC_SPAWN, 14, 1),
                make_abc(PROC_SET_ARG_CHAN, 14, 3, 0),
                make_ad(MOV_RI, 44, 13),
                make_abc(PROC_SET_ARG, 14, 44, 1),
                make_ad(PROC_START, 14, 0),

                make_abc(PROC_AWAIT, 20, 10, 50),
                make_abc(PROC_GET_RET, 25, 10, 10),

                make_ad(CHAN_CLOSE, 0, 0),
                make_ad(CHAN_CLOSE, 1, 0),
                make_ad(CHAN_CLOSE, 2, 0),
                make_ad(CHAN_CLOSE, 3, 0),

                make_abc(PROC_AWAIT, 20, 11, 50),
                make_abc(PROC_AWAIT, 20, 12, 50),
                make_abc(PROC_AWAIT, 20, 13, 50),
                make_abc(PROC_AWAIT, 20, 14, 50),

                make_ad(FS_RET, 25, 1),
            };
            build_function(&prog->functions[2], consts, 2,
                           code, sizeof(code)/sizeof(code[0]), 0, 50);
        }

        uint8_t exit_status;
        uint64_t result = run_and_get_result(prog, 4, &exit_status);
        free_program(prog);

        if (result > 3 || exit_status != 0) {
            printf("  iter %d FAILED: winner=%lu exit=%u (expected 0..3)\n",
                   iter, (unsigned long)result, exit_status);
            failures++;
        }
    }

    if (failures == 0) {
        printf("  PASSED (100/100)\n");
        return 0;
    } else {
        printf("  FAILED (%d/100 failed)\n", failures);
        return 1;
    }
}

static int test_close_kill_race(void) {
    printf("\n=== Race Test 3: Close/kill race on blocked recv (A_CLOSE + A_KILL_PROCESS) [50 iter] ===\n");

    int failures = 0;
    for (int iter = 0; iter < 50; iter++) {
        tv_loaded_program* prog = create_program(3, 2, 0);

        {
            uint32_t code[] = {
                make_abc(CHAN_RECV, 3, 0, 4),
                make_ad(FS_RET, 4, 1),
            };
            build_function(&prog->functions[0], NULL, 0,
                           code, sizeof(code)/sizeof(code[0]), 1, 4);
        }

        {
            uint32_t code[] = {
                make_ad(PROC_YIELD, 0, 0),
                make_ad(PROC_YIELD, 0, 0),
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
                make_ad(MOV_RI, 30, 0),
                make_abc(CHAN_NEW, 0, 30, 0),

                make_ad(PROC_SPAWN, 10, 1),
                make_abc(PROC_SET_ARG_CHAN, 10, 0, 0),
                make_ad(PROC_START, 10, 0),

                make_ad(PROC_SPAWN, 11, 2),
                make_abc(PROC_SET_ARG_CHAN, 11, 0, 0),
                make_ad(PROC_START, 11, 0),

                make_ad(PROC_YIELD, 0, 0),
                make_ad(PROC_YIELD, 0, 0),

                make_ad(MOV_RI, 12, 1),
                make_abc(PROC_KILL, 10, 12, 0),

                make_abc(PROC_AWAIT, 20, 10, 40),
                make_abc(PROC_AWAIT, 20, 11, 40),

                make_ad(CHAN_CLOSE, 0, 0),

                make_ad(MOV_RI, 0, 0),
                make_ad(FS_RET, 0, 1),
            };
            build_function(&prog->functions[2], consts, 2,
                           code, sizeof(code)/sizeof(code[0]), 0, 40);
        }

        uint8_t exit_status;
        run_and_get_result(prog, 4, &exit_status);
        free_program(prog);

        if (exit_status != 0) {
            printf("  iter %d FAILED: exit=%u (expected 0)\n",
                   iter, exit_status);
            failures++;
        }
    }

    if (failures == 0) {
        printf("  PASSED (50/50)\n");
        return 0;
    } else {
        printf("  FAILED (%d/50 failed)\n", failures);
        return 1;
    }
}

static int test_rapid_select_epoch(void) {
    printf("\n=== Race Test 4: Rapid select epoch stale nodes (A_SEL_TOCTOU_ROLLBACK) [30 iter] ===\n");

    int failures = 0;
    for (int iter = 0; iter < 30; iter++) {
        tv_loaded_program* prog = create_program(3, 2, 0);

        {
            uint32_t code[] = {
                make_abc(CHAN_SEND, 0, 2, 1),
                make_ad(MOV_RI, 3, 0),
                make_ad(FS_RET, 3, 1),
            };
            build_function(&prog->functions[0], NULL, 0,
                           code, sizeof(code)/sizeof(code[0]), 2, 3);
        }

        {
            uint32_t code[] = {
                make_ad(MOV_RI, 50, 0),
                make_ad(MOV_RI, 51, 5),
                make_ad(MOV_RI, 52, 1),
                make_ad(MOV_RI, 7, 0),

                make_ad(MOV_RI, 20, 0),
                make_ad(MOV_RI, 21, 0),

                make_ad(FORII, 50, 9 + BCBIAS_J),

                make_ad(SELECT_BEGIN, 10, 2),
                make_abc(SELECT_ADD_RECV, 10, 0, 20),
                make_abc(SELECT_ADD_RECV, 10, 1, 21),
                make_ad(SELECT_WAIT, 10, 0),

                make_abc(ADD_IU_RR, 7, 7, 20),
                make_abc(ADD_IU_RR, 7, 7, 21),

                make_ad(MOV_RI, 20, 0),
                make_ad(MOV_RI, 21, 0),

                make_ad(FORLI, 50, (uint16_t)(-9 + BCBIAS_J)),

                make_ad(FS_RET, 7, 1),
            };
            build_function(&prog->functions[1], NULL, 0,
                           code, sizeof(code)/sizeof(code[0]), 2, 52);
        }

        {
            uint32_t consts[] = { 1, 0 };
            uint32_t code[] = {
                make_ad(MOV_RI, 40, 0),
                make_abc(CHAN_NEW, 0, 40, 0),
                make_abc(CHAN_NEW, 1, 40, 0),

                make_ad(PROC_SPAWN, 10, 2),
                make_abc(PROC_SET_ARG_CHAN, 10, 0, 0),
                make_abc(PROC_SET_ARG_CHAN, 10, 1, 1),
                make_ad(PROC_START, 10, 0),

                make_ad(PROC_SPAWN, 11, 1),
                make_abc(PROC_SET_ARG_CHAN, 11, 0, 0),
                make_ad(MOV_RI, 41, 1),
                make_abc(PROC_SET_ARG, 11, 41, 1),
                make_ad(PROC_START, 11, 0),

                make_ad(PROC_SPAWN, 12, 1),
                make_abc(PROC_SET_ARG_CHAN, 12, 1, 0),
                make_ad(MOV_RI, 42, 2),
                make_abc(PROC_SET_ARG, 12, 42, 1),
                make_ad(PROC_START, 12, 0),

                make_ad(PROC_SPAWN, 13, 1),
                make_abc(PROC_SET_ARG_CHAN, 13, 0, 0),
                make_ad(MOV_RI, 43, 3),
                make_abc(PROC_SET_ARG, 13, 43, 1),
                make_ad(PROC_START, 13, 0),

                make_ad(PROC_SPAWN, 14, 1),
                make_abc(PROC_SET_ARG_CHAN, 14, 1, 0),
                make_ad(MOV_RI, 44, 4),
                make_abc(PROC_SET_ARG, 14, 44, 1),
                make_ad(PROC_START, 14, 0),

                make_ad(PROC_SPAWN, 15, 1),
                make_abc(PROC_SET_ARG_CHAN, 15, 0, 0),
                make_ad(MOV_RI, 45, 5),
                make_abc(PROC_SET_ARG, 15, 45, 1),
                make_ad(PROC_START, 15, 0),

                make_abc(PROC_AWAIT, 20, 10, 50),
                make_abc(PROC_GET_RET, 25, 10, 7),

                make_ad(CHAN_CLOSE, 0, 0),
                make_ad(CHAN_CLOSE, 1, 0),

                make_abc(PROC_AWAIT, 20, 11, 50),
                make_abc(PROC_AWAIT, 20, 12, 50),
                make_abc(PROC_AWAIT, 20, 13, 50),
                make_abc(PROC_AWAIT, 20, 14, 50),
                make_abc(PROC_AWAIT, 20, 15, 50),

                make_ad(FS_RET, 25, 1),
            };
            build_function(&prog->functions[2], consts, 2,
                           code, sizeof(code)/sizeof(code[0]), 0, 50);
        }

        uint8_t exit_status;
        uint64_t result = run_and_get_result(prog, 4, &exit_status);
        free_program(prog);

        if (result != 15 || exit_status != 0) {
            printf("  iter %d FAILED: sum=%lu exit=%u (expected 15)\n",
                   iter, (unsigned long)result, exit_status);
            failures++;
        }
    }

    if (failures == 0) {
        printf("  PASSED (30/30)\n");
        return 0;
    } else {
        printf("  FAILED (%d/30 failed)\n", failures);
        return 1;
    }
}

static int test_handoff_forcewake_race(void) {
    printf("\n=== Race Test 5: Send handoff vs force_wake race (A_SEND_HANDOFF) [50 iter] ===\n");

    int failures = 0;
    for (int iter = 0; iter < 50; iter++) {
        tv_loaded_program* prog = create_program(3, 2, 0);

        {
            uint32_t code[] = {
                make_abc(CHAN_RECV, 3, 0, 4),
                make_ad(FS_RET, 3, 1),
            };
            build_function(&prog->functions[0], NULL, 0,
                           code, sizeof(code)/sizeof(code[0]), 1, 4);
        }

        {
            uint32_t code[] = {
                make_ad(PROC_YIELD, 0, 0),
                make_ad(PROC_YIELD, 0, 0),
                make_ad(MOV_RI, 1, 99),
                make_abc(CHAN_SEND, 0, 2, 1),
                make_ad(MOV_RI, 3, 0),
                make_ad(FS_RET, 3, 1),
            };
            build_function(&prog->functions[1], NULL, 0,
                           code, sizeof(code)/sizeof(code[0]), 1, 3);
        }

        {
            uint32_t code[] = {
                make_ad(MOV_RI, 30, 1),
                make_abc(CHAN_NEW, 0, 30, 0),

                make_ad(PROC_SPAWN, 10, 1),
                make_abc(PROC_SET_ARG_CHAN, 10, 0, 0),
                make_ad(PROC_START, 10, 0),

                make_ad(PROC_SPAWN, 11, 2),
                make_abc(PROC_SET_ARG_CHAN, 11, 0, 0),
                make_ad(PROC_START, 11, 0),

                make_ad(PROC_YIELD, 0, 0),
                make_ad(PROC_YIELD, 0, 0),

                make_ad(MOV_RI, 12, 1),
                make_abc(PROC_KILL, 10, 12, 0),

                make_abc(PROC_AWAIT, 20, 10, 40),
                make_abc(PROC_AWAIT, 20, 11, 40),

                make_ad(CHAN_CLOSE, 0, 0),
                make_ad(MOV_RI, 0, 0),
                make_ad(FS_RET, 0, 1),
            };
            uint32_t consts[] = { 1, 0 };
            build_function(&prog->functions[2], consts, 2,
                           code, sizeof(code)/sizeof(code[0]), 0, 40);
        }

        uint8_t exit_status;
        run_and_get_result(prog, 4, &exit_status);
        free_program(prog);

        if (exit_status != 0) {
            printf("  iter %d FAILED: exit=%u\n", iter, exit_status);
            failures++;
        }
    }

    if (failures == 0) {
        printf("  PASSED (50/50)\n");
        return 0;
    } else {
        printf("  FAILED (%d/50 failed)\n", failures);
        return 1;
    }
}

static int test_backfill_select_race(void) {
    printf("\n=== Race Test 6: Buffer backfill select claim race (A_RECV_BUF_BACKFILL_SEL) [50 iter] ===\n");

    int failures = 0;
    for (int iter = 0; iter < 50; iter++) {
        tv_loaded_program* prog = create_program(5, 4, 0);

        {
            uint32_t code[] = {
                make_ad(MOV_RI, 1, 1),
                make_abc(CHAN_SEND, 0, 2, 1),
                make_ad(MOV_RI, 3, 0),
                make_ad(FS_RET, 3, 1),
            };
            build_function(&prog->functions[0], NULL, 0,
                           code, sizeof(code)/sizeof(code[0]), 1, 3);
        }

        {
            uint32_t code[] = {
                make_ad(MOV_RI, 5, 42),
                make_ad(SELECT_BEGIN, 10, 2),
                make_abc(SELECT_ADD_SEND, 10, 0, 5),
                make_abc(SELECT_ADD_RECV, 10, 1, 20),
                make_ad(SELECT_WAIT, 10, 0),
                make_ad(FS_RET, 10, 1),
            };
            build_function(&prog->functions[1], NULL, 0,
                           code, sizeof(code)/sizeof(code[0]), 2, 20);
        }

        {
            uint32_t code[] = {
                make_ad(PROC_YIELD, 0, 0),
                make_ad(PROC_YIELD, 0, 0),
                make_abc(CHAN_RECV, 1, 0, 2),
                make_ad(FS_RET, 1, 1),
            };
            build_function(&prog->functions[2], NULL, 0,
                           code, sizeof(code)/sizeof(code[0]), 1, 2);
        }

        {
            uint32_t code[] = {
                make_ad(PROC_YIELD, 0, 0),
                make_ad(PROC_YIELD, 0, 0),
                make_ad(MOV_RI, 1, 77),
                make_abc(CHAN_SEND, 0, 2, 1),
                make_ad(MOV_RI, 3, 0),
                make_ad(FS_RET, 3, 1),
            };
            build_function(&prog->functions[3], NULL, 0,
                           code, sizeof(code)/sizeof(code[0]), 1, 3);
        }

        {
            uint32_t consts[] = { 3, 2, 1, 0 };
            uint32_t code[] = {
                make_ad(MOV_RI, 40, 1),
                make_abc(CHAN_NEW, 0, 40, 0),
                make_ad(MOV_RI, 40, 0),
                make_abc(CHAN_NEW, 1, 40, 0),

                make_ad(PROC_SPAWN, 10, 1),
                make_abc(PROC_SET_ARG_CHAN, 10, 0, 0),
                make_ad(PROC_START, 10, 0),
                make_abc(PROC_AWAIT, 20, 10, 50),

                make_ad(PROC_SPAWN, 11, 2),
                make_abc(PROC_SET_ARG_CHAN, 11, 0, 0),
                make_abc(PROC_SET_ARG_CHAN, 11, 1, 1),
                make_ad(PROC_START, 11, 0),

                make_ad(PROC_SPAWN, 12, 3),
                make_abc(PROC_SET_ARG_CHAN, 12, 0, 0),
                make_ad(PROC_START, 12, 0),

                make_ad(PROC_SPAWN, 13, 4),
                make_abc(PROC_SET_ARG_CHAN, 13, 1, 0),
                make_ad(PROC_START, 13, 0),

                make_abc(PROC_AWAIT, 20, 11, 50),
                make_abc(PROC_GET_RET, 25, 11, 10),

                make_ad(CHAN_CLOSE, 0, 0),
                make_ad(CHAN_CLOSE, 1, 0),

                make_abc(PROC_AWAIT, 20, 12, 50),
                make_abc(PROC_AWAIT, 20, 13, 50),

                make_ad(FS_RET, 25, 1),
            };
            build_function(&prog->functions[4], consts, 4,
                           code, sizeof(code)/sizeof(code[0]), 0, 50);
        }

        uint8_t exit_status;
        uint64_t result = run_and_get_result(prog, 4, &exit_status);
        free_program(prog);

        if (result > 1 || exit_status != 0) {
            printf("  iter %d FAILED: winner=%lu exit=%u\n",
                   iter, (unsigned long)result, exit_status);
            failures++;
        }
    }

    if (failures == 0) {
        printf("  PASSED (50/50)\n");
        return 0;
    } else {
        printf("  FAILED (%d/50 failed)\n", failures);
        return 1;
    }
}


static int test_kill_during_select(void) {
    printf("\n=== Race Test 7: Kill during select slow path (A_KILL_DIE + A_SEL_BLOCK) [50 iter] ===\n");

    int failures = 0;
    for (int iter = 0; iter < 50; iter++) {
        tv_loaded_program* prog = create_program(3, 2, 0);

        {
            uint32_t code[] = {
                make_ad(SELECT_BEGIN, 10, 1),
                make_abc(SELECT_ADD_RECV, 10, 0, 20),
                make_ad(SELECT_WAIT, 10, 0),
                make_ad(MOV_RI, 3, 0),
                make_ad(FS_RET, 3, 1),
            };
            build_function(&prog->functions[0], NULL, 0,
                           code, sizeof(code)/sizeof(code[0]), 1, 20);
        }

        {
            uint32_t code[] = {
                make_ad(PROC_YIELD, 0, 0),
                make_ad(PROC_YIELD, 0, 0),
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
                make_ad(MOV_RI, 30, 0),
                make_abc(CHAN_NEW, 0, 30, 0),

                make_ad(PROC_SPAWN, 10, 1),
                make_abc(PROC_SET_ARG_CHAN, 10, 0, 0),
                make_ad(PROC_START, 10, 0),

                make_ad(PROC_SPAWN, 11, 2),
                make_abc(PROC_SET_ARG_CHAN, 11, 0, 0),
                make_ad(PROC_START, 11, 0),

                make_ad(PROC_YIELD, 0, 0),
                make_ad(PROC_YIELD, 0, 0),

                make_ad(MOV_RI, 12, 1),
                make_abc(PROC_KILL, 10, 12, 0),

                make_abc(PROC_AWAIT, 20, 10, 40),
                make_abc(PROC_AWAIT, 20, 11, 40),

                make_ad(CHAN_CLOSE, 0, 0),
                make_ad(MOV_RI, 0, 0),
                make_ad(FS_RET, 0, 1),
            };
            build_function(&prog->functions[2], consts, 2,
                           code, sizeof(code)/sizeof(code[0]), 0, 40);
        }

        uint8_t exit_status;
        run_and_get_result(prog, 4, &exit_status);
        free_program(prog);

        if (exit_status != 0) {
            printf("  iter %d FAILED: exit=%u\n", iter, exit_status);
            failures++;
        }
    }

    if (failures == 0) {
        printf("  PASSED (50/50)\n");
        return 0;
    } else {
        printf("  FAILED (%d/50 failed)\n", failures);
        return 1;
    }
}


static int test_death_cleanup_race(void) {
    printf("\n=== Race Test 8: Death during channel cleanup (A_PROC_DIE) [100 iter] ===\n");

    int failures = 0;
    for (int iter = 0; iter < 100; iter++) {
        tv_loaded_program* prog = create_program(3, 2, 0);

        {
            uint32_t code[] = {
                make_abc(CHAN_RECV, 1, 0, 2),
                make_ad(FS_RET, 2, 1),
            };
            build_function(&prog->functions[0], NULL, 0,
                           code, sizeof(code)/sizeof(code[0]), 1, 2);
        }

        {
            uint32_t code[] = {
                make_ad(MOV_RI, 1, 42),
                make_abc(CHAN_SEND, 0, 2, 1),
                make_ad(FS_RET, 2, 1),
            };
            build_function(&prog->functions[1], NULL, 0,
                           code, sizeof(code)/sizeof(code[0]), 1, 2);
        }

        {
            uint32_t consts[] = { 1, 0 };

            uint32_t code[200];
            int pc = 0;

            code[pc++] = make_ad(MOV_RI, 60, 0);
            code[pc++] = make_abc(CHAN_NEW, 0, 60, 0);

            for (int i = 0; i < 10; i++) {
                code[pc++] = make_ad(PROC_SPAWN, 10 + i, 1);
                code[pc++] = make_abc(PROC_SET_ARG_CHAN, 10 + i, 0, 0);
                code[pc++] = make_ad(PROC_START, 10 + i, 0);
            }

            code[pc++] = make_ad(PROC_YIELD, 0, 0);
            code[pc++] = make_ad(PROC_YIELD, 0, 0);

            for (int i = 0; i < 5; i++) {
                code[pc++] = make_ad(PROC_SPAWN, 30 + i, 2);
                code[pc++] = make_abc(PROC_SET_ARG_CHAN, 30 + i, 0, 0);
                code[pc++] = make_ad(PROC_START, 30 + i, 0);
            }

            code[pc++] = make_ad(CHAN_CLOSE, 0, 0);

            for (int i = 0; i < 10; i++) {
                code[pc++] = make_abc(PROC_AWAIT, 40, 10 + i, 50);
            }
            for (int i = 0; i < 5; i++) {
                code[pc++] = make_abc(PROC_AWAIT, 40, 30 + i, 50);
            }

            code[pc++] = make_ad(MOV_RI, 0, 0);
            code[pc++] = make_ad(FS_RET, 0, 1);

            build_function(&prog->functions[2], consts, 2,
                           code, pc, 0, 60);
        }

        uint8_t exit_status;
        run_and_get_result(prog, 4, &exit_status);
        free_program(prog);

        if (exit_status != 0) {
            printf("  iter %d FAILED: exit=%u\n", iter, exit_status);
            failures++;
        }
    }

    if (failures == 0) {
        printf("  PASSED (100/100)\n");
        return 0;
    } else {
        printf("  FAILED (%d/100 failed)\n", failures);
        return 1;
    }
}


int main(void) {
    setbuf(stdout, NULL);
    setbuf(stderr, NULL);

    printf("============================================\n");
    printf("   Type-V Protocol Race Tests\n");
    printf("   (SPEC_ID-targeted known-danger interleavings)\n");
    printf("============================================\n");

    const char* only = getenv("TEST_ONLY");
    int failures = 0;

    if (!only || strcmp(only, "1") == 0) failures += test_stale_node_cleanup();
    if (!only || strcmp(only, "2") == 0) failures += test_select_multi_sender_race();
    if (!only || strcmp(only, "3") == 0) failures += test_close_kill_race();
    if (!only || strcmp(only, "4") == 0) failures += test_rapid_select_epoch();
    if (!only || strcmp(only, "5") == 0) failures += test_handoff_forcewake_race();
    if (!only || strcmp(only, "6") == 0) failures += test_backfill_select_race();
    if (!only || strcmp(only, "7") == 0) failures += test_kill_during_select();
    if (!only || strcmp(only, "8") == 0) failures += test_death_cleanup_race();

    printf("\n============================================\n");
    if (failures == 0) {
        printf("All 8 race tests PASSED!\n");
    } else {
        printf("%d race test(s) FAILED!\n", failures);
    }
    printf("============================================\n");

    return failures;
}
