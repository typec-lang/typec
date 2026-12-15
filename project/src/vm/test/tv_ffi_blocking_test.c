
#include "../typev.h"
#include "../tvbc.h"
#include "../tvloader.h"
#include "../tv_runtime.h"
#include "../tv_ffi_raw.h"
#include "../tcffi/tvffi_desc.h"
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

    uint32_t total = const_count + code_count;
    fn->memory = calloc(total, sizeof(uint32_t));
    assert(fn->memory);

    if (const_pool && const_count > 0)
        memcpy(fn->memory, const_pool, const_count * sizeof(uint32_t));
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
    prog->ffi_table = NULL;
    prog->ffi_table_count = 0;
    prog->ffi_state = NULL;
    return prog;
}

static void free_program(tv_loaded_program* prog) {
    for (uint16_t i = 0; i < prog->num_functions; i++)
        free(prog->functions[i].memory);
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
    uint64_t result = rt->root_result.u64;
    if (exit_status) *exit_status = rt->root_exit_status;
    tv_runtime_destroy(rt, 0);
    return result;
}

static void setup_ffi_table(tv_loaded_program* prog, uint16_t count) {
    prog->ffi_table = calloc(count, sizeof(tv_ffi_entry));
    assert(prog->ffi_table);
    prog->ffi_table_count = count;
}

static void set_ffi_entry(tv_loaded_program* prog, uint16_t idx,
                          void (*fn)(tv_core*, tv_reg*),
                          uint8_t flags, uint8_t nargs, uint8_t nrets) {
    assert(idx < prog->ffi_table_count);
    prog->ffi_table[idx].fn    = fn;
    prog->ffi_table[idx].flags = flags;
    prog->ffi_table[idx].nargs = nargs;
    prog->ffi_table[idx].nrets = nrets;
}


static void ffi_blocking_const_42(tv_core* core, tv_reg* args) {
    (void)core;
    tv_sleep_us(1000);
    args[0].i64 = 42;
}

static void ffi_blocking_double(tv_core* core, tv_reg* args) {
    (void)core;
    tv_sleep_us(1000);
    args[0].i64 = args[0].i64 * 2;
}

static void ffi_blocking_two_returns(tv_core* core, tv_reg* args) {
    (void)core;
    tv_sleep_us(1000);
    int64_t a = args[0].i64;
    int64_t b = args[1].i64;
    args[0].i64 = a + b;
    args[1].i64 = a * b;
}

static void ffi_blocking_three_rets_one_arg(tv_core* core, tv_reg* args) {
    (void)core;
    tv_sleep_us(1000);
    int64_t v = args[0].i64;
    args[0].i64 = v + 1;
    args[1].i64 = v + 2;
    args[2].i64 = v + 3;
}


static int test_blocking_single_scalar(void) {
    printf("\n=== Test 1: BLOCKING single scalar return (const 42) ===\n");

    tv_loaded_program* prog = create_program(1, 0, 0);
    setup_ffi_table(prog, 1);
    set_ffi_entry(prog, 0, ffi_blocking_const_42,
                  TVFFI_SIG_FLAG_BLOCKING, 0, 1);

    uint32_t code[] = {
        make_ad(FFI_CALL_D, 0, 0),
        make_ad(FS_RET, 0, 1),
    };
    build_function(&prog->functions[0], NULL, 0, code, 2, 0, 1);

    uint8_t status;
    uint64_t result = run_and_get_result(prog, 1, &status);
    free_program(prog);

    printf("  result=%llu, status=%u\n", (unsigned long long)result, status);
    if (status != 0 || result != 42) {
        printf("  FAIL: expected 42, got %llu (status=%u)\n",
               (unsigned long long)result, status);
        return 1;
    }
    printf("  PASS\n");
    return 0;
}


