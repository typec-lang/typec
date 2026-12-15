
#include "../typev.h"
#include "../tvbc.h"
#include "../tvloader.h"
#include "../tv_runtime.h"
#include "../tv_kill.h"
#include "../tv_process.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <assert.h>
#include "tv_compat.h"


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
    /* The loader's minimum. These programs are built by hand and never pass
       through it, so nothing else would enforce it. */
    fn->framesize = (uint32_t)max_reg + 1 + TV_FRAME_LINK_SLOTS;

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

static int tests_passed = 0;
static int tests_failed = 0;


static int test_try_send_ok(void) {
    printf("\n=== T01a: CHAN_TRY_SEND to buffered (ok) ===\n");
    tv_loaded_program* prog = create_program(1, 0, 0);

    uint32_t code[] = {
        make_ad(MOV_RI, 0, 4),
        make_abc(CHAN_NEW, 1, 0, 0),
        make_ad(MOV_RI, 2, 42),
        make_abc(CHAN_TRY_SEND, 1, 2, 3),
        make_abc(CHAN_CLOSE, 1, 0, 0),
        make_abc(EXIT, 3, 0, 0),
    };
    build_function(&prog->functions[0], NULL, 0, code, 6, 0, 10);

    uint8_t exit_status;
    uint64_t result = run_and_get_result(prog, 2, &exit_status);
    free_program(prog);

    printf("  Status: %llu (expected 0=TV_CHAN_OK), exit: %u\n",
           (unsigned long long)result, exit_status);
    if (result == TV_CHAN_OK && exit_status == 0) {
        printf("  PASSED\n"); tests_passed++; return 0;
    }
    printf("  FAILED\n"); tests_failed++; return 1;
}

static int test_try_send_full(void) {
    printf("\n=== T01b: CHAN_TRY_SEND to full channel ===\n");
    tv_loaded_program* prog = create_program(1, 0, 0);

    uint32_t code[] = {
        make_ad(MOV_RI, 0, 1),
        make_abc(CHAN_NEW, 1, 0, 0),
        make_ad(MOV_RI, 2, 10),
        make_abc(CHAN_TRY_SEND, 1, 2, 3),
        make_ad(MOV_RI, 4, 20),
        make_abc(CHAN_TRY_SEND, 1, 4, 5),
        make_abc(CHAN_CLOSE, 1, 0, 0),
        make_abc(EXIT, 5, 0, 0),
    };
    build_function(&prog->functions[0], NULL, 0, code, 8, 0, 10);

    uint8_t exit_status;
    uint64_t result = run_and_get_result(prog, 2, &exit_status);
    free_program(prog);

    printf("  Status: %llu (expected 4=TV_CHAN_FULL), exit: %u\n",
           (unsigned long long)result, exit_status);
    if (result == TV_CHAN_FULL && exit_status == 0) {
        printf("  PASSED\n"); tests_passed++; return 0;
    }
    printf("  FAILED\n"); tests_failed++; return 1;
}

static int test_try_send_closed(void) {
    printf("\n=== T01c: CHAN_TRY_SEND to closed channel ===\n");
    tv_loaded_program* prog = create_program(2, 1, 0);

    uint32_t closer_code[] = {
        make_ad(CHAN_CLOSE, 0, 0),
        make_ad(FS_RET, 0, 1),
    };
    build_function(&prog->functions[0], NULL, 0, closer_code, 2, 1, 5);

    uint32_t const_pool[] = { 0 };
    uint32_t main_code[] = {
        make_ad(MOV_RI, 0, 4),
        make_abc(CHAN_NEW, 1, 0, 0),
        make_ad(PROC_SPAWN, 2, 1),
        make_abc(PROC_SET_ARG_CHAN, 2, 1, 0),
        make_ad(PROC_START, 2, 0),
        make_abc(PROC_AWAIT, 6, 2, 7),
        make_ad(MOV_RI, 3, 42),
        make_abc(CHAN_TRY_SEND, 1, 3, 4),
        make_ad(CHAN_CLOSE, 1, 0),
        make_abc(EXIT, 4, 0, 0),
    };
    build_function(&prog->functions[1], const_pool, 1, main_code, 10, 0, 12);

    uint8_t exit_status;
    uint64_t result = run_and_get_result(prog, 2, &exit_status);
    free_program(prog);

    printf("  Status: %llu (expected 2=TV_CHAN_CLOSED), exit: %u\n",
           (unsigned long long)result, exit_status);
    if (result == TV_CHAN_CLOSED && exit_status == 0) {
        printf("  PASSED\n"); tests_passed++; return 0;
    }
    printf("  FAILED\n"); tests_failed++; return 1;
}

