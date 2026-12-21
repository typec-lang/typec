
#include "../typev.h"
#include "../tvbc.h"
#include "../tvloader.h"
#include "../tv_runtime.h"
#include "../tv_process.h"
#include "../tv_channel.h"
#include "../vm_asm.h"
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


static int test_unbuffered_rendezvous(void) {
    printf("\n=== Test 1: Unbuffered rendezvous ===\n");

    tv_loaded_program* prog = create_program(3, 2, 0);

    {
        uint32_t code[] = {
            make_ad(MOV_RI, 1, 42),
            make_abc(CHAN_SEND, 0, 2, 1),
            make_ad(FS_RET, 2, 1),
        };
        build_function(&prog->functions[0], NULL, 0,
                       code, sizeof(code)/sizeof(code[0]), 1, 2);
    }

    {
        uint32_t code[] = {
            make_abc(CHAN_RECV, 1, 0, 2),
            make_ad(FS_RET, 1, 1),
        };
        build_function(&prog->functions[1], NULL, 0,
                       code, sizeof(code)/sizeof(code[0]), 1, 2);
    }

    {
        uint32_t consts[] = { 1, 0 };
        uint32_t code[] = {
            make_ad(MOV_RI, 10, 0),
            make_abc(CHAN_NEW, 0, 10, 0),

            make_ad(PROC_SPAWN, 1, 1),
            make_abc(PROC_SET_ARG_CHAN, 1, 0, 0),
            make_ad(PROC_START, 1, 0),

            make_ad(PROC_SPAWN, 2, 2),
            make_abc(PROC_SET_ARG_CHAN, 2, 0, 0),
            make_ad(PROC_START, 2, 0),

            make_abc(PROC_AWAIT, 3, 2, 9),
            make_abc(PROC_GET_RET, 3, 2, 1),
            make_abc(PROC_AWAIT, 4, 1, 9),

            make_ad(CHAN_CLOSE, 0, 0),

            make_ad(FS_RET, 3, 1),
        };
        build_function(&prog->functions[2], consts, 2,
                       code, sizeof(code)/sizeof(code[0]), 0, 10);
    }

    uint8_t exit_status;
    uint64_t result = run_and_get_result(prog, 2, &exit_status);
    free_program(prog);

    printf("  Received value: %lu (expected 42), exit_status: %u\n",
           (unsigned long)result, exit_status);

    if (result == 42 && exit_status == 0) {
        printf("  PASSED\n");
        return 0;
    } else {
        printf("  FAILED\n");
        return 1;
    }
}


static int test_buffered_fifo(void) {
    printf("\n=== Test 2: Buffered FIFO ===\n");

    tv_loaded_program* prog = create_program(3, 2, 0);

    {
        uint32_t code[] = {
            make_ad(MOV_RI, 1, 1),
            make_abc(CHAN_SEND, 0, 2, 1),
            make_ad(MOV_RI, 1, 2),
            make_abc(CHAN_SEND, 0, 2, 1),
            make_ad(MOV_RI, 1, 3),
            make_abc(CHAN_SEND, 0, 2, 1),
            make_ad(MOV_RI, 1, 4),
            make_abc(CHAN_SEND, 0, 2, 1),
            make_ad(MOV_RI, 3, 0),
            make_ad(FS_RET, 3, 1),
        };
        build_function(&prog->functions[0], NULL, 0,
                       code, sizeof(code)/sizeof(code[0]), 1, 3);
    }

    {
        uint32_t code[] = {
            make_ad(MOV_RI, 5, 0),
            make_abc(CHAN_RECV, 1, 0, 2),
            make_abc(ADD_IU_RR, 5, 5, 1),
            make_abc(CHAN_RECV, 1, 0, 2),
            make_abc(ADD_IU_RR, 5, 5, 1),
            make_abc(CHAN_RECV, 1, 0, 2),
            make_abc(ADD_IU_RR, 5, 5, 1),
            make_abc(CHAN_RECV, 1, 0, 2),
            make_abc(ADD_IU_RR, 5, 5, 1),
            make_ad(FS_RET, 5, 1),
        };
        build_function(&prog->functions[1], NULL, 0,
                       code, sizeof(code)/sizeof(code[0]), 1, 5);
    }

    {
        uint32_t consts[] = { 1, 0 };
        uint32_t code[] = {
            make_ad(MOV_RI, 10, 4),
            make_abc(CHAN_NEW, 0, 10, 0),

            make_ad(PROC_SPAWN, 1, 1),
            make_abc(PROC_SET_ARG_CHAN, 1, 0, 0),
            make_ad(PROC_START, 1, 0),

            make_ad(PROC_SPAWN, 2, 2),
            make_abc(PROC_SET_ARG_CHAN, 2, 0, 0),
            make_ad(PROC_START, 2, 0),

            make_abc(PROC_AWAIT, 3, 2, 9),
            make_abc(PROC_GET_RET, 3, 2, 5),
            make_abc(PROC_AWAIT, 4, 1, 9),
            make_ad(CHAN_CLOSE, 0, 0),
            make_ad(FS_RET, 3, 1),
        };
        build_function(&prog->functions[2], consts, 2,
                       code, sizeof(code)/sizeof(code[0]), 0, 10);
    }

    uint8_t exit_status;
    uint64_t result = run_and_get_result(prog, 2, &exit_status);
    free_program(prog);

    printf("  Sum: %lu (expected 10), exit_status: %u\n",
           (unsigned long)result, exit_status);

    if (result == 10 && exit_status == 0) {
        printf("  PASSED\n");
        return 0;
    } else {
        printf("  FAILED\n");
        return 1;
    }
}


static int test_close_wake(void) {
    printf("\n=== Test 3: CHAN_CLOSE wakes blocked receiver ===\n");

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
            make_ad(MOV_RI, 10, 0),
            make_abc(CHAN_NEW, 0, 10, 0),

            make_ad(PROC_SPAWN, 1, 1),
            make_abc(PROC_SET_ARG_CHAN, 1, 0, 0),
            make_ad(PROC_START, 1, 0),

            make_ad(PROC_SPAWN, 2, 2),
            make_abc(PROC_SET_ARG_CHAN, 2, 0, 0),
            make_ad(PROC_START, 2, 0),

            make_abc(PROC_AWAIT, 3, 1, 9),
            make_abc(PROC_GET_RET, 3, 1, 2),
            make_abc(PROC_AWAIT, 4, 2, 9),
            make_ad(FS_RET, 3, 1),
        };
        build_function(&prog->functions[2], consts, 2,
                       code, sizeof(code)/sizeof(code[0]), 0, 10);
    }

    uint8_t exit_status;
    uint64_t result = run_and_get_result(prog, 2, &exit_status);
    free_program(prog);

    printf("  Recv status: %lu (expected %d=TV_CHAN_CLOSED), exit: %u\n",
           (unsigned long)result, TV_CHAN_CLOSED, exit_status);

    if (result == TV_CHAN_CLOSED && exit_status == 0) {
        printf("  PASSED\n");
        return 0;
    } else {
        printf("  FAILED\n");
        return 1;
    }
}


static int test_try_recv(void) {
    printf("\n=== Test 4: CHAN_TRY_RECV ===\n");

    tv_loaded_program* prog = create_program(2, 1, 0);

    {
        uint32_t code[] = {
            make_ad(MOV_RI, 1, 99),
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
            make_ad(MOV_RI, 10, 2),
            make_abc(CHAN_NEW, 0, 10, 0),

            make_abc(CHAN_TRY_RECV, 1, 0, 2),
            make_abc(MOV_RR, 5, 2, 0),

            make_ad(PROC_SPAWN, 3, 1),
            make_abc(PROC_SET_ARG_CHAN, 3, 0, 0),
            make_ad(PROC_START, 3, 0),
            make_abc(PROC_AWAIT, 4, 3, 9),

            make_abc(CHAN_TRY_RECV, 1, 0, 2),

            make_ad(MOV_RI, 6, 10),
            make_abc(MUL_IU_RR, 7, 1, 6),
            make_abc(ADD_IU_RR, 7, 7, 5),

            make_ad(CHAN_CLOSE, 0, 0),
            make_ad(FS_RET, 7, 1),
        };
        build_function(&prog->functions[1], consts, 1,
                       code, sizeof(code)/sizeof(code[0]), 0, 10);
    }

    uint8_t exit_status;
    uint64_t result = run_and_get_result(prog, 2, &exit_status);
    free_program(prog);

    printf("  Result: %lu (expected 991), exit_status: %u\n",
           (unsigned long)result, exit_status);

    if (result == 991 && exit_status == 0) {
        printf("  PASSED\n");
        return 0;
    } else {
        printf("  FAILED\n");
        return 1;
    }
}


