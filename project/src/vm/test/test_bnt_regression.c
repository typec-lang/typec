
#include "../typev.h"
#include "../tvbc.h"
#include "../tvloader.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <assert.h>

extern void* tv_asm_struct_alloc(tv_gc* gc, tv_loaded_program* prog, uint32_t shape_id);


static int tests_run    = 0;
static int tests_passed = 0;
static int tests_failed = 0;

static void test_result(const char* name, int ok) {
    tests_run++;
    if (ok) {
        printf("  PASS: %s\n", name);
        tests_passed++;
    } else {
        fprintf(stderr, "  FAIL: %s\n", name);
        tests_failed++;
    }
}


typedef struct {
    tv_core            core;
    tv_gc*             gc;
    tv_regfile         regfile;
    tv_loaded_program* prog;
    uint32_t           code_buf[32];
} reg_ctx;

static void build_struct_shape_simple(tv_loaded_struct_shape* shape, uint16_t num_fields) {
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
    size_t cb = shape->ptrbm_bytes < sizeof(tmpl_s->ptrbm)
        ? shape->ptrbm_bytes : sizeof(tmpl_s->ptrbm);
    if (shape->cached_ptrbm && cb > 0) memcpy(tmpl_s->ptrbm, shape->cached_ptrbm, cb);
}

static void sync_packed_code(tv_loaded_program* prog) {
    for (uint16_t i = 0; i < prog->num_functions; i++) {
        tv_loaded_function* fn = &prog->functions[i];
        if (!fn->memory) continue;
        memcpy((uint32_t*)fn->base,
               fn->memory + fn->const_pool_slots, (size_t)fn->code_size * 4u);
        if (fn->const_pool_slots)
            memcpy(fn->base - fn->const_pool_slots,
                   fn->memory, (size_t)fn->const_pool_slots * 4u);
    }
}

static tv_loaded_program* create_reg_program(uint32_t* code_buf, int with_structs, int has_bnt) {
    tv_loaded_program* prog = calloc(1, sizeof(tv_loaded_program));
    prog->version  = TVBC_VERSION;
    prog->has_bnt  = has_bnt;
    prog->num_functions = 1;
    prog->functions = calloc(1, sizeof(tv_loaded_function));
    tv_loaded_function* fn = &prog->functions[0];
    fn->name_index      = 0xFFFF;
    fn->const_pool_slots = 0;
    fn->code_size       = 32;
    fn->num_params      = 0;
    fn->num_returns     = 1;
    fn->flags           = 0;
    fn->max_reg         = 255;
    fn->framesize       = 256 + 3;
    fn->has_bnt         = has_bnt;
    fn->memory          = code_buf;
    fn->base            = code_buf;
    prog->entry_func_index = 0;
    prog->num_globals   = 0;
    prog->num_strings   = 0;

    if (with_structs) {
        prog->num_structs = 1;
        prog->struct_shapes = calloc(1, sizeof(tv_loaded_struct_shape));
        build_struct_shape_simple(&prog->struct_shapes[0], 4);
    } else {
        prog->num_structs   = 0;
        prog->struct_shapes = NULL;
    }
    prog->num_classes   = 0;
    prog->class_shapes  = NULL;

    return prog;
}

static void reg_ctx_init(reg_ctx* ctx, int with_structs, int has_bnt) {
    memset(ctx->code_buf, 0, sizeof(ctx->code_buf));
    ctx->prog = create_reg_program(ctx->code_buf, with_structs, has_bnt);

    tv_core_init_embedded(&ctx->core, ctx->prog);
    ctx->gc = tv_gc_init();
    ctx->gc->core    = &ctx->core;
    ctx->core.gc     = ctx->gc;
    tv_regfile_init(&ctx->regfile, 256, has_bnt);
    ctx->core.base          = ctx->regfile.regs;
    ctx->core.active_regfile = &ctx->regfile;
    ctx->core.bnt_null_bits_cache = ctx->regfile.null_bits;
    ctx->core.current_max_reg = 255;
    ctx->core.const_base = ctx->prog->functions[0].base;
    ctx->core.code       = ctx->prog->functions[0].base;
}

static void reg_ctx_destroy(reg_ctx* ctx) {
    tv_gc_destroy(ctx->gc);
    tv_regfile_free(&ctx->regfile);
    if (ctx->prog->num_structs > 0) {
        for (int i = 0; i < ctx->prog->num_structs; i++) {
            free(ctx->prog->struct_shapes[i].fields);
            free(ctx->prog->struct_shapes[i].tmpl.image);
            free(ctx->prog->struct_shapes[i].cached_ptrbm);
        }
        free(ctx->prog->struct_shapes);
    }
    ctx->prog->functions[0].memory = NULL;
    free(ctx->prog->functions);
    free(ctx->prog);
}

static int reg_run(reg_ctx* ctx) {
    sync_packed_code(ctx->prog);
    ctx->core.resume_pc   = ctx->prog->functions[0].base;
    ctx->core.single_step = 0;
    return tv_core_run(&ctx->core);
}