static int test_blocking_arg_through(void) {
    printf("\n=== Test 2: BLOCKING arg → return (double(21)) ===\n");

    tv_loaded_program* prog = create_program(1, 0, 0);
    setup_ffi_table(prog, 1);
    set_ffi_entry(prog, 0, ffi_blocking_double,
                  TVFFI_SIG_FLAG_BLOCKING, 1, 1);

    uint32_t code[] = {
        make_ad(MOV_RI, 0, 21),
        make_ad(FFI_CALL_D, 0, 0),
        make_ad(FS_RET, 0, 1),
    };
    build_function(&prog->functions[0], NULL, 0, code, 3, 0, 1);

    uint8_t status;
    uint64_t result = run_and_get_result(prog, 1, &status);
    free_program(prog);

    printf("  result=%llu, status=%u\n", (unsigned long long)result, status);
    if (status != 0 || result != 42) {
        printf("  FAIL: expected 42, got %llu (status=%u)\n",
               (unsigned long long)result, status);
        return 1;
    }
    printf("  PASS\n");
    return 0;
}


static int test_blocking_multi_return(void) {
    printf("\n=== Test 3: BLOCKING multi-return (sum, prod) ===\n");

    tv_loaded_program* prog = create_program(1, 0, 0);
    setup_ffi_table(prog, 1);
    set_ffi_entry(prog, 0, ffi_blocking_two_returns,
                  TVFFI_SIG_FLAG_BLOCKING, 2, 2);

    uint32_t code[] = {
        make_ad(MOV_RI, 0, 3),
        make_ad(MOV_RI, 1, 4),
        make_ad(FFI_CALL_D, 0, 0),
        make_ad(MOV_RI, 2, 100),
        make_abc(MUL_IU_RR, 3, 0, 2),
        make_abc(ADD_IU_RR, 3, 3, 1),
        make_ad(FS_RET, 3, 1),
    };
    build_function(&prog->functions[0], NULL, 0, code, 7, 0, 4);

    uint8_t status;
    uint64_t result = run_and_get_result(prog, 1, &status);
    free_program(prog);

    printf("  result=%llu, status=%u\n", (unsigned long long)result, status);
    if (status != 0 || result != 712) {
        printf("  FAIL: expected 712, got %llu (status=%u)\n",
               (unsigned long long)result, status);
        return 1;
    }
    printf("  PASS\n");
    return 0;
}


static int test_blocking_nrets_gt_nargs(void) {
    printf("\n=== Test 4: BLOCKING nrets > nargs (pre-clear interaction) ===\n");

    tv_loaded_program* prog = create_program(1, 0, 0);
    setup_ffi_table(prog, 1);
    set_ffi_entry(prog, 0, ffi_blocking_three_rets_one_arg,
                  TVFFI_SIG_FLAG_BLOCKING, 1, 3);

    uint32_t code[] = {
        make_ad(MOV_RI, 1, 0xDEAD),
        make_ad(MOV_RI, 2, 0xBEEF),
        make_ad(MOV_RI, 0, 10),
        make_ad(FFI_CALL_D, 0, 0),
        make_ad(MOV_RI, 4, 10000),
        make_ad(MOV_RI, 5, 100),
        make_abc(MUL_IU_RR, 6, 0, 4),
        make_abc(MUL_IU_RR, 7, 1, 5),
        make_abc(ADD_IU_RR, 6, 6, 7),
        make_abc(ADD_IU_RR, 6, 6, 2),
        make_ad(FS_RET, 6, 1),
    };
    build_function(&prog->functions[0], NULL, 0, code, 11, 0, 8);

    uint8_t status;
    uint64_t result = run_and_get_result(prog, 1, &status);
    free_program(prog);

    printf("  result=%llu, status=%u\n", (unsigned long long)result, status);
    if (status != 0 || result != 111213) {
        printf("  FAIL: expected 111213, got %llu (status=%u)\n",
               (unsigned long long)result, status);
        return 1;
    }
    printf("  PASS\n");
    return 0;
}


static int test_blocking_back_to_back(void) {
    printf("\n=== Test 5: BLOCKING back-to-back calls ===\n");

    tv_loaded_program* prog = create_program(1, 0, 0);
    setup_ffi_table(prog, 1);
    set_ffi_entry(prog, 0, ffi_blocking_double,
                  TVFFI_SIG_FLAG_BLOCKING, 1, 1);

    uint32_t code[] = {
        make_ad(MOV_RI, 0, 5),
        make_ad(FFI_CALL_D, 0, 0),
        make_ad(FFI_CALL_D, 0, 0),
        make_ad(FFI_CALL_D, 0, 0),
        make_ad(FS_RET, 0, 1),
    };
    build_function(&prog->functions[0], NULL, 0, code, 5, 0, 1);

    uint8_t status;
    uint64_t result = run_and_get_result(prog, 1, &status);
    free_program(prog);

    printf("  result=%llu, status=%u\n", (unsigned long long)result, status);
    if (status != 0 || result != 40) {
        printf("  FAIL: expected 40, got %llu (status=%u)\n",
               (unsigned long long)result, status);
        return 1;
    }
    printf("  PASS\n");
    return 0;
}