static int test_multiple_producers(void) {
    printf("\n=== Test 5: Multiple producers ===\n");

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
            make_ad(MOV_RI, 5, 0),
            make_abc(CHAN_RECV, 1, 0, 2),
            make_abc(ADD_IU_RR, 5, 5, 1),
            make_abc(CHAN_RECV, 1, 0, 2),
            make_abc(ADD_IU_RR, 5, 5, 1),
            make_abc(CHAN_RECV, 1, 0, 2),
            make_abc(ADD_IU_RR, 5, 5, 1),
            make_ad(FS_RET, 5, 1),
        };
        build_function(&prog->functions[1], NULL, 0,
                       code, sizeof(code)/sizeof(code[0]), 1, 5);
    }

    {
        uint32_t consts[] = { 1, 0 };
        uint32_t code[] = {
            make_ad(MOV_RI, 10, 0),
            make_abc(CHAN_NEW, 0, 10, 0),

            make_ad(PROC_SPAWN, 1, 1),
            make_abc(PROC_SET_ARG_CHAN, 1, 0, 0),
            make_ad(MOV_RI, 11, 10),
            make_abc(PROC_SET_ARG, 1, 11, 1),
            make_ad(PROC_START, 1, 0),

            make_ad(PROC_SPAWN, 2, 1),
            make_abc(PROC_SET_ARG_CHAN, 2, 0, 0),
            make_ad(MOV_RI, 11, 20),
            make_abc(PROC_SET_ARG, 2, 11, 1),
            make_ad(PROC_START, 2, 0),

            make_ad(PROC_SPAWN, 3, 1),
            make_abc(PROC_SET_ARG_CHAN, 3, 0, 0),
            make_ad(MOV_RI, 11, 30),
            make_abc(PROC_SET_ARG, 3, 11, 1),
            make_ad(PROC_START, 3, 0),

            make_ad(PROC_SPAWN, 4, 2),
            make_abc(PROC_SET_ARG_CHAN, 4, 0, 0),
            make_ad(PROC_START, 4, 0),

            make_abc(PROC_AWAIT, 5, 4, 9),
            make_abc(PROC_GET_RET, 5, 4, 5),
            make_abc(PROC_AWAIT, 6, 1, 9),
            make_abc(PROC_AWAIT, 7, 2, 9),
            make_abc(PROC_AWAIT, 8, 3, 9),

            make_ad(CHAN_CLOSE, 0, 0),
            make_ad(FS_RET, 5, 1),
        };
        build_function(&prog->functions[2], consts, 2,
                       code, sizeof(code)/sizeof(code[0]), 0, 11);
    }

    uint8_t exit_status;
    uint64_t result = run_and_get_result(prog, 2, &exit_status);
    free_program(prog);

    printf("  Sum: %lu (expected 60), exit_status: %u\n",
           (unsigned long)result, exit_status);

    if (result == 60 && exit_status == 0) {
        printf("  PASSED\n");
        return 0;
    } else {
        printf("  FAILED\n");
        return 1;
    }
}


static int test_multiple_receivers_fifo(void) {
    printf("\n=== Test 6 (T01): Multiple receivers FIFO ===\n");

    tv_loaded_program* prog = create_program(3, 2, 0);

    {
        uint32_t code[] = {
            make_abc(CHAN_RECV, 1, 0, 2),
            make_ad(FS_RET, 1, 1),
        };
        build_function(&prog->functions[0], NULL, 0,
                       code, sizeof(code)/sizeof(code[0]), 1, 2);
    }

    {
        uint32_t code[] = {
            make_ad(MOV_RI, 1, 10),
            make_abc(CHAN_SEND, 0, 2, 1),
            make_ad(MOV_RI, 1, 20),
            make_abc(CHAN_SEND, 0, 2, 1),
            make_ad(MOV_RI, 1, 30),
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
            make_ad(MOV_RI, 15, 0),
            make_abc(CHAN_NEW, 0, 15, 0),

            make_ad(PROC_SPAWN, 1, 1),
            make_abc(PROC_SET_ARG_CHAN, 1, 0, 0),
            make_ad(PROC_START, 1, 0),

            make_ad(PROC_SPAWN, 2, 1),
            make_abc(PROC_SET_ARG_CHAN, 2, 0, 0),
            make_ad(PROC_START, 2, 0),

            make_ad(PROC_SPAWN, 3, 1),
            make_abc(PROC_SET_ARG_CHAN, 3, 0, 0),
            make_ad(PROC_START, 3, 0),

            make_ad(PROC_SPAWN, 4, 2),
            make_abc(PROC_SET_ARG_CHAN, 4, 0, 0),
            make_ad(PROC_START, 4, 0),

            make_abc(PROC_AWAIT, 5, 1, 14),
            make_abc(PROC_GET_RET, 5, 1, 1),

            make_abc(PROC_AWAIT, 6, 2, 14),
            make_abc(PROC_GET_RET, 6, 2, 1),

            make_abc(PROC_AWAIT, 7, 3, 14),
            make_abc(PROC_GET_RET, 7, 3, 1),

            make_abc(PROC_AWAIT, 8, 4, 14),

            make_abc(ADD_IU_RR, 10, 5, 6),
            make_abc(ADD_IU_RR, 10, 10, 7),

            make_ad(CHAN_CLOSE, 0, 0),
            make_ad(FS_RET, 10, 1),
        };
        build_function(&prog->functions[2], consts, 2,
                       code, sizeof(code)/sizeof(code[0]), 0, 15);
    }

    uint8_t exit_status;
    uint64_t result = run_and_get_result(prog, 4, &exit_status);
    free_program(prog);

    printf("  Sum: %lu (expected 60), exit_status: %u\n",
           (unsigned long)result, exit_status);

    if (result == 60 && exit_status == 0) {
        printf("  PASSED\n");
        return 0;
    } else {
        printf("  FAILED\n");
        return 1;
    }
}


static int test_close_with_buffered_data(void) {
    printf("\n=== Test 7 (T02): Close with buffered data ===\n");

    tv_loaded_program* prog = create_program(3, 2, 0);

    {
        uint32_t code[] = {
            make_ad(MOV_RI, 1, 1),
            make_abc(CHAN_SEND, 0, 2, 1),
            make_ad(MOV_RI, 1, 2),
            make_abc(CHAN_SEND, 0, 2, 1),
            make_ad(MOV_RI, 1, 3),
            make_abc(CHAN_SEND, 0, 2, 1),
            make_ad(MOV_RI, 1, 4),
            make_abc(CHAN_SEND, 0, 2, 1),
            make_ad(CHAN_CLOSE, 0, 0),
            make_ad(MOV_RI, 3, 0),
            make_ad(FS_RET, 3, 1),
        };
        build_function(&prog->functions[0], NULL, 0,
                       code, sizeof(code)/sizeof(code[0]), 1, 3);
    }

    {
        uint32_t code[] = {
            make_ad(MOV_RI, 5, 0),
            make_abc(CHAN_RECV, 1, 0, 2),
            make_abc(ADD_IU_RR, 5, 5, 1),
            make_abc(CHAN_RECV, 1, 0, 2),
            make_abc(ADD_IU_RR, 5, 5, 1),
            make_abc(CHAN_RECV, 1, 0, 2),
            make_abc(ADD_IU_RR, 5, 5, 1),
            make_abc(CHAN_RECV, 1, 0, 2),
            make_abc(ADD_IU_RR, 5, 5, 1),
            make_abc(CHAN_RECV, 1, 0, 2),
            make_ad(MOV_RI, 6, 10),
            make_abc(MUL_IU_RR, 7, 5, 6),
            make_abc(ADD_IU_RR, 7, 7, 2),
            make_ad(FS_RET, 7, 1),
        };
        build_function(&prog->functions[1], NULL, 0,
                       code, sizeof(code)/sizeof(code[0]), 1, 7);
    }

    {
        uint32_t consts[] = { 1, 0 };
        uint32_t code[] = {
            make_ad(MOV_RI, 10, 4),
            make_abc(CHAN_NEW, 0, 10, 0),

            make_ad(PROC_SPAWN, 1, 1),
            make_abc(PROC_SET_ARG_CHAN, 1, 0, 0),
            make_ad(PROC_START, 1, 0),

            make_ad(PROC_SPAWN, 2, 2),
            make_abc(PROC_SET_ARG_CHAN, 2, 0, 0),
            make_ad(PROC_START, 2, 0),

            make_abc(PROC_AWAIT, 3, 2, 9),
            make_abc(PROC_GET_RET, 3, 2, 7),
            make_abc(PROC_AWAIT, 4, 1, 9),
            make_ad(FS_RET, 3, 1),
        };
        build_function(&prog->functions[2], consts, 2,
                       code, sizeof(code)/sizeof(code[0]), 0, 10);
    }

    uint8_t exit_status;
    uint64_t result = run_and_get_result(prog, 2, &exit_status);
    free_program(prog);

    printf("  Result: %lu (expected 102), exit_status: %u\n",
           (unsigned long)result, exit_status);

    if (result == 102 && exit_status == 0) {
        printf("  PASSED\n");
        return 0;
    } else {
        printf("  FAILED\n");
        return 1;
    }
}


static int test_send_on_closed(void) {
    printf("\n=== Test 8 (T03): Send on closed channel ===\n");

    tv_loaded_program* prog = create_program(2, 1, 0);

    {
        uint32_t code[] = {
            make_ad(CHAN_CLOSE, 0, 0),
            make_ad(MOV_RI, 1, 0),
            make_ad(FS_RET, 1, 1),
        };
        build_function(&prog->functions[0], NULL, 0,
                       code, sizeof(code)/sizeof(code[0]), 1, 1);
    }

    {
        uint32_t consts[] = { 0 };
        uint32_t code[] = {
            make_ad(MOV_RI, 10, 2),
            make_abc(CHAN_NEW, 0, 10, 0),

            make_ad(PROC_SPAWN, 1, 1),
            make_abc(PROC_SET_ARG_CHAN, 1, 0, 0),
            make_ad(PROC_START, 1, 0),
            make_abc(PROC_AWAIT, 2, 1, 9),

            make_ad(MOV_RI, 3, 42),
            make_abc(CHAN_SEND, 0, 4, 3),

            make_ad(FS_RET, 4, 1),
        };
        build_function(&prog->functions[1], consts, 1,
                       code, sizeof(code)/sizeof(code[0]), 0, 10);
    }

    uint8_t exit_status;
    uint64_t result = run_and_get_result(prog, 2, &exit_status);
    free_program(prog);

    printf("  Send status: %lu (expected %d=TV_CHAN_CLOSED), exit: %u\n",
           (unsigned long)result, TV_CHAN_CLOSED, exit_status);

    if (result == TV_CHAN_CLOSED && exit_status == 0) {
        printf("  PASSED\n");
        return 0;
    } else {
        printf("  FAILED\n");
        return 1;
    }
}