static void test_non_bnt_arithmetic(void) {
    const char* name = "Non-BNT arithmetic (ADD + MUL)";
    reg_ctx ctx;
    reg_ctx_init(&ctx, 0, 1);

    ctx.core.base[0].u64 = 5;
    ctx.core.base[1].u64 = 7;

    ctx.code_buf[0] = make_abc(ADD_IU_RR, 2, 0, 1);
    ctx.code_buf[1] = make_abc(MUL_IU_RR, 3, 2, 0);
    ctx.code_buf[2] = make_abc(EXIT, 3, 0, 0);

    int rc = reg_run(&ctx);

    int ok = (rc == TV_RUN_OK)
          && (ctx.core.base[2].u64 == 12)
          && (ctx.core.base[3].u64 == 60);

    if (!ok) {
        fprintf(stderr, "    rc=%d, R[2]=%llu (expect 12), R[3]=%llu (expect 60)\n",
                rc, (unsigned long long)ctx.core.base[2].u64,
                (unsigned long long)ctx.core.base[3].u64);
    }

    test_result(name, ok);
    reg_ctx_destroy(&ctx);
}


static void test_non_bnt_struct_access(void) {
    const char* name = "Non-BNT struct access (STRUCT_GET_I + STRUCT_SET_I)";
    reg_ctx ctx;
    reg_ctx_init(&ctx, 1, 1);

    tv_struct* s = (tv_struct*)tv_asm_struct_alloc(ctx.gc, ctx.prog, 0);
    assert(s != NULL);

    s->data[2] = 0xDEADBEEF;

    ctx.core.base[0].ptr = (uintptr_t)s;
    ctx.core.base[2].u64 = 0x12345678;

    ctx.code_buf[0] = make_abc(STRUCT_GET_I, 1, 0, 2);
    ctx.code_buf[1] = make_abc(STRUCT_SET_I, 2, 0, 3);
    ctx.code_buf[2] = make_abc(STRUCT_GET_I, 3, 0, 3);
    ctx.code_buf[3] = make_abc(EXIT, 1, 0, 0);

    int rc = reg_run(&ctx);

    int ok = (rc == TV_RUN_OK)
          && (ctx.core.base[1].u64 == 0xDEADBEEF)
          && (ctx.core.base[3].u64 == 0x12345678);

    if (!ok) {
        fprintf(stderr, "    rc=%d, R[1]=0x%llx (expect 0xDEADBEEF), R[3]=0x%llx (expect 0x12345678)\n",
                rc, (unsigned long long)ctx.core.base[1].u64,
                (unsigned long long)ctx.core.base[3].u64);
    }

    test_result(name, ok);
    reg_ctx_destroy(&ctx);
}


static void test_non_bnt_array_ops(void) {
    const char* name = "Non-BNT array ops (non-nullable)";
    reg_ctx ctx;
    reg_ctx_init(&ctx, 0, 1);

    uint8_t c_enc = (8 << 1) | 0;
    ctx.core.base[1].u64 = 4;

    ctx.code_buf[0] = make_abc(ARRAY_ALLOC, 0, 1, c_enc);

    ctx.code_buf[1] = make_ad(MOV_RI, 2, 2);
    ctx.code_buf[2] = make_ad(MOV_RI, 3, 999);
    ctx.code_buf[3] = make_abc(ARRAY_SET_N_RR, 0, 2, 3);

    ctx.code_buf[4] = make_abc(ARRAY_GET_N_R, 4, 0, 2);

    ctx.code_buf[5] = make_abc(ARRAY_LENGTH, 5, 0, 0);

    ctx.code_buf[6] = make_abc(EXIT, 4, 0, 0);

    int rc = reg_run(&ctx);

    tv_array* arr = (tv_array*)ctx.core.base[0].ptr;
    int ok = (rc == TV_RUN_OK)
          && (arr != NULL)
          && (arr->nullbm == NULL)
          && (!(arr->ext_flags & TV_ARRAY_EXT_NULLABLE))
          && (ctx.core.base[4].u64 == 999)
          && (ctx.core.base[5].u64 == 4);

    if (!ok) {
        fprintf(stderr, "    rc=%d, R[4]=%llu (expect 999), R[5]=%llu (expect 4)\n",
                rc, (unsigned long long)ctx.core.base[4].u64,
                (unsigned long long)ctx.core.base[5].u64);
        if (arr) {
            fprintf(stderr, "    nullbm=%p, ext_flags=0x%02x\n",
                    (void*)arr->nullbm, arr->ext_flags);
        }
    }

    test_result(name, ok);
    reg_ctx_destroy(&ctx);
}


