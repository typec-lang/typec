
#include "../typev.h"
#include "../tvbc.h"
#include "../tvloader.h"
#include "../vm_asm.h"
#include "../tvgc.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <assert.h>


static int tests_run = 0;
static int tests_passed = 0;
static int tests_failed = 0;


typedef struct {
    tv_core   c_core;
    tv_core   a_core;
    tv_gc*    c_gc;
    tv_gc*    a_gc;
    tv_regfile c_regfile;
    tv_regfile a_regfile;
    tv_loaded_program* prog;
    uint32_t  code_buf[8];
} dual_ctx;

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

static void dual_ctx_init(dual_ctx* ctx) {
    memset(ctx->code_buf, 0, sizeof(ctx->code_buf));

    ctx->prog = calloc(1, sizeof(tv_loaded_program));
    assert(ctx->prog);
    ctx->prog->version = TVBC_VERSION;
    ctx->prog->has_bnt = 1;
    ctx->prog->num_functions = 1;
    ctx->prog->functions = calloc(1, sizeof(tv_loaded_function));
    assert(ctx->prog->functions);

    tv_loaded_function* fn = &ctx->prog->functions[0];
    fn->name_index = 0xFFFF;
    fn->const_pool_slots = 0;
    fn->code_size = 8;
    fn->num_params = 0;
    fn->num_returns = 1;
    fn->flags = 0;
    fn->max_reg = 255;
    fn->has_bnt = 1;
    fn->memory = ctx->code_buf;
    fn->base = ctx->code_buf;

    ctx->prog->entry_func_index = 0;
    ctx->prog->num_globals = 0;
    ctx->prog->num_structs = 0;
    ctx->prog->num_classes = 0;
    ctx->prog->num_strings = 0;

    tv_core_init_embedded(&ctx->c_core, ctx->prog);
    ctx->c_gc = tv_gc_init();
    ctx->c_gc->core = &ctx->c_core;
    ctx->c_core.gc = ctx->c_gc;
    tv_regfile_init(&ctx->c_regfile, 256, 1);
    ctx->c_core.base = ctx->c_regfile.regs;
    ctx->c_core.active_regfile = &ctx->c_regfile;
    ctx->c_core.bnt_null_bits_cache = ctx->c_regfile.null_bits;
    ctx->c_core.const_base = ctx->prog->functions[0].base;
    ctx->c_core.code = ctx->prog->functions[0].base;

    tv_core_init_embedded(&ctx->a_core, ctx->prog);
    ctx->a_gc = tv_gc_init();
    ctx->a_gc->core = &ctx->a_core;
    ctx->a_core.gc = ctx->a_gc;
    tv_regfile_init(&ctx->a_regfile, 256, 1);
    ctx->a_core.base = ctx->a_regfile.regs;
    ctx->a_core.active_regfile = &ctx->a_regfile;
    ctx->a_core.bnt_null_bits_cache = ctx->a_regfile.null_bits;
    ctx->a_core.const_base = ctx->prog->functions[0].base;
    ctx->a_core.code = ctx->prog->functions[0].base;
}

static void dual_ctx_destroy(dual_ctx* ctx) {
    tv_gc_destroy(ctx->c_gc);
    tv_regfile_free(&ctx->c_regfile);
    tv_gc_destroy(ctx->a_gc);
    tv_regfile_free(&ctx->a_regfile);
    ctx->prog->functions[0].memory = NULL;
    free(ctx->prog->functions);
    free(ctx->prog);
}

static void dual_ctx_reset(dual_ctx* ctx) {
    memset(ctx->c_core.base, 0, 256 * sizeof(tv_reg));
    memset(ctx->a_core.base, 0, 256 * sizeof(tv_reg));
    memset(ctx->code_buf, 0, sizeof(ctx->code_buf));
    if (ctx->c_regfile.null_bits)
        memset(ctx->c_regfile.null_bits, 0, TV_NB_WORDS(256) * sizeof(uint64_t));
    if (ctx->a_regfile.null_bits)
        memset(ctx->a_regfile.null_bits, 0, TV_NB_WORDS(256) * sizeof(uint64_t));
}

static int run_c(dual_ctx* ctx) {
    sync_packed_code(ctx->prog);
    ctx->c_core.resume_pc = ctx->prog->functions[0].base;
    ctx->c_core.single_step = 0;
    return tv_core_run(&ctx->c_core);
}

static int run_asm(dual_ctx* ctx) {
    sync_packed_code(ctx->prog);
    ctx->a_core.resume_pc = ctx->prog->functions[0].base;
    return tv_core_run_asm(&ctx->a_core);
}