static int test_try_send_recv_roundtrip(void) {
    printf("\n=== T01d: CHAN_TRY_SEND + TRY_RECV round-trip ===\n");
    tv_loaded_program* prog = create_program(1, 0, 0);

    uint32_t code[] = {
        make_ad(MOV_RI, 0, 2),
        make_abc(CHAN_NEW, 1, 0, 0),
        make_ad(MOV_RI, 2, 42),
        make_abc(CHAN_TRY_SEND, 1, 2, 3),
        make_abc(CHAN_TRY_RECV, 4, 1, 5),
        make_ad(CHAN_CLOSE, 1, 0),
        make_abc(EXIT, 4, 0, 0),
    };
    build_function(&prog->functions[0], NULL, 0, code, 7, 0, 10);

    uint8_t exit_status;
    uint64_t result = run_and_get_result(prog, 2, &exit_status);
    free_program(prog);

    printf("  Value: %llu (expected 42), exit: %u\n",
           (unsigned long long)result, exit_status);
    if (result == 42 && exit_status == 0) {
        printf("  PASSED\n"); tests_passed++; return 0;
    }
    printf("  FAILED\n"); tests_failed++; return 1;
}


static int test_select_default_fires(void) {
    printf("\n=== T02a: SELECT_WAIT default fires ===\n");
    tv_loaded_program* prog = create_program(1, 0, 0);

    uint32_t code[] = {
        make_ad(MOV_RI, 0, 1),
        make_abc(CHAN_NEW, 4, 0, 0),
        make_ad(SELECT_BEGIN, 1, 1),
        make_abc(SELECT_ADD_RECV, 1, 4, 2),
        make_ad(SELECT_WAIT, 1, 1),
        make_abc(MOV_RR, 3, 1, 0),
        make_abc(ADD_IU_RI, 3, 3, 1),
        make_ad(CHAN_CLOSE, 4, 0),
        make_abc(EXIT, 3, 0, 0),
    };
    build_function(&prog->functions[0], NULL, 0, code, 9, 0, 10);

    uint8_t exit_status;
    uint64_t result = run_and_get_result(prog, 2, &exit_status);
    free_program(prog);

    printf("  Result: %llu (expected 0 = default fired), exit: %u\n",
           (unsigned long long)result, exit_status);
    if (result == 0 && exit_status == 0) {
        printf("  PASSED\n"); tests_passed++; return 0;
    }
    printf("  FAILED\n"); tests_failed++; return 1;
}

static int test_select_default_channel_wins(void) {
    printf("\n=== T02b: SELECT_WAIT channel wins over default ===\n");
    tv_loaded_program* prog = create_program(1, 0, 0);

    uint32_t code[] = {
        make_ad(MOV_RI, 0, 4),
        make_abc(CHAN_NEW, 4, 0, 0),
        make_ad(MOV_RI, 5, 77),
        make_abc(CHAN_TRY_SEND, 4, 5, 9),
        make_ad(SELECT_BEGIN, 1, 1),
        make_abc(SELECT_ADD_RECV, 1, 4, 2),
        make_ad(SELECT_WAIT, 1, 1),
        make_ad(CHAN_CLOSE, 4, 0),
        make_abc(EXIT, 2, 0, 0),
    };
    build_function(&prog->functions[0], NULL, 0, code, 9, 0, 12);

    uint8_t exit_status;
    uint64_t result = run_and_get_result(prog, 2, &exit_status);
    free_program(prog);

    printf("  Result: %llu (expected 77), exit: %u\n",
           (unsigned long long)result, exit_status);
    if (result == 77 && exit_status == 0) {
        printf("  PASSED\n"); tests_passed++; return 0;
    }
    printf("  FAILED\n"); tests_failed++; return 1;
}


