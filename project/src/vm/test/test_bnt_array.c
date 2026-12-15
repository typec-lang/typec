
#include "../typev.h"
#include "../tvbc.h"
#include "../tvloader.h"
#include "../tvgc_core.h"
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
    tv_core        core;
    tv_gc*         gc;
    tv_regfile     regfile;
    tv_loaded_program* prog;
    uint32_t       code_buf[128];
} bnt_ctx;

static tv_loaded_program* create_bnt_program(uint32_t* code_buf, uint32_t code_count) {
    tv_loaded_program* prog = calloc(1, sizeof(tv_loaded_program));
    prog->version  = TVBC_VERSION;
    prog->has_bnt  = 1;
    prog->num_functions = 1;
    prog->functions = calloc(1, sizeof(tv_loaded_function));
    tv_loaded_function* fn = &prog->functions[0];
    fn->name_index      = 0xFFFF;
    fn->const_pool_slots = 0;
    fn->code_size       = code_count;
    fn->num_params      = 0;
    fn->num_returns     = 1;
    fn->flags           = 0;
    fn->max_reg         = 255;
    fn->framesize       = 256 + 3;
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
    return prog;
}

static void bnt_ctx_init(bnt_ctx* ctx) {
    memset(ctx->code_buf, 0, sizeof(ctx->code_buf));
    ctx->prog = create_bnt_program(ctx->code_buf, 128);

    tv_core_init_embedded(&ctx->core, ctx->prog);
    ctx->gc = tv_gc_init();
    ctx->gc->core    = &ctx->core;
    ctx->core.gc     = ctx->gc;
    tv_regfile_init(&ctx->regfile, 256, 1);
    ctx->core.base          = ctx->regfile.regs;
    ctx->core.active_regfile = &ctx->regfile;
    ctx->core.bnt_null_bits_cache = ctx->regfile.null_bits;
    ctx->core.const_base = ctx->code_buf;
    ctx->core.code       = ctx->code_buf;
    ctx->core.current_max_reg = 255;
}

static void bnt_ctx_destroy(bnt_ctx* ctx) {
    tv_gc_destroy(ctx->gc);
    tv_regfile_free(&ctx->regfile);
    ctx->prog->functions[0].memory = NULL;
    free(ctx->prog->functions);
    free(ctx->prog);
}

static void bnt_ctx_reset(bnt_ctx* ctx) {
    memset(ctx->core.base, 0, 256 * sizeof(tv_reg));
    memset(ctx->regfile.null_bits, 0, TV_NB_WORDS(ctx->regfile.capacity + 64) * sizeof(uint64_t));
    memset(ctx->code_buf, 0, sizeof(ctx->code_buf));
}

static int run_c(bnt_ctx* ctx) {
    ctx->core.resume_pc    = ctx->code_buf;
    ctx->core.single_step  = 0;
    return tv_core_run(&ctx->core);
}


static void test_array_alloc_nullable(void) {
    const char* name = "ARRAY_ALLOC nullable";
    bnt_ctx ctx;
    bnt_ctx_init(&ctx);
    bnt_ctx_reset(&ctx);

    ctx.core.base[1].u64 = 5;
    uint8_t c_enc = (8 << 1) | 0 | (1 << 7);

    ctx.code_buf[0] = make_abc(ARRAY_ALLOC, 0, 1, c_enc);
    ctx.code_buf[1] = make_abc(EXIT, 0, 0, 0);

    int rc = run_c(&ctx);
    tv_array* arr = (tv_array*)ctx.core.base[0].ptr;

    int ok = (rc == TV_RUN_OK)
          && (arr != NULL)
          && (arr->len == 5)
          && (arr->esize == 8)
          && (arr->ext_flags & TV_ARRAY_EXT_NULLABLE)
          && (arr->nullbm != NULL);

    test_result(name, ok);
    bnt_ctx_destroy(&ctx);
}