static int test_close_wakes_blocked_senders(void) {
    printf("\n=== Test 9 (T04): Close wakes all blocked senders ===\n");

    tv_loaded_program* prog = create_program(3, 2, 0);

    {
        uint32_t code[] = {
            make_abc(CHAN_SEND, 0, 2, 1),
            make_ad(FS_RET, 2, 1),
        };
        build_function(&prog->functions[0], NULL, 0,
                       code, sizeof(code)/sizeof(code[0]), 2, 2);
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
            make_ad(MOV_RI, 15, 0),
            make_abc(CHAN_NEW, 0, 15, 0),

            make_ad(PROC_SPAWN, 1, 1),
            make_abc(PROC_SET_ARG_CHAN, 1, 0, 0),
            make_ad(MOV_RI, 15, 1),
            make_abc(PROC_SET_ARG, 1, 15, 1),
            make_ad(PROC_START, 1, 0),

            make_ad(PROC_SPAWN, 2, 1),
            make_abc(PROC_SET_ARG_CHAN, 2, 0, 0),
            make_ad(MOV_RI, 15, 2),
            make_abc(PROC_SET_ARG, 2, 15, 1),
            make_ad(PROC_START, 2, 0),

            make_ad(PROC_SPAWN, 3, 1),
            make_abc(PROC_SET_ARG_CHAN, 3, 0, 0),
            make_ad(MOV_RI, 15, 3),
            make_abc(PROC_SET_ARG, 3, 15, 1),
            make_ad(PROC_START, 3, 0),

            make_ad(PROC_SPAWN, 4, 2),
            make_abc(PROC_SET_ARG_CHAN, 4, 0, 0),
            make_ad(PROC_START, 4, 0),

            make_abc(PROC_AWAIT, 5, 1, 14),
            make_abc(PROC_GET_RET, 5, 1, 2),

            make_abc(PROC_AWAIT, 6, 2, 14),
            make_abc(PROC_GET_RET, 6, 2, 2),

            make_abc(PROC_AWAIT, 7, 3, 14),
            make_abc(PROC_GET_RET, 7, 3, 2),

            make_abc(PROC_AWAIT, 8, 4, 14),

            make_abc(ADD_IU_RR, 10, 5, 6),
            make_abc(ADD_IU_RR, 10, 10, 7),

            make_ad(FS_RET, 10, 1),
        };
        build_function(&prog->functions[2], consts, 2,
                       code, sizeof(code)/sizeof(code[0]), 0, 15);
    }

    uint8_t exit_status;
    uint64_t result = run_and_get_result(prog, 4, &exit_status);
    free_program(prog);

    printf("  Sum of statuses: %lu (expected 6), exit_status: %u\n",
           (unsigned long)result, exit_status);

    if (result == 6 && exit_status == 0) {
        printf("  PASSED\n");
        return 0;
    } else {
        printf("  FAILED\n");
        return 1;
    }
}


static int test_close_wakes_blocked_receivers(void) {
    printf("\n=== Test 10 (T05): Close wakes all blocked receivers ===\n");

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
            make_ad(MOV_RI, 15, 0),
            make_abc(CHAN_NEW, 0, 15, 0),

            make_ad(PROC_SPAWN, 1, 1),
            make_abc(PROC_SET_ARG_CHAN, 1, 0, 0),
            make_ad(PROC_START, 1, 0),

            make_ad(PROC_SPAWN, 2, 1),
            make_abc(PROC_SET_ARG_CHAN, 2, 0, 0),
            make_ad(PROC_START, 2, 0),

            make_ad(PROC_SPAWN, 3, 1),
            make_abc(PROC_SET_ARG_CHAN, 3, 0, 0),
            make_ad(PROC_START, 3, 0),

            make_ad(PROC_SPAWN, 4, 2),
            make_abc(PROC_SET_ARG_CHAN, 4, 0, 0),
            make_ad(PROC_START, 4, 0),

            make_abc(PROC_AWAIT, 5, 1, 14),
            make_abc(PROC_GET_RET, 5, 1, 2),

            make_abc(PROC_AWAIT, 6, 2, 14),
            make_abc(PROC_GET_RET, 6, 2, 2),

            make_abc(PROC_AWAIT, 7, 3, 14),
            make_abc(PROC_GET_RET, 7, 3, 2),

            make_abc(PROC_AWAIT, 8, 4, 14),

            make_abc(ADD_IU_RR, 10, 5, 6),
            make_abc(ADD_IU_RR, 10, 10, 7),

            make_ad(FS_RET, 10, 1),
        };
        build_function(&prog->functions[2], consts, 2,
                       code, sizeof(code)/sizeof(code[0]), 0, 15);
    }

    uint8_t exit_status;
    uint64_t result = run_and_get_result(prog, 4, &exit_status);
    free_program(prog);

    printf("  Sum of statuses: %lu (expected 6), exit_status: %u\n",
           (unsigned long)result, exit_status);

    if (result == 6 && exit_status == 0) {
        printf("  PASSED\n");
        return 0;
    } else {
        printf("  FAILED\n");
        return 1;
    }
}


static int test_channel_multi_process(void) {
    printf("\n=== Test 11 (T06): Channel multi-use across processes ===\n");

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
            make_abc(CHAN_RECV, 1, 0, 2),
            make_ad(FS_RET, 1, 1),
        };
        build_function(&prog->functions[1], NULL, 0,
                       code, sizeof(code)/sizeof(code[0]), 1, 2);
    }

    {
        uint32_t consts[] = { 1, 0 };
        uint32_t code[] = {
            make_ad(MOV_RI, 20, 2),
            make_abc(CHAN_NEW, 0, 20, 0),

            make_ad(PROC_SPAWN, 1, 1),
            make_abc(PROC_SET_ARG_CHAN, 1, 0, 0),
            make_ad(MOV_RI, 20, 1),
            make_abc(PROC_SET_ARG, 1, 20, 1),
            make_ad(PROC_START, 1, 0),

            make_ad(PROC_SPAWN, 2, 1),
            make_abc(PROC_SET_ARG_CHAN, 2, 0, 0),
            make_ad(MOV_RI, 20, 2),
            make_abc(PROC_SET_ARG, 2, 20, 1),
            make_ad(PROC_START, 2, 0),

            make_ad(PROC_SPAWN, 3, 1),
            make_abc(PROC_SET_ARG_CHAN, 3, 0, 0),
            make_ad(MOV_RI, 20, 3),
            make_abc(PROC_SET_ARG, 3, 20, 1),
            make_ad(PROC_START, 3, 0),

            make_ad(PROC_SPAWN, 4, 1),
            make_abc(PROC_SET_ARG_CHAN, 4, 0, 0),
            make_ad(MOV_RI, 20, 4),
            make_abc(PROC_SET_ARG, 4, 20, 1),
            make_ad(PROC_START, 4, 0),

            make_ad(PROC_SPAWN, 5, 2),
            make_abc(PROC_SET_ARG_CHAN, 5, 0, 0),
            make_ad(PROC_START, 5, 0),

            make_ad(PROC_SPAWN, 6, 2),
            make_abc(PROC_SET_ARG_CHAN, 6, 0, 0),
            make_ad(PROC_START, 6, 0),

            make_ad(PROC_SPAWN, 7, 2),
            make_abc(PROC_SET_ARG_CHAN, 7, 0, 0),
            make_ad(PROC_START, 7, 0),

            make_ad(PROC_SPAWN, 8, 2),
            make_abc(PROC_SET_ARG_CHAN, 8, 0, 0),
            make_ad(PROC_START, 8, 0),

            make_abc(PROC_AWAIT, 10, 5, 19),
            make_abc(PROC_GET_RET, 10, 5, 1),

            make_abc(PROC_AWAIT, 11, 6, 19),
            make_abc(PROC_GET_RET, 11, 6, 1),

            make_abc(PROC_AWAIT, 12, 7, 19),
            make_abc(PROC_GET_RET, 12, 7, 1),

            make_abc(PROC_AWAIT, 13, 8, 19),
            make_abc(PROC_GET_RET, 13, 8, 1),

            make_abc(PROC_AWAIT, 14, 1, 19),
            make_abc(PROC_AWAIT, 14, 2, 19),
            make_abc(PROC_AWAIT, 14, 3, 19),
            make_abc(PROC_AWAIT, 14, 4, 19),

            make_abc(ADD_IU_RR, 15, 10, 11),
            make_abc(ADD_IU_RR, 15, 15, 12),
            make_abc(ADD_IU_RR, 15, 15, 13),

            make_ad(CHAN_CLOSE, 0, 0),
            make_ad(FS_RET, 15, 1),
        };
        build_function(&prog->functions[2], consts, 2,
                       code, sizeof(code)/sizeof(code[0]), 0, 20);
    }

    uint8_t exit_status;
    uint64_t result = run_and_get_result(prog, 4, &exit_status);
    free_program(prog);

    printf("  Sum: %lu (expected 10), exit_status: %u\n",
           (unsigned long)result, exit_status);

    if (result == 10 && exit_status == 0) {
        printf("  PASSED\n");
        return 0;
    } else {
        printf("  FAILED\n");
        return 1;
    }
}


static int test_try_send_unbuffered_no_receiver(void) {
    printf("\n=== Test 12 (T07): Try_send unbuffered, no receiver ===\n");

    tv_loaded_program* prog = create_program(1, 0, 0);

    {
        uint32_t code[] = {
            make_ad(MOV_RI, 10, 0),
            make_abc(CHAN_NEW, 0, 10, 0),

            make_ad(MOV_RI, 1, 42),
            make_abc(CHAN_TRY_SEND, 0, 1, 2),

            make_ad(CHAN_CLOSE, 0, 0),
            make_ad(FS_RET, 2, 1),
        };
        build_function(&prog->functions[0], NULL, 0,
                       code, sizeof(code)/sizeof(code[0]), 0, 10);
    }

    uint8_t exit_status;
    uint64_t result = run_and_get_result(prog, 1, &exit_status);
    free_program(prog);

    printf("  Status: %lu (expected %d=TV_CHAN_FULL), exit: %u\n",
           (unsigned long)result, TV_CHAN_FULL, exit_status);

    if (result == TV_CHAN_FULL && exit_status == 0) {
        printf("  PASSED\n");
        return 0;
    } else {
        printf("  FAILED\n");
        return 1;
    }
}


