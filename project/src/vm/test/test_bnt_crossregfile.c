
#include "../typev.h"
#include "../tvbc.h"
#include "../tvloader.h"
#include "../tv_process.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <assert.h>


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
    uint32_t           caller_code[32];
    uint32_t           callee_code[16];
} xreg_ctx;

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

static void xreg_ctx_init(xreg_ctx* ctx, uint8_t caller_max_reg, uint8_t callee_max_reg) {
    memset(ctx->caller_code, 0, sizeof(ctx->caller_code));
    memset(ctx->callee_code, 0, sizeof(ctx->callee_code));

    ctx->caller_code[0] = 1;

    ctx->prog = calloc(1, sizeof(tv_loaded_program));
    ctx->prog->version  = TVBC_VERSION;
    ctx->prog->has_bnt  = 1;
    ctx->prog->num_functions = 2;
    ctx->prog->functions = calloc(2, sizeof(tv_loaded_function));

    tv_loaded_function* fn0 = &ctx->prog->functions[0];
    fn0->name_index      = 0xFFFF;
    fn0->const_pool_slots = 1;
    fn0->code_size       = 30;
    fn0->num_params      = 0;
    fn0->num_returns     = 1;
    fn0->flags           = 0;
    fn0->max_reg         = caller_max_reg;
    fn0->framesize       = caller_max_reg + 1 + 3;
    fn0->has_bnt         = 1;
    fn0->memory          = ctx->caller_code;
    fn0->base            = &ctx->caller_code[1];

    tv_loaded_function* fn1 = &ctx->prog->functions[1];
    fn1->name_index      = 0xFFFF;
    fn1->const_pool_slots = 0;
    fn1->code_size       = 16;
    fn1->num_params      = 0;
    fn1->num_returns     = 1;
    fn1->flags           = 0;
    fn1->max_reg         = callee_max_reg;
    fn1->framesize       = callee_max_reg + 1 + 3;
    fn1->has_bnt         = 1;
    fn1->memory          = ctx->callee_code;
    fn1->base            = ctx->callee_code;

    ctx->prog->entry_func_index = 0;
    ctx->prog->num_globals   = 0;
    ctx->prog->num_strings   = 0;
    ctx->prog->num_structs   = 0;
    ctx->prog->struct_shapes = NULL;
    ctx->prog->num_classes   = 0;
    ctx->prog->class_shapes  = NULL;

    tv_core_init_embedded(&ctx->core, ctx->prog);
    ctx->gc = tv_gc_init();
    ctx->gc->core    = &ctx->core;
    ctx->core.gc     = ctx->gc;

    uint32_t total_slots = (caller_max_reg + 1) + 3 + (callee_max_reg + 1) + 64;
    tv_regfile_init(&ctx->regfile, total_slots, 1);

    ctx->core.base            = ctx->regfile.regs;
    ctx->core.active_regfile   = &ctx->regfile;
    ctx->core.bnt_null_bits_cache   = ctx->regfile.null_bits;
    ctx->core.current_max_reg  = caller_max_reg;
    ctx->core.current_func_idx = 0;
    ctx->core.const_base       = TV_FN_KBASE(ctx->prog, fn0);
    ctx->core.code             = fn0->base;
}

static void xreg_ctx_destroy(xreg_ctx* ctx) {
    tv_gc_destroy(ctx->gc);
    tv_regfile_free(&ctx->regfile);
    ctx->prog->functions[0].memory = NULL;
    ctx->prog->functions[1].memory = NULL;
    free(ctx->prog->functions);
    free(ctx->prog);
}

static int xreg_run(xreg_ctx* ctx) {
    sync_packed_code(ctx->prog);
    ctx->core.resume_pc   = ctx->prog->functions[0].base;
    ctx->core.single_step = 0;
    return tv_core_run(&ctx->core);
}


static void test_fs_ret_n_null(void) {
    const char* name = "FS_RET_N return null";
    xreg_ctx ctx;
    xreg_ctx_init(&ctx, 15, 7);

    uint32_t* caller = &ctx.caller_code[1];
    caller[0] = make_ad(FS_CALL, 5, 1);
    caller[1] = make_abc(IS_NULL, 6, 5, 0);
    caller[2] = make_abc(EXIT, 6, 0, 0);

    ctx.callee_code[0] = make_ad(MOV_NULL, 0, 0);
    ctx.callee_code[1] = make_ad(FS_RET_N, 0, 1);

    int rc = xreg_run(&ctx);

    int ok = (rc == TV_RUN_OK);

    uint64_t result = ctx.regfile.regs[6].u64;

    ok = ok && (result == 1);

    if (!ok) {
        fprintf(stderr, "    rc=%d, R[6]=%llu (expected 1)\n",
                rc, (unsigned long long)result);
    }

    test_result(name, ok);
    xreg_ctx_destroy(&ctx);
}