static void test_array_set_get_nullable(void) {
    const char* name = "ARRAY_SET_NB_RR + ARRAY_GET_NB_R round-trip";
    bnt_ctx ctx;
    bnt_ctx_init(&ctx);
    bnt_ctx_reset(&ctx);

    ctx.core.base[1].u64 = 4;
    uint8_t c_enc = (8 << 1) | 0 | (1 << 7);
    ctx.code_buf[0] = make_abc(ARRAY_ALLOC, 0, 1, c_enc);

    ctx.code_buf[1] = make_abc(ARRAY_SET_NB_RR, 0, 2, 3);

    ctx.code_buf[2] = make_ad(MOV_NULL, 5, 0);
    ctx.code_buf[3] = make_ad(MOV_RI, 4, 1);
    ctx.code_buf[4] = make_abc(ARRAY_SET_NB_RR, 0, 4, 5);

    ctx.code_buf[5] = make_ad(MOV_RI, 6, 0);
    ctx.code_buf[6] = make_abc(ARRAY_GET_NB_R, 10, 0, 6);

    ctx.code_buf[7] = make_ad(MOV_RI, 7, 1);
    ctx.code_buf[8] = make_abc(ARRAY_GET_NB_R, 11, 0, 7);

    ctx.code_buf[9]  = make_abc(IS_NULL, 12, 10, 0);
    ctx.code_buf[10] = make_abc(IS_NULL, 13, 11, 0);
    ctx.code_buf[11] = make_abc(EXIT, 0, 0, 0);

    ctx.core.base[3].u64 = 42;

    int rc = run_c(&ctx);

    int ok = (rc == TV_RUN_OK)
          && (ctx.core.base[10].u64 == 42)
          && (ctx.core.base[12].u64 == 0)
          && (ctx.core.base[11].u64 == 0)
          && (ctx.core.base[13].u64 == 1);

    if (!ok) {
        fprintf(stderr, "    R[10]=%llu (expect 42), R[12]=%llu (expect 0), "
                        "R[11]=%llu (expect 0), R[13]=%llu (expect 1)\n",
                (unsigned long long)ctx.core.base[10].u64,
                (unsigned long long)ctx.core.base[12].u64,
                (unsigned long long)ctx.core.base[11].u64,
                (unsigned long long)ctx.core.base[13].u64);
    }

    test_result(name, ok);
    bnt_ctx_destroy(&ctx);
}


static void test_array_push_nullable(void) {
    const char* name = "ARRAY_PUSH nullable";
    bnt_ctx ctx;
    bnt_ctx_init(&ctx);
    bnt_ctx_reset(&ctx);

    ctx.core.base[1].u64 = 0;
    uint8_t c_enc = (8 << 1) | 0 | (1 << 7);
    ctx.code_buf[0] = make_abc(ARRAY_ALLOC, 0, 1, c_enc);

    ctx.code_buf[1] = make_ad(MOV_RI, 2, 100);
    ctx.code_buf[2] = make_abc(ARRAY_PUSH, 0, 2, 0);

    ctx.code_buf[3] = make_ad(MOV_NULL, 3, 0);
    ctx.code_buf[4] = make_abc(ARRAY_PUSH, 0, 3, 0);

    ctx.code_buf[5] = make_ad(MOV_RI, 4, 200);
    ctx.code_buf[6] = make_abc(ARRAY_PUSH, 0, 4, 0);

    ctx.code_buf[7]  = make_ad(MOV_RI, 5, 0);
    ctx.code_buf[8]  = make_abc(ARRAY_GET_NB_R, 10, 0, 5);
    ctx.code_buf[9]  = make_ad(MOV_RI, 5, 1);
    ctx.code_buf[10] = make_abc(ARRAY_GET_NB_R, 11, 0, 5);
    ctx.code_buf[11] = make_ad(MOV_RI, 5, 2);
    ctx.code_buf[12] = make_abc(ARRAY_GET_NB_R, 12, 0, 5);

    ctx.code_buf[13] = make_abc(IS_NULL, 20, 10, 0);
    ctx.code_buf[14] = make_abc(IS_NULL, 21, 11, 0);
    ctx.code_buf[15] = make_abc(IS_NULL, 22, 12, 0);
    ctx.code_buf[16] = make_abc(EXIT, 0, 0, 0);

    int rc = run_c(&ctx);

    tv_array* arr = (tv_array*)ctx.core.base[0].ptr;
    int ok = (rc == TV_RUN_OK)
          && (arr != NULL)
          && (arr->len == 3)
          && (ctx.core.base[10].u64 == 100)
          && (ctx.core.base[20].u64 == 0)
          && (ctx.core.base[11].u64 == 0)
          && (ctx.core.base[21].u64 == 1)
          && (ctx.core.base[12].u64 == 200)
          && (ctx.core.base[22].u64 == 0);

    if (!ok) {
        fprintf(stderr, "    arr->len=%llu, R[10]=%llu null=%llu, "
                        "R[11]=%llu null=%llu, R[12]=%llu null=%llu\n",
                arr ? (unsigned long long)arr->len : 0,
                (unsigned long long)ctx.core.base[10].u64,
                (unsigned long long)ctx.core.base[20].u64,
                (unsigned long long)ctx.core.base[11].u64,
                (unsigned long long)ctx.core.base[21].u64,
                (unsigned long long)ctx.core.base[12].u64,
                (unsigned long long)ctx.core.base[22].u64);
    }

    test_result(name, ok);
    bnt_ctx_destroy(&ctx);
}