static int check_reg(const char* test_name, int trial, uint8_t reg,
                     tv_core* c_core, tv_core* a_core) {
    uint64_t c_val = c_core->base[reg].u64;
    uint64_t a_val = a_core->base[reg].u64;
    if (c_val != a_val) {
        fprintf(stderr, "  MISMATCH %s trial %d: R[%u] C=0x%016llx ASM=0x%016llx\n",
                test_name, trial, reg,
                (unsigned long long)c_val, (unsigned long long)a_val);
        return 1;
    }
    return 0;
}

static int check_null_bit(const char* test_name, int trial, uint32_t slot,
                          tv_regfile* c_rf, tv_regfile* a_rf) {
    int c_bit = (c_rf->null_bits && TV_NB_GET(c_rf, slot)) ? 1 : 0;
    int a_bit = (a_rf->null_bits && TV_NB_GET(a_rf, slot)) ? 1 : 0;
    if (c_bit != a_bit) {
        fprintf(stderr, "  MISMATCH %s trial %d: null_bit[%u] C=%d ASM=%d\n",
                test_name, trial, slot, c_bit, a_bit);
        return 1;
    }
    return 0;
}

static void test_result(const char* name, int failures) {
    tests_run++;
    if (failures == 0) {
        printf("  PASS: %s\n", name);
        tests_passed++;
    } else {
        fprintf(stderr, "  FAIL: %s (%d failures)\n", name, failures);
        tests_failed++;
    }
}


static void test_mov_null(void) {
    const char* name = "MOV_NULL";
    int failures = 0;
    uint8_t test_regs[] = {0, 1, 5, 127};

    dual_ctx ctx;
    dual_ctx_init(&ctx);

    for (int t = 0; t < 4; t++) {
        dual_ctx_reset(&ctx);

        uint8_t a = test_regs[t];

        ctx.c_core.base[a].u64 = 0xDEADBEEFCAFEBABEULL;
        ctx.a_core.base[a].u64 = 0xDEADBEEFCAFEBABEULL;

        ctx.code_buf[0] = make_ad(MOV_NULL, a, 0);
        ctx.code_buf[1] = make_abc(EXIT, 0, 0, 0);

        run_c(&ctx);
        run_asm(&ctx);

        failures += check_reg(name, t, a, &ctx.c_core, &ctx.a_core);
        failures += check_null_bit(name, t, 0 + a,
                                   &ctx.c_regfile, &ctx.a_regfile);

        if (ctx.c_core.base[a].u64 != 0) {
            fprintf(stderr, "  MISMATCH %s trial %d: C R[%u] not zeroed (0x%016llx)\n",
                    name, t, a, (unsigned long long)ctx.c_core.base[a].u64);
            failures++;
        }

        if (!TV_NB_GET(&ctx.c_regfile, 0 + a)) {
            fprintf(stderr, "  MISMATCH %s trial %d: C null_bit[%u] not set\n",
                    name, t, 0 + a);
            failures++;
        }

        if (failures >= 3) break;
    }

    dual_ctx_destroy(&ctx);
    test_result(name, failures);
}


static void test_clr_null(void) {
    const char* name = "CLR_NULL";
    int failures = 0;
    uint8_t test_regs[] = {0, 1, 5, 127};

    dual_ctx ctx;
    dual_ctx_init(&ctx);

    for (int t = 0; t < 4; t++) {
        dual_ctx_reset(&ctx);

        uint8_t a = test_regs[t];

        ctx.c_core.base[a].u64 = 0x1234567890ABCDEFULL;
        ctx.a_core.base[a].u64 = 0x1234567890ABCDEFULL;

        TV_NB_SET(&ctx.c_regfile, 0 + a);
        TV_NB_SET(&ctx.a_regfile, 0 + a);

        ctx.code_buf[0] = make_ad(CLR_NULL, a, 0);
        ctx.code_buf[1] = make_abc(EXIT, 0, 0, 0);

        run_c(&ctx);
        run_asm(&ctx);

        failures += check_reg(name, t, a, &ctx.c_core, &ctx.a_core);
        if (ctx.c_core.base[a].u64 != 0x1234567890ABCDEFULL) {
            fprintf(stderr, "  MISMATCH %s trial %d: C R[%u] was modified (0x%016llx)\n",
                    name, t, a, (unsigned long long)ctx.c_core.base[a].u64);
            failures++;
        }

        failures += check_null_bit(name, t, 0 + a,
                                   &ctx.c_regfile, &ctx.a_regfile);
        if (TV_NB_GET(&ctx.c_regfile, 0 + a)) {
            fprintf(stderr, "  MISMATCH %s trial %d: C null_bit[%u] not cleared\n",
                    name, t, 0 + a);
            failures++;
        }

        if (failures >= 3) break;
    }

    dual_ctx_destroy(&ctx);
    test_result(name, failures);
}