static void test_fs_ret_n_not_null(void) {
    const char* name = "FS_RET_N return not-null";
    xreg_ctx ctx;
    xreg_ctx_init(&ctx, 15, 7);

    uint32_t* caller = &ctx.caller_code[1];
    caller[0] = make_ad(FS_CALL, 5, 1);
    caller[1] = make_abc(IS_NULL, 6, 5, 0);
    caller[2] = make_abc(EXIT, 6, 0, 0);

    ctx.callee_code[0] = make_ad(MOV_RI, 0, 42);
    ctx.callee_code[1] = make_ad(FS_RET_N, 0, 1);

    int rc = xreg_run(&ctx);

    uint64_t is_null_result = ctx.regfile.regs[6].u64;
    uint64_t ret_value      = ctx.regfile.regs[5].u64;

    int ok = (rc == TV_RUN_OK)
          && (ret_value == 42)
          && (is_null_result == 0);

    if (!ok) {
        fprintf(stderr, "    rc=%d, R[5]=%llu (expect 42), R[6]=%llu (expect 0)\n",
                rc, (unsigned long long)ret_value,
                (unsigned long long)is_null_result);
    }

    test_result(name, ok);
    xreg_ctx_destroy(&ctx);
}


static void test_fs_ret_n_root_exit(void) {
    const char* name = "FS_RET_N root-frame exit (result_is_null)";


    uint32_t code_buf[16];
    memset(code_buf, 0, sizeof(code_buf));

    tv_loaded_program* prog = calloc(1, sizeof(tv_loaded_program));
    prog->version  = TVBC_VERSION;
    prog->has_bnt  = 1;
    prog->num_functions = 1;
    prog->functions = calloc(1, sizeof(tv_loaded_function));
    tv_loaded_function* fn = &prog->functions[0];
    fn->name_index      = 0xFFFF;
    fn->const_pool_slots = 0;
    fn->code_size       = 16;
    fn->num_params      = 0;
    fn->num_returns     = 1;
    fn->flags           = 0;
    fn->max_reg         = 15;
    fn->framesize       = 16 + 3;
    fn->has_bnt         = 1;
    fn->memory          = code_buf;
    fn->base            = code_buf;
    prog->entry_func_index = 0;
    prog->num_globals   = 0;
    prog->num_strings   = 0;
    prog->num_structs   = 0;
    prog->struct_shapes = NULL;
    prog->num_classes   = 0;
    prog->class_shapes  = NULL;

    code_buf[0] = make_ad(MOV_NULL, 0, 0);
    code_buf[1] = make_ad(FS_RET_N, 0, 1);

    tv_core core;
    tv_core_init_embedded(&core, prog);
    tv_gc* gc = tv_gc_init();
    gc->core   = &core;
    core.gc    = gc;
    tv_regfile rf;
    tv_regfile_init(&rf, 256, 1);
    core.base          = rf.regs;
    core.active_regfile = &rf;
    core.bnt_null_bits_cache = rf.null_bits;
    core.current_max_reg = 15;
    core.const_base     = prog->functions[0].base;
    core.code           = prog->functions[0].base;

    tv_process proc;
    memset(&proc, 0, sizeof(proc));
    core.owner_process = (struct tv_process*)&proc;

    core.resume_pc   = prog->functions[0].base;
    core.single_step = 0;
    int rc = tv_core_run(&core);

    int ok = (rc == TV_RUN_OK)
          && (proc.result.u64 == 0)
          && (proc.result_is_null == 1);

    if (!ok) {
        fprintf(stderr, "    rc=%d, result=%llu, result_is_null=%d\n",
                rc, (unsigned long long)proc.result.u64,
                proc.result_is_null);
    }

    test_result(name, ok);

    tv_gc_destroy(gc);
    tv_regfile_free(&rf);
    fn->memory = NULL;
    free(prog->functions);
    free(prog);
}


int main(void) {
    printf("=== BNT Cross-Regfile Tests (C interpreter) ===\n\n");

    test_fs_ret_n_null();
    test_fs_ret_n_not_null();
    test_fs_ret_n_root_exit();

    printf("\n=== Results: %d passed, %d failed (of %d) ===\n",
           tests_passed, tests_failed, tests_run);

    return tests_failed > 0 ? 1 : 0;
}