static _Thread_local int tl_on_main_thread;

static void ffi_where_am_i(tv_core* core, tv_reg* args) {
    (void)core;
    args[0].i64 = tl_on_main_thread ? 1 : 2;
}

static void build_where_body(tv_loaded_function* fn) {
    uint32_t code[] = {
        make_ad(FFI_CALL_D, 0, 0),
        make_ad(FFI_CALL_D, 1, 1),
        make_ad(FFI_CALL_D, 2, 0),
        make_ad(MOV_RI, 4, 100),
        make_abc(MUL_IU_RR, 3, 0, 4),
        make_ad(MOV_RI, 5, 10),
        make_abc(MUL_IU_RR, 6, 1, 5),
        make_abc(ADD_IU_RR, 3, 3, 6),
        make_abc(ADD_IU_RR, 3, 3, 2),
        make_ad(FS_RET, 3, 1),
    };
    build_function(fn, NULL, 0, code, 10, 0, 7);
}

static tv_loaded_program* where_program(int calls_in_child) {
    tv_loaded_program* prog = create_program(2, 1, 0);
    setup_ffi_table(prog, 2);
    set_ffi_entry(prog, 0, ffi_where_am_i, 0, 0, 1);
    set_ffi_entry(prog, 1, ffi_where_am_i, TVFFI_SIG_FLAG_BLOCKING, 0, 1);
    uint32_t consts[] = { 0 };
    if (calls_in_child) {
        build_where_body(&prog->functions[0]);
        uint32_t main_code[] = {
            make_ad(PROC_SPAWN, 0, 1),
            make_ad(PROC_START, 0, 0),
            make_abc(PROC_AWAIT, 1, 0, 2),
            make_abc(PROC_GET_RET, 1, 0, 0),
            make_ad(FS_RET, 1, 1),
        };
        build_function(&prog->functions[1], consts, 1, main_code, 5, 0, 3);
    } else {
        uint32_t child_code[] = {
            make_ad(MOV_RI, 0, 7),
            make_ad(FS_RET, 0, 1),
        };
        build_function(&prog->functions[0], NULL, 0, child_code, 2, 0, 1);
        uint32_t main_code[] = {
            make_ad(PROC_SPAWN, 10, 1),
            make_ad(PROC_START, 10, 0),
            make_ad(FFI_CALL_D, 0, 0),
            make_ad(FFI_CALL_D, 1, 1),
            make_ad(FFI_CALL_D, 2, 0),
            make_ad(MOV_RI, 4, 100),
            make_abc(MUL_IU_RR, 3, 0, 4),
            make_ad(MOV_RI, 5, 10),
            make_abc(MUL_IU_RR, 6, 1, 5),
            make_abc(ADD_IU_RR, 3, 3, 6),
            make_abc(ADD_IU_RR, 3, 3, 2),
            make_abc(PROC_AWAIT, 11, 10, 12),
            make_ad(FS_RET, 3, 1),
        };
        build_function(&prog->functions[1], consts, 1, main_code, 13, 0, 13);
    }
    return prog;
}

static int test_root_flagged_call_leaves_the_main_thread(void) {
    printf("\n=== Test 7: the root's flagged call runs off the main thread, its unflagged calls on it ===\n");
    static const uint32_t workers[] = { 0, 1, 4 };
    for (int w = 0; w < 3; w++) {
        for (int round = 0; round < 10; round++) {
            tv_loaded_program* prog = where_program(0);
            uint8_t status;
            uint64_t result = run_and_get_result(prog, workers[w], &status);
            free_program(prog);
            if (status != 0 || result != 121) {
                printf("  FAIL: %u workers, round %d: expected 121 (main, other, main), got %llu (status=%u)\n",
                       (unsigned)workers[w], round, (unsigned long long)result, status);
                return 1;
            }
        }
    }
    printf("  PASS\n");
    return 0;
}