static int test_try_send_wakes_receiver(void) {
    printf("\n=== Test 13 (T08): Try_send wakes blocked receiver ===\n");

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
            make_ad(MOV_RI, 10, 2),
            make_abc(CHAN_NEW, 0, 10, 0),

            make_ad(PROC_SPAWN, 1, 1),
            make_abc(PROC_SET_ARG_CHAN, 1, 0, 0),
            make_ad(PROC_START, 1, 0),

            make_ad(PROC_YIELD, 0, 0),

            make_ad(MOV_RI, 3, 99),
            make_abc(CHAN_TRY_SEND, 0, 3, 4),

            make_abc(PROC_AWAIT, 5, 1, 9),
            make_abc(PROC_GET_RET, 5, 1, 1),

            make_ad(CHAN_CLOSE, 0, 0),

            make_ad(MOV_RI, 6, 10),
            make_abc(MUL_IU_RR, 7, 5, 6),
            make_abc(ADD_IU_RR, 7, 7, 4),
            make_ad(FS_RET, 7, 1),
        };
        build_function(&prog->functions[1], consts, 1,
                       code, sizeof(code)/sizeof(code[0]), 0, 10);
    }

    uint8_t exit_status;
    uint64_t result = run_and_get_result(prog, 2, &exit_status);
    free_program(prog);

    printf("  Result: %lu (expected 990), exit_status: %u\n",
           (unsigned long)result, exit_status);

    if (result == 990 && exit_status == 0) {
        printf("  PASSED\n");
        return 0;
    } else {
        printf("  FAILED\n");
        return 1;
    }
}


static int test_tryrecv_backfill_slot(void) {
    printf("\n=== Test 14: try_recv backfills the tail slot, not the vacated head ===\n");

    tv_loaded_program* prog = create_program(1, 0, 0);
    {
        uint32_t code[] = { make_ad(MOV_RI, 0, 0), make_ad(FS_RET, 0, 1) };
        build_function(&prog->functions[0], NULL, 0, code, 2, 0, 3);
    }
    tv_runtime* rt = tv_runtime_create(prog, 1, 0, 64);
    tv_process* root = rt->root_process;
    tv_process* sender = tv_process_create(rt, root, 0);

    tv_channel* ch = tv_channel_create(1);
    int failed = 0;
    if (!ch || ch->capacity != 1 || ch->mask != 1) {
        printf("  FAILED: channel geometry (cap %zu mask %zu)\n",
               ch ? ch->capacity : 0, ch ? ch->mask : 0);
        return 1;
    }

    /* With no export, sender_pid is a payload tag. Both values are
     * scalars. The parking pin below still uses the real sender PID. */
    ch->buffer[0].value.u64 = 11;
    ch->buffer[0].export_handle = 0;
    ch->buffer[0].sender_pid = 0;
    atomic_store_explicit(&ch->tail, 1, memory_order_relaxed);

    /* a sender blocked on the full ring, second message in hand */
    tv_wait_node* n = &sender->inline_wait_node;
    memset(n, 0, sizeof *n);
    n->process = sender;
    n->value.u64 = 22;
    n->is_inline = 1;
    n->sender_pid = 0;
    tv_pid_ref_inc(&rt->pid_table, sender->pid);
    wq_push(&ch->senders, n);
    {
        tv_packed_state_t ps = tv_ps_load(&sender->packed_state);
        while (1) {
            tv_packed_state_t d = ps_set_state(ps, TV_PROC_WAITING_CHAN);
            if (tv_ps_cas(&sender->packed_state, &ps, d)) break;
        }
    }

    tv_reg* R = root->core.base;
    R[1].ptr = (uintptr_t)ch;

    tv_asm_chan_try_recv(&root->core, 0, 1, 2);
    if (R[2].u64 != TV_CHAN_OK || R[0].u64 != 11) {
        printf("  FAILED: first recv (status %llu value %llu)\n",
               (unsigned long long)R[2].u64, (unsigned long long)R[0].u64);
        failed = 1;
    }

    tv_asm_chan_try_recv(&root->core, 0, 1, 2);
    if (R[2].u64 != TV_CHAN_OK) {
        printf("  FAILED: second recv status %llu\n",
               (unsigned long long)R[2].u64);
        failed = 1;
    }
    if (R[0].u64 != 22) {
        printf("  FAILED: the backfill landed in the vacated slot — "
               "second recv read %llu, expected 22\n",
               (unsigned long long)R[0].u64);
        failed = 1;
    }

    tv_channel_release(ch, rt);
    tv_runtime_destroy(rt, 1);
    free_program(prog);

    if (!failed) printf("  PASSED\n");
    return failed;
}

static int test_park_writes_payload_fields(void) {
    printf("\n=== Test 15: a park writes the payload trio; removal reads no residue ===\n");

    tv_loaded_program* prog = create_program(1, 0, 0);
    {
        uint32_t code[] = { make_ad(MOV_RI, 0, 0), make_ad(FS_RET, 0, 1) };
        build_function(&prog->functions[0], NULL, 0, code, 2, 0, 3);
    }
    tv_runtime* rt = tv_runtime_create(prog, 1, 0, 64);
    tv_process* root = rt->root_process;
    tv_process* owner    = tv_process_create(rt, root, 0);
    tv_process* receiver = tv_process_create(rt, root, 0);
    int failed = 0;

    void* obj = tv_gc_alloc(owner->core.gc, 48, TV_OBJ_ARRAY);
    memset((char*)obj + 8, 0, 40);
    uint32_t h = tv_export_alloc(&owner->export_table, obj);
    tv_pid_ref_inc(&rt->pid_table, owner->pid);
    uint32_t held = atomic_load_explicit(
        &rt->pid_table.entries[owner->pid].refcount, memory_order_acquire);

    /* residue a prior blocking send leaves in the inline node */
    receiver->inline_wait_node.value.u64 = 99;
    receiver->inline_wait_node.export_handle = h;
    receiver->inline_wait_node.sender_pid = owner->pid;

    {
        tv_packed_state_t ps = tv_ps_load(&receiver->packed_state);
        while (1) {
            tv_packed_state_t d = ps_set_state(ps, TV_PROC_RUNNING);
            if (tv_ps_cas(&receiver->packed_state, &ps, d)) break;
        }
    }

    tv_channel* ch = tv_channel_create(1);
    int rc = tv_channel_recv(ch, receiver, 0, 1);
    if (rc != TV_CHAN_BLOCKED) {
        printf("  FAILED: recv on empty did not block (rc %d)\n", rc);
        failed = 1;
    }

    chan_lock(ch);
    wq_remove_node(&ch->receivers, &receiver->inline_wait_node, rt);
    atomic_store_explicit(&receiver->blocked_channel, (tv_channel*)NULL,
                          memory_order_relaxed);
    atomic_store_explicit(&receiver->blocked_queue, (tv_wait_queue*)NULL,
                          memory_order_relaxed);
    chan_unlock(ch);
    tv_pid_ref_dec(rt, receiver->pid);

    uint32_t after = atomic_load_explicit(
        &rt->pid_table.entries[owner->pid].refcount, memory_order_acquire);
    if (after != held) {
        printf("  FAILED: the removal read residue and stole a pid ref "
               "(%u -> %u)\n", held, after);
        failed = 1;
    }
    if (receiver->inline_wait_node.export_handle != 0
        || receiver->inline_wait_node.sender_pid != 0) {
        printf("  FAILED: the receive park left the payload trio unwritten "
               "(handle %u, pid %u)\n",
               receiver->inline_wait_node.export_handle,
               receiver->inline_wait_node.sender_pid);
        failed = 1;
    }

    tv_pid_ref_dec(rt, owner->pid);
    tv_channel_release(ch, rt);
    tv_runtime_destroy(rt, 1);
    free_program(prog);

    if (!failed) printf("  PASSED\n");
    return failed;
}

static int test_select_park_writes_payload(void) {
    printf("\n=== Test 16: a select receive case parks with the trio zeroed ===\n");

    tv_loaded_program* prog = create_program(1, 0, 0);
    {
        uint32_t code[] = { make_ad(MOV_RI, 0, 0), make_ad(FS_RET, 0, 1) };
        build_function(&prog->functions[0], NULL, 0, code, 2, 0, 3);
    }
    tv_runtime* rt = tv_runtime_create(prog, 1, 0, 64);
    tv_process* root = rt->root_process;
    tv_process* owner    = tv_process_create(rt, root, 0);
    tv_process* selector = tv_process_create(rt, root, 0);
    int failed = 0;

    void* obj = tv_gc_alloc(owner->core.gc, 48, TV_OBJ_ARRAY);
    memset((char*)obj + 8, 0, 40);
    uint32_t h = tv_export_alloc(&owner->export_table, obj);
    tv_pid_ref_inc(&rt->pid_table, owner->pid);
    uint32_t held = atomic_load_explicit(
        &rt->pid_table.entries[owner->pid].refcount, memory_order_acquire);

    /* recycled-node residue: seed the thread-local freelist with poison */
    tv_wait_node* pn = tv_wait_node_alloc();
    pn->is_inline = 0;
    pn->value.u64 = 99;
    pn->export_handle = h;
    pn->sender_pid = owner->pid;
    tv_wait_node_free(pn);

    {
        tv_packed_state_t ps = tv_ps_load(&selector->packed_state);
        while (1) {
            tv_packed_state_t d = ps_set_state(ps, TV_PROC_RUNNING);
            if (tv_ps_cas(&selector->packed_state, &ps, d)) break;
        }
    }

    tv_channel* ch = tv_channel_create(1);
    tv_select_token* tok = tv_select_token_alloc();
    memset(tok, 0, sizeof *tok);
    tok->result_reg = 2;
    tv_select_case cs;
    memset(&cs, 0, sizeof cs);
    cs.channel = ch;
    cs.is_send = 0;
    cs.dest_reg = 0;
    tv_select_ctx ctx;
    memset(&ctx, 0, sizeof ctx);
    ctx.cases = &cs;
    ctx.num_cases = 1;
    ctx.token = tok;
    ctx.cases_inline = 1;

    tv_pid_entry* entry = &rt->pid_table.entries[selector->pid];
    uint32_t before = atomic_load(&entry->refcount);
    int rc = tv_select_wait_slow(&ctx, selector);
    if (rc != TV_SELECT_BLOCKED) {
        printf("  FAILED: slow select did not block (rc %d)\n", rc);
        failed = 1;
    }

    /* After the parking worker returns, only the node pins the process.
     * The node and context each retain one token reference. */
    if (atomic_load(&entry->refcount) != before + 1 || atomic_load(&tok->refcount) != 2) {
        printf("  FAILED: select park left unbalanced references\n");
        failed = 1;
    }

    tv_wait_node* parked = atomic_load_explicit(&ch->receivers.head,
                                                memory_order_acquire);
    if (!parked) {
        printf("  FAILED: no node parked on the receivers queue\n");
        failed = 1;
    } else if (parked->export_handle != 0 || parked->sender_pid != 0) {
        printf("  FAILED: the select park reused residue (handle %u, pid %u)\n",
               parked->export_handle, parked->sender_pid);
        failed = 1;
    }

    /* unwind as the TOCTOU restart does: unlink, release the node's token
       ref, consume (returns the parking pin), then drop the owner ref */
    if (parked) {
        chan_lock(ch);
        atomic_store_explicit(&ch->receivers.head, parked->next,
                              memory_order_release);
        if (!parked->next) ch->receivers.tail = NULL;
        chan_unlock(ch);
        tv_select_token_release(parked->select_token);
        tv_wait_node_consume(parked);
    }
    tv_select_token_release(tok);

    /* A fatal kill refuses the park after registration. The caller still
     * owns its context and must be able to sweep the one remaining node. */
    tv_ps_unpark_self(&selector->packed_state, TV_PROC_RUNNING);
    tv_ps_or_kill_flags(&selector->packed_state, TV_KILL_FATAL);
    ctx.token = tv_select_token_alloc();
    ctx.token->result_reg = 2;
    ctx.armed = 1;
    rc = tv_select_wait_slow(&ctx, selector);
    if (rc != TV_SELECT_KILLED || atomic_load(&ctx.token->refcount) != 2 ||
        atomic_load(&entry->refcount) != before + 1) {
        printf("  FAILED: refused select park left unbalanced references\n");
        failed = 1;
    }
    tv_ps_set_token(&selector->packed_state, 0);
    tv_select_abandon(&ctx, selector);
    if (atomic_load(&entry->refcount) != before) {
        printf("  FAILED: selector still pinned after cleanup\n");
        failed = 1;
    }

    uint32_t after = atomic_load_explicit(
        &rt->pid_table.entries[owner->pid].refcount, memory_order_acquire);
    if (after != held) {
        printf("  FAILED: the unwind disturbed the owner's references "
               "(%u -> %u)\n", held, after);
        failed = 1;
    }

    tv_pid_ref_dec(rt, owner->pid);
    tv_channel_release(ch, rt);
    tv_runtime_destroy(rt, 1);
    free_program(prog);

    if (!failed) printf("  PASSED\n");
    return failed;
}

