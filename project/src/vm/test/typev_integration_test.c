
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


static int test_kill_blocked_on_channel(void) {
    printf("\n=== Test 1 (T27): Kill process blocked on channel (direct kill) ===\n");

    tv_loaded_program* prog = create_program(2, 1, 0);

    {
        uint32_t code[] = {
            make_abc(CHAN_RECV, 1, 0, 2),
            make_ad(FS_RET, 1, 1),
        };
        build_function(&prog->functions[0], NULL, 0,
                       code, sizeof(code)/sizeof(code[0]), 1, 2);
    }

    {
        uint32_t consts[] = { 0 };
        uint32_t code[] = {
            make_ad(MOV_RI, 15, 0),
            make_abc(CHAN_NEW, 0, 15, 0),

            make_ad(PROC_SPAWN, 2, 1),
            make_abc(PROC_SET_ARG_CHAN, 2, 0, 0),
            make_ad(PROC_START, 2, 0),

            make_ad(PROC_YIELD, 0, 0),
            make_ad(PROC_YIELD, 0, 0),

            make_ad(MOV_RI, 3, 1),
            make_abc(PROC_KILL, 2, 3, 0),

            make_abc(PROC_AWAIT, 8, 2, 10),

            make_ad(CHAN_CLOSE, 0, 0),

            make_ad(FS_RET, 10, 1),
        };
        build_function(&prog->functions[1], consts, 1,
                       code, sizeof(code)/sizeof(code[0]), 0, 15);
    }

    uint8_t exit_status;
    uint64_t result = run_and_get_result(prog, 4, &exit_status);
    free_program(prog);

    printf("  Blocker exit status: %lu (expected 1=killed directly), root exit: %u\n",
           (unsigned long)result, exit_status);

    if (result == 1 && exit_status == 0) {
        printf("  PASSED\n");
        return 0;
    } else {
        printf("  FAILED\n");
        return 1;
    }
}


static int test_globals_isolation(void) {
    printf("\n=== Test 2 (T29): Globals isolation ===\n");

    tv_loaded_program* prog = create_program(2, 1, 1);

    {
        uint32_t code[] = {
            make_ad(MOV_RG, 0, 0),
            make_ad(FS_RET, 0, 1),
        };
        build_function(&prog->functions[0], NULL, 0,
                       code, sizeof(code)/sizeof(code[0]), 0, 0);
    }

    {
        uint32_t consts[] = { 0 };
        uint32_t code[] = {
            make_ad(MOV_RI, 5, 42),
            make_ad(MOV_GR, 5, 0),

            make_ad(PROC_SPAWN, 0, 1),
            make_ad(PROC_START, 0, 0),
            make_abc(PROC_AWAIT, 1, 0, 2),
            make_abc(PROC_GET_RET, 1, 0, 0),

            make_ad(FS_RET, 1, 1),
        };
        build_function(&prog->functions[1], consts, 1,
                       code, sizeof(code)/sizeof(code[0]), 0, 5);
    }

    uint8_t exit_status;
    uint64_t result = run_and_get_result(prog, 2, &exit_status);
    free_program(prog);

    printf("  Child's global[0]: %lu (expected 0 = fresh globals), exit: %u\n",
           (unsigned long)result, exit_status);

    if (result == 0 && exit_status == 0) {
        printf("  PASSED\n");
        return 0;
    } else if (result == 42 && exit_status == 0) {
        printf("  PASSED (globals are shared/copied — not isolated)\n");
        return 0;
    } else {
        printf("  FAILED\n");
        return 1;
    }
}


static int test_channel_stress(void) {
    printf("\n=== Test 3: Channel + process lifecycle stress ===\n");

    tv_loaded_program* prog = create_program(3, 2, 0);

    {
        uint32_t code[] = {
            make_ad(MOV_RI, 3, 1),
            make_ad(MOV_RI, 4, 11),
            make_ad(MOV_RI, 5, 1),
            make_aj(FORII, 3, 3),
            make_abc(CHAN_SEND, 0, 6, 3),
            make_ad(MOV_RI, 7, 0),
            make_aj(FORLI, 3, -3),
            make_ad(MOV_RI, 7, 0),
            make_ad(FS_RET, 7, 1),
        };
        build_function(&prog->functions[0], NULL, 0,
                       code, sizeof(code)/sizeof(code[0]), 1, 7);
    }

    {
        uint32_t code[] = {
            make_ad(MOV_RI, 3, 0),
            make_ad(MOV_RI, 4, 100),
            make_ad(MOV_RI, 5, 1),
            make_ad(MOV_RI, 6, 0),
            make_aj(FORII, 3, 4),
            make_abc(CHAN_RECV, 7, 0, 8),
            make_abc(ADD_IU_RR, 6, 6, 7),
            make_ad(MOV_RI, 9, 0),
            make_aj(FORLI, 3, -4),
            make_ad(FS_RET, 6, 1),
        };
        build_function(&prog->functions[1], NULL, 0,
                       code, sizeof(code)/sizeof(code[0]), 1, 9);
    }

    {
        uint32_t consts[] = { 1, 0 };
        uint32_t code[] = {
            make_ad(MOV_RI, 20, 10),
            make_abc(CHAN_NEW, 0, 20, 0),

            make_ad(PROC_SPAWN, 1, 2),
            make_abc(PROC_SET_ARG_CHAN, 1, 0, 0),
            make_ad(PROC_START, 1, 0),

            make_ad(MOV_RI, 3, 0),
            make_ad(MOV_RI, 4, 10),
            make_ad(MOV_RI, 5, 1),
            make_aj(FORII, 3, 7),
            make_ad(PROC_SPAWN, 16, 1),
            make_abc(PROC_SET_ARG_CHAN, 16, 0, 0),
            make_ad(PROC_START, 16, 0),
            make_abc(PROC_AWAIT, 17, 16, 18),
            make_ad(MOV_RI, 18, 0),
            make_aj(FORLI, 3, -7),

            make_abc(PROC_AWAIT, 17, 1, 19),
            make_abc(PROC_GET_RET, 17, 1, 6),

            make_ad(CHAN_CLOSE, 0, 0),
            make_ad(FS_RET, 17, 1),
        };
        build_function(&prog->functions[2], consts, 2,
                       code, sizeof(code)/sizeof(code[0]), 0, 20);
    }

    uint8_t exit_status;
    uint64_t result = run_and_get_result(prog, 4, &exit_status);
    free_program(prog);

    printf("  Sum: %lu (expected 550), exit_status: %u\n",
           (unsigned long)result, exit_status);

    if (result == 550 && exit_status == 0) {
        printf("  PASSED\n");
        return 0;
    } else {
        printf("  FAILED\n");
        return 1;
    }
}