static void test_array_pop_nullable(void) {
    const char* name = "ARRAY_POP nullable";
    bnt_ctx ctx;
    bnt_ctx_init(&ctx);
    bnt_ctx_reset(&ctx);

    ctx.core.base[1].u64 = 2;
    uint8_t c_enc = (8 << 1) | 0 | (1 << 7);
    ctx.code_buf[0] = make_abc(ARRAY_ALLOC, 0, 1, c_enc);

    ctx.code_buf[1] = make_ad(MOV_RI, 2, 0);
    ctx.code_buf[2] = make_ad(MOV_RI, 3, 42);
    ctx.code_buf[3] = make_abc(ARRAY_SET_NB_RR, 0, 2, 3);

    ctx.code_buf[4] = make_ad(MOV_RI, 2, 1);
    ctx.code_buf[5] = make_ad(MOV_NULL, 4, 0);
    ctx.code_buf[6] = make_abc(ARRAY_SET_NB_RR, 0, 2, 4);

    ctx.code_buf[7] = make_abc(ARRAY_POP, 10, 0, 0);
    ctx.code_buf[8] = make_abc(IS_NULL, 20, 10, 0);

    ctx.code_buf[9]  = make_abc(ARRAY_POP, 11, 0, 0);
    ctx.code_buf[10] = make_abc(IS_NULL, 21, 11, 0);
    ctx.code_buf[11] = make_abc(EXIT, 0, 0, 0);

    int rc = run_c(&ctx);

    int ok = (rc == TV_RUN_OK)
          && (ctx.core.base[10].u64 == 0)
          && (ctx.core.base[20].u64 == 1)
          && (ctx.core.base[11].u64 == 42)
          && (ctx.core.base[21].u64 == 0);

    if (!ok) {
        fprintf(stderr, "    R[10]=%llu null=%llu, R[11]=%llu null=%llu\n",
                (unsigned long long)ctx.core.base[10].u64,
                (unsigned long long)ctx.core.base[20].u64,
                (unsigned long long)ctx.core.base[11].u64,
                (unsigned long long)ctx.core.base[21].u64);
    }

    test_result(name, ok);
    bnt_ctx_destroy(&ctx);
}


static void emit_push_nonnull(uint32_t* code, int* pc, uint8_t arr_reg,
                               uint8_t val_reg, int16_t value) {
    code[(*pc)++] = make_ad(MOV_RI, val_reg, value);
    code[(*pc)++] = make_ad(CLR_NULL, val_reg, 0);
    code[(*pc)++] = make_abc(ARRAY_PUSH, arr_reg, val_reg, 0);
}

static void emit_push_null(uint32_t* code, int* pc, uint8_t arr_reg,
                             uint8_t val_reg) {
    code[(*pc)++] = make_ad(MOV_NULL, val_reg, 0);
    code[(*pc)++] = make_abc(ARRAY_PUSH, arr_reg, val_reg, 0);
}


static void test_array_insert_nullable(void) {
    const char* name = "ARRAY_INSERT nullable";
    bnt_ctx ctx;
    bnt_ctx_init(&ctx);
    bnt_ctx_reset(&ctx);

    ctx.core.base[1].u64 = 0;
    uint8_t c_enc = (8 << 1) | 0 | (1 << 7);
    int pc = 0;
    ctx.code_buf[pc++] = make_abc(ARRAY_ALLOC, 0, 1, c_enc);

    emit_push_nonnull(ctx.code_buf, &pc, 0, 2, 10);
    emit_push_null(ctx.code_buf, &pc, 0, 2);
    emit_push_nonnull(ctx.code_buf, &pc, 0, 2, 30);
    emit_push_null(ctx.code_buf, &pc, 0, 2);
    emit_push_nonnull(ctx.code_buf, &pc, 0, 2, 50);

    ctx.code_buf[pc++] = make_ad(MOV_RI, 3, 2);
    ctx.code_buf[pc++] = make_ad(MOV_RI, 4, 99);
    ctx.code_buf[pc++] = make_ad(CLR_NULL, 4, 0);
    ctx.code_buf[pc++] = make_abc(ARRAY_INSERT, 0, 3, 4);

    for (int i = 0; i < 6; i++) {
        ctx.code_buf[pc++] = make_ad(MOV_RI, 5, i);
        ctx.code_buf[pc++] = make_abc(ARRAY_GET_NB_R, 10 + i, 0, 5);
        ctx.code_buf[pc++] = make_abc(IS_NULL, 20 + i, 10 + i, 0);
    }
    ctx.code_buf[pc++] = make_abc(EXIT, 0, 0, 0);
    assert(pc <= 128);

    int rc = run_c(&ctx);
    tv_reg* R = ctx.core.base;

    int ok = (rc == TV_RUN_OK)
          && (R[10].u64 == 10 && R[20].u64 == 0)
          && (R[11].u64 == 0  && R[21].u64 == 1)
          && (R[12].u64 == 99 && R[22].u64 == 0)
          && (R[13].u64 == 30 && R[23].u64 == 0)
          && (R[14].u64 == 0  && R[24].u64 == 1)
          && (R[15].u64 == 50 && R[25].u64 == 0);

    if (!ok) {
        for (int i = 0; i < 6; i++) {
            fprintf(stderr, "    elem[%d] = %llu, null=%llu\n",
                    i, (unsigned long long)R[10+i].u64,
                    (unsigned long long)R[20+i].u64);
        }
    }

    test_result(name, ok);
    bnt_ctx_destroy(&ctx);
}