static int test_asm_tryrecv_channel_value_recorded(void) {
    printf("\n=== Test 20: asm try-recv records a channel taken from the buffer ===\n");

    tv_loaded_program* prog = create_program(1, 0, 0);
    {
        uint32_t code[] = { make_ad(MOV_RI, 0, 0), make_ad(FS_RET, 0, 1) };
        build_function(&prog->functions[0], NULL, 0, code, 2, 0, 3);
    }
    tv_runtime* rt = tv_runtime_create(prog, 1, 0, 64);
    tv_process* root = rt->root_process;
    int failed = 0;

    tv_channel* transport = tv_channel_create(1);
    tv_channel* payload = tv_channel_create(1);
    uint32_t base = atomic_load_explicit(&payload->refcount, memory_order_acquire);

    atomic_fetch_add(&payload->refcount, 1);
    transport->buffer[0].value.ptr = (uintptr_t)payload;
    transport->buffer[0].export_handle = TV_EXPORT_HANDLE_CHAN;
    transport->buffer[0].sender_pid = 0;
    atomic_store_explicit(&transport->tail, 1, memory_order_relaxed);

    tv_reg* R = root->core.base;
    R[1].ptr = (uintptr_t)transport;
    tv_asm_chan_try_recv(&root->core, 0, 1, 2);
    if (R[2].u64 != TV_CHAN_OK) {
        printf("  FAILED: asm try-recv rc %llu\n", (unsigned long long)R[2].u64);
        failed = 1;
    }

    tv_proc_chan_release_all(root, rt);
    uint32_t after = atomic_load_explicit(&payload->refcount, memory_order_acquire);
    if (after != base) {
        printf("  FAILED: the asm-received channel leaked its ref "
               "(%u -> %u, base %u)\n", base + 1, after, base);
        failed = 1;
    }

    tv_channel_release(transport, rt);
    tv_channel_release(payload, rt);
    tv_runtime_destroy(rt, 1);
    free_program(prog);

    if (!failed) printf("  PASSED\n");
    return failed;
}

static int test_asm_tryrecv_drain_channel_recorded(void) {
    printf("\n=== Test 21: asm try-recv records a channel drained from a sender ===\n");

    tv_loaded_program* prog = create_program(1, 0, 0);
    {
        uint32_t code[] = { make_ad(MOV_RI, 0, 0), make_ad(FS_RET, 0, 1) };
        build_function(&prog->functions[0], NULL, 0, code, 2, 0, 3);
    }
    tv_runtime* rt = tv_runtime_create(prog, 1, 0, 64);
    tv_process* root = rt->root_process;
    tv_process* sender = tv_process_create(rt, root, 0);
    int failed = 0;

    tv_channel* transport = tv_channel_create(1);
    tv_channel* payload = tv_channel_create(1);
    uint32_t base = atomic_load_explicit(&payload->refcount, memory_order_acquire);

    /* empty ring, a plain channel-send parked on it: the drain takes the
       empty-buffer sender path (vm_asm.c:714) */
    atomic_fetch_add(&payload->refcount, 1);
    tv_wait_node* n = &sender->inline_wait_node;
    memset(n, 0, sizeof *n);
    n->process = sender;
    n->value.ptr = (uintptr_t)payload;
    n->export_handle = TV_EXPORT_HANDLE_CHAN;
    n->sender_pid = 0;
    n->status_reg = 2;
    n->is_inline = 1;
    tv_pid_ref_inc(&rt->pid_table, sender->pid);
    wq_push(&transport->senders, n);
    {
        tv_packed_state_t ps = tv_ps_load(&sender->packed_state);
        while (1) {
            tv_packed_state_t d = ps_set_state(ps, TV_PROC_WAITING_CHAN);
            if (tv_ps_cas(&sender->packed_state, &ps, d)) break;
        }
    }

    tv_reg* R = root->core.base;
    R[1].ptr = (uintptr_t)transport;
    tv_asm_chan_try_recv(&root->core, 0, 1, 2);
    if (R[2].u64 != TV_CHAN_OK || R[0].ptr != (uintptr_t)payload) {
        printf("  FAILED: drain recv (status %llu)\n",
               (unsigned long long)R[2].u64);
        failed = 1;
    }

    tv_proc_chan_release_all(root, rt);
    uint32_t after = atomic_load_explicit(&payload->refcount, memory_order_acquire);
    if (after != base) {
        printf("  FAILED: the drained channel leaked its ref "
               "(%u -> %u, base %u)\n", base + 1, after, base);
        failed = 1;
    }

    tv_channel_release(transport, rt);
    tv_channel_release(payload, rt);
    tv_runtime_destroy(rt, 1);
    free_program(prog);

    if (!failed) printf("  PASSED\n");
    return failed;
}

static int test_recv_channel_value_recorded(void) {
    printf("\n=== Test 19: a channel received from the buffer is recorded ===\n");

    tv_loaded_program* prog = create_program(1, 0, 0);
    {
        uint32_t code[] = { make_ad(MOV_RI, 0, 0), make_ad(FS_RET, 0, 1) };
        build_function(&prog->functions[0], NULL, 0, code, 2, 0, 3);
    }
    tv_runtime* rt = tv_runtime_create(prog, 1, 0, 64);
    tv_process* receiver = tv_process_create(rt, rt->root_process, 0);
    int failed = 0;

    tv_channel* transport = tv_channel_create(1);
    tv_channel* payload = tv_channel_create(1);
    uint32_t base = atomic_load_explicit(&payload->refcount, memory_order_acquire);

    /* a channel value buffered on the transport, as a sender's handoff leaves
       it: +1 on the payload, the sentinel handle */
    atomic_fetch_add(&payload->refcount, 1);
    transport->buffer[0].value.ptr = (uintptr_t)payload;
    transport->buffer[0].export_handle = TV_EXPORT_HANDLE_CHAN;
    transport->buffer[0].sender_pid = 0;
    atomic_store_explicit(&transport->tail, 1, memory_order_relaxed);

    {
        tv_packed_state_t ps = tv_ps_load(&receiver->packed_state);
        while (1) {
            tv_packed_state_t d = ps_set_state(ps, TV_PROC_RUNNING);
            if (tv_ps_cas(&receiver->packed_state, &ps, d)) break;
        }
    }

    int rc = tv_channel_recv(transport, receiver, 0, 1);
    if (rc != TV_CHAN_OK) {
        printf("  FAILED: buffered recv rc %d\n", rc);
        failed = 1;
    }

    /* the receiver must now own the channel; releasing its recorded refs
       drops the +1 back to baseline */
    tv_proc_chan_release_all(receiver, rt);
    uint32_t after = atomic_load_explicit(&payload->refcount, memory_order_acquire);
    if (after != base) {
        printf("  FAILED: the received channel was recorded nowhere, its ref "
               "leaked (%u -> %u, base %u)\n", base + 1, after, base);
        failed = 1;
    }

    tv_channel_release(transport, rt);
    tv_channel_release(payload, rt);
    tv_runtime_destroy(rt, 1);
    free_program(prog);

    if (!failed) printf("  PASSED\n");
    return failed;
}