static void test_non_bnt_call_ret(void) {
    const char* name = "Non-BNT FS_CALL + FS_RET";

    uint32_t caller_code[32];
    uint32_t callee_code[16];
    memset(caller_code, 0, sizeof(caller_code));
    memset(callee_code, 0, sizeof(callee_code));

    caller_code[0] = 1;

    tv_loaded_program* prog = calloc(1, sizeof(tv_loaded_program));
    prog->version  = TVBC_VERSION;
    prog->has_bnt  = 1;
    prog->num_functions = 2;
    prog->functions = calloc(2, sizeof(tv_loaded_function));

    tv_loaded_function* fn0 = &prog->functions[0];
    fn0->name_index      = 0xFFFF;
    fn0->const_pool_slots = 1;
    fn0->code_size       = 30;
    fn0->num_params      = 0;
    fn0->num_returns     = 1;
    fn0->flags           = 0;
    fn0->max_reg         = 15;
    fn0->framesize       = 16 + 3;
    fn0->has_bnt         = 0;
    fn0->memory          = caller_code;
    fn0->base            = &caller_code[1];

    tv_loaded_function* fn1 = &prog->functions[1];
    fn1->name_index      = 0xFFFF;
    fn1->const_pool_slots = 0;
    fn1->code_size       = 16;
    fn1->num_params      = 0;
    fn1->num_returns     = 1;
    fn1->flags           = 0;
    fn1->max_reg         = 7;
    fn1->framesize       = 8 + 3;
    fn1->has_bnt         = 0;
    fn1->memory          = callee_code;
    fn1->base            = callee_code;

    prog->entry_func_index = 0;
    prog->num_globals   = 0;
    prog->num_strings   = 0;
    prog->num_structs   = 0;
    prog->struct_shapes = NULL;
    prog->num_classes   = 0;
    prog->class_shapes  = NULL;

    uint32_t* caller = &caller_code[1];
    caller[0] = make_ad(MOV_RI, 0, 10);
    caller[1] = make_ad(FS_CALL, 5, 1);
    caller[2] = make_abc(ADD_IU_RR, 6, 5, 0);
    caller[3] = make_abc(EXIT, 6, 0, 0);

    callee_code[0] = make_ad(MOV_RI, 0, 42);
    callee_code[1] = make_ad(FS_RET, 0, 1);

    tv_core core;
    tv_core_init_embedded(&core, prog);
    tv_gc* gc = tv_gc_init();
    gc->core  = &core;
    core.gc   = gc;
    tv_regfile rf;
    tv_regfile_init(&rf, 256, 1);
    core.base          = rf.regs;
    core.active_regfile = &rf;
    core.bnt_null_bits_cache = rf.null_bits;
    core.current_max_reg = 15;
    core.current_func_idx = 0;
    core.const_base     = TV_FN_KBASE(prog, fn0);
    core.code           = fn0->base;

    core.resume_pc   = fn0->base;
    core.single_step = 0;
    int rc = tv_core_run(&core);

    uint64_t r5 = rf.regs[5].u64;
    uint64_t r6 = rf.regs[6].u64;

    int ok = (rc == TV_RUN_OK) && (r5 == 42) && (r6 == 52);

    if (rf.null_bits) {
        int is_null = TV_NB_GET(&rf, 5) ? 1 : 0;
        ok = ok && (is_null == 0);
        if (is_null != 0) {
            fprintf(stderr, "    null bit for R[5] unexpectedly SET after non-BNT FS_RET\n");
        }
    }

    if (!ok) {
        fprintf(stderr, "    rc=%d, R[5]=%llu (expect 42), R[6]=%llu (expect 52)\n",
                rc, (unsigned long long)r5, (unsigned long long)r6);
    }

    test_result(name, ok);

    tv_gc_destroy(gc);
    tv_regfile_free(&rf);
    fn0->memory = NULL;
    fn1->memory = NULL;
    free(prog->functions);
    free(prog);
}


static void test_spawn_cl_null_closure(void) {
    const char* name = "PROC_SPAWN_CL refuses a null closure";
    reg_ctx ctx;
    reg_ctx_init(&ctx, 0, 1);

    /* The register holds no closure. Every other closure-consuming opcode
       raises illegal access here rather than reading through it. */
    ctx.core.base[1].ptr = 0;
    ctx.core.base[0].ptr = 0xDEAD;      /* must survive: the guard precedes the store */
    ctx.code_buf[0] = make_abc(PROC_SPAWN_CL, 0, 1, 0);
    ctx.code_buf[1] = make_abc(EXIT, 0, 0, 0);

    int rc = reg_run(&ctx);

    int ok = (rc == TV_RUN_ERROR) && (ctx.core.base[0].ptr == 0xDEAD);
    if (!ok) fprintf(stderr, "    rc=%d (expect %d), dest=%llu (expect 57005)\n",
                     rc, TV_RUN_ERROR, (unsigned long long)ctx.core.base[0].ptr);

    test_result(name, ok);
    reg_ctx_destroy(&ctx);
}


int main(void) {
    printf("=== BNT Regression Tests (C interpreter) ===\n\n");

    test_non_bnt_arithmetic();
    test_non_bnt_struct_access();
    test_non_bnt_array_ops();
    test_non_bnt_call_ret();
    test_spawn_cl_null_closure();

    printf("\n=== Results: %d passed, %d failed (of %d) ===\n",
           tests_passed, tests_failed, tests_run);

    return tests_failed > 0 ? 1 : 0;
}