static void test_array_remove_nullable(void) {
    const char* name = "ARRAY_REMOVE nullable";
    bnt_ctx ctx;
    bnt_ctx_init(&ctx);
    bnt_ctx_reset(&ctx);

    ctx.core.base[1].u64 = 0;
    uint8_t c_enc = (8 << 1) | 0 | (1 << 7);
    int pc = 0;
    ctx.code_buf[pc++] = make_abc(ARRAY_ALLOC, 0, 1, c_enc);

    emit_push_nonnull(ctx.code_buf, &pc, 0, 2, 10);
    emit_push_null(ctx.code_buf, &pc, 0, 2);
    emit_push_nonnull(ctx.code_buf, &pc, 0, 2, 30);
    emit_push_null(ctx.code_buf, &pc, 0, 2);
    emit_push_nonnull(ctx.code_buf, &pc, 0, 2, 50);

    ctx.code_buf[pc++] = make_ad(MOV_RI, 3, 2);
    ctx.code_buf[pc++] = make_abc(ARRAY_REMOVE, 10, 0, 3);
    ctx.code_buf[pc++] = make_abc(IS_NULL, 20, 10, 0);

    for (int i = 0; i < 4; i++) {
        ctx.code_buf[pc++] = make_ad(MOV_RI, 5, i);
        ctx.code_buf[pc++] = make_abc(ARRAY_GET_NB_R, 11 + i, 0, 5);
        ctx.code_buf[pc++] = make_abc(IS_NULL, 21 + i, 11 + i, 0);
    }
    ctx.code_buf[pc++] = make_abc(EXIT, 0, 0, 0);
    assert(pc <= 128);

    int rc = run_c(&ctx);
    tv_reg* R = ctx.core.base;

    int ok = (rc == TV_RUN_OK)
          && (R[10].u64 == 30 && R[20].u64 == 0)
          && (R[11].u64 == 10 && R[21].u64 == 0)
          && (R[12].u64 == 0  && R[22].u64 == 1)
          && (R[13].u64 == 0  && R[23].u64 == 1)
          && (R[14].u64 == 50 && R[24].u64 == 0);

    if (!ok) {
        fprintf(stderr, "    removed: val=%llu null=%llu\n",
                (unsigned long long)R[10].u64, (unsigned long long)R[20].u64);
        for (int i = 0; i < 4; i++) {
            fprintf(stderr, "    elem[%d] = %llu, null=%llu\n",
                    i, (unsigned long long)R[11+i].u64,
                    (unsigned long long)R[21+i].u64);
        }
    }

    test_result(name, ok);
    bnt_ctx_destroy(&ctx);
}