static int test_forcewake_channel_send_releases(void) {
    printf("\n=== Test 18: force-removing a parked channel-send releases the ref ===\n");

    tv_loaded_program* prog = create_program(1, 0, 0);
    {
        uint32_t code[] = { make_ad(MOV_RI, 0, 0), make_ad(FS_RET, 0, 1) };
        build_function(&prog->functions[0], NULL, 0, code, 2, 0, 3);
    }
    tv_runtime* rt = tv_runtime_create(prog, 1, 0, 64);
    tv_process* root = rt->root_process;
    tv_process* sender = tv_process_create(rt, root, 0);
    int failed = 0;

    tv_channel* transport = tv_channel_create(1);
    tv_channel* payload = tv_channel_create(1);
    uint32_t base = atomic_load_explicit(&payload->refcount, memory_order_acquire);

    /* a mode-0 channel-send parked on the transport: +1 on the payload
       channel, node carries the sentinel handle */
    atomic_fetch_add(&payload->refcount, 1);
    tv_wait_node* n = &sender->inline_wait_node;
    memset(n, 0, sizeof *n);
    n->process = sender;
    n->value.ptr = (uintptr_t)payload;
    n->export_handle = TV_EXPORT_HANDLE_CHAN;
    n->sender_pid = 0;
    n->status_reg = 2;
    n->is_inline = 1;
    tv_pid_ref_inc(&rt->pid_table, sender->pid);
    wq_push(&transport->senders, n);
    {
        tv_packed_state_t ps = tv_ps_load(&sender->packed_state);
        while (1) {
            tv_packed_state_t d = ps_set_state(ps, TV_PROC_WAITING_CHAN);
            if (tv_ps_cas(&sender->packed_state, &ps, d)) break;
        }
    }

    /* force-wake cancellation, as force_wake_if_blocked does it: unlink the
       node (which now releases the sentinel channel) and drop the parking pin */
    chan_lock(transport);
    wq_remove_node(&transport->senders, n, rt);
    chan_unlock(transport);
    tv_pid_ref_dec(rt, sender->pid);

    uint32_t after = atomic_load_explicit(&payload->refcount, memory_order_acquire);
    if (after != base) {
        printf("  FAILED: the cancelled channel-send leaked its ref "
               "(%u -> %u, base %u)\n", base + 1, after, base);
        failed = 1;
    }

    tv_channel_release(transport, rt);
    tv_channel_release(payload, rt);
    tv_runtime_destroy(rt, 1);
    free_program(prog);

    if (!failed) printf("  PASSED\n");
    return failed;
}

static int test_trysend_wake_writes_status(void) {
    printf("\n=== Test 17: waking a blocked sender writes its status register ===\n");

    tv_loaded_program* prog = create_program(1, 0, 0);
    {
        uint32_t code[] = { make_ad(MOV_RI, 0, 0), make_ad(FS_RET, 0, 1) };
        build_function(&prog->functions[0], NULL, 0, code, 2, 0, 4);
    }
    tv_runtime* rt = tv_runtime_create(prog, 1, 0, 64);
    tv_process* root = rt->root_process;
    tv_process* sender   = tv_process_create(rt, root, 0);
    tv_process* receiver = tv_process_create(rt, root, 0);
    int failed = 0;

    tv_channel* ch = tv_channel_create(1);
    /* fill the ring so the sender must block */
    ch->buffer[0].value.u64 = 7;
    ch->buffer[0].export_handle = 0;
    ch->buffer[0].sender_pid = 0;        /* a plain scalar: with export 0 this field is the null marker, not a pid */
    atomic_store_explicit(&ch->tail, 1, memory_order_relaxed);

    /* park the sender with a scalar payload and a status register seeded
       with a sentinel the wake must overwrite */
    const uint8_t STATUS_REG = 3;
    sender->core.base[STATUS_REG].u64 = 0xABCD;
    tv_wait_node* n = &sender->inline_wait_node;
    memset(n, 0, sizeof *n);
    n->process = sender;
    n->value.u64 = 55;
    n->status_reg = STATUS_REG;
    n->is_inline = 1;
    n->sender_pid = 0;
    tv_pid_ref_inc(&rt->pid_table, sender->pid);
    wq_push(&ch->senders, n);
    {
        tv_packed_state_t ps = tv_ps_load(&sender->packed_state);
        while (1) {
            tv_packed_state_t d = ps_set_state(ps, TV_PROC_WAITING_CHAN);
            if (tv_ps_cas(&sender->packed_state, &ps, d)) break;
        }
    }

    tv_reg* R = root->core.base;
    R[1].ptr = (uintptr_t)ch;
    tv_asm_chan_try_recv(&root->core, 0, 1, 2);

    if (R[2].u64 != TV_CHAN_OK || R[0].u64 != 7) {
        printf("  FAILED: receive itself (status %llu value %llu)\n",
               (unsigned long long)R[2].u64, (unsigned long long)R[0].u64);
        failed = 1;
    }
    if (sender->core.base[STATUS_REG].u64 != TV_CHAN_OK) {
        printf("  FAILED: buffered-branch wake left the status register "
               "unwritten (0x%llx)\n",
               (unsigned long long)sender->core.base[STATUS_REG].u64);
        failed = 1;
    }

    /* a fresh empty channel with a parked sender: try_recv finds t == h,
       takes the empty-buffer branch, and hands the sender's value straight
       to the receiver — the other patched asm site */
    tv_channel* ch2 = tv_channel_create(1);
    tv_process* sender2 = tv_process_create(rt, root, 0);
    sender2->core.base[STATUS_REG].u64 = 0xABCD;
    tv_wait_node* n2 = &sender2->inline_wait_node;
    memset(n2, 0, sizeof *n2);
    n2->process = sender2;
    n2->value.u64 = 66;
    n2->status_reg = STATUS_REG;
    n2->is_inline = 1;
    n2->sender_pid = 0;                  /* pid 3 here would read as TV_CHAN_IMAGE */
    tv_pid_ref_inc(&rt->pid_table, sender2->pid);
    wq_push(&ch2->senders, n2);
    {
        tv_packed_state_t ps = tv_ps_load(&sender2->packed_state);
        while (1) {
            tv_packed_state_t d = ps_set_state(ps, TV_PROC_WAITING_CHAN);
            if (tv_ps_cas(&sender2->packed_state, &ps, d)) break;
        }
    }
    R[1].ptr = (uintptr_t)ch2;
    tv_asm_chan_try_recv(&root->core, 0, 1, 2);
    if (R[2].u64 != TV_CHAN_OK || R[0].u64 != 66) {
        printf("  FAILED: empty-branch receive (status %llu value %llu)\n",
               (unsigned long long)R[2].u64, (unsigned long long)R[0].u64);
        failed = 1;
    }
    if (sender2->core.base[STATUS_REG].u64 != TV_CHAN_OK) {
        printf("  FAILED: empty-branch wake left the status register "
               "unwritten (0x%llx)\n",
               (unsigned long long)sender2->core.base[STATUS_REG].u64);
        failed = 1;
    }

    tv_channel_release(ch, rt);
    tv_channel_release(ch2, rt);
    tv_runtime_destroy(rt, 1);
    free_program(prog);

    if (!failed) printf("  PASSED\n");
    return failed;
}

static int test_forcewake_pop_skip_releases_handle(void) {
    printf("\n=== Test 22: wq_pop's skip path releases a real handle and its pin ===\n");

    tv_loaded_program* prog = create_program(1, 0, 0);
    {
        uint32_t code[] = { make_ad(MOV_RI, 0, 0), make_ad(FS_RET, 0, 1) };
        build_function(&prog->functions[0], NULL, 0, code, 2, 0, 3);
    }
    tv_runtime* rt = tv_runtime_create(prog, 1, 0, 64);
    tv_process* root = rt->root_process;
    tv_process* sender = tv_process_create(rt, root, 0);
    int failed = 0;

    /* an object the sender exported for a real-handle send */
    void* obj = tv_gc_alloc(sender->core.gc, 48, TV_OBJ_ARRAY);
    memset((char*)obj + 8, 0, 40);
    uint32_t h = tv_export_alloc(&sender->export_table, obj);

    uint32_t base = atomic_load_explicit(
        &rt->pid_table.entries[sender->pid].refcount, memory_order_acquire);

    /* the send's payload pin: the owner is kept alive until delivery */
    tv_pid_ref_inc(&rt->pid_table, sender->pid);

    tv_channel* transport = tv_channel_create(1);

    tv_wait_node* n = &sender->inline_wait_node;
    memset(n, 0, sizeof *n);
    n->process = sender;
    n->value.ptr = (uintptr_t)obj;
    n->export_handle = h;
    n->sender_pid = sender->pid;
    n->status_reg = 2;
    n->is_inline = 1;
    tv_pid_ref_inc(&rt->pid_table, sender->pid);   /* the parking pin */
    wq_push(&transport->senders, n);

    /* force-woken: no longer WAITING_CHAN, but still queued — the window where
       a draining wq_pop, not wq_remove_node, is the cleanup path */
    {
        tv_packed_state_t ps = tv_ps_load(&sender->packed_state);
        while (1) {
            tv_packed_state_t d = ps_set_state(ps, TV_PROC_READY);
            if (tv_ps_cas(&sender->packed_state, &ps, d)) break;
        }
    }

    chan_lock(transport);
    tv_wait_node* popped = wq_pop(&transport->senders);
    chan_unlock(transport);

    if (popped != NULL) {
        printf("  FAILED: wq_pop returned a force-woken node instead of skipping it\n");
        failed = 1;
    }

    uint32_t after = atomic_load_explicit(
        &rt->pid_table.entries[sender->pid].refcount, memory_order_acquire);
    if (after != base) {
        printf("  FAILED: skip path leaked the send's handle pin (%u -> %u, base %u)\n",
               base + 2, after, base);
        failed = 1;
    }

    tv_channel_release(transport, rt);
    tv_runtime_destroy(rt, 1);
    free_program(prog);

    if (!failed) printf("  PASSED\n");
    return failed;
}