static int test_get_err_div_by_zero(void) {
    printf("\n=== T05a: PROC_GET_ERR div-by-zero ===\n");
    tv_loaded_program* prog = create_program(2, 1, 0);

    uint32_t child_code[] = {
        make_ad(MOV_RI, 0, 1),
        make_ad(MOV_RI, 1, 0),
        make_abc(DIV_I_RR, 2, 0, 1),
        make_ad(FS_RET, 0, 1),
    };
    build_function(&prog->functions[0], NULL, 0, child_code, 4, 0, 5);

    uint32_t const_pool[] = { 0 };
    uint32_t main_code[] = {
        make_ad(PROC_SPAWN, 0, 1),
        make_ad(PROC_START, 0, 0),
        make_abc(PROC_AWAIT, 1, 0, 2),
        make_abc(PROC_GET_ERR, 0, 3, 4),
        make_abc(EXIT, 3, 0, 0),
    };
    build_function(&prog->functions[1], const_pool, 1, main_code, 5, 0, 10);

    uint8_t exit_status;
    uint64_t result = run_and_get_result(prog, 2, &exit_status);
    free_program(prog);

    printf("  Error code: %llu (expected %d=TV_ERR_DIV_BY_ZERO), exit: %u\n",
           (unsigned long long)result, TV_ERR_DIV_BY_ZERO, exit_status);
    if (result == TV_ERR_DIV_BY_ZERO && exit_status == 0) {
        printf("  PASSED\n"); tests_passed++; return 0;
    }
    printf("  FAILED\n"); tests_failed++; return 1;
}

static int test_get_err_normal_exit(void) {
    printf("\n=== T05b: PROC_GET_ERR normal exit ===\n");
    tv_loaded_program* prog = create_program(2, 1, 0);

    uint32_t child_code[] = {
        make_ad(MOV_RI, 0, 0),
        make_ad(FS_RET, 0, 1),
    };
    build_function(&prog->functions[0], NULL, 0, child_code, 2, 0, 5);

    uint32_t const_pool[] = { 0 };
    uint32_t main_code[] = {
        make_ad(PROC_SPAWN, 0, 1),
        make_ad(PROC_START, 0, 0),
        make_abc(PROC_AWAIT, 1, 0, 2),
        make_abc(PROC_GET_ERR, 0, 3, 4),
        make_abc(EXIT, 3, 0, 0),
    };
    build_function(&prog->functions[1], const_pool, 1, main_code, 5, 0, 10);

    uint8_t exit_status;
    uint64_t result = run_and_get_result(prog, 2, &exit_status);
    free_program(prog);

    printf("  Error code: %llu (expected 0=TV_ERR_NONE), exit: %u\n",
           (unsigned long long)result, exit_status);
    if (result == TV_ERR_NONE && exit_status == 0) {
        printf("  PASSED\n"); tests_passed++; return 0;
    }
    printf("  FAILED\n"); tests_failed++; return 1;
}

static int test_get_err_throw(void) {
    printf("\n=== T05c: PROC_GET_ERR throw ===\n");
    tv_loaded_program* prog = create_program(2, 1, 0);

    uint32_t child_code[] = {
        make_ad(MOV_RI, 0, 0),
        make_abc(THROW, 0, 0, 0),
    };
    build_function(&prog->functions[0], NULL, 0, child_code, 2, 0, 5);

    uint32_t const_pool[] = { 0 };
    uint32_t main_code[] = {
        make_ad(PROC_SPAWN, 0, 1),
        make_ad(PROC_START, 0, 0),
        make_abc(PROC_AWAIT, 1, 0, 2),
        make_abc(PROC_GET_ERR, 0, 3, 4),
        make_abc(EXIT, 3, 0, 0),
    };
    build_function(&prog->functions[1], const_pool, 1, main_code, 5, 0, 10);

    uint8_t exit_status;
    uint64_t result = run_and_get_result(prog, 2, &exit_status);
    free_program(prog);

    printf("  Error code: %llu (expected %d=TV_ERR_THROW), exit: %u\n",
           (unsigned long long)result, TV_ERR_THROW, exit_status);
    if (result == TV_ERR_THROW && exit_status == 0) {
        printf("  PASSED\n"); tests_passed++; return 0;
    }
    printf("  FAILED\n"); tests_failed++; return 1;
}

typedef struct {
    const char* name;
    uint8_t     opcode;
    uint8_t     format;
} divmod_variant;