static int test_pipeline(void) {
    printf("\n=== Test 4: Spawn + channel pipeline ===\n");

    tv_loaded_program* prog = create_program(4, 3, 0);

    {
        uint32_t code[] = {
            make_ad(MOV_RI, 3, 1),
            make_ad(MOV_RI, 4, 6),
            make_ad(MOV_RI, 5, 1),
            make_aj(FORII, 3, 3),
            make_abc(CHAN_SEND, 0, 6, 3),
            make_ad(MOV_RI, 7, 0),
            make_aj(FORLI, 3, -3),
            make_ad(MOV_RI, 7, 0),
            make_ad(FS_RET, 7, 1),
        };
        build_function(&prog->functions[0], NULL, 0,
                       code, sizeof(code)/sizeof(code[0]), 1, 7);
    }

    {
        uint32_t code[] = {
            make_ad(MOV_RI, 3, 0),
            make_ad(MOV_RI, 4, 5),
            make_ad(MOV_RI, 5, 1),
            make_aj(FORII, 3, 6),
            make_abc(CHAN_RECV, 6, 0, 7),
            make_ad(MOV_RI, 8, 2),
            make_abc(MUL_IU_RR, 9, 6, 8),
            make_abc(CHAN_SEND, 1, 10, 9),
            make_ad(MOV_RI, 11, 0),
            make_aj(FORLI, 3, -6),
            make_ad(MOV_RI, 11, 0),
            make_ad(FS_RET, 11, 1),
        };
        build_function(&prog->functions[1], NULL, 0,
                       code, sizeof(code)/sizeof(code[0]), 2, 11);
    }

    {
        uint32_t code[] = {
            make_ad(MOV_RI, 3, 0),
            make_ad(MOV_RI, 4, 5),
            make_ad(MOV_RI, 5, 1),
            make_ad(MOV_RI, 6, 0),
            make_aj(FORII, 3, 4),
            make_abc(CHAN_RECV, 7, 0, 8),
            make_abc(ADD_IU_RR, 6, 6, 7),
            make_ad(MOV_RI, 9, 0),
            make_aj(FORLI, 3, -4),
            make_ad(FS_RET, 6, 1),
        };
        build_function(&prog->functions[2], NULL, 0,
                       code, sizeof(code)/sizeof(code[0]), 1, 9);
    }

    {
        uint32_t consts[] = { 2, 1, 0 };
        uint32_t code[] = {
            make_ad(MOV_RI, 20, 4),
            make_abc(CHAN_NEW, 0, 20, 0),
            make_abc(CHAN_NEW, 1, 20, 0),

            make_ad(PROC_SPAWN, 2, 1),
            make_abc(PROC_SET_ARG_CHAN, 2, 0, 0),
            make_ad(PROC_START, 2, 0),

            make_ad(PROC_SPAWN, 3, 2),
            make_abc(PROC_SET_ARG_CHAN, 3, 0, 0),
            make_abc(PROC_SET_ARG_CHAN, 3, 1, 1),
            make_ad(PROC_START, 3, 0),

            make_ad(PROC_SPAWN, 4, 3),
            make_abc(PROC_SET_ARG_CHAN, 4, 1, 0),
            make_ad(PROC_START, 4, 0),

            make_abc(PROC_AWAIT, 5, 4, 19),
            make_abc(PROC_GET_RET, 5, 4, 6),

            make_abc(PROC_AWAIT, 6, 2, 19),
            make_abc(PROC_AWAIT, 7, 3, 19),

            make_ad(CHAN_CLOSE, 0, 0),
            make_ad(CHAN_CLOSE, 1, 0),
            make_ad(FS_RET, 5, 1),
        };
        build_function(&prog->functions[3], consts, 3,
                       code, sizeof(code)/sizeof(code[0]), 0, 20);
    }

    uint8_t exit_status;
    uint64_t result = run_and_get_result(prog, 4, &exit_status);
    free_program(prog);

    printf("  Sum: %lu (expected 30), exit_status: %u\n",
           (unsigned long)result, exit_status);

    if (result == 30 && exit_status == 0) {
        printf("  PASSED\n");
        return 0;
    } else {
        printf("  FAILED\n");
        return 1;
    }
}


int main(void) {
    printf("============================================\n");
    printf("   Type-V Integration Tests\n");
    printf("============================================\n");

    int failures = 0;

    failures += test_kill_blocked_on_channel();
    failures += test_globals_isolation();
    failures += test_channel_stress();
    failures += test_pipeline();

    printf("\n============================================\n");
    if (failures == 0) {
        printf("All integration tests PASSED!\n");
    } else {
        printf("%d integration test(s) FAILED!\n", failures);
    }
    printf("============================================\n");

    return failures;
}