static int test_close_root_send_releases_pin(void) {
    printf("\n=== Test 23: close releases a root-parked (pid 0) real-handle send's pin ===\n");

    tv_loaded_program* prog = create_program(1, 0, 0);
    {
        uint32_t code[] = { make_ad(MOV_RI, 0, 0), make_ad(FS_RET, 0, 1) };
        build_function(&prog->functions[0], NULL, 0, code, 2, 0, 3);
    }
    tv_runtime* rt = tv_runtime_create(prog, 1, 0, 64);
    tv_process* root = rt->root_process;   /* pid 0 */
    int failed = 0;

    void* obj = tv_gc_alloc(root->core.gc, 48, TV_OBJ_ARRAY);
    memset((char*)obj + 8, 0, 40);
    uint32_t h = tv_export_alloc(&root->export_table, obj);

    uint32_t base = atomic_load_explicit(
        &rt->pid_table.entries[root->pid].refcount, memory_order_acquire);

    /* the real-handle send's payload pin on the sender (root, pid 0) */
    tv_pid_ref_inc(&rt->pid_table, root->pid);

    tv_channel* ch = tv_channel_create(1);

    tv_wait_node* n = &root->inline_wait_node;
    memset(n, 0, sizeof *n);
    n->process = root;
    n->value.ptr = (uintptr_t)obj;
    n->export_handle = h;
    n->sender_pid = root->pid;   /* 0 */
    n->status_reg = 2;
    n->is_inline = 1;
    tv_pid_ref_inc(&rt->pid_table, root->pid);   /* the parking pin */
    wq_push(&ch->senders, n);
    {
        tv_packed_state_t ps = tv_ps_load(&root->packed_state);
        while (1) {
            tv_packed_state_t d = ps_set_state(ps, TV_PROC_WAITING_CHAN);
            if (tv_ps_cas(&root->packed_state, &ps, d)) break;
        }
    }

    tv_channel_close(ch, rt);

    uint32_t after = atomic_load_explicit(
        &rt->pid_table.entries[root->pid].refcount, memory_order_acquire);
    if (after != base) {
        printf("  FAILED: close leaked the root send's pin (%u -> %u, base %u)\n",
               base + 2, after, base);
        failed = 1;
    }

    tv_channel_release(ch, rt);
    tv_runtime_destroy(rt, 1);
    free_program(prog);

    if (!failed) printf("  PASSED\n");
    return failed;
}

static int test_close_chan_send_releases_payload(void) {
    printf("\n=== Test 26: close releases a parked channel-valued send's payload ===\n");

    tv_loaded_program* prog = create_program(1, 0, 0);
    {
        uint32_t code[] = { make_ad(MOV_RI, 0, 0), make_ad(FS_RET, 0, 1) };
        build_function(&prog->functions[0], NULL, 0, code, 2, 0, 3);
    }
    tv_runtime* rt = tv_runtime_create(prog, 0, 0, 64);
    tv_process* root = rt->root_process;
    tv_process* sender = tv_process_create(rt, root, 0);
    int failed = 0;

    tv_channel* transport = tv_channel_create(1);
    tv_channel* payload = tv_channel_create(1);
    uint32_t base = atomic_load_explicit(&payload->refcount, memory_order_acquire);

    /* a mode-0 channel-send parked on the transport: the in-flight +1 and the
       sentinel handle are the node's */
    atomic_fetch_add(&payload->refcount, 1);
    tv_wait_node* n = &sender->inline_wait_node;
    memset(n, 0, sizeof *n);
    n->process = sender;
    n->value.ptr = (uintptr_t)payload;
    n->export_handle = TV_EXPORT_HANDLE_CHAN;
    n->sender_pid = 0;
    n->status_reg = 2;
    n->is_inline = 1;
    tv_pid_ref_inc(&rt->pid_table, sender->pid);
    atomic_store_explicit(&sender->blocked_channel, transport,
                          memory_order_relaxed);
    atomic_store_explicit(&sender->blocked_queue, &transport->senders,
                          memory_order_relaxed);
    wq_push(&transport->senders, n);
    {
        tv_packed_state_t ps = tv_ps_load(&sender->packed_state);
        while (1) {
            tv_packed_state_t d = ps_set_state(ps, TV_PROC_WAITING_CHAN);
            if (tv_ps_cas(&sender->packed_state, &ps, d)) break;
        }
    }

    tv_channel_close(transport, rt);

    uint32_t after = atomic_load_explicit(&payload->refcount, memory_order_acquire);
    if (after != base) {
        printf("  FAILED: close leaked the sent channel's ref "
               "(%u -> %u, base %u)\n", base + 1, after, base);
        failed = 1;
    }
    if (sender->core.base[2].u64 != TV_CHAN_CLOSED) {
        printf("  FAILED: the woken sender's status register reads 0x%llx\n",
               (unsigned long long)sender->core.base[2].u64);
        failed = 1;
    }

    tv_channel_release(transport, rt);
    tv_channel_release(payload, rt);
    tv_runtime_destroy(rt, 1);
    free_program(prog);

    if (!failed) printf("  PASSED\n");
    return failed;
}

static int test_select_sweep_ownership(void) {
    printf("\n=== Test 25: the kill sweep drops node freight and leaves case roots ===\n");

    tv_loaded_program* prog = create_program(1, 0, 0);
    {
        uint32_t code[] = { make_ad(MOV_RI, 0, 0), make_ad(FS_RET, 0, 1) };
        build_function(&prog->functions[0], NULL, 0, code, 2, 0, 3);
    }
    tv_runtime* rt = tv_runtime_create(prog, 0, 0, 64);
    tv_process* root = rt->root_process;
    tv_process* selector = tv_process_create(rt, root, 0);
    int failed = 0;

    /* a parked SEND_CH case: the channel's +1 belongs to the case, not the node */
    tv_channel* tr1 = tv_channel_create(1);
    tv_channel* payload = tv_channel_create(1);
    uint32_t pay_base = atomic_load_explicit(&payload->refcount, memory_order_acquire);
    atomic_fetch_add(&payload->refcount, 1);

    tv_select_token* tok1 = tv_select_token_alloc();
    memset(tok1, 0, sizeof *tok1);
    tok1->result_reg = 2;
    atomic_store_explicit(&tok1->winner, -1, memory_order_relaxed);
    atomic_store_explicit(&tok1->refcount, 2, memory_order_relaxed);
    atomic_store_explicit(&tok1->epoch, 1, memory_order_relaxed);

    uint32_t gen1;
    {
        tv_packed_state_t ps = tv_ps_load(&selector->packed_state);
        tv_packed_state_t d;
        while (1) {
            d = ps_inc_select_gen(ps);
            d = ps_set_token(d, (uintptr_t)tok1);
            d = ps_set_state(d, TV_PROC_WAITING_CHAN);
            if (tv_ps_cas(&selector->packed_state, &ps, d)) break;
        }
        gen1 = ps_select_gen(d);
    }

    uint32_t sel_base = atomic_load_explicit(
        &rt->pid_table.entries[selector->pid].refcount, memory_order_acquire);

    tv_wait_node* n1 = tv_wait_node_alloc();
    memset(n1, 0, sizeof *n1);
    n1->process = selector;
    n1->select_token = tok1;
    n1->token_epoch = 1;
    n1->select_gen = gen1;
    n1->case_index = 0;
    n1->value.ptr = (uintptr_t)payload;
    n1->export_handle = TV_EXPORT_HANDLE_CHAN;
    n1->sender_pid = 0;
    n1->status_reg = tok1->result_reg;
    tv_pid_ref_inc(&rt->pid_table, selector->pid);   /* parking pin */
    wq_push(&tr1->senders, n1);

    tv_select_case cs1;
    memset(&cs1, 0, sizeof cs1);
    cs1.channel = tr1;
    cs1.is_send = SELECT_OP_SEND_CH;
    cs1.value.ptr = (uintptr_t)payload;
    cs1.export_handle = TV_EXPORT_HANDLE_CHAN;
    tv_select_ctx ctx1;
    memset(&ctx1, 0, sizeof ctx1);
    ctx1.cases = &cs1;
    ctx1.num_cases = 1;
    ctx1.token = tok1;
    ctx1.cases_inline = 1;

    uint32_t root_base = atomic_load_explicit(
        &rt->pid_table.entries[root->pid].refcount, memory_order_acquire);

    tv_select_sweep_attempt(&ctx1, selector, tok1, rt);

    uint32_t root_after = atomic_load_explicit(
        &rt->pid_table.entries[root->pid].refcount, memory_order_acquire);
    if (root_after != root_base) {
        printf("  FAILED: the sweep touched pid 0 through the sentinel node "
               "(%u -> %u)\n", root_base, root_after);
        failed = 1;
    }

    if (atomic_load_explicit(&tr1->senders.head, memory_order_acquire) != NULL) {
        printf("  FAILED: the sweep left a node queued\n");
        failed = 1;
    }
    if (atomic_load(&tok1->winner) != -1) {
        printf("  FAILED: the sweep disturbed the winner (%d)\n",
               (int)atomic_load(&tok1->winner));
        failed = 1;
    }
    uint32_t sel_after = atomic_load_explicit(
        &rt->pid_table.entries[selector->pid].refcount, memory_order_acquire);
    if (sel_after != sel_base) {
        printf("  FAILED: the sweep leaked the parking pin (%u -> %u)\n",
               sel_base + 1, sel_after);
        failed = 1;
    }
    uint32_t pay_mid = atomic_load_explicit(&payload->refcount, memory_order_acquire);
    if (pay_mid != pay_base + 1) {
        printf("  FAILED: the sweep touched the case's channel ref "
               "(%u, want %u)\n", pay_mid, pay_base + 1);
        failed = 1;
    }

    tv_select_cleanup_roots(&ctx1, selector, -1);
    uint32_t pay_after = atomic_load_explicit(&payload->refcount, memory_order_acquire);
    if (pay_after != pay_base) {
        printf("  FAILED: the rollback ran %s (%u, want %u)\n",
               pay_after > pay_base ? "never" : "twice", pay_after, pay_base);
        failed = 1;
    }
    tv_select_token_release(tok1);

    tv_channel_release(tr1, rt);
    tv_channel_release(payload, rt);
    tv_runtime_destroy(rt, 1);
    free_program(prog);

    if (!failed) printf("  PASSED\n");
    return failed;
}