static int test_child_flagged_call_runs_on_a_pool_thread(void) {
    printf("\n=== Test 8: a spawned process's flagged call runs on a pool thread ===\n");
    for (int round = 0; round < 10; round++) {
        tv_loaded_program* prog = where_program(1);
        uint8_t status;
        uint64_t result = run_and_get_result(prog, 0, &status);
        free_program(prog);
        if (status != 0 || result != 121) {
            printf("  FAIL: no workers, round %d: expected 121 (main, pool, main), got %llu (status=%u)\n",
                   round, (unsigned long long)result, status);
            return 1;
        }
    }
    for (int round = 0; round < 10; round++) {
        tv_loaded_program* prog = where_program(1);
        uint8_t status;
        uint64_t result = run_and_get_result(prog, 4, &status);
        free_program(prog);
        if (status != 0 || (result / 10) % 10 != 2) {
            printf("  FAIL: 4 workers, round %d: the flagged call must not run on the main thread, got %llu (status=%u)\n",
                   round, (unsigned long long)result, status);
            return 1;
        }
    }
    printf("  PASS\n");
    return 0;
}


static int test_blocking_concurrent(void) {
    printf("\n=== Test 6: BLOCKING concurrent (8 children) ===\n");

    tv_loaded_program* prog = create_program(2, 1, 0);
    setup_ffi_table(prog, 1);
    set_ffi_entry(prog, 0, ffi_blocking_double,
                  TVFFI_SIG_FLAG_BLOCKING, 1, 1);

    uint32_t child_code[] = {
        make_ad(MOV_RI, 0, 7),
        make_ad(FFI_CALL_D, 0, 0),
        make_ad(FS_RET, 0, 1),
    };
    build_function(&prog->functions[0], NULL, 0, child_code, 3, 0, 1);

    uint32_t consts[] = { 0 };
    uint32_t main_code[80];
    int pc = 0;
    for (int i = 0; i < 8; i++) {
        main_code[pc++] = make_ad(PROC_SPAWN, i, 1);
        main_code[pc++] = make_ad(PROC_START, i, 0);
    }
    main_code[pc++] = make_ad(MOV_RI, 8, 0);
    for (int i = 0; i < 8; i++) {
        main_code[pc++] = make_abc(PROC_AWAIT, 9, i, 10);
        main_code[pc++] = make_abc(PROC_GET_RET, 9, i, 0);
        main_code[pc++] = make_abc(ADD_IU_RR, 8, 8, 9);
    }
    main_code[pc++] = make_ad(FS_RET, 8, 1);
    build_function(&prog->functions[1], consts, 1, main_code, pc, 0, 11);

    uint8_t status;
    uint64_t result = run_and_get_result(prog, 4, &status);
    free_program(prog);

    printf("  result=%llu, status=%u (expected 112 = 8 * double(7))\n",
           (unsigned long long)result, status);
    if (status != 0 || result != 112) {
        printf("  FAIL: expected 112, got %llu (status=%u)\n",
               (unsigned long long)result, status);
        return 1;
    }
    printf("  PASS\n");
    return 0;
}


int main(void) {
    printf("=== TVFFI_SIG_FLAG_BLOCKING return-value delivery tests ===\n");
    tl_on_main_thread = 1;

    int failed = 0;
    int total  = 0;

    #define RUN_TEST(fn) do { total++; failed += fn(); } while(0)

    RUN_TEST(test_blocking_single_scalar);
    RUN_TEST(test_blocking_arg_through);
    RUN_TEST(test_blocking_multi_return);
    RUN_TEST(test_blocking_nrets_gt_nargs);
    RUN_TEST(test_blocking_back_to_back);
    RUN_TEST(test_blocking_concurrent);
    RUN_TEST(test_root_flagged_call_leaves_the_main_thread);
    RUN_TEST(test_child_flagged_call_runs_on_a_pool_thread);

    printf("\n=== Results: %d/%d passed ===\n", total - failed, total);
    return failed > 0 ? 1 : 0;
}
