
#include "../typev.h"
#include "../tvbc.h"
#include "../tvloader.h"
#include "../vm_asm.h"
#include "../tvgc.h"
#include "../tvobj.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <assert.h>

static int tests_run = 0;
static int tests_passed = 0;
static int tests_failed = 0;

static void test_result(const char* name, int failures) {
    tests_run++;
    if (failures == 0) {
        printf("  PASS: %s\n", name);
        tests_passed++;
    } else {
        fprintf(stderr, "  FAIL: %s (%d mismatch%s)\n",
                name, failures, failures == 1 ? "" : "es");
        tests_failed++;
    }
}


#define CODE_SLOTS  128

typedef struct {
    tv_core   c_core;
    tv_core   a_core;
    tv_gc*    c_gc;
    tv_gc*    a_gc;
    tv_regfile c_regfile;
    tv_regfile a_regfile;
    tv_loaded_program* prog;
    uint32_t  code_buf[CODE_SLOTS];
} dual_ctx;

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
    return prog;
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

static void dual_ctx_init(dual_ctx* ctx) {
    memset(ctx->code_buf, 0, sizeof(ctx->code_buf));
    ctx->prog = create_bnt_program(ctx->code_buf, CODE_SLOTS);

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
    ctx->c_core.current_max_reg = 255;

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
    ctx->a_core.current_max_reg = 255;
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
        memset(ctx->c_regfile.null_bits, 0, TV_NB_WORDS(ctx->c_regfile.capacity) * sizeof(uint64_t));
    if (ctx->a_regfile.null_bits)
        memset(ctx->a_regfile.null_bits, 0, TV_NB_WORDS(ctx->a_regfile.capacity) * sizeof(uint64_t));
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


static int cmp_arrays(const char* tag, tv_array* c_arr, tv_array* a_arr) {
    int fails = 0;
    if (!c_arr || !a_arr) {
        fprintf(stderr, "    %s: NULL array (C=%p ASM=%p)\n",
                tag, (void*)c_arr, (void*)a_arr);
        return 1;
    }
    if (c_arr->len != a_arr->len) {
        fprintf(stderr, "    %s: len mismatch C=%llu ASM=%llu\n", tag,
                (unsigned long long)c_arr->len, (unsigned long long)a_arr->len);
        fails++;
    }
    if (c_arr->cap != a_arr->cap) {
        fprintf(stderr, "    %s: cap mismatch C=%llu ASM=%llu\n", tag,
                (unsigned long long)c_arr->cap, (unsigned long long)a_arr->cap);
        fails++;
    }
    if (c_arr->esize != a_arr->esize) {
        fprintf(stderr, "    %s: esize mismatch C=%u ASM=%u\n", tag,
                c_arr->esize, a_arr->esize);
        fails++;
    }
    if (c_arr->ext_flags != a_arr->ext_flags) {
        fprintf(stderr, "    %s: ext_flags mismatch C=0x%x ASM=0x%x\n",
                tag, c_arr->ext_flags, a_arr->ext_flags);
        fails++;
    }
    if (fails) return fails;

    size_t data_bytes = (size_t)c_arr->len * c_arr->esize;
    if (data_bytes && c_arr->data && a_arr->data &&
        memcmp(c_arr->data, a_arr->data, data_bytes) != 0) {
        fprintf(stderr, "    %s: data bytes mismatch (len=%llu esize=%u)\n",
                tag, (unsigned long long)c_arr->len, c_arr->esize);
        fails++;
    }

    int c_has = (c_arr->nullbm != NULL);
    int a_has = (a_arr->nullbm != NULL);
    if (c_has != a_has) {
        fprintf(stderr, "    %s: nullbm presence mismatch C=%d ASM=%d\n",
                tag, c_has, a_has);
        fails++;
    } else if (c_has && a_has) {
        size_t nullbm_bytes = TV_ARR_NB_BYTES(c_arr->len);
        if (nullbm_bytes && memcmp(c_arr->nullbm, a_arr->nullbm, nullbm_bytes) != 0) {
            fprintf(stderr, "    %s: nullbm bytes mismatch (len=%llu)\n",
                    tag, (unsigned long long)c_arr->len);
            for (uint64_t i = 0; i < c_arr->len; i++) {
                int cb = TV_ARR_NB_GET(c_arr, i) ? 1 : 0;
                int ab = TV_ARR_NB_GET(a_arr, i) ? 1 : 0;
                if (cb != ab) {
                    fprintf(stderr, "      bit[%llu] C=%d ASM=%d\n",
                            (unsigned long long)i, cb, ab);
                }
            }
            fails++;
        }
    }
    return fails;
}

static uint8_t alloc_c(uint8_t esize, uint8_t isptr, uint8_t nullable) {
    return (uint8_t)((esize << 1) | (isptr & 1) | ((nullable & 1) << 7));
}

static int emit_alloc_and_fill_alternating(uint32_t* code, int pc,
                                            uint8_t dst, uint8_t lenReg,
                                            uint64_t len) {
    code[pc++] = make_abc(ARRAY_ALLOC, dst, lenReg, alloc_c(8, 0, 1));
    for (uint64_t i = 0; i < len; i++) {
        uint8_t valReg = 100 + (uint8_t)(i % 50);
        uint8_t idxReg = 50 + (uint8_t)(i % 50);
        if ((i & 1) == 0) {
            code[pc++] = make_ad(MOV_NULL, valReg, 0);
        } else {
            code[pc++] = make_ad(MOV_RI, valReg, (uint16_t)(0x100 + (i & 0xFF)));
            code[pc++] = make_ad(CLR_NULL, valReg, 0);
        }
        code[pc++] = make_ad(MOV_RI, idxReg, (uint16_t)i);
        code[pc++] = make_abc(ARRAY_SET_NB_RR, dst, idxReg, valReg);
    }
    return pc;
}


static void test_extend_i_nullable_growth(void) {
    const char* name = "ARRAY_EXTEND_I nullable growth (cap fix)";
    int failures = 0;
    dual_ctx ctx;
    dual_ctx_init(&ctx);
    dual_ctx_reset(&ctx);

    uint8_t  arrR = 0, lenR = 1;
    uint64_t initial_len = 4;
    uint64_t grown_len   = 250;

    ctx.c_core.base[lenR].u64 = initial_len;
    ctx.a_core.base[lenR].u64 = initial_len;

    int pc = 0;
    pc = emit_alloc_and_fill_alternating(ctx.code_buf, pc, arrR, lenR, initial_len);
    ctx.code_buf[pc++] = make_abc(ARRAY_EXTEND_I, arrR, (uint8_t)grown_len, 0);
    ctx.code_buf[pc++] = make_abc(EXIT, 0, 0, 0);

    run_c(&ctx);
    run_asm(&ctx);

    tv_array* c_arr = (tv_array*)ctx.c_core.base[arrR].ptr;
    tv_array* a_arr = (tv_array*)ctx.a_core.base[arrR].ptr;
    failures += cmp_arrays(name, c_arr, a_arr);

    if (c_arr && (c_arr->len != c_arr->cap)) {
        fprintf(stderr, "    %s: C invariant len(%llu) != cap(%llu)\n", name,
                (unsigned long long)c_arr->len, (unsigned long long)c_arr->cap);
        failures++;
    }
    if (a_arr && (a_arr->len != a_arr->cap)) {
        fprintf(stderr, "    %s: ASM invariant len(%llu) != cap(%llu)\n", name,
                (unsigned long long)a_arr->len, (unsigned long long)a_arr->cap);
        failures++;
    }

    dual_ctx_destroy(&ctx);
    test_result(name, failures);
}

static void test_extend_i_nullable_embed_growth(void) {
    const char* name = "ARRAY_EXTEND_I nullable embed growth";
    int failures = 0;
    dual_ctx ctx;
    dual_ctx_init(&ctx);
    dual_ctx_reset(&ctx);

    uint8_t  arrR = 0, lenR = 1;
    uint64_t initial_len = 2;
    uint64_t grown_len   = 6;

    ctx.c_core.base[lenR].u64 = initial_len;
    ctx.a_core.base[lenR].u64 = initial_len;

    int pc = 0;
    pc = emit_alloc_and_fill_alternating(ctx.code_buf, pc, arrR, lenR, initial_len);
    ctx.code_buf[pc++] = make_abc(ARRAY_EXTEND_I, arrR, (uint8_t)grown_len, 0);
    ctx.code_buf[pc++] = make_abc(EXIT, 0, 0, 0);

    run_c(&ctx);
    run_asm(&ctx);

    tv_array* c_arr = (tv_array*)ctx.c_core.base[arrR].ptr;
    tv_array* a_arr = (tv_array*)ctx.a_core.base[arrR].ptr;
    failures += cmp_arrays(name, c_arr, a_arr);
    if (c_arr && (c_arr->len != c_arr->cap)) {
        fprintf(stderr, "    %s: C invariant len(%llu) != cap(%llu)\n", name,
                (unsigned long long)c_arr->len, (unsigned long long)c_arr->cap);
        failures++;
    }

    dual_ctx_destroy(&ctx);
    test_result(name, failures);
}


static void test_extend_r_nullable_growth(void) {
    const char* name = "ARRAY_EXTEND_R nullable growth";
    int failures = 0;
    dual_ctx ctx;
    dual_ctx_init(&ctx);
    dual_ctx_reset(&ctx);

    uint8_t  arrR = 0, lenR = 1, newLenR = 2;
    uint64_t initial_len = 4;
    uint64_t grown_len   = 100;

    ctx.c_core.base[lenR].u64 = initial_len;
    ctx.a_core.base[lenR].u64 = initial_len;
    ctx.c_core.base[newLenR].u64 = grown_len;
    ctx.a_core.base[newLenR].u64 = grown_len;

    int pc = 0;
    pc = emit_alloc_and_fill_alternating(ctx.code_buf, pc, arrR, lenR, initial_len);
    ctx.code_buf[pc++] = make_abc(ARRAY_EXTEND_R, arrR, newLenR, 0);
    ctx.code_buf[pc++] = make_abc(EXIT, 0, 0, 0);

    run_c(&ctx);
    run_asm(&ctx);

    tv_array* c_arr = (tv_array*)ctx.c_core.base[arrR].ptr;
    tv_array* a_arr = (tv_array*)ctx.a_core.base[arrR].ptr;
    failures += cmp_arrays(name, c_arr, a_arr);

    dual_ctx_destroy(&ctx);
    test_result(name, failures);
}


static void test_slice_nullable(void) {
    const char* name = "ARRAY_SLICE nullable";
    int failures = 0;
    dual_ctx ctx;
    dual_ctx_init(&ctx);
    dual_ctx_reset(&ctx);

    uint8_t srcR = 0, lenR = 1, sliceR = 2, startR = 3, endR = 4;
    uint64_t src_len = 16;
    uint64_t start = 4, end = 12;

    ctx.c_core.base[lenR].u64 = src_len;
    ctx.a_core.base[lenR].u64 = src_len;
    ctx.c_core.base[startR].u64 = start;
    ctx.a_core.base[startR].u64 = start;
    ctx.c_core.base[startR + 1].u64 = end;
    ctx.a_core.base[startR + 1].u64 = end;
    (void)endR;

    int pc = 0;
    pc = emit_alloc_and_fill_alternating(ctx.code_buf, pc, srcR, lenR, src_len);
    ctx.code_buf[pc++] = make_abc(ARRAY_SLICE, sliceR, srcR, startR);
    ctx.code_buf[pc++] = make_abc(EXIT, 0, 0, 0);

    run_c(&ctx);
    run_asm(&ctx);

    tv_array* c_slice = (tv_array*)ctx.c_core.base[sliceR].ptr;
    tv_array* a_slice = (tv_array*)ctx.a_core.base[sliceR].ptr;
    failures += cmp_arrays(name, c_slice, a_slice);

    if (c_slice && !(c_slice->ext_flags & TV_ARRAY_EXT_NULLABLE)) {
        fprintf(stderr, "    %s: C slice lost TV_ARRAY_EXT_NULLABLE\n", name);
        failures++;
    }
    if (a_slice && !(a_slice->ext_flags & TV_ARRAY_EXT_NULLABLE)) {
        fprintf(stderr, "    %s: ASM slice lost TV_ARRAY_EXT_NULLABLE\n", name);
        failures++;
    }
    if (c_slice && c_slice->nullbm == NULL) {
        fprintf(stderr, "    %s: C slice nullbm is NULL\n", name);
        failures++;
    }
    if (a_slice && a_slice->nullbm == NULL) {
        fprintf(stderr, "    %s: ASM slice nullbm is NULL\n", name);
        failures++;
    }

    dual_ctx_destroy(&ctx);
    test_result(name, failures);
}


static void test_extend_from_nullable(void) {
    const char* name = "ARRAY_EXTEND_FROM nullable";
    int failures = 0;
    dual_ctx ctx;
    dual_ctx_init(&ctx);
    dual_ctx_reset(&ctx);

    uint8_t destR = 0, srcR = 1, srcLenR = 2, destLenR = 3, startR = 4;
    uint64_t src_len = 8, dest_len = 16, start = 4;

    ctx.c_core.base[srcLenR].u64 = src_len;
    ctx.a_core.base[srcLenR].u64 = src_len;
    ctx.c_core.base[destLenR].u64 = dest_len;
    ctx.a_core.base[destLenR].u64 = dest_len;
    ctx.c_core.base[startR].u64 = start;
    ctx.a_core.base[startR].u64 = start;

    int pc = 0;
    pc = emit_alloc_and_fill_alternating(ctx.code_buf, pc, destR, destLenR, dest_len);
    ctx.code_buf[pc++] = make_abc(ARRAY_ALLOC, srcR, srcLenR, alloc_c(8, 0, 1));
    for (uint64_t i = 0; i < src_len; i++) {
        uint8_t valReg = 200 + (uint8_t)i;
        uint8_t idxReg = 220 + (uint8_t)i;
        if ((i % 3) == 0) {
            ctx.code_buf[pc++] = make_ad(MOV_NULL, valReg, 0);
        } else {
            ctx.code_buf[pc++] = make_ad(MOV_RI, valReg, (uint16_t)(i + 1));
            ctx.code_buf[pc++] = make_ad(CLR_NULL, valReg, 0);
        }
        ctx.code_buf[pc++] = make_ad(MOV_RI, idxReg, (uint16_t)i);
        ctx.code_buf[pc++] = make_abc(ARRAY_SET_NB_RR, srcR, idxReg, valReg);
    }
    ctx.code_buf[pc++] = make_abc(ARRAY_EXTEND_FROM, destR, srcR, startR);
    ctx.code_buf[pc++] = make_abc(EXIT, 0, 0, 0);

    run_c(&ctx);
    run_asm(&ctx);

    tv_array* c_dest = (tv_array*)ctx.c_core.base[destR].ptr;
    tv_array* a_dest = (tv_array*)ctx.a_core.base[destR].ptr;
    failures += cmp_arrays(name, c_dest, a_dest);

    dual_ctx_destroy(&ctx);
    test_result(name, failures);
}


static void test_extend_from_nullable_to_plain(void) {
    const char* name = "ARRAY_EXTEND_FROM nullable<-plain";
    int failures = 0;
    dual_ctx ctx;
    dual_ctx_init(&ctx);
    dual_ctx_reset(&ctx);

    uint8_t destR = 0, srcR = 1, srcLenR = 2, destLenR = 3, startR = 4;
    uint64_t src_len = 6, dest_len = 16, start = 2;

    ctx.c_core.base[srcLenR].u64 = src_len;
    ctx.a_core.base[srcLenR].u64 = src_len;
    ctx.c_core.base[destLenR].u64 = dest_len;
    ctx.a_core.base[destLenR].u64 = dest_len;
    ctx.c_core.base[startR].u64 = start;
    ctx.a_core.base[startR].u64 = start;

    int pc = 0;
    pc = emit_alloc_and_fill_alternating(ctx.code_buf, pc, destR, destLenR, dest_len);
    ctx.code_buf[pc++] = make_abc(ARRAY_ALLOC, srcR, srcLenR, alloc_c(8, 0, 0));
    for (uint64_t i = 0; i < src_len; i++) {
        uint8_t valReg = 200 + (uint8_t)i;
        uint8_t idxReg = 220 + (uint8_t)i;
        ctx.code_buf[pc++] = make_ad(MOV_RI, valReg, (uint16_t)(i + 100));
        ctx.code_buf[pc++] = make_ad(MOV_RI, idxReg, (uint16_t)i);
        ctx.code_buf[pc++] = make_abc(ARRAY_SET_NB_RR, srcR, idxReg, valReg);
    }
    ctx.code_buf[pc++] = make_abc(ARRAY_EXTEND_FROM, destR, srcR, startR);
    ctx.code_buf[pc++] = make_abc(EXIT, 0, 0, 0);

    run_c(&ctx);
    run_asm(&ctx);

    tv_array* c_dest = (tv_array*)ctx.c_core.base[destR].ptr;
    tv_array* a_dest = (tv_array*)ctx.a_core.base[destR].ptr;
    failures += cmp_arrays(name, c_dest, a_dest);

    if (c_dest) {
        for (uint64_t i = start; i < start + src_len; i++) {
            if (TV_ARR_NB_GET(c_dest, i)) {
                fprintf(stderr, "    %s: C dest null bit[%llu] should be cleared\n",
                        name, (unsigned long long)i);
                failures++;
            }
        }
    }

    dual_ctx_destroy(&ctx);
    test_result(name, failures);
}


static void test_array_set_n_nn_rr(void) {
    const char* name = "ARRAY_SET_NB_NN_RR (Phase 4 fused store)";
    int failures = 0;
    dual_ctx ctx;
    dual_ctx_init(&ctx);
    dual_ctx_reset(&ctx);

    uint8_t arrR = 0, lenR = 1, valR = 2, idxR = 3;
    uint8_t valNullR = 4, valFreshR = 5;
    ctx.c_core.base[lenR].u64 = 8;
    ctx.a_core.base[lenR].u64 = 8;

    int pc = 0;
    ctx.code_buf[pc++] = make_abc(ARRAY_ALLOC, arrR, lenR, alloc_c(8, 0, 1));

    ctx.code_buf[pc++] = make_ad(MOV_NULL, valNullR, 0);
    ctx.code_buf[pc++] = make_ad(MOV_RI, idxR, 3);
    ctx.code_buf[pc++] = make_abc(ARRAY_SET_NB_RR, arrR, idxR, valNullR);

    ctx.code_buf[pc++] = make_ad(MOV_RI, valR, 0x0CDE);
    ctx.code_buf[pc++] = make_ad(MOV_NULL, valFreshR, 0);
    ctx.code_buf[pc++] = make_ad(MOV_NULL, valR, 0);
    ctx.code_buf[pc++] = make_ad(MOV_RI, valR, 0x0CDE);

    ctx.code_buf[pc++] = make_abc(ARRAY_SET_NB_NN_RR, arrR, idxR, valR);
    ctx.code_buf[pc++] = make_abc(EXIT, 0, 0, 0);

    run_c(&ctx);
    run_asm(&ctx);

    tv_array* c_arr = (tv_array*)ctx.c_core.base[arrR].ptr;
    tv_array* a_arr = (tv_array*)ctx.a_core.base[arrR].ptr;
    failures += cmp_arrays(name, c_arr, a_arr);

    if (c_arr) {
        uint64_t* data = (uint64_t*)c_arr->data;
        if (data[3] != 0x0CDE) {
            fprintf(stderr, "    %s: C data[3]=0x%llx (expect 0x0CDE)\n",
                    name, (unsigned long long)data[3]);
            failures++;
        }
        if (TV_ARR_NB_GET(c_arr, 3)) {
            fprintf(stderr, "    %s: C nullbm[3] still set after fused op\n", name);
            failures++;
        }
    }
    if (a_arr) {
        uint64_t* data = (uint64_t*)a_arr->data;
        if (data[3] != 0x0CDE) {
            fprintf(stderr, "    %s: ASM data[3]=0x%llx (expect 0x0CDE)\n",
                    name, (unsigned long long)data[3]);
            failures++;
        }
        if (TV_ARR_NB_GET(a_arr, 3)) {
            fprintf(stderr, "    %s: ASM nullbm[3] still set after fused op\n", name);
            failures++;
        }
    }

    dual_ctx_destroy(&ctx);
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
    printf("=== ASM BNT Lifecycle Parity Test ===\n");
    printf("Validates that vm_asm.c lifecycle ops thread null bitmaps\n");
    printf("identically to the C interpreter.\n\n");

    canary_absolute();

    test_extend_i_nullable_growth();
    test_extend_i_nullable_embed_growth();
    test_extend_r_nullable_growth();
    test_slice_nullable();
    test_extend_from_nullable();
    test_extend_from_nullable_to_plain();
    test_array_set_n_nn_rr();

    printf("\n=== Results: %d passed, %d failed (of %d) ===\n",
           tests_passed, tests_failed, tests_run);
    return tests_failed == 0 ? 0 : 1;
}