static int test_cached_process_export(void) {
    printf("\n=== Test 27: cached processes can export again ===\n");
    tv_loaded_program* prog = create_program(1, 0, 0);
    uint32_t code[] = { make_ad(MOV_RI, 0, 0), make_ad(FS_RET, 0, 1) };
    build_function(&prog->functions[0], NULL, 0, code, 2, 0, 3);
    tv_runtime* rt = tv_runtime_create(prog, 0, 0, 64);
    tv_process* root = rt->root_process;
    tv_worker worker = {0};
    tv_worker* saved_worker = root->core.current_worker;
    root->core.current_worker = &worker;
    tv_process* child = tv_process_create(rt, root, 0);
    child->core.current_worker = &worker;
    tv_ps_dispatch(&child->packed_state);
    handle_completion(child, 0);

    int failed = worker.process_cache != child;
    tv_process* reused = tv_process_create(rt, root, 0);
    if (reused != child || reused->export_table.control || !tv_export_table_is_empty(&reused->export_table)) {
        printf("  FAILED: cached process should start with an empty deferred export table\n");
        failed = 1;
    } else {
        uint64_t value = 42;
        uint32_t handle = tv_export_alloc(&reused->export_table, &value);
        uint32_t generation = 0;
        tv_export_control* lease = tv_export_capture_lease(
            &reused->export_table, handle, &generation);
        if (!lease || !generation || lease != reused->export_table.control) failed = 1;
        tv_export_release_control(lease, handle, generation);
        tv_export_control_release(lease);
        if (!tv_export_table_is_empty(&reused->export_table)) failed = 1;
    }
    reused->core.current_worker = &worker;
    tv_ps_dispatch(&reused->packed_state);
    handle_completion(reused, 0);
    root->core.current_worker = saved_worker;
    tv_process* cached;
    while ((cached = tv_worker_cache_pop(&worker)) != NULL)
        tv_process_finalize_struct(rt, NULL, cached, NULL);
    tv_runtime_destroy(rt, 1);
    free_program(prog);
    if (!failed) printf("  PASSED\n");
    return failed;
}

static int test_mailbox_retry_transfers_lease(void) {
    printf("\n=== Test 28: a parked mailbox retry transfers its existing lease ===\n");
    tv_loaded_program* prog = create_program(1, 0, 0);
    uint32_t code[] = { make_ad(MOV_RI, 0, 0), make_ad(FS_RET, 0, 1) };
    build_function(&prog->functions[0], NULL, 0, code, 2, 0, 3);
    tv_runtime* rt = tv_runtime_create(prog, 0, 0, 64);
    tv_process* sender = rt->root_process;
    tv_process* receiver = tv_process_create(rt, sender, 0);
    tv_channel* ch = tv_channel_create(0);
    ch->mb = tv_mailbox_create(2);
    tv_reg scalar = {.u64 = 1};
    int failed = tv_mb_post(ch, sender, scalar, 0, 0, 0, 0, NULL) != TV_CHAN_OK;
    failed |= tv_mb_post(ch, sender, scalar, 0, 0, 0, 0, NULL) != TV_CHAN_OK;
    void* object = tv_gc_alloc(sender->core.gc, sizeof(tv_array), TV_OBJ_ARRAY);
    memset((char*)object + sizeof(tv_obj_header), 0, sizeof(tv_array) - sizeof(tv_obj_header));
    uint32_t h = tv_export_alloc(&sender->export_table, object);
    tv_wait_node* node = &sender->inline_wait_node;
    node->process = sender;
    node->export_handle = h;
    node->value.ptr = (uintptr_t)object;
    node->sender_pid = sender->pid;
    node->export_control = tv_export_capture_owner_lease(&sender->export_table, h, &node->export_generation);
    tv_export_control* lease = node->export_control;
    uint32_t generation = node->export_generation;
    uint32_t refs = atomic_load(&lease->refcount);
    uint32_t credits = sender->export_table.lease_credits;
    uint32_t pid_refs = atomic_load(&rt->pid_table.entries[sender->pid].refcount);
    tv_pid_ref_inc(&rt->pid_table, sender->pid);
    tv_fastlock_lock(&ch->lock);
    failed |= tv_mb_post(ch, sender, node->value, h, 0, 1, 1, NULL) != TV_CHAN_FULL;
    failed |= node->export_control != lease;
    tv_fastlock_unlock(&ch->lock);
    failed |= tv_mb_try_take(ch, receiver, 0) != TV_CHAN_OK;
    tv_fastlock_lock(&ch->lock);
    failed |= tv_mb_post(ch, sender, node->value, h, 0, 1, 1, NULL) != TV_CHAN_OK;
    tv_fastlock_unlock(&ch->lock);
    size_t tail = atomic_load(&ch->mb->tail);
    tv_channel_slot* slot = &ch->mb->slots[(tail - 1) & ch->mb->mask].u.ex;
    failed |= slot->export_control != lease || slot->export_generation != generation;
    failed |= node->export_control != NULL || node->export_generation != 0;
    failed |= atomic_load(&lease->refcount) != refs || sender->export_table.lease_credits != credits;
    node->export_handle = 0;
    node->sender_pid = 0;
    failed |= tv_mb_try_take(ch, receiver, 0) != TV_CHAN_OK;
    failed |= tv_mb_try_take(ch, receiver, 0) != TV_CHAN_OK;
    failed |= receiver->num_foreign_refs != 1 || (void*)receiver->core.base[0].ptr != object;
    tv_foreign_ref_sweep(receiver, rt);
    failed |= !tv_export_table_is_empty(&sender->export_table);
    failed |= atomic_load(&lease->refcount) != sender->export_table.lease_credits + 1;
    failed |= atomic_load(&rt->pid_table.entries[sender->pid].refcount) != pid_refs;
    tv_channel_release(ch, rt);
    tv_runtime_destroy(rt, 1);
    free_program(prog);
    printf(failed ? "  FAILED\n" : "  PASSED\n");
    return failed;
}

static int test_select_finish_sweeps_losing_send(void) {
    printf("\n=== Test 29: a finished select sweeps its parked losing send arm ===\n");
    tv_loaded_program* prog = create_program(1, 0, 0);
    uint32_t code[] = { make_ad(MOV_RI, 0, 0), make_ad(FS_RET, 0, 1) };
    build_function(&prog->functions[0], NULL, 0, code, 2, 0, 3);
    tv_runtime* rt = tv_runtime_create(prog, 0, 0, 64);
    tv_process* root = rt->root_process;
    tv_process* selector = tv_process_create(rt, root, 0);
    tv_ps_dispatch(&selector->packed_state);
    int failed = 0;

    tv_channel* full = tv_channel_create(1);
    tv_channel* ready = tv_channel_create(1);
    tv_reg one = {.u64 = 1}, two = {.u64 = 2};
    failed |= tv_channel_send(full, root, one, 0, 1) != TV_CHAN_OK;
    failed |= tv_channel_send(ready, root, two, 0, 1) != TV_CHAN_OK;

    uint32_t pid_base = atomic_load_explicit(
        &rt->pid_table.entries[selector->pid].refcount, memory_order_acquire);

    tv_select_case cs[2];
    memset(cs, 0, sizeof cs);
    cs[0].channel = full; cs[0].is_send = SELECT_OP_SEND;
    cs[0].value.u64 = 7;
    cs[1].channel = ready; cs[1].is_send = SELECT_OP_RECV; cs[1].dest_reg = 5;
    tv_select_ctx ctx;
    memset(&ctx, 0, sizeof ctx);
    ctx.cases = cs; ctx.num_cases = 2; ctx.cases_inline = 1;
    ctx.token = tv_select_token_alloc();
    memset(ctx.token, 0, sizeof *ctx.token);
    ctx.token->result_reg = 2;
    atomic_store_explicit(&ctx.token->refcount, 1, memory_order_relaxed);
    tv_ps_set_token(&selector->packed_state, (uintptr_t)ctx.token);

    int r = tv_select_wait_slow(&ctx, selector);
    tv_ps_set_token(&selector->packed_state, 0);
    if (r != TV_SELECT_READY || selector->core.base[2].i64 != 1 || selector->core.base[5].u64 != 2) {
        printf("  FAILED: the receive arm did not win (r=%d winner=%lld value=%llu)\n", r,
               (long long)selector->core.base[2].i64, (unsigned long long)selector->core.base[5].u64);
        failed = 1;
    }
    if (atomic_load_explicit(&full->senders.head, memory_order_acquire) != NULL) {
        printf("  FAILED: the losing send arm's node stayed queued\n");
        failed = 1;
    }
    uint32_t pid_after = atomic_load_explicit(
        &rt->pid_table.entries[selector->pid].refcount, memory_order_acquire);
    if (pid_after != pid_base) {
        printf("  FAILED: pid refs did not return to base (%u -> %u)\n", pid_base, pid_after);
        failed = 1;
    }

    tv_channel_release(full, rt);
    tv_channel_release(ready, rt);
    tv_ps_preempt(&selector->packed_state);
    tv_runtime_destroy(rt, 1);
    free_program(prog);
    printf(failed ? "  FAILED\n" : "  PASSED\n");
    return failed;
}


int main(void) {
    printf("============================================\n");
    printf("   Type-V Channel Integration Tests\n");
    printf("============================================\n");

    int failures = 0;

    failures += test_unbuffered_rendezvous();
    failures += test_buffered_fifo();
    failures += test_close_wake();
    failures += test_try_recv();
    failures += test_multiple_producers();
    failures += test_multiple_receivers_fifo();
    failures += test_close_with_buffered_data();
    failures += test_send_on_closed();
    failures += test_close_wakes_blocked_senders();
    failures += test_close_wakes_blocked_receivers();
    failures += test_channel_multi_process();
    failures += test_try_send_unbuffered_no_receiver();
    failures += test_try_send_wakes_receiver();
    failures += test_tryrecv_backfill_slot();
    failures += test_park_writes_payload_fields();
    failures += test_select_park_writes_payload();
    failures += test_trysend_wake_writes_status();
    failures += test_forcewake_channel_send_releases();
    failures += test_recv_channel_value_recorded();
    failures += test_asm_tryrecv_channel_value_recorded();
    failures += test_asm_tryrecv_drain_channel_recorded();
    failures += test_forcewake_pop_skip_releases_handle();
    failures += test_close_root_send_releases_pin();
    failures += test_close_chan_send_releases_payload();
    failures += test_select_sweep_ownership();
    failures += test_cached_process_export();
    failures += test_mailbox_retry_transfers_lease();
    failures += test_select_finish_sweeps_losing_send();

    printf("\n============================================\n");
    if (failures == 0) {
        printf("All channel tests PASSED!\n");
    } else {
        printf("%d channel test(s) FAILED!\n", failures);
    }
    printf("============================================\n");

    return failures;
}
