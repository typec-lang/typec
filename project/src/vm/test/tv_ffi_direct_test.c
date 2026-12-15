
#include "../typev.h"
#include "../tvbc.h"
#include "../tvloader.h"
#include "../tv_runtime.h"
#include "../tv_ffi_raw.h"
#include "../tv_io_platform.h"
#include "../tv_time.h"
#include "../tcffi/tvffi_desc.h"
#include "../tvapi.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <assert.h>
#include <errno.h>

/* Exercise the same constructor/vtable used by loaded native plugins. */
TVFFI_PLUGIN_HOST_STORAGE
static const tvffi_host_api builder_test_host = {
    TVFFI_HOST_ABI_VERSION, 0,
    tv_gc_alloc_nogc, tv_gc_calloc_nogc,
    tvgc_register_finalizer, tv_io_release_bufring_array, tv_io_attach, tv_ffi_fail, tv_ffi_struct_new, tv_gc_write_barrier_ptr_fn,
};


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


static void ffi_abs(tv_core* core, tv_reg* args) {
    int64_t v = args[0].i64;
    args[0].i64 = v < 0 ? -v : v;
}

static void ffi_add3(tv_core* core, tv_reg* args) {
    args[0].i64 = args[0].i64 + args[1].i64 + args[2].i64;
}

static void ffi_divmod(tv_core* core, tv_reg* args) {
    int64_t a = args[0].i64;
    int64_t b = args[1].i64;
    args[0].i64 = a / b;
    args[1].i64 = a % b;
}

static void ffi_noop(tv_core* core, tv_reg* args) {
    (void)core; (void)args;
}

static void ffi_identity(tv_core* core, tv_reg* args) {
    (void)core;
}

static void ffi_sum_5(tv_core* core, tv_reg* args) {
    (void)core;
    args[0].i64 = args[0].i64 + args[1].i64 + args[2].i64 +
                  args[3].i64 + args[4].i64;
}

static void ffi_swap(tv_core* core, tv_reg* args) {
    (void)core;
    int64_t tmp = args[0].i64;
    args[0].i64 = args[1].i64;
    args[1].i64 = tmp;
}

