
#include "../typev.h"
#include "../tvbc.h"
#include "../tvloader.h"
#include "../tv_runtime.h"
#include "../tvgc.h"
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

static void build_scalar_struct_shape(tv_loaded_struct_shape* shape) {
    uint16_t num_fields = 1;
    shape->num_fields = num_fields;
    shape->data_size  = num_fields * 8;
    shape->fields = calloc(num_fields, sizeof(tv_struct_field_shape));
    shape->fields[0].type.tag = 0;
    shape->ptrbm_bytes  = 1;
    shape->cached_ptrbm = calloc(1, 1);

    size_t data_off = (sizeof(tv_struct) + 7) & ~(size_t)7;
    size_t total    = data_off + shape->data_size;

    shape->tmpl.total_size  = total;
    shape->tmpl.copy_size   = sizeof(tv_struct);
    shape->tmpl.data_offset = data_off;

    shape->tmpl.image = calloc(1, shape->tmpl.copy_size);
    tv_struct* tmpl_s = (tv_struct*)shape->tmpl.image;
    tmpl_s->header.type = TV_OBJ_STRUCT;
    tmpl_s->header._gc_gray = 0;
    tmpl_s->nfields  = (uint8_t)num_fields;
    tmpl_s->shape_id = 0;
    memset(tmpl_s->ptrbm, 0, sizeof(tmpl_s->ptrbm));
}

static void build_outer_struct_shape(tv_loaded_struct_shape* shape, uint16_t shape_id) {
    uint16_t num_fields = 2;
    shape->num_fields = num_fields;
    shape->data_size  = num_fields * 8;
    shape->fields = calloc(num_fields, sizeof(tv_struct_field_shape));
    shape->fields[0].type.tag = 0;
    shape->fields[1].type.tag = 0;
    shape->ptrbm_bytes  = 1;
    shape->cached_ptrbm = calloc(1, 1);
    shape->cached_ptrbm[0] = 0x02;

    size_t data_off = (sizeof(tv_struct) + 7) & ~(size_t)7;
    size_t total    = data_off + shape->data_size;

    shape->tmpl.total_size  = total;
    shape->tmpl.copy_size   = sizeof(tv_struct);
    shape->tmpl.data_offset = data_off;

    shape->tmpl.image = calloc(1, shape->tmpl.copy_size);
    tv_struct* tmpl_s = (tv_struct*)shape->tmpl.image;
    tmpl_s->header.type = TV_OBJ_STRUCT_PTR;
    tmpl_s->header._gc_gray = 0;
    tmpl_s->nfields  = (uint8_t)num_fields;
    tmpl_s->shape_id = shape_id;
    memset(tmpl_s->ptrbm, 0, sizeof(tmpl_s->ptrbm));
    tmpl_s->ptrbm[0] = 0x02;
}

static tv_loaded_program* create_program_with_shapes(uint16_t num_functions,
                                                     uint16_t entry_func,
                                                     uint16_t num_struct_shapes) {
    tv_loaded_program* prog = calloc(1, sizeof(tv_loaded_program));
    assert(prog);
    prog->version = TVBC_VERSION;
    prog->flags = 0;
    prog->num_strings = 0;
    prog->strings = NULL;
    prog->num_globals = 0;
    prog->globals = NULL;
    prog->num_classes = 0;
    prog->class_shapes = NULL;
    prog->num_functions = num_functions;
    prog->functions = calloc(num_functions, sizeof(tv_loaded_function));
    assert(prog->functions);
    prog->entry_func_index = entry_func;
    prog->num_method_slots = 0;
    prog->num_method_names = 0;

    if (num_struct_shapes > 0) {
        prog->num_structs = num_struct_shapes;
        prog->struct_shapes = calloc(num_struct_shapes, sizeof(tv_loaded_struct_shape));
        assert(prog->struct_shapes);
        build_scalar_struct_shape(&prog->struct_shapes[0]);
        if (num_struct_shapes > 1) {
            build_outer_struct_shape(&prog->struct_shapes[1], 1);
        }
    } else {
        prog->num_structs = 0;
        prog->struct_shapes = NULL;
    }
    return prog;
}

