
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

static void build_simple_struct_shape(tv_loaded_struct_shape* shape) {
    uint16_t num_fields = 1;
    shape->num_fields = num_fields;
    shape->data_size  = num_fields * 8;
    shape->fields = calloc(num_fields, sizeof(tv_struct_field_shape));
    for (uint16_t j = 0; j < num_fields; j++) {
        shape->fields[j].type.tag = 0;
    }
    shape->ptrbm_bytes  = (uint16_t)((shape->num_fields + 7) / 8);
    shape->cached_ptrbm = calloc(shape->ptrbm_bytes ? shape->ptrbm_bytes : 1, 1);

    size_t data_off = (sizeof(tv_struct) + 7) & ~(size_t)7;
    size_t total    = data_off + shape->data_size;

    shape->tmpl.total_size  = total;
    shape->tmpl.copy_size   = sizeof(tv_struct);
    shape->tmpl.data_offset = data_off;

    shape->tmpl.image = calloc(1, shape->tmpl.copy_size);
    tv_struct* tmpl_s = (tv_struct*)shape->tmpl.image;
    tmpl_s->header.type = TV_OBJ_STRUCT;
    tmpl_s->header._gc_gray = 0;
    tmpl_s->nfields  = (uint8_t)shape->num_fields;
    tmpl_s->shape_id = 0;
    memset(tmpl_s->ptrbm, 0, sizeof(tmpl_s->ptrbm));
}

static tv_loaded_program* create_program(uint16_t num_functions,
                                          uint16_t entry_func) {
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

    prog->num_structs = 1;
    prog->struct_shapes = calloc(1, sizeof(tv_loaded_struct_shape));
    assert(prog->struct_shapes);
    build_simple_struct_shape(&prog->struct_shapes[0]);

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


static int test_proc_set_arg_ptr_basic(void) {
    printf("\n=== Test 1: PROC_SET_ARG_PTR basic (struct ptr arg) ===\n");

    tv_loaded_program* prog = create_program(2, 1);

    {
        uint32_t code[] = {
            make_abc(STRUCT_GET_I, 1, 0, 0),
            make_ad(FS_RET, 1, 1),
        };
        build_function(&prog->functions[0], NULL, 0,
                       code, sizeof(code)/sizeof(code[0]), 1, 1);
    }

    {
        uint32_t consts[] = {
            0,
            0,
        };
        uint32_t code[] = {
            make_ad(STRUCT_ALLOC_I, 10, 1),
            make_ad(MOV_RI, 11, 0x7AFE),
            make_abc(STRUCT_SET_I, 11, 10, 0),

            make_ad(PROC_SPAWN, 20, 2),
            make_abc(PROC_SET_ARG_PTR, 20, 10, 0),
            make_ad(PROC_START, 20, 0),

            make_abc(PROC_AWAIT, 30, 20, 31),
            make_abc(PROC_GET_RET, 30, 20, 0),
            make_ad(FS_RET, 30, 1),
        };
        build_function(&prog->functions[1], consts, 2,
                       code, sizeof(code)/sizeof(code[0]), 0, 31);
    }

    uint8_t exit_status;
    uint64_t result = run_and_get_result(prog, 1, &exit_status);
    free_program(prog);

    printf("  Result: 0x%lx (expected 0x7AFE), exit_status: %u\n",
           (unsigned long)result, exit_status);
    if (result == 0x7AFE && exit_status == 0) {
        printf("  PASSED\n");
        return 0;
    }
    printf("  FAILED\n");
    return 1;
}


static int test_proc_set_arg_ptr_gc_stress(void) {
    printf("\n=== Test 2: PROC_SET_ARG_PTR + parent GC stress ===\n");

    tv_loaded_program* prog = create_program(2, 1);

    {
        uint32_t code[] = {
            make_abc(STRUCT_GET_I, 1, 0, 0),

            make_ad(MOV_RI, 2, 0),
            make_ad(MOV_RI, 3, 256),
            make_ad(MOV_RI, 4, 1),
            make_aj(FORII, 2, 4),
            make_ad(STRUCT_ALLOC_I, 5, 1),
            make_aj(FORLI, 2, -2),

            make_abc(STRUCT_GET_I, 1, 0, 0),
            make_ad(FS_RET, 1, 1),
        };
        uint32_t consts[] = { 0, 0 };
        build_function(&prog->functions[0], consts, 2,
                       code, sizeof(code)/sizeof(code[0]), 1, 5);
    }

    {
        uint32_t consts[] = {
            0,
            0,
        };
        uint32_t code[] = {
            make_ad(STRUCT_ALLOC_I, 10, 1),
            make_ad(MOV_RI, 11, 0x7BEF),
            make_abc(STRUCT_SET_I, 11, 10, 0),

            make_ad(PROC_SPAWN, 20, 2),
            make_abc(PROC_SET_ARG_PTR, 20, 10, 0),
            make_ad(PROC_START, 20, 0),

            make_ad(MOV_RI, 40, 0),
            make_ad(MOV_RI, 41, 4000),
            make_ad(MOV_RI, 42, 1),
            make_aj(FORII, 40, 4),
            make_ad(STRUCT_ALLOC_I, 43, 1),
            make_aj(FORLI, 40, -2),

            make_abc(PROC_AWAIT, 30, 20, 31),
            make_abc(PROC_GET_RET, 30, 20, 0),
            make_ad(FS_RET, 30, 1),
        };
        build_function(&prog->functions[1], consts, 2,
                       code, sizeof(code)/sizeof(code[0]), 0, 43);
    }

    uint8_t exit_status;
    uint64_t result = run_and_get_result(prog, 2, &exit_status);
    free_program(prog);

    printf("  Result: 0x%lx (expected 0x7BEF), exit_status: %u\n",
           (unsigned long)result, exit_status);
    if (result == 0x7BEF && exit_status == 0) {
        printf("  PASSED\n");
        return 0;
    }
    printf("  FAILED\n");
    return 1;
}


static int test_proc_set_arg_ptr_null(void) {
    printf("\n=== Test 3: PROC_SET_ARG_PTR NULL fast-path ===\n");

    tv_loaded_program* prog = create_program(2, 1);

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
            make_ad(MOV_RI, 10, 0),
            make_ad(PROC_SPAWN, 20, 1),
            make_abc(PROC_SET_ARG_PTR, 20, 10, 0),
            make_ad(PROC_START, 20, 0),
            make_abc(PROC_AWAIT, 30, 20, 31),
            make_abc(PROC_GET_RET, 30, 20, 0),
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


int main(void) {
    int failures = 0;

    failures += test_proc_set_arg_ptr_basic();
    failures += test_proc_set_arg_ptr_gc_stress();
    failures += test_proc_set_arg_ptr_null();

    printf("\n=========================================\n");
    if (failures == 0) {
        printf("All PROC_SET_ARG_PTR tests PASSED\n");
        return 0;
    }
    printf("PROC_SET_ARG_PTR tests FAILED: %d failure(s)\n", failures);
    return 1;
}