static void test_mov_rr_n(void) {
    const char* name = "MOV_RR_N";
    int failures = 0;

    {
        dual_ctx ctx;
        dual_ctx_init(&ctx);
        dual_ctx_reset(&ctx);

        uint8_t a = 10, b = 11;
        ctx.c_core.base[b].u64 = 0xAAAA;
        ctx.a_core.base[b].u64 = 0xAAAA;
        TV_NB_SET(&ctx.c_regfile, 0 + b);
        TV_NB_SET(&ctx.a_regfile, 0 + b);

        ctx.code_buf[0] = make_abc(MOV_RR_N, a, b, 0);
        ctx.code_buf[1] = make_abc(EXIT, 0, 0, 0);

        run_c(&ctx);
        run_asm(&ctx);

        failures += check_reg(name, 0, a, &ctx.c_core, &ctx.a_core);
        failures += check_null_bit(name, 0, 0 + a,
                                   &ctx.c_regfile, &ctx.a_regfile);

        dual_ctx_destroy(&ctx);
    }

    {
        dual_ctx ctx;
        dual_ctx_init(&ctx);
        dual_ctx_reset(&ctx);

        uint8_t a = 10, b = 11;
        ctx.c_core.base[b].u64 = 0xBBBB;
        ctx.a_core.base[b].u64 = 0xBBBB;
        TV_NB_SET(&ctx.c_regfile, 0 + a);
        TV_NB_SET(&ctx.a_regfile, 0 + a);

        ctx.code_buf[0] = make_abc(MOV_RR_N, a, b, 0);
        ctx.code_buf[1] = make_abc(EXIT, 0, 0, 0);

        run_c(&ctx);
        run_asm(&ctx);

        failures += check_reg(name, 1, a, &ctx.c_core, &ctx.a_core);
        failures += check_null_bit(name, 1, 0 + a,
                                   &ctx.c_regfile, &ctx.a_regfile);

        if (TV_NB_GET(&ctx.c_regfile, 0 + a)) {
            fprintf(stderr, "  MISMATCH %s trial 1: dest null bit should be CLEAR\n", name);
            failures++;
        }

        dual_ctx_destroy(&ctx);
    }

    {
        dual_ctx ctx;
        dual_ctx_init(&ctx);
        dual_ctx_reset(&ctx);

        uint8_t a = 0, b = 127;
        ctx.c_core.base[b].u64 = 0xDEADCAFE12345678ULL;
        ctx.a_core.base[b].u64 = 0xDEADCAFE12345678ULL;
        TV_NB_SET(&ctx.c_regfile, 0 + b);
        TV_NB_SET(&ctx.a_regfile, 0 + b);

        ctx.code_buf[0] = make_abc(MOV_RR_N, a, b, 0);
        ctx.code_buf[1] = make_abc(EXIT, 0, 0, 0);

        run_c(&ctx);
        run_asm(&ctx);

        failures += check_reg(name, 2, a, &ctx.c_core, &ctx.a_core);
        failures += check_null_bit(name, 2, 0 + a,
                                   &ctx.c_regfile, &ctx.a_regfile);

        dual_ctx_destroy(&ctx);
    }

    test_result(name, failures);
}


static void test_is_null(void) {
    const char* name = "IS_NULL";
    int failures = 0;

    {
        dual_ctx ctx;
        dual_ctx_init(&ctx);
        dual_ctx_reset(&ctx);

        uint8_t a = 10, b = 11;
        TV_NB_SET(&ctx.c_regfile, 0 + b);
        TV_NB_SET(&ctx.a_regfile, 0 + b);

        ctx.code_buf[0] = make_abc(IS_NULL, a, b, 0);
        ctx.code_buf[1] = make_abc(EXIT, 0, 0, 0);

        run_c(&ctx);
        run_asm(&ctx);

        failures += check_reg(name, 0, a, &ctx.c_core, &ctx.a_core);
        if (ctx.c_core.base[a].u64 != 1) {
            fprintf(stderr, "  MISMATCH %s trial 0: C R[%u] expected 1, got 0x%016llx\n",
                    name, a, (unsigned long long)ctx.c_core.base[a].u64);
            failures++;
        }

        dual_ctx_destroy(&ctx);
    }

    {
        dual_ctx ctx;
        dual_ctx_init(&ctx);
        dual_ctx_reset(&ctx);

        uint8_t a = 10, b = 11;
        ctx.c_core.base[a].u64 = 0xFF;
        ctx.a_core.base[a].u64 = 0xFF;

        ctx.code_buf[0] = make_abc(IS_NULL, a, b, 0);
        ctx.code_buf[1] = make_abc(EXIT, 0, 0, 0);

        run_c(&ctx);
        run_asm(&ctx);

        failures += check_reg(name, 1, a, &ctx.c_core, &ctx.a_core);
        if (ctx.c_core.base[a].u64 != 0) {
            fprintf(stderr, "  MISMATCH %s trial 1: C R[%u] expected 0, got 0x%016llx\n",
                    name, a, (unsigned long long)ctx.c_core.base[a].u64);
            failures++;
        }

        dual_ctx_destroy(&ctx);
    }

    test_result(name, failures);
}