static void free_program(tv_loaded_program* prog) {
    for (uint16_t i = 0; i < prog->num_functions; i++) {
        free(prog->functions[i].memory);
    }
    free(prog->functions);
    if (prog->num_structs > 0) {
        for (uint16_t i = 0; i < prog->num_structs; i++) {
            free(prog->struct_shapes[i].fields);
            free(prog->struct_shapes[i].cached_ptrbm);
            free(prog->struct_shapes[i].tmpl.image);
        }
        free(prog->struct_shapes);
    }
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


static int test_basic(void) {
    printf("\n=== Test 1: PROC_GET_RET_PTR basic ===\n");

    tv_loaded_program* prog = create_program_with_shapes(2, 1, 1);

    {
        uint32_t consts[] = { 0 };
        uint32_t code[] = {
            make_ad(STRUCT_ALLOC_I, 0, 1),
            make_ad(MOV_RI, 1, 0x1234),
            make_abc(STRUCT_SET_I, 1, 0, 0),
            make_ad(FS_RET, 0, 1 | 0x8000),
        };
        build_function(&prog->functions[0], consts, 1,
                       code, sizeof(code)/sizeof(code[0]), 0, 1);
    }

    {
        uint32_t consts[] = { 0 };
        uint32_t code[] = {
            make_ad(PROC_SPAWN, 20, 1),
            make_ad(PROC_START, 20, 0),
            make_abc(PROC_AWAIT, 30, 20, 31),
            make_abc(PROC_GET_RET_PTR, 30, 20, 0),
            make_abc(STRUCT_GET_I, 32, 30, 0),
            make_ad(FS_RET, 32, 1),
        };
        build_function(&prog->functions[1], consts, 1,
                       code, sizeof(code)/sizeof(code[0]), 0, 32);
    }

    uint8_t exit_status;
    uint64_t result = run_and_get_result(prog, 2, &exit_status);
    free_program(prog);

    printf("  Result: 0x%lx (expected 0x1234), exit_status: %u\n",
           (unsigned long)result, exit_status);
    if (result == 0x1234 && exit_status == 0) {
        printf("  PASSED\n");
        return 0;
    }
    printf("  FAILED\n");
    return 1;
}


#define BS_N 16

static int test_bootstrap_shape(void) {
    printf("\n=== Test 2: PROC_GET_RET_PTR bootstrap-shape (struct + array of struct ptrs) ===\n");

    tv_loaded_program* prog = create_program_with_shapes(2, 1, 2);

    {
        uint32_t consts[] = {
            1,
            0,
        };
        uint32_t code[] = {
            make_ad(STRUCT_ALLOC_I, 10, 2),
            make_ad(MOV_RI, 11, BS_N),
            make_abc(STRUCT_SET_I, 11, 10, 0),

            make_ad(MOV_RI, 12, BS_N),
            make_ad(MOV_RI, 13, 17),
            make_abc(ARRAY_ALLOC, 14, 12, 17),
            make_abc(STRUCT_SET_PTR_RI, 14, 10, 1),

            make_ad(MOV_RI, 0, 0),
            make_ad(MOV_RI, 1, BS_N),
            make_ad(MOV_RI, 2, 1),
            make_aj(FORII, 0, 7),
            make_ad(STRUCT_ALLOC_I, 20, 1),
            make_ad(MOV_RI, 22, 0x1000),
            make_abc(ADD_IU_RR, 21, 22, 0),
            make_abc(STRUCT_SET_I, 21, 20, 0),
            make_abc(ARRAY_SET_PTR_RR, 14, 0, 20),
            make_aj(FORLI, 0, -7),

            make_ad(FS_RET, 10, 1 | 0x8000),
        };
        build_function(&prog->functions[0], consts, 2,
                       code, sizeof(code)/sizeof(code[0]), 0, 22);
    }

    {
        uint32_t consts[] = {
            0,
        };
        uint32_t code[] = {
            make_ad(PROC_SPAWN, 50, 1),
            make_ad(PROC_START, 50, 0),

            make_abc(PROC_AWAIT, 70, 50, 71),
            make_abc(PROC_GET_RET_PTR, 70, 50, 0),

            make_abc(STRUCT_GET_I, 72, 70, 0),
            make_abc(STRUCT_GET_I, 73, 70, 1),

            make_ad(MOV_RI, 80, 0),
            make_ad(MOV_RI, 81, 0),
            make_ad(MOV_RI, 82, BS_N),
            make_ad(MOV_RI, 83, 1),
            make_aj(FORII, 81, 5),
            make_abc(ARRAY_GET_N_R, 84, 73, 81),
            make_abc(STRUCT_GET_I, 85, 84, 0),
            make_abc(ADD_IU_RR, 80, 80, 85),
            make_aj(FORLI, 81, -4),

            make_ad(FS_RET, 80, 1),
        };
        build_function(&prog->functions[1], consts, 1,
                       code, sizeof(code)/sizeof(code[0]), 0, 85);
    }

    uint8_t exit_status;
    uint64_t result = run_and_get_result(prog, 2, &exit_status);
    free_program(prog);

    uint64_t expected = (uint64_t)BS_N * 0x1000 + (uint64_t)BS_N * (BS_N - 1) / 2;
    printf("  Sum of array element fields: 0x%lx (expected 0x%lx), exit_status: %u\n",
           (unsigned long)result, (unsigned long)expected, exit_status);
    if (result == expected && exit_status == 0) {
        printf("  PASSED\n");
        return 0;
    }
    printf("  FAILED\n");
    return 1;
}


static int test_null(void) {
    printf("\n=== Test 3: PROC_GET_RET_PTR NULL return ===\n");

    tv_loaded_program* prog = create_program_with_shapes(2, 1, 1);

    {
        uint32_t code[] = {
            make_ad(MOV_RI, 0, 0),
            make_ad(FS_RET, 0, 1 | 0x8000),
        };
        build_function(&prog->functions[0], NULL, 0,
                       code, sizeof(code)/sizeof(code[0]), 0, 0);
    }

    {
        uint32_t consts[] = { 0 };
        uint32_t code[] = {
            make_ad(PROC_SPAWN, 20, 1),
            make_ad(PROC_START, 20, 0),
            make_abc(PROC_AWAIT, 30, 20, 31),
            make_abc(PROC_GET_RET_PTR, 30, 20, 0),
            make_ad(FS_RET, 30, 1),
        };
        build_function(&prog->functions[1], consts, 1,
                       code, sizeof(code)/sizeof(code[0]), 0, 31);
    }

    uint8_t exit_status;
    uint64_t result = run_and_get_result(prog, 1, &exit_status);
    free_program(prog);

    printf("  Result: 0x%lx (expected 0x0), exit_status: %u\n",
           (unsigned long)result, exit_status);
    if (result == 0 && exit_status == 0) {
        printf("  PASSED\n");
        return 0;
    }
    printf("  FAILED\n");
    return 1;
}


#define MC_N 4

static int test_multi_child(void) {
    printf("\n=== Test 4: PROC_GET_RET_PTR multi-child concurrency ===\n");

    tv_loaded_program* prog = create_program_with_shapes(2, 1, 1);

    {
        uint32_t consts[] = { 0 };
        uint32_t code[] = {
            make_ad(STRUCT_ALLOC_I, 1, 1),
            make_ad(MOV_RI, 2, 0x100),
            make_abc(ADD_IU_RR, 3, 2, 0),
            make_abc(STRUCT_SET_I, 3, 1, 0),
            make_ad(FS_RET, 1, 1 | 0x8000),
        };
        build_function(&prog->functions[0], consts, 1,
                       code, sizeof(code)/sizeof(code[0]), 1, 3);
    }

    {
        uint32_t consts[] = { 0 };
        uint32_t code[] = {
            make_ad(PROC_SPAWN, 10, 1),
            make_ad(MOV_RI, 50, 0),
            make_abc(PROC_SET_ARG, 10, 50, 0),
            make_ad(PROC_START, 10, 0),

            make_ad(PROC_SPAWN, 11, 1),
            make_ad(MOV_RI, 50, 1),
            make_abc(PROC_SET_ARG, 11, 50, 0),
            make_ad(PROC_START, 11, 0),

            make_ad(PROC_SPAWN, 12, 1),
            make_ad(MOV_RI, 50, 2),
            make_abc(PROC_SET_ARG, 12, 50, 0),
            make_ad(PROC_START, 12, 0),

            make_ad(PROC_SPAWN, 13, 1),
            make_ad(MOV_RI, 50, 3),
            make_abc(PROC_SET_ARG, 13, 50, 0),
            make_ad(PROC_START, 13, 0),

            make_ad(MOV_RI, 80, 0),

            make_abc(PROC_AWAIT, 60, 10, 61),
            make_abc(PROC_GET_RET_PTR, 60, 10, 0),
            make_abc(STRUCT_GET_I, 62, 60, 0),
            make_ad(MOV_RI, 63, 0x100),
            make_abc(SUB_IU_RR, 62, 62, 63),
            make_abc(ADD_IU_RR, 80, 80, 62),

            make_abc(PROC_AWAIT, 60, 11, 61),
            make_abc(PROC_GET_RET_PTR, 60, 11, 0),
            make_abc(STRUCT_GET_I, 62, 60, 0),
            make_ad(MOV_RI, 63, 0x100),
            make_abc(SUB_IU_RR, 62, 62, 63),
            make_ad(MOV_RI, 64, 4),
            make_abc(SHL_RR, 62, 62, 64),
            make_abc(ADD_IU_RR, 80, 80, 62),

            make_abc(PROC_AWAIT, 60, 12, 61),
            make_abc(PROC_GET_RET_PTR, 60, 12, 0),
            make_abc(STRUCT_GET_I, 62, 60, 0),
            make_ad(MOV_RI, 63, 0x100),
            make_abc(SUB_IU_RR, 62, 62, 63),
            make_ad(MOV_RI, 64, 8),
            make_abc(SHL_RR, 62, 62, 64),
            make_abc(ADD_IU_RR, 80, 80, 62),

            make_abc(PROC_AWAIT, 60, 13, 61),
            make_abc(PROC_GET_RET_PTR, 60, 13, 0),
            make_abc(STRUCT_GET_I, 62, 60, 0),
            make_ad(MOV_RI, 63, 0x100),
            make_abc(SUB_IU_RR, 62, 62, 63),
            make_ad(MOV_RI, 64, 12),
            make_abc(SHL_RR, 62, 62, 64),
            make_abc(ADD_IU_RR, 80, 80, 62),

            make_ad(FS_RET, 80, 1),
        };
        build_function(&prog->functions[1], consts, 1,
                       code, sizeof(code)/sizeof(code[0]), 0, 80);
    }

    uint8_t exit_status;
    uint64_t result = run_and_get_result(prog, 4, &exit_status);
    free_program(prog);

    uint64_t expected = 0x3210;
    printf("  Packed result (c3 c2 c1 c0): 0x%04lx (expected 0x3210), exit_status: %u\n",
           (unsigned long)result, exit_status);
    if (result == expected && exit_status == 0) {
        printf("  PASSED\n");
        return 0;
    }
    printf("  FAILED\n");
    return 1;
}


static int test_recycled_result_is_null(void) {
    printf("\n=== Test 5: result_is_null does not leak from a recycled process ===\n");

    tv_loaded_program* prog = create_program_with_shapes(3, 0, 1);
    prog->has_bnt = 1;

    /* f1 returns null through FS_RET_N, so its process records result_is_null=1.
       The inline await frees the struct (its pin drops with no worker in hand);
       the very next same-size spawn reuses that memory, which is what f2 rides. */
    {
        uint32_t code[] = {
            make_ad(MOV_NULL, 0, 0),
            make_ad(FS_RET_N, 0, 1 | 0x8000),
        };
        build_function(&prog->functions[1], NULL, 0,
                       code, sizeof(code)/sizeof(code[0]), 0, 1);
        prog->functions[1].has_bnt = 1;
    }

    /* f2 returns 42 through plain FS_RET, which never writes result_is_null —
       on a recycled struct the field keeps f1's 1 unless create resets it. */
    {
        uint32_t code[] = {
            make_ad(MOV_RI, 0, 42),
            make_ad(FS_RET, 0, 1),
        };
        build_function(&prog->functions[2], NULL, 0,
                       code, sizeof(code)/sizeof(code[0]), 0, 1);
        prog->functions[2].has_bnt = 1;
    }

    {
        uint32_t consts[] = { 1, 2 };
        uint32_t code[] = {
            make_ad(PROC_SPAWN, 10, 2),
            make_abc(PROC_RUN_AWAIT, 10, 0, 11),
            make_abc(PROC_GET_RET_NB, 12, 10, 0),
            make_abc(IS_NULL, 13, 12, 0),

            make_ad(PROC_SPAWN, 20, 1),
            make_abc(PROC_RUN_AWAIT, 20, 0, 21),
            make_abc(PROC_GET_RET_NB, 22, 20, 0),
            make_abc(IS_NULL, 23, 22, 0),

            make_ad(MOV_RI, 25, 1),
            make_abc(SHL_RR, 26, 13, 25),
            make_abc(ADD_IU_RR, 27, 26, 23),
            make_ad(FS_RET, 27, 1),
        };
        build_function(&prog->functions[0], consts, 2,
                       code, sizeof(code)/sizeof(code[0]), 0, 27);
        prog->functions[0].has_bnt = 1;
    }

    uint8_t exit_status;
    uint64_t result = run_and_get_result(prog, 1, &exit_status);
    free_program(prog);

    printf("  Packed (f1_null << 1 | f2_null): 0x%lx (expected 0x2), exit_status: %u\n",
           (unsigned long)result, exit_status);
    if (result == 0x2 && exit_status == 0) {
        printf("  PASSED\n");
        return 0;
    }
    printf("  FAILED\n");
    return 1;
}


int main(void) {
    int failures = 0;

    failures += test_basic();
    failures += test_bootstrap_shape();
    failures += test_null();
    failures += test_multi_child();
    failures += test_recycled_result_is_null();

    printf("\n=========================================\n");
    if (failures == 0) {
        printf("All PROC_GET_RET_PTR tests PASSED\n");
        return 0;
    }
    printf("PROC_GET_RET_PTR tests FAILED: %d failure(s)\n", failures);
    return 1;
}