static void test_array_extend_nullable_nullable(void) {
    const char* name = "ARRAY_EXTEND_FROM nullable x nullable";
    bnt_ctx ctx;
    bnt_ctx_init(&ctx);
    bnt_ctx_reset(&ctx);

    uint8_t c_enc = (8 << 1) | 0 | (1 << 7);
    int pc = 0;

    ctx.core.base[1].u64 = 0;
    ctx.code_buf[pc++] = make_abc(ARRAY_ALLOC, 0, 1, c_enc);

    emit_push_nonnull(ctx.code_buf, &pc, 0, 2, 10);
    emit_push_null(ctx.code_buf, &pc, 0, 2);
    emit_push_nonnull(ctx.code_buf, &pc, 0, 2, 30);
    emit_push_null(ctx.code_buf, &pc, 0, 2);

    ctx.core.base[8].u64 = 0;
    ctx.code_buf[pc++] = make_abc(ARRAY_ALLOC, 7, 8, c_enc);

    emit_push_nonnull(ctx.code_buf, &pc, 7, 2, 100);
    emit_push_null(ctx.code_buf, &pc, 7, 2);

    ctx.code_buf[pc++] = make_ad(MOV_RI, 8, 6);
    ctx.code_buf[pc++] = make_abc(ARRAY_EXTEND_R, 0, 8, 0);

    ctx.code_buf[pc++] = make_ad(MOV_RI, 9, 4);
    ctx.code_buf[pc++] = make_abc(ARRAY_EXTEND_FROM, 0, 7, 9);

    for (int i = 0; i < 6; i++) {
        ctx.code_buf[pc++] = make_ad(MOV_RI, 5, i);
        ctx.code_buf[pc++] = make_abc(ARRAY_GET_NB_R, 10 + i, 0, 5);
        ctx.code_buf[pc++] = make_abc(IS_NULL, 30 + i, 10 + i, 0);
    }
    ctx.code_buf[pc++] = make_abc(EXIT, 0, 0, 0);
    assert(pc <= 128);

    int rc = run_c(&ctx);
    tv_reg* R = ctx.core.base;

    int ok = (rc == TV_RUN_OK)
          && (R[10].u64 == 10  && R[30].u64 == 0)
          && (R[11].u64 == 0   && R[31].u64 == 1)
          && (R[12].u64 == 30  && R[32].u64 == 0)
          && (R[13].u64 == 0   && R[33].u64 == 1)
          && (R[14].u64 == 100 && R[34].u64 == 0)
          && (R[15].u64 == 0   && R[35].u64 == 1);

    if (!ok) {
        for (int i = 0; i < 6; i++) {
            fprintf(stderr, "    elem[%d] = %llu, null=%llu\n",
                    i, (unsigned long long)R[10+i].u64,
                    (unsigned long long)R[30+i].u64);
        }
    }

    test_result(name, ok);
    bnt_ctx_destroy(&ctx);
}


static void test_array_extend_nullable_nonnullable(void) {
    const char* name = "ARRAY_EXTEND_FROM nullable x non-nullable";
    bnt_ctx ctx;
    bnt_ctx_init(&ctx);
    bnt_ctx_reset(&ctx);

    uint8_t c_enc_nullable    = (8 << 1) | 0 | (1 << 7);
    uint8_t c_enc_nonnullable = (8 << 1) | 0;
    int pc = 0;

    ctx.core.base[1].u64 = 0;
    ctx.code_buf[pc++] = make_abc(ARRAY_ALLOC, 0, 1, c_enc_nullable);

    emit_push_null(ctx.code_buf, &pc, 0, 2);
    emit_push_nonnull(ctx.code_buf, &pc, 0, 2, 10);

    ctx.core.base[8].u64 = 0;
    ctx.code_buf[pc++] = make_abc(ARRAY_ALLOC, 7, 8, c_enc_nonnullable);

    ctx.code_buf[pc++] = make_ad(MOV_RI, 2, 77);
    ctx.code_buf[pc++] = make_ad(CLR_NULL, 2, 0);
    ctx.code_buf[pc++] = make_abc(ARRAY_PUSH, 7, 2, 0);
    ctx.code_buf[pc++] = make_ad(MOV_RI, 2, 88);
    ctx.code_buf[pc++] = make_ad(CLR_NULL, 2, 0);
    ctx.code_buf[pc++] = make_abc(ARRAY_PUSH, 7, 2, 0);

    ctx.code_buf[pc++] = make_ad(MOV_RI, 8, 4);
    ctx.code_buf[pc++] = make_abc(ARRAY_EXTEND_R, 0, 8, 0);

    ctx.code_buf[pc++] = make_ad(MOV_RI, 9, 2);
    ctx.code_buf[pc++] = make_abc(ARRAY_EXTEND_FROM, 0, 7, 9);

    for (int i = 0; i < 4; i++) {
        ctx.code_buf[pc++] = make_ad(MOV_RI, 5, i);
        ctx.code_buf[pc++] = make_abc(ARRAY_GET_NB_R, 10 + i, 0, 5);
        ctx.code_buf[pc++] = make_abc(IS_NULL, 30 + i, 10 + i, 0);
    }
    ctx.code_buf[pc++] = make_abc(EXIT, 0, 0, 0);
    assert(pc <= 128);

    int rc = run_c(&ctx);
    tv_reg* R = ctx.core.base;

    int ok = (rc == TV_RUN_OK)
          && (R[10].u64 == 0   && R[30].u64 == 1)
          && (R[11].u64 == 10  && R[31].u64 == 0)
          && (R[12].u64 == 77  && R[32].u64 == 0)
          && (R[13].u64 == 88  && R[33].u64 == 0);

    if (!ok) {
        for (int i = 0; i < 4; i++) {
            fprintf(stderr, "    elem[%d] = %llu, null=%llu\n",
                    i, (unsigned long long)R[10+i].u64,
                    (unsigned long long)R[30+i].u64);
        }
    }

    test_result(name, ok);
    bnt_ctx_destroy(&ctx);
}