static int run_divmod_zero_variant(const divmod_variant* v) {
    printf("  %-12s ", v->name);
    tv_loaded_program* prog = create_program(2, 1, 0);

    uint32_t op_inst;
    if (v->format == 0) {
        op_inst = make_abc(v->opcode, 2, 0, 1);
    } else {
        op_inst = make_ad(v->opcode, 2, 0);
        op_inst = make_abc(v->opcode, 2, 0, 0);
    }
    uint32_t child_code[] = {
        make_ad(MOV_RI, 0, 5),
        make_ad(MOV_RI, 1, 0),
        op_inst,
        make_ad(FS_RET, 0, 1),
    };
    build_function(&prog->functions[0], NULL, 0, child_code, 4, 0, 5);

    uint32_t const_pool[] = { 0 };
    uint32_t main_code[] = {
        make_ad(PROC_SPAWN, 0, 1),
        make_ad(PROC_START, 0, 0),
        make_abc(PROC_AWAIT, 1, 0, 2),
        make_abc(PROC_GET_ERR, 0, 3, 4),
        make_abc(EXIT, 3, 0, 0),
    };
    build_function(&prog->functions[1], const_pool, 1, main_code, 5, 0, 10);

    uint8_t exit_status;
    uint64_t result = run_and_get_result(prog, 2, &exit_status);
    free_program(prog);

    int ok = (result == TV_ERR_DIV_BY_ZERO && exit_status == 0);
    printf("error_code=%llu (want %d) exit=%u — %s\n",
           (unsigned long long)result, TV_ERR_DIV_BY_ZERO, exit_status,
           ok ? "PASS" : "FAIL");
    return ok ? 0 : 1;
}

static int test_stack_overflow_reaches_the_awaiter(void) {
    printf("\n=== Register-file growth failure carries its own code ===\n");
    tv_loaded_program* prog = create_program(2, 1, 0);

    /* Unbounded recursion. Each frame is max_reg + 3 slots, so a wide frame
       reaches the cap in fewer calls. */
    uint32_t child_const[] = { 0 };
    uint32_t child_code[] = {
        make_ad(FS_CALL, 0, 1),
        make_ad(FS_RET, 0, 0),
    };
    build_function(&prog->functions[0], child_const, 1, child_code, 2, 0, 255);

    uint32_t const_pool[] = { 0 };
    uint32_t main_code[] = {
        make_ad(PROC_SPAWN, 0, 1),
        make_ad(PROC_START, 0, 0),
        make_abc(PROC_AWAIT, 1, 0, 2),
        make_abc(PROC_GET_ERR, 0, 3, 4),
        make_abc(EXIT, 3, 0, 0),
    };
    build_function(&prog->functions[1], const_pool, 1, main_code, 5, 0, 10);

    uint8_t exit_status;
    uint64_t result = run_and_get_result(prog, 2, &exit_status);
    free_program(prog);

    int ok = (result == TV_ERR_STACK_OVERFLOW && exit_status == 0);
    printf("error_code=%llu (want %d) exit=%u — %s\n",
           (unsigned long long)result, TV_ERR_STACK_OVERFLOW, exit_status,
           ok ? "PASS" : "FAIL");
    return ok ? 0 : 1;
}

static int test_divmod_zero_parity_sweep(void) {
    printf("\n=== T05d: DIV/MOD-by-zero parity sweep ===\n");
    const divmod_variant variants[] = {
        {"DIV_I_RR", DIV_I_RR, 0},
        {"DIV_U_RR", DIV_U_RR, 0},
        {"DIV_I_RI", DIV_I_RI, 1},
        {"DIV_U_RI", DIV_U_RI, 1},
        {"MOD_I_RR", MOD_I_RR, 0},
        {"MOD_U_RR", MOD_U_RR, 0},
        {"MOD_I_RI", MOD_I_RI, 1},
        {"MOD_U_RI", MOD_U_RI, 1},
    };
    int fails = 0;
    for (size_t i = 0; i < sizeof(variants)/sizeof(variants[0]); i++) {
        if (run_divmod_zero_variant(&variants[i]) != 0) fails++;
    }
    if (fails == 0) {
        printf("  PASSED (8/8)\n"); tests_passed++; return 0;
    }
    printf("  FAILED (%d/8 broken)\n", fails); tests_failed++; return 1;
}






int main(void) {
    printf("============================================\n");
    printf("   Concurrency Completeness Tests\n");
    printf("============================================\n");

    test_try_send_ok();
    test_try_send_full();
    test_try_send_closed();
    test_try_send_recv_roundtrip();

    test_select_default_fires();
    test_select_default_channel_wins();

    test_get_err_div_by_zero();
    test_get_err_normal_exit();
    test_get_err_throw();
    test_divmod_zero_parity_sweep();
    if (test_stack_overflow_reaches_the_awaiter()) tests_failed++; else tests_passed++;

    printf("\n============================================\n");
    printf("  Results: %d passed, %d failed\n", tests_passed, tests_failed);
    printf("============================================\n");

    return tests_failed > 0 ? 1 : 0;
}