#define BRANCH_RESULT_REG 15

static void test_is_not_null(void) {
    const char* name = "IS_NOT_NULL";
    int failures = 0;

    {
        dual_ctx ctx;
        dual_ctx_init(&ctx);
        dual_ctx_reset(&ctx);

        uint8_t a = 10;

        ctx.code_buf[0] = make_ad(IS_NOT_NULL, a, 0);
        ctx.code_buf[1] = make_ad(MOV_RI, BRANCH_RESULT_REG, 0);
        ctx.code_buf[2] = make_abc(EXIT, 0, 0, 0);

        ctx.c_core.base[BRANCH_RESULT_REG].u64 = 1;
        ctx.a_core.base[BRANCH_RESULT_REG].u64 = 1;

        run_c(&ctx);
        run_asm(&ctx);

        failures += check_reg(name, 0, BRANCH_RESULT_REG, &ctx.c_core, &ctx.a_core);
        if (ctx.c_core.base[BRANCH_RESULT_REG].u64 != 1) {
            fprintf(stderr, "  MISMATCH %s trial 0: C R[%u] expected 1 (skip), got 0x%016llx\n",
                    name, BRANCH_RESULT_REG,
                    (unsigned long long)ctx.c_core.base[BRANCH_RESULT_REG].u64);
            failures++;
        }

        dual_ctx_destroy(&ctx);
    }

    {
        dual_ctx ctx;
        dual_ctx_init(&ctx);
        dual_ctx_reset(&ctx);

        uint8_t a = 10;
        TV_NB_SET(&ctx.c_regfile, 0 + a);
        TV_NB_SET(&ctx.a_regfile, 0 + a);

        ctx.code_buf[0] = make_ad(IS_NOT_NULL, a, 0);
        ctx.code_buf[1] = make_ad(MOV_RI, BRANCH_RESULT_REG, 0);
        ctx.code_buf[2] = make_abc(EXIT, 0, 0, 0);

        ctx.c_core.base[BRANCH_RESULT_REG].u64 = 1;
        ctx.a_core.base[BRANCH_RESULT_REG].u64 = 1;

        run_c(&ctx);
        run_asm(&ctx);

        failures += check_reg(name, 1, BRANCH_RESULT_REG, &ctx.c_core, &ctx.a_core);
        if (ctx.c_core.base[BRANCH_RESULT_REG].u64 != 0) {
            fprintf(stderr, "  MISMATCH %s trial 1: C R[%u] expected 0 (no skip), got 0x%016llx\n",
                    name, BRANCH_RESULT_REG,
                    (unsigned long long)ctx.c_core.base[BRANCH_RESULT_REG].u64);
            failures++;
        }

        dual_ctx_destroy(&ctx);
    }

    test_result(name, failures);
}


static void canary_absolute(void) {
    dual_ctx ctx;
    dual_ctx_init(&ctx);
    ctx.c_core.base[1].u64 = 40; ctx.c_core.base[2].u64 = 2;
    ctx.a_core.base[1].u64 = 40; ctx.a_core.base[2].u64 = 2;
    ctx.code_buf[0] = make_abc(ADD_IU_RR, 7, 1, 2);
    ctx.code_buf[1] = make_abc(EXIT, 0, 0, 0);
    run_c(&ctx); run_asm(&ctx);
    if (ctx.c_core.base[7].u64 != 42 || ctx.a_core.base[7].u64 != 42) {
        fprintf(stderr, "CANARY FAILED: post-init mutation not executed "
                "(C=%llu ASM=%llu, want 42) -- all parity below would be vacuous\n",
                (unsigned long long)ctx.c_core.base[7].u64,
                (unsigned long long)ctx.a_core.base[7].u64);
        exit(1);
    }
    dual_ctx_destroy(&ctx);
    printf("canary: post-init mutation reaches execution on both engines\n");
}

int main(void) {
    printf("=== ASM BNT Scalar Parity Test ===\n");
    printf("Testing BNT scalar opcodes (C vs ASM with has_bnt=1)\n\n");

    tv_asm_dispatch_init();

    canary_absolute();

    printf("--- BNT scalar ops ---\n");
    test_mov_null();
    test_clr_null();
    test_mov_rr_n();
    test_is_null();
    test_is_not_null();

    printf("\n=== Results: %d passed, %d failed (of %d) ===\n",
           tests_passed, tests_failed, tests_run);

    return tests_failed > 0 ? 1 : 0;
}