static void test_array_slice_nullable(void) {
    const char* name = "ARRAY_SLICE nullable";
    bnt_ctx ctx;
    bnt_ctx_init(&ctx);
    bnt_ctx_reset(&ctx);

    uint8_t c_enc = (8 << 1) | 0 | (1 << 7);
    int pc = 0;

    ctx.core.base[1].u64 = 0;
    ctx.code_buf[pc++] = make_abc(ARRAY_ALLOC, 0, 1, c_enc);

    emit_push_nonnull(ctx.code_buf, &pc, 0, 2, 10);
    emit_push_null(ctx.code_buf, &pc, 0, 2);
    emit_push_nonnull(ctx.code_buf, &pc, 0, 2, 30);
    emit_push_null(ctx.code_buf, &pc, 0, 2);
    emit_push_nonnull(ctx.code_buf, &pc, 0, 2, 50);

    ctx.code_buf[pc++] = make_ad(MOV_RI, 3, 1);
    ctx.code_buf[pc++] = make_ad(MOV_RI, 4, 4);
    ctx.code_buf[pc++] = make_abc(ARRAY_SLICE, 6, 0, 3);

    for (int i = 0; i < 3; i++) {
        ctx.code_buf[pc++] = make_ad(MOV_RI, 5, i);
        ctx.code_buf[pc++] = make_abc(ARRAY_GET_NB_R, 10 + i, 6, 5);
        ctx.code_buf[pc++] = make_abc(IS_NULL, 20 + i, 10 + i, 0);
    }
    ctx.code_buf[pc++] = make_abc(EXIT, 0, 0, 0);
    assert(pc <= 128);

    int rc = run_c(&ctx);
    tv_reg* R = ctx.core.base;
    tv_array* slice = (tv_array*)R[6].ptr;

    int ok = (rc == TV_RUN_OK)
          && (slice != NULL)
          && (slice->len == 3)
          && (slice->ext_flags & TV_ARRAY_EXT_NULLABLE)
          && (R[10].u64 == 0  && R[20].u64 == 1)
          && (R[11].u64 == 30 && R[21].u64 == 0)
          && (R[12].u64 == 0  && R[22].u64 == 1);

    if (!ok) {
        fprintf(stderr, "    slice->len=%llu\n", slice ? (unsigned long long)slice->len : 0);
        for (int i = 0; i < 3; i++) {
            fprintf(stderr, "    slice[%d] = %llu, null=%llu\n",
                    i, (unsigned long long)R[10+i].u64,
                    (unsigned long long)R[20+i].u64);
        }
    }

    test_result(name, ok);
    bnt_ctx_destroy(&ctx);
}