static void ffi_counter(tv_core* core, tv_reg* args) {
    (void)core;
    args[0].i64 += 1;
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


static int test_simple_scalar(void) {
    printf("\n=== Test 1: Simple scalar FFI call (abs) ===\n");

    tv_loaded_program* prog = create_program(1, 0, 0);
    setup_ffi_table(prog, 1);
    set_ffi_entry(prog, 0, ffi_abs, 0, 1, 1);

    uint32_t code[] = {
        make_ad(MOV_RI, 0, (uint16_t)-42),
        make_ad(FFI_CALL_D, 0, 0),
        make_ad(FS_RET, 0, 1),
    };
    build_function(&prog->functions[0], NULL, 0, code, 3, 0, 1);

    uint8_t status;
    uint64_t result = run_and_get_result(prog, 1, &status);
    free_program(prog);

    printf("  result=%llu, status=%u\n", (unsigned long long)result, status);
    if (status != 0) { printf("  FAIL: non-zero exit status\n"); return 1; }
    if (result != 42) { printf("  FAIL: expected 42, got %llu\n", (unsigned long long)result); return 1; }
    printf("  PASS\n");
    return 0;
}


static int test_multi_arg(void) {
    printf("\n=== Test 2: Multi-arg FFI call (add3) ===\n");

    tv_loaded_program* prog = create_program(1, 0, 0);
    setup_ffi_table(prog, 1);
    set_ffi_entry(prog, 0, ffi_add3, 0, 3, 1);

    uint32_t code[] = {
        make_ad(MOV_RI, 0, 10),
        make_ad(MOV_RI, 1, 20),
        make_ad(MOV_RI, 2, 30),
        make_ad(FFI_CALL_D, 0, 0),
        make_ad(FS_RET, 0, 1),
    };
    build_function(&prog->functions[0], NULL, 0, code, 5, 0, 3);

    uint8_t status;
    uint64_t result = run_and_get_result(prog, 1, &status);
    free_program(prog);

    printf("  result=%llu, status=%u\n", (unsigned long long)result, status);
    if (status != 0 || result != 60) {
        printf("  FAIL: expected 60, got %llu (status=%u)\n", (unsigned long long)result, status);
        return 1;
    }
    printf("  PASS\n");
    return 0;
}


static int test_multi_return(void) {
    printf("\n=== Test 3: Multi-return FFI call (divmod) ===\n");

    tv_loaded_program* prog = create_program(1, 0, 0);
    setup_ffi_table(prog, 1);
    set_ffi_entry(prog, 0, ffi_divmod, 0, 2, 2);

    uint32_t code[] = {
        make_ad(MOV_RI, 0, 17),
        make_ad(MOV_RI, 1, 5),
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
    if (status != 0 || result != 302) {
        printf("  FAIL: expected 302, got %llu (status=%u)\n", (unsigned long long)result, status);
        return 1;
    }
    printf("  PASS\n");
    return 0;
}


static int test_high_base_register(void) {
    printf("\n=== Test 4: High base register (A=10, nrets=1) ===\n");

    tv_loaded_program* prog = create_program(1, 0, 0);
    setup_ffi_table(prog, 1);
    set_ffi_entry(prog, 0, ffi_identity, 0, 1, 1);

    uint32_t code[] = {
        make_ad(MOV_RI, 10, 777),
        make_ad(FFI_CALL_D, 10, 0),
        make_abc(MOV_RR, 0, 10, 0),
        make_ad(FS_RET, 0, 1),
    };
    build_function(&prog->functions[0], NULL, 0, code, 4, 0, 11);

    uint8_t status;
    uint64_t result = run_and_get_result(prog, 1, &status);
    free_program(prog);

    printf("  result=%llu, status=%u\n", (unsigned long long)result, status);
    if (status != 0 || result != 777) {
        printf("  FAIL: expected 777, got %llu (status=%u)\n", (unsigned long long)result, status);
        return 1;
    }
    printf("  PASS\n");
    return 0;
}


static int test_multiple_ffi_entries(void) {
    printf("\n=== Test 5: Multiple FFI table entries ===\n");

    tv_loaded_program* prog = create_program(1, 0, 0);
    setup_ffi_table(prog, 3);
    set_ffi_entry(prog, 0, ffi_abs,   0, 1, 1);
    set_ffi_entry(prog, 1, ffi_add3,  0, 3, 1);
    set_ffi_entry(prog, 2, ffi_divmod, 0, 2, 2);

    uint32_t code[] = {
        make_ad(MOV_RI, 0, (uint16_t)-10),
        make_ad(FFI_CALL_D, 0, 0),

        make_ad(MOV_RI, 1, 20),
        make_ad(MOV_RI, 2, 30),
        make_ad(FFI_CALL_D, 0, 1),

        make_ad(MOV_RI, 1, 7),
        make_ad(FFI_CALL_D, 0, 2),

        make_ad(MOV_RI, 2, 100),
        make_abc(MUL_IU_RR, 3, 0, 2),
        make_abc(ADD_IU_RR, 3, 3, 1),
        make_ad(FS_RET, 3, 1),
    };
    build_function(&prog->functions[0], NULL, 0, code, 11, 0, 4);

    uint8_t status;
    uint64_t result = run_and_get_result(prog, 1, &status);
    free_program(prog);

    printf("  result=%llu, status=%u\n", (unsigned long long)result, status);
    if (status != 0 || result != 804) {
        printf("  FAIL: expected 804, got %llu (status=%u)\n", (unsigned long long)result, status);
        return 1;
    }
    printf("  PASS\n");
    return 0;
}


static int test_many_args(void) {
    printf("\n=== Test 6: 5-arg FFI call (sum_5) ===\n");

    tv_loaded_program* prog = create_program(1, 0, 0);
    setup_ffi_table(prog, 1);
    set_ffi_entry(prog, 0, ffi_sum_5, 0, 5, 1);

    uint32_t code[] = {
        make_ad(MOV_RI, 0, 1),
        make_ad(MOV_RI, 1, 2),
        make_ad(MOV_RI, 2, 3),
        make_ad(MOV_RI, 3, 4),
        make_ad(MOV_RI, 4, 5),
        make_ad(FFI_CALL_D, 0, 0),
        make_ad(FS_RET, 0, 1),
    };
    build_function(&prog->functions[0], NULL, 0, code, 7, 0, 5);

    uint8_t status;
    uint64_t result = run_and_get_result(prog, 1, &status);
    free_program(prog);

    printf("  result=%llu, status=%u\n", (unsigned long long)result, status);
    if (status != 0 || result != 15) {
        printf("  FAIL: expected 15, got %llu (status=%u)\n", (unsigned long long)result, status);
        return 1;
    }
    printf("  PASS\n");
    return 0;
}


static int test_swap_high_reg(void) {
    printf("\n=== Test 7: Swap at high base register (A=20) ===\n");

    tv_loaded_program* prog = create_program(1, 0, 0);
    setup_ffi_table(prog, 1);
    set_ffi_entry(prog, 0, ffi_swap, 0, 2, 2);

    uint32_t code[] = {
        make_ad(MOV_RI, 20, 111),
        make_ad(MOV_RI, 21, 222),
        make_ad(FFI_CALL_D, 20, 0),
        make_ad(MOV_RI, 2, 1000),
        make_abc(MUL_IU_RR, 0, 20, 2),
        make_abc(ADD_IU_RR, 0, 0, 21),
        make_ad(FS_RET, 0, 1),
    };
    build_function(&prog->functions[0], NULL, 0, code, 7, 0, 22);

    uint8_t status;
    uint64_t result = run_and_get_result(prog, 1, &status);
    free_program(prog);

    printf("  result=%llu, status=%u\n", (unsigned long long)result, status);
    if (status != 0 || result != 222111) {
        printf("  FAIL: expected 222111, got %llu (status=%u)\n", (unsigned long long)result, status);
        return 1;
    }
    printf("  PASS\n");
    return 0;
}


static int test_invalid_ffi_index(void) {
    printf("\n=== Test 8: Invalid FFI table index → error ===\n");

    tv_loaded_program* prog = create_program(1, 0, 0);
    setup_ffi_table(prog, 1);
    set_ffi_entry(prog, 0, ffi_noop, 0, 0, 0);

    uint32_t code[] = {
        make_ad(FFI_CALL_D, 0, 999),
        make_ad(FS_RET, 0, 1),
    };
    build_function(&prog->functions[0], NULL, 0, code, 2, 0, 1);

    uint8_t status;
    uint64_t result = run_and_get_result(prog, 1, &status);
    (void)result;
    free_program(prog);

    printf("  status=%u (expect non-zero)\n", status);
    if (status == 0) {
        printf("  FAIL: expected error status, got 0\n");
        return 1;
    }
    printf("  PASS (got error status %u as expected)\n", status);
    return 0;
}


static int test_null_fn_guard(void) {
    printf("\n=== Test 9: NULL fn pointer → error ===\n");

    tv_loaded_program* prog = create_program(1, 0, 0);
    setup_ffi_table(prog, 1);
    prog->ffi_table[0].fn    = NULL;
    prog->ffi_table[0].flags = 0;
    prog->ffi_table[0].nargs = 0;
    prog->ffi_table[0].nrets = 0;

    uint32_t code[] = {
        make_ad(FFI_CALL_D, 0, 0),
        make_ad(FS_RET, 0, 1),
    };
    build_function(&prog->functions[0], NULL, 0, code, 2, 0, 1);

    uint8_t status;
    uint64_t result = run_and_get_result(prog, 1, &status);
    (void)result;
    free_program(prog);

    printf("  status=%u (expect non-zero)\n", status);
    if (status == 0) {
        printf("  FAIL: expected error status, got 0\n");
        return 1;
    }
    printf("  PASS (got error status %u as expected)\n", status);
    return 0;
}


static int test_concurrent_ffi(void) {
    printf("\n=== Test 10: Concurrent FFI calls (4 processes) ===\n");

    tv_loaded_program* prog = create_program(2, 1, 0);
    setup_ffi_table(prog, 1);
    set_ffi_entry(prog, 0, ffi_add3, 0, 3, 1);

    uint32_t child_code[] = {
        make_abc(MOV_RR, 1, 0, 0),
        make_abc(MOV_RR, 2, 0, 0),
        make_ad(FFI_CALL_D, 0, 0),
        make_ad(FS_RET, 0, 1),
    };
    build_function(&prog->functions[0], NULL, 0, child_code, 4, 1, 3);

    uint32_t consts[] = { 0 };
    uint32_t main_code[] = {
        make_ad(PROC_SPAWN, 0, 1),
        make_ad(MOV_RI, 10, 10),
        make_abc(PROC_SET_ARG, 0, 10, 0),
        make_ad(PROC_START, 0, 0),

        make_ad(PROC_SPAWN, 1, 1),
        make_ad(MOV_RI, 10, 20),
        make_abc(PROC_SET_ARG, 1, 10, 0),
        make_ad(PROC_START, 1, 0),

        make_ad(PROC_SPAWN, 2, 1),
        make_ad(MOV_RI, 10, 30),
        make_abc(PROC_SET_ARG, 2, 10, 0),
        make_ad(PROC_START, 2, 0),

        make_ad(PROC_SPAWN, 3, 1),
        make_ad(MOV_RI, 10, 40),
        make_abc(PROC_SET_ARG, 3, 10, 0),
        make_ad(PROC_START, 3, 0),

        make_ad(MOV_RI, 5, 0),

        make_abc(PROC_AWAIT, 6, 0, 9),
        make_abc(PROC_GET_RET, 6, 0, 0),
        make_abc(ADD_IU_RR, 5, 5, 6),

        make_abc(PROC_AWAIT, 6, 1, 9),
        make_abc(PROC_GET_RET, 6, 1, 0),
        make_abc(ADD_IU_RR, 5, 5, 6),

        make_abc(PROC_AWAIT, 6, 2, 9),
        make_abc(PROC_GET_RET, 6, 2, 0),
        make_abc(ADD_IU_RR, 5, 5, 6),

        make_abc(PROC_AWAIT, 6, 3, 9),
        make_abc(PROC_GET_RET, 6, 3, 0),
        make_abc(ADD_IU_RR, 5, 5, 6),

        make_ad(FS_RET, 5, 1),
    };
    build_function(&prog->functions[1], consts, 1, main_code,
                   sizeof(main_code)/sizeof(main_code[0]), 0, 11);

    uint8_t status;
    uint64_t result = run_and_get_result(prog, 4, &status);
    free_program(prog);

    printf("  result=%llu, status=%u\n", (unsigned long long)result, status);
    if (status != 0 || result != 300) {
        printf("  FAIL: expected 300, got %llu (status=%u)\n", (unsigned long long)result, status);
        return 1;
    }
    printf("  PASS\n");
    return 0;
}


static int test_stress_loop(void) {
    printf("\n=== Test 11: Stress — 100K FFI calls in tight loop ===\n");

    tv_loaded_program* prog = create_program(1, 0, 0);
    setup_ffi_table(prog, 1);
    set_ffi_entry(prog, 0, ffi_counter, 0, 1, 1);

    uint32_t code[] = {
        make_ad(MOV_RI, 0, 0),
        make_ad(MOV_RI, 1, 100),
        make_ad(MOV_RI, 2, 1000),
        make_abc(MUL_IU_RR, 1, 1, 2),
        make_ad(FFI_CALL_D, 0, 0),
        make_abc(LT_I, 0, 1, 0),
        make_aj(JMP, 0, 1),
        make_aj(JMP, 0, -4),
        make_ad(FS_RET, 0, 1),
    };
    build_function(&prog->functions[0], NULL, 0, code, 9, 0, 3);

    uint8_t status;
    uint64_t result = run_and_get_result(prog, 1, &status);
    free_program(prog);

    printf("  result=%llu, status=%u\n", (unsigned long long)result, status);
    if (status != 0 || result != 100000) {
        printf("  FAIL: expected 100000, got %llu (status=%u)\n", (unsigned long long)result, status);
        return 1;
    }
    printf("  PASS\n");
    return 0;
}


static int test_varying_base_registers(void) {
    printf("\n=== Test 12: Varying base registers (bitmap boundaries) ===\n");

    const uint8_t bases[] = { 0, 4, 8, 16, 32, 63, 64, 65, 128 };
    const int nbases = sizeof(bases) / sizeof(bases[0]);

    int failed = 0;
    for (int i = 0; i < nbases; i++) {
        uint8_t base = bases[i];

        tv_loaded_program* prog = create_program(1, 0, 0);
        setup_ffi_table(prog, 1);
        set_ffi_entry(prog, 0, ffi_identity, 0, 1, 1);

        uint16_t val = 42 + base;
        uint32_t code[] = {
            make_ad(MOV_RI, base, val),
            make_ad(FFI_CALL_D, base, 0),
            make_abc(MOV_RR, 0, base, 0),
            make_ad(FS_RET, 0, 1),
        };
        build_function(&prog->functions[0], NULL, 0, code, 4, 0,
                       base > 0 ? base : 1);

        uint8_t status;
        uint64_t result = run_and_get_result(prog, 1, &status);
        free_program(prog);

        if (status != 0 || result != val) {
            printf("  FAIL: base=%u, expected %u, got %llu (status=%u)\n",
                   base, val, (unsigned long long)result, status);
            failed++;
        }
    }

    if (failed) {
        printf("  FAIL: %d/%d base register tests failed\n", failed, nbases);
        return 1;
    }
    printf("  PASS (%d base registers tested)\n", nbases);
    return 0;
}


static int test_concurrent_stress(void) {
    printf("\n=== Test 13: Concurrent stress — 8 processes × 10K FFI calls ===\n");

    tv_loaded_program* prog = create_program(2, 1, 0);
    setup_ffi_table(prog, 1);
    set_ffi_entry(prog, 0, ffi_counter, 0, 1, 1);

    uint32_t child_code[] = {
        make_ad(MOV_RI, 0, 0),
        make_ad(MOV_RI, 1, 10000),
        make_ad(FFI_CALL_D, 0, 0),
        make_abc(LT_I, 0, 1, 0),
        make_aj(JMP, 0, 1),
        make_aj(JMP, 0, -4),
        make_ad(FS_RET, 0, 1),
    };
    build_function(&prog->functions[0], NULL, 0, child_code, 7, 0, 2);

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

    printf("  result=%llu, status=%u\n", (unsigned long long)result, status);
    if (status != 0 || result != 80000) {
        printf("  FAIL: expected 80000, got %llu (status=%u)\n", (unsigned long long)result, status);
        return 1;
    }
    printf("  PASS\n");
    return 0;
}


static void ffi_bad_file_read(tv_core* core, tv_reg* args) {
    (void)args;
    static char scratch[8];
    memset(&core->io_req, 0, sizeof(core->io_req));
    core->io_req.op = TV_IO_OP_READ;
    core->io_req.fd = -1;
    core->io_req.buf = scratch;
    core->io_req.len = sizeof(scratch);
    core->io_req.offset = 0;
    core->io_req.result_type = TV_IO_RES_I32;
    core->io_req.status_type = TV_IO_RES_NONE;
    core->io_req.fd_kind = TV_FD_FILE;
    core->io_request_pending = 1;
}

static int test_inline_file_failure_encoding(void) {
    printf("\n=== Test 14: Inline file failure — negated error, full width ===\n");

    tv_loaded_program* prog = create_program(1, 0, 0);
    setup_ffi_table(prog, 1);
    set_ffi_entry(prog, 0, ffi_bad_file_read, 0, 1, 1);

    /* squaring twice plants garbage in the result slot's high half; a read
       on descriptor -1 then fails EBADF through the inline shortcut */
    uint32_t code[] = {
        make_ad(MOV_RI, 0, 0x7FFF),
        make_abc(MUL_IU_RR, 0, 0, 0),
        make_abc(MUL_IU_RR, 0, 0, 0),
        make_ad(FFI_CALL_D, 0, 0),
        make_ad(FS_RET, 0, 1),
    };
    build_function(&prog->functions[0], NULL, 0, code, 5, 0, 1);

    uint8_t status;
    uint64_t result = run_and_get_result(prog, 1, &status);
    free_program(prog);

    uint64_t want = (uint64_t)(int64_t)-EBADF;
    printf("  result=0x%llx, status=%u (want 0x%llx)\n",
           (unsigned long long)result, status, (unsigned long long)want);
    if (status != 0 || result != want) {
        printf("  FAIL: expected the sign-extended negated EBADF\n");
        return 1;
    }
    printf("  PASS\n");
    return 0;
}



/* ---- the two shapes the assembler hands to its C fallback ---- */

/* one argument, three results: writes only the first */
static void ffi_one_in_three_out(tv_core* core, tv_reg* args) {
    (void)core;
    args[0].u64 = args[0].u64 * 7u;
}

/* a blocking-flagged function that raises a sleep request instead of blocking */
static void ffi_flagged_sleep(tv_core* core, tv_reg* args) {
    args[0].u64 = 1;
    core->io_req.op          = TV_IO_OP_SLEEP;
    core->io_req.fd          = -1;
    core->io_req.buf         = NULL;
    core->io_req.len         = 0;
    core->io_req.buf2        = NULL;
    core->io_req.len2        = 0;
    core->io_req.offset      = 60;                /* ms */
    core->io_req.result_type = TV_IO_RES_NONE;
    core->io_req.status_type = TV_IO_RES_NONE;
    core->io_req.fd_kind     = TV_FD_TIMER;
    core->io_request_pending = 1;
}

/* a runtime without an I/O pool: a flagged call runs inline on the caller */
static uint64_t run_no_pool(tv_loaded_program* prog, uint8_t* exit_status) {
    tv_runtime* rt = tv_runtime_create(prog, 1, 0, 256);
    tv_runtime_wait(rt);
    uint64_t result = rt->root_result.u64;
    if (exit_status) *exit_status = rt->root_exit_status;
    tv_runtime_destroy(rt, 0);
    return result;
}

static int test_extra_results_are_zeroed(void) {
    printf("\n=== Test 15: more results than arguments: the extra slots read zero ===\n");
    tv_loaded_program* prog = create_program(1, 0, 0);
    setup_ffi_table(prog, 1);
    set_ffi_entry(prog, 0, ffi_one_in_three_out, 0, 1, 3);
    uint32_t code[] = {
        make_ad(MOV_RI, 0, 3),
        make_ad(MOV_RI, 1, 55),           /* poison the two result slots */
        make_ad(MOV_RI, 2, 66),
        make_ad(FFI_CALL_D, 0, 0),        /* R0 = 21, R1 and R2 must be 0 */
        make_ad(MOV_RI, 3, 10000),
        make_abc(MUL_IU_RR, 4, 0, 3),
        make_ad(MOV_RI, 5, 100),
        make_abc(MUL_IU_RR, 6, 1, 5),
        make_abc(ADD_IU_RR, 4, 4, 6),
        make_abc(ADD_IU_RR, 4, 4, 2),
        make_ad(FS_RET, 4, 1),
    };
    build_function(&prog->functions[0], NULL, 0, code, 11, 0, 7);
    uint8_t status;
    uint64_t result = run_and_get_result(prog, 1, &status);
    free_program(prog);
    printf("  result=%llu status=%u (want 210000, 0)\n", (unsigned long long)result, status);
    if (status != 0 || result != 210000) {
        printf("  FAIL: the extra result slots were not zeroed before the call\n");
        return 1;
    }
    printf("  PASS\n");
    return 0;
}

static int test_window_overflow_is_refused(void) {
    printf("\n=== Test 16: a register window past 255 is refused ===\n");
    tv_loaded_program* prog = create_program(1, 0, 0);
    setup_ffi_table(prog, 1);
    set_ffi_entry(prog, 0, ffi_divmod, 0, 10, 1);     /* A=250 + 10 > 256 */
    uint32_t code[] = {
        make_ad(MOV_RI, 250, 1),
        make_ad(FFI_CALL_D, 250, 0),
        make_ad(FS_RET, 250, 1),
    };
    build_function(&prog->functions[0], NULL, 0, code, 3, 0, 255);
    uint8_t status;
    (void)run_and_get_result(prog, 1, &status);
    free_program(prog);
    printf("  status=%u (expect non-zero)\n", status);
    if (status == 0) {
        printf("  FAIL: the overflowing window was accepted\n");
        return 1;
    }
    printf("  PASS\n");
    return 0;
}

static int test_flagged_request_parks(void) {
    printf("\n=== Test 17: a flagged function that raises a request parks the process ===\n");
    tv_loaded_program* prog = create_program(1, 0, 0);
    setup_ffi_table(prog, 1);
    set_ffi_entry(prog, 0, ffi_flagged_sleep, TVFFI_SIG_FLAG_BLOCKING, 1, 1);
    uint32_t code[] = {
        make_ad(MOV_RI, 0, 0),
        make_ad(FFI_CALL_D, 0, 0),        /* raises a 60 ms sleep */
        make_ad(FS_RET, 0, 1),
    };
    build_function(&prog->functions[0], NULL, 0, code, 3, 0, 1);
    uint8_t status;
    uint64_t t0 = tv_now_ns();
    uint64_t result = run_no_pool(prog, &status);
    uint64_t ms = (tv_now_ns() - t0) / 1000000u;
    free_program(prog);
    printf("  result=%llu status=%u elapsed=%llu ms (want 1, 0, at least 50)\n",
           (unsigned long long)result, status, (unsigned long long)ms);
    if (status != 0 || result != 1 || ms < 50) {
        printf("  FAIL: the request raised by the flagged call did not park the process\n");
        return 1;
    }
    printf("  PASS\n");
    return 0;
}

static _Atomic int failed_call_after;

static void ffi_fails(tv_core* core, tv_reg* args) {
    (void)args;
    tv_ffi_fail(core, TV_ERR_FFI_ERROR, "failed by the test");
}

static void ffi_counts_after(tv_core* core, tv_reg* args) {
    (void)core; (void)args;
    atomic_fetch_add(&failed_call_after, 1);
}

static int failed_call_case(const char* what, uint8_t flags, uint8_t nargs, uint8_t nrets,
                            uint32_t pool_threads) {
    tv_loaded_program* prog = create_program(1, 0, 0);
    setup_ffi_table(prog, 2);
    set_ffi_entry(prog, 0, ffi_fails, flags, nargs, nrets);
    set_ffi_entry(prog, 1, ffi_counts_after, 0, 0, 0);
    uint32_t code[] = {
        make_ad(MOV_RI, 0, 0),
        make_ad(FFI_CALL_D, 0, 0),
        make_ad(FFI_CALL_D, 0, 1),
        make_ad(FS_RET, 0, 1),
    };
    build_function(&prog->functions[0], NULL, 0, code, 4, 0, 1);
    atomic_store(&failed_call_after, 0);
    tv_runtime* rt = tv_runtime_create(prog, 1, pool_threads, 256);
    tv_runtime_wait(rt);
    uint8_t status = rt->root_exit_status;
    int code_seen = rt->root_error_code;
    tv_runtime_destroy(rt, 0);
    free_program(prog);
    int after = atomic_load(&failed_call_after);
    printf("  %s: status=%u code=%d later calls=%d (want non-zero, 6, 0)\n",
           what, status, code_seen, after);
    return status == 0 || code_seen != TV_ERR_FFI_ERROR || after != 0;
}

static int test_failed_call_stops_the_process(void) {
    printf("\n=== Test 18: a binding that fails the process stops it after the call ===\n");
    int bad = 0;
    bad += failed_call_case("fast path", 0, 1, 1, 4);
    bad += failed_call_case("C fallback", 0, 0, 2, 4);
    bad += failed_call_case("flagged, inline", TVFFI_SIG_FLAG_BLOCKING, 1, 1, 0);
    bad += failed_call_case("flagged, pool thread", TVFFI_SIG_FLAG_BLOCKING, 1, 1, 4);
    if (bad) {
        printf("  FAIL: a failed process ran on\n");
        return 1;
    }
    printf("  PASS\n");
    return 0;
}

static _Atomic int builder_errors;
static uintptr_t builder_parent, builder_string;
static size_t builder_length;

static void builder_require(int ok, const char* what) {
    if (!ok) {
        fprintf(stderr, "  builder FFI failure: %s\n", what);
        atomic_fetch_add(&builder_errors, 1);
    }
}

static void ffi_builder_string(tv_core* core, tv_reg* args) {
    builder_require(core->arena_parent_gc != NULL, "missing temporary context");
    if (!core->arena_parent_gc) { args[0].ptr = 0; return; }
    builder_parent = (uintptr_t)core->arena_parent_gc;
    uint32_t parent_arenas = core->arena_parent_gc->arena_count;
    char bytes[4096];
    memset(bytes, 'x', sizeof(bytes));
    memcpy(bytes, "C-string", 8);
    tv_string* s = tvffi_string_new(core, bytes, builder_length);
    builder_require(s != NULL, "string allocation failed");
    builder_require(s && tvgc_resolve(core->gc, s) != NULL,
                    "string is not owned by message GC");
    builder_require(s && tvgc_resolve(core->arena_parent_gc, s) == NULL,
                    "string belongs to sender GC");
    builder_require(core->arena_parent_gc->arena_count == parent_arenas,
                    "sender arena count changed");
    builder_string = (uintptr_t)s;
    TV_FFI_SET_PTR(core, args, 0, s);
}

static void ffi_builder_restored(tv_core* core, tv_reg* args) {
    (void)args;
    builder_require(!core->arena_parent_gc && (uintptr_t)core->gc == builder_parent,
                    "sender allocation context was not restored");
    tv_string* ordinary = tvffi_string_new(core, "sender", 6);
    builder_require(ordinary && tvgc_resolve(core->gc, ordinary) != NULL,
                    "ordinary FFI allocation did not return to sender GC");
}

static void ffi_builder_received(tv_core* core, tv_reg* args) {
    tv_string* s = (void*)args[0].ptr;
    builder_require(s && tvgc_resolve(core->gc, s) != NULL,
                    "received string is not owned by receiver");
    builder_require((uintptr_t)core->gc != builder_parent,
                    "receiver reused sender context");
    /* The 4 KiB case exceeds the default small-string copy threshold.
     * All cases also run with copying explicitly disabled by the harness. */
    const char* copy_limit = getenv("TV_MESSAGE_COPY_MAX_BYTES");
    if (builder_length == 4096 || (copy_limit && !strcmp(copy_limit, "0")))
        builder_require((uintptr_t)s == builder_string, "move changed address");
    if (builder_length == 32 && (!copy_limit || !strcmp(copy_limit, "1024")))
        builder_require((uintptr_t)s != builder_string, "small-string copy was bypassed");
    if (s) {
        /* Hand-built bytecode has no precise maps; its register window is
         * scanned conservatively. Keep args[0] rooted through both cycles. */
        tv_gc_collect(core->gc, core);
        tv_gc_collect(core->gc, core);
        builder_require(tvgc_resolve(core->gc, s) != NULL, "lost receiver root");
        builder_require(s->len == builder_length &&
                        !memcmp(s->data, "C-string", 8) &&
                        s->data[s->len] == '\0', "corrupted string or terminator");
        for (size_t i = 8; i < builder_length; i++)
            if (s->data[i] != 'x') { builder_require(0, "corrupted string bytes"); break; }
    }
    args[0].u64 = atomic_load(&builder_errors) ? 1 : 42;
}

static int test_message_builder_ffi_string(void) {
    printf("\n=== Allocating C FFI inside message builder ===\n");
    int failed = 0;
    tvffi_host = &builder_test_host;
    for (int capacity = 0; capacity <= 1; capacity++) {
        for (int large = 0; large <= 1; large++) {
            builder_length = large ? 4096 : 32;
            atomic_store(&builder_errors, 0);
            tv_loaded_program* prog = create_program(2, 1, 0);
            setup_ffi_table(prog, 3);
            /* One primitive argument keeps the native direct-call path eligible. */
            set_ffi_entry(prog, 0, ffi_builder_string, 0, 1, 1);
            set_ffi_entry(prog, 1, ffi_builder_restored, 0, 0, 0);
            set_ffi_entry(prog, 2, ffi_builder_received, 0, 1, 1);
            uint32_t child[] = {
                make_abc(ARENA_BEGIN, 0, 0, 1),
                make_ad(MOV_RI, 1, 0),
                make_ad(FFI_CALL_D, 1, 0),
                make_abc(ARENA_END, 1, 1, 2),
                make_ad(FFI_CALL_D, 4, 1),
                make_abc(CHAN_CH_PREFIX, 4, 0, 0),
                make_abc(CHAN_SEND, 0, 2, 1),
                make_ad(MOV_RI, 1, 0),
                make_ad(FS_RET, 1, 1),
            };
            build_function(&prog->functions[0], NULL, 0, child,
                           sizeof(child)/sizeof(child[0]), 1, 5);
            uint32_t constants[] = {0};
            uint32_t parent[] = {
                make_ad(MOV_RI, 10, capacity),
                make_abc(CHAN_NEW, 0, 10, 0),
                make_ad(PROC_SPAWN, 1, 1),
                make_abc(PROC_SET_ARG_CHAN, 1, 0, 0),
                make_ad(PROC_START, 1, 0),
                make_abc(CHAN_RECV, 2, 0, 3),
                make_abc(PROC_AWAIT, 4, 1, 9),
                /* Validate only after sender exit, then collect receiver. */
                make_ad(FFI_CALL_D, 2, 2),
                make_ad(CHAN_CLOSE, 0, 0),
                make_ad(FS_RET, 2, 1),
            };
            build_function(&prog->functions[1], constants, 1, parent,
                           sizeof(parent)/sizeof(parent[0]), 0, 11);
            uint8_t status;
            uint64_t result = run_and_get_result(prog, 4, &status);
            int bad = status != 0 || result != 42 || atomic_load(&builder_errors);
            printf("  capacity=%d bytes=%zu result=%llu status=%u: %s\n",
                   capacity, builder_length, (unsigned long long)result, status,
                   bad ? "FAIL" : "PASS");
            failed += bad;
            free_program(prog);
        }
    }
    return failed != 0;
}

int main(void) {
    printf("=== FFI_CALL_D Integration Tests ===\n");

    int failed = 0;
    int total = 0;

    #define RUN_TEST(fn) do { total++; failed += fn(); } while(0)

    RUN_TEST(test_simple_scalar);
    RUN_TEST(test_multi_arg);
    RUN_TEST(test_multi_return);
    RUN_TEST(test_high_base_register);
    RUN_TEST(test_multiple_ffi_entries);
    RUN_TEST(test_many_args);
    RUN_TEST(test_swap_high_reg);
    RUN_TEST(test_invalid_ffi_index);
    RUN_TEST(test_null_fn_guard);
    RUN_TEST(test_concurrent_ffi);
    RUN_TEST(test_stress_loop);
    RUN_TEST(test_varying_base_registers);
    RUN_TEST(test_concurrent_stress);
    RUN_TEST(test_inline_file_failure_encoding);
    RUN_TEST(test_extra_results_are_zeroed);
    RUN_TEST(test_window_overflow_is_refused);
    RUN_TEST(test_flagged_request_parks);
    RUN_TEST(test_failed_call_stops_the_process);
    RUN_TEST(test_message_builder_ffi_string);

    printf("\n=== Results: %d/%d passed ===\n", total - failed, total);
    return failed > 0 ? 1 : 0;
}