static void test_array_concat_nullable(void) {
    const char* name = "ARRAY_CONCAT nullable";
    bnt_ctx ctx;
    bnt_ctx_init(&ctx);
    bnt_ctx_reset(&ctx);

    uint8_t c_enc = (8 << 1) | 0 | (1 << 7);
    int pc = 0;

    ctx.core.base[1].u64 = 0;
    ctx.code_buf[pc++] = make_abc(ARRAY_ALLOC, 0, 1, c_enc);

    emit_push_nonnull(ctx.code_buf, &pc, 0, 2, 10);
    emit_push_null(ctx.code_buf, &pc, 0, 2);

    ctx.core.base[8].u64 = 0;
    ctx.code_buf[pc++] = make_abc(ARRAY_ALLOC, 7, 8, c_enc);

    emit_push_null(ctx.code_buf, &pc, 7, 2);
    emit_push_nonnull(ctx.code_buf, &pc, 7, 2, 40);

    ctx.code_buf[pc++] = make_abc(ARRAY_CONCAT, 6, 0, 7);

    for (int i = 0; i < 4; i++) {
        ctx.code_buf[pc++] = make_ad(MOV_RI, 5, i);
        ctx.code_buf[pc++] = make_abc(ARRAY_GET_NB_R, 10 + i, 6, 5);
        ctx.code_buf[pc++] = make_abc(IS_NULL, 30 + i, 10 + i, 0);
    }
    ctx.code_buf[pc++] = make_abc(EXIT, 0, 0, 0);
    assert(pc <= 128);

    int rc = run_c(&ctx);
    tv_reg* R = ctx.core.base;
    tv_array* result = (tv_array*)R[6].ptr;

    int ok = (rc == TV_RUN_OK)
          && (result != NULL)
          && (result->len == 4)
          && (result->ext_flags & TV_ARRAY_EXT_NULLABLE)
          && (R[10].u64 == 10 && R[30].u64 == 0)
          && (R[11].u64 == 0  && R[31].u64 == 1)
          && (R[12].u64 == 0  && R[32].u64 == 1)
          && (R[13].u64 == 40 && R[33].u64 == 0);

    if (!ok) {
        fprintf(stderr, "    result->len=%llu\n", result ? (unsigned long long)result->len : 0);
        for (int i = 0; i < 4; i++) {
            fprintf(stderr, "    concat[%d] = %llu, null=%llu\n",
                    i, (unsigned long long)R[10+i].u64,
                    (unsigned long long)R[30+i].u64);
        }
    }

    test_result(name, ok);
    bnt_ctx_destroy(&ctx);
}


static void test_array_set_out_of_bounds(void) {
    const char* name = "ARRAY_SET_NB_NN_RR and ARRAY_SET_NB_RR refuse an index past the end";
    bnt_ctx ctx;

    /* Four elements, then a store at 99 through the non-null variant. */
    bnt_ctx_init(&ctx);
    bnt_ctx_reset(&ctx);
    ctx.core.base[1].u64 = 4;
    uint8_t c_enc = (8 << 1) | 0 | (1 << 7);
    ctx.code_buf[0] = make_abc(ARRAY_ALLOC, 0, 1, c_enc);
    ctx.code_buf[1] = make_ad(MOV_RI, 2, 99);
    ctx.code_buf[2] = make_abc(ARRAY_SET_NB_NN_RR, 0, 2, 3);
    ctx.code_buf[3] = make_abc(EXIT, 0, 0, 0);
    ctx.core.base[3].u64 = 0xDEADBEEF;
    int nn_rc = run_c(&ctx);
    /* The array must exist, or the refusal was a null dereference instead. */
    int nn_had_array = (ctx.core.base[0].ptr != 0);
    bnt_ctx_destroy(&ctx);

    /* The sibling, as a control: it already refused. */
    bnt_ctx_init(&ctx);
    bnt_ctx_reset(&ctx);
    ctx.core.base[1].u64 = 4;
    ctx.code_buf[0] = make_abc(ARRAY_ALLOC, 0, 1, c_enc);
    ctx.code_buf[1] = make_ad(MOV_RI, 2, 99);
    ctx.code_buf[2] = make_abc(ARRAY_SET_NB_RR, 0, 2, 3);
    ctx.code_buf[3] = make_abc(EXIT, 0, 0, 0);
    ctx.core.base[3].u64 = 0xDEADBEEF;
    int rr_rc = run_c(&ctx);
    bnt_ctx_destroy(&ctx);

    /* In range, same program: this must succeed, so a failure above cannot be
       blamed on the setup. This harness has no process, so the error code is
       not recorded anywhere the test could read. */
    bnt_ctx_init(&ctx);
    bnt_ctx_reset(&ctx);
    ctx.core.base[1].u64 = 4;
    ctx.code_buf[0] = make_abc(ARRAY_ALLOC, 0, 1, c_enc);
    ctx.code_buf[1] = make_ad(MOV_RI, 2, 2);
    ctx.code_buf[2] = make_abc(ARRAY_SET_NB_NN_RR, 0, 2, 3);
    ctx.code_buf[3] = make_abc(EXIT, 0, 0, 0);
    ctx.core.base[3].u64 = 0xDEADBEEF;
    int in_rc = run_c(&ctx);
    bnt_ctx_destroy(&ctx);

    int ok = (nn_rc == TV_RUN_ERROR) && nn_had_array
          && (rr_rc == TV_RUN_ERROR) && (in_rc == TV_RUN_OK);
    if (!ok) {
        fprintf(stderr, "    NN_RR rc=%d array=%d, RR rc=%d (expect %d), in-range rc=%d (expect %d)\n",
                nn_rc, nn_had_array, rr_rc, TV_RUN_ERROR, in_rc, TV_RUN_OK);
    }
    test_result(name, ok);
}


static void test_extend_from_start_overflow(void) {
    const char* name = "ARRAY_EXTEND_FROM refuses a start that wraps the length sum";
    bnt_ctx ctx;
    bnt_ctx_init(&ctx);
    bnt_ctx_reset(&ctx);

    /* dest of 8, src of 2, then a start chosen so start + src->len is zero. */
    ctx.core.base[1].u64 = 8;
    uint8_t c_enc = (8 << 1) | 0 | (1 << 7);
    ctx.code_buf[0] = make_abc(ARRAY_ALLOC, 0, 1, c_enc);
    ctx.core.base[2].u64 = 2;
    ctx.code_buf[1] = make_abc(ARRAY_ALLOC, 3, 2, c_enc);
    ctx.core.base[4].u64 = ~(uint64_t)0 - 1;
    ctx.code_buf[2] = make_abc(ARRAY_EXTEND_FROM, 0, 3, 4);
    ctx.code_buf[3] = make_abc(EXIT, 0, 0, 0);

    int rc = run_c(&ctx);
    int ok = (rc == TV_RUN_ERROR);
    if (!ok) fprintf(stderr, "    rc=%d (expect %d) — the copy landed before the array\n",
                     rc, TV_RUN_ERROR);
    test_result(name, ok);
    bnt_ctx_destroy(&ctx);
}


static void test_gc_traverse_respects_stride(void) {
    const char* name = "GC traversal skips a pointer-tagged array with a non-pointer stride";
    bnt_ctx ctx;

    /* isptr with a one-byte stride. 300 keeps the payload out of the embedded
       window and off a cache size class, so ASan can see its end. The array is
       live in R[0], so the collector marks it and traverses it. */
    bnt_ctx_init(&ctx);
    bnt_ctx_reset(&ctx);
    ctx.core.base[1].u64 = 300;
    ctx.code_buf[0] = make_abc(ARRAY_ALLOC, 0, 1, (1 << 1) | 1);
    ctx.code_buf[1] = make_abc(EXIT, 0, 0, 0);
    int bad_rc = run_c(&ctx);
    tv_array* bad = (tv_array*)ctx.core.base[0].ptr;
    int bad_shape = bad && bad->isptr == 1 && bad->esize == 1
                 && bad->len == 300 && bad->data != NULL;
    tvgc_collect_now(ctx.gc);
    bnt_ctx_destroy(&ctx);

    /* The same length at pointer stride, so the arm above cannot have been
       skipped for a reason other than its stride. */
    bnt_ctx_init(&ctx);
    bnt_ctx_reset(&ctx);
    ctx.core.base[1].u64 = 300;
    ctx.code_buf[0] = make_abc(ARRAY_ALLOC, 0, 1, (8 << 1) | 1);
    ctx.code_buf[1] = make_abc(EXIT, 0, 0, 0);
    int good_rc = run_c(&ctx);
    tv_array* good = (tv_array*)ctx.core.base[0].ptr;
    int good_shape = good && good->isptr == 1 && good->esize == 8
                  && good->len == 300 && good->data != NULL;
    tvgc_collect_now(ctx.gc);
    bnt_ctx_destroy(&ctx);

    int ok = (bad_rc == TV_RUN_OK) && bad_shape
          && (good_rc == TV_RUN_OK) && good_shape;
    if (!ok) {
        fprintf(stderr, "    bad rc=%d shape=%d, good rc=%d shape=%d (expect %d,1,%d,1)\n",
                bad_rc, bad_shape, good_rc, good_shape, TV_RUN_OK, TV_RUN_OK);
    }
    test_result(name, ok);
}


int main(void) {
    printf("=== BNT Array Lifecycle Tests (C interpreter) ===\n\n");

    test_array_alloc_nullable();
    test_array_set_get_nullable();
    test_array_push_nullable();
    test_array_pop_nullable();
    test_array_insert_nullable();
    test_array_remove_nullable();
    test_array_extend_nullable_nullable();
    test_array_extend_nullable_nonnullable();
    test_array_slice_nullable();
    test_array_concat_nullable();
    test_array_set_out_of_bounds();
    test_extend_from_start_overflow();
    test_gc_traverse_respects_stride();

    printf("\n=== Results: %d passed, %d failed (of %d) ===\n",
           tests_passed, tests_failed, tests_run);

    return tests_failed > 0 ? 1 : 0;
}
