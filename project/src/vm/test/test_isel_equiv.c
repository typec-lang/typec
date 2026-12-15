#include "../typev.h"
#include "../tvbc.h"
#include "../tvloader.h"
#include "../vm_asm.h"
#include <inttypes.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define REG_A    1
#define REG_K    2
#define REG_OUT  15
#define CODE_WORDS 8
#define RANDOM_PER_K 64

static uint32_t code_buf[CODE_WORDS];

static uint64_t rng_state = 0x9E3779B97F4A7C15ULL;
static uint64_t rng64(void) {
    rng_state ^= rng_state << 13; rng_state ^= rng_state >> 7; rng_state ^= rng_state << 17;
    return rng_state;
}

static tv_loaded_program *make_program(void) {
    tv_loaded_program *prog = calloc(1, sizeof *prog);
    prog->version = TVBC_VERSION;
    prog->num_functions = 1;
    prog->functions = calloc(1, sizeof(tv_loaded_function));
    tv_loaded_function *fn = &prog->functions[0];
    fn->name_index = 0xFFFF; fn->const_pool_slots = 0; fn->code_size = CODE_WORDS;
    fn->num_params = 0; fn->num_returns = 1; fn->flags = 0; fn->max_reg = 255;
    fn->memory = code_buf; fn->base = code_buf;
    prog->entry_func_index = 0;
    return prog;
}
static void free_program(tv_loaded_program *prog) {
    prog->functions[0].memory = NULL;
    free(prog->functions); free(prog);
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

typedef struct { tv_core core; tv_gc *gc; tv_regfile rf; } engine;
static void engine_init(engine *e, tv_loaded_program *prog) {
    tv_core_init_embedded(&e->core, prog);
    e->gc = tv_gc_init();
    e->gc->core = &e->core; e->core.gc = e->gc;
    tv_regfile_init(&e->rf, 256, 0);
    e->core.base = e->rf.regs;
    e->core.active_regfile = &e->rf;
    e->core.bnt_null_bits_cache = e->rf.null_bits;
    e->core.const_base = prog->functions[0].base; e->core.code = prog->functions[0].base;
}
static void engine_destroy(engine *e) { tv_gc_destroy(e->gc); tv_regfile_free(&e->rf); }

typedef struct { const char *name; uint8_t rr, ri; } cmp_row;
static const cmp_row cmp_rows[] = {
    { "LT_I",  LT_I,  LT_I_RI  }, { "LT_U",  LT_U,  LT_U_RI  },
    { "GE_I",  GE_I,  GE_I_RI  }, { "GE_U",  GE_U,  GE_U_RI  },
    { "LE_I",  LE_I,  LE_I_RI  }, { "LE_U",  LE_U,  LE_U_RI  },
    { "GT_I",  GT_I,  GT_I_RI  }, { "GT_U",  GT_U,  GT_U_RI  },
    { "EQ_IU", EQ_IU, EQ_IU_RI }, { "NE_IU", NE_IU, NE_IU_RI },
};
static const int KS[] = { 0, 1, -1, 2, -2, 3, 7, 10, 42, 63, 64, 100, 126, 127,
                          -3, -7, -10, -42, -63, -64, -100, -126, -127, -128 };
static const int64_t AS[] = {
    0, 1, -1, 2, -2, 42, 100, 126, 127, 128, 129, 255, 256, -127, -128, -129, -255, -256,
    0x7FFF, 0x8000, 0xFFFF, 0x10000, -0x8000, -0x8001,
    INT32_MAX, INT32_MIN, (int64_t)INT32_MAX + 1, (int64_t)INT32_MIN - 1,
    INT64_MAX, INT64_MIN, INT64_MAX - 1, INT64_MIN + 1,
    (int64_t)0xFFFFFFFFFFFFFF80ULL, (int64_t)0xFFFFFFFFFFFFFF7FULL, (int64_t)0x8000000000000080ULL,
};

static void build_reference(uint8_t rr, int K, int swapped) {
    code_buf[0] = make_ad(MOV_RI, REG_K, (uint16_t)(int16_t)K);
    code_buf[1] = swapped ? make_abc(rr, REG_K, REG_A, 0)
                          : make_abc(rr, REG_A, REG_K, 0);
    code_buf[2] = make_ad(MOV_RI, REG_OUT, 0);
    code_buf[3] = make_abc(EXIT, 0, 0, 0);
    code_buf[4] = 0;
}
static void build_fused(uint8_t ri, int K) {
    code_buf[0] = make_abc(ri, REG_A, 0, (uint8_t)(int8_t)K);
    code_buf[1] = make_ad(MOV_RI, REG_OUT, 0);
    code_buf[2] = make_abc(EXIT, 0, 0, 0);
    code_buf[3] = 0;
}
static uint64_t run_witness(engine *e, int use_asm, int64_t a) {
    e->core.base[REG_A].i64 = a;
    e->core.base[REG_K].u64 = 0xDEADBEEFDEADBEEFULL;
    e->core.base[REG_OUT].u64 = 1;
    sync_packed_code(e->core.program);
    e->core.resume_pc = e->core.program->functions[0].base;
    e->core.single_step = 0;
    int rc = use_asm ? tv_core_run_asm(&e->core) : tv_core_run(&e->core);
    (void)rc;
    return e->core.base[REG_OUT].u64;
}


enum { W_SEXT = 0, W_SEXT_NZ, W_ZEXT_NZ, W_SHIFT };
typedef struct { const char *name; uint8_t rr, ri; int win; } arith_row;
static const arith_row arith_rows[] = {
    { "ADD_IU", ADD_IU_RR, ADD_IU_RI, W_SEXT }, { "SUB_IU", SUB_IU_RR, SUB_IU_RI, W_SEXT }, { "MUL_IU", MUL_IU_RR, MUL_IU_RI, W_SEXT },
    { "DIV_I", DIV_I_RR, DIV_I_RI, W_SEXT_NZ }, { "DIV_U", DIV_U_RR, DIV_U_RI, W_ZEXT_NZ },
    { "MOD_I", MOD_I_RR, MOD_I_RI, W_SEXT_NZ }, { "MOD_U", MOD_U_RR, MOD_U_RI, W_ZEXT_NZ },
    { "SHL", SHL_RR, SHL_RI, W_SHIFT }, { "SHR_I", SHR_I_RR, SHR_I_RI, W_SHIFT }, { "SHR_U", SHR_U_RR, SHR_U_RI, W_SHIFT },
    { "BAND", BAND_RR, BAND_RI, W_SEXT }, { "BOR", BOR_RR, BOR_RI, W_SEXT }, { "BXOR", BXOR_RR, BXOR_RI, W_SEXT },
};
static const int KS_ZEXT[]  = { 1, 2, 3, 7, 10, 42, 100, 127, 128, 129, 200, 254, 255 };
static const int KS_SHIFT[] = { 0, 1, 2, 3, 7, 8, 15, 16, 31, 32, 33, 62, 63 };
#define REG_D 3

static void build_arith_reference(uint8_t rr, int K, int swapped) {
    code_buf[0] = make_ad(MOV_RI, REG_K, (uint16_t)(int16_t)K);
    code_buf[1] = swapped ? make_abc(rr, REG_D, REG_K, REG_A)
                          : make_abc(rr, REG_D, REG_A, REG_K);
    code_buf[2] = make_abc(EXIT, 0, 0, 0);
    code_buf[3] = 0;
}
static void build_arith_fused(uint8_t ri, int K) {
    code_buf[0] = make_abc(ri, REG_D, REG_A, (uint8_t)K);
    code_buf[1] = make_abc(EXIT, 0, 0, 0);
    code_buf[2] = 0;
}
static uint64_t run_value(engine *e, int use_asm, int64_t a) {
    e->core.base[REG_A].i64 = a;
    e->core.base[REG_K].u64 = 0xDEADBEEFDEADBEEFULL;
    e->core.base[REG_D].u64 = 0x5A5A5A5A5A5A5A5AULL;
    sync_packed_code(e->core.program);
    e->core.resume_pc = e->core.program->functions[0].base;
    e->core.single_step = 0;
    int rc = use_asm ? tv_core_run_asm(&e->core) : tv_core_run(&e->core);
    (void)rc;
    return e->core.base[REG_D].u64;
}
static int arith_commutes(uint8_t rr) { return rr == ADD_IU_RR || rr == MUL_IU_RR || rr == BAND_RR || rr == BOR_RR || rr == BXOR_RR; }
static int run_arith_rows(engine *c, engine *a, int *rows_failed) {
    int rows = 0;
    for (size_t r = 0; r < 2 * (sizeof arith_rows / sizeof arith_rows[0]); r++) {
        const arith_row *row = &arith_rows[r % (sizeof arith_rows / sizeof arith_rows[0])];
        int swapped = r >= sizeof arith_rows / sizeof arith_rows[0];
        if (swapped && !arith_commutes(row->rr)) continue;
        const int *ks; size_t nks;
        if (row->win == W_ZEXT_NZ)     { ks = KS_ZEXT;  nks = sizeof KS_ZEXT / sizeof KS_ZEXT[0]; }
        else if (row->win == W_SHIFT)  { ks = KS_SHIFT; nks = sizeof KS_SHIFT / sizeof KS_SHIFT[0]; }
        else                           { ks = KS;       nks = sizeof KS / sizeof KS[0]; }
        int fails = 0, trials = 0;
        rows++;
        for (size_t ki = 0; ki < nks; ki++) {
            int K = ks[ki];
            if (row->win == W_SEXT_NZ && K == 0) continue;
            size_t nfixed = sizeof AS / sizeof AS[0];
            for (size_t ai = 0; ai < nfixed + RANDOM_PER_K; ai++) {
                int64_t A = ai < nfixed ? AS[ai] : (int64_t)rng64();
                build_arith_reference(row->rr, K, swapped);
                uint64_t rc_ = run_value(c, 0, A), ra_ = run_value(a, 1, A);
                build_arith_fused(row->ri, K);
                uint64_t fc_ = run_value(c, 0, A), fa_ = run_value(a, 1, A);
                trials++;
                if (!(rc_ == ra_ && rc_ == fc_ && rc_ == fa_)) {
                    fails++;
                    if (fails <= 3)
                        fprintf(stderr, "  MISMATCH %s K=%d A=%" PRId64 " (0x%016" PRIx64 "): reference C=0x%" PRIx64 " ASM=0x%" PRIx64
                                        " | fused C=0x%" PRIx64 " ASM=0x%" PRIx64 "\n", row->name, K, A, (uint64_t)A, rc_, ra_, fc_, fa_);
                }
            }
        }
        if (fails) { (*rows_failed)++; fprintf(stderr, "  FAIL: %s_RI%s (%d/%d trials)\n", row->name, swapped ? " (K on the left)" : "", fails, trials); }
        else printf("  PASS: %s_RI ≡ %s (%d trials, C and ASM)\n", row->name, swapped ? "K op x, MOV_RI+RR" : "MOV_RI+RR", trials);
    }
    return rows;
}

typedef struct { const char *name; uint8_t rr, ri; int is_f32; } float_row;
static const float_row float_rows[] = {
    { "ADD_F", ADD_F_RR, ADD_F_RI, 1 }, { "SUB_F", SUB_F_RR, SUB_F_RI, 1 }, { "MUL_F", MUL_F_RR, MUL_F_RI, 1 },
    { "DIV_F", DIV_F_RR, DIV_F_RI, 1 }, { "MOD_F", MOD_F_RR, MOD_F_RI, 1 },
    { "ADD_D", ADD_D_RR, ADD_D_RI, 0 }, { "SUB_D", SUB_D_RR, SUB_D_RI, 0 }, { "MUL_D", MUL_D_RR, MUL_D_RI, 0 },
    { "DIV_D", DIV_D_RR, DIV_D_RI, 0 }, { "MOD_D", MOD_D_RR, MOD_D_RI, 0 },
};
#define FCODE 4
static const double DS[] = { 0.0, -0.0, 1.0, -1.0, 0.5, -0.5, 2.5, -2.5, 3.0, 7.5, 123.456, -987.654, 1e-300, -1e-300,
                             1e300, -1e300, 4503599627370496.0, 1.0 / 3.0, 2.2250738585072014e-308, 1.7976931348623157e308 };
static void build_float_reference(const float_row *row, int K, int swapped) {
    if (row->is_f32) { float f = (float)K; uint32_t b; memcpy(&b, &f, 4); code_buf[3] = b; code_buf[FCODE] = make_ad(MOV_RK_32, REG_K, 1); }
    else { double d = (double)K; uint64_t b; memcpy(&b, &d, 8); code_buf[3] = (uint32_t)b; code_buf[2] = (uint32_t)(b >> 32); code_buf[FCODE] = make_ad(MOV_RK_64, REG_K, 1); }
    code_buf[FCODE + 1] = swapped ? make_abc(row->rr, REG_D, REG_K, REG_A) : make_abc(row->rr, REG_D, REG_A, REG_K);
    code_buf[FCODE + 2] = make_abc(EXIT, 0, 0, 0);
    code_buf[FCODE + 3] = 0;
}
static void build_float_fused(const float_row *row, int K) {
    code_buf[FCODE] = make_abc(row->ri, REG_D, REG_A, (uint8_t)K);
    code_buf[FCODE + 1] = make_abc(EXIT, 0, 0, 0);
    code_buf[FCODE + 2] = 0;
}
static uint64_t run_float(engine *e, int use_asm, uint64_t abits) {
    e->core.base[REG_A].u64 = abits;
    e->core.base[REG_K].u64 = 0xDEADBEEFDEADBEEFULL;
    e->core.base[REG_D].u64 = 0x5A5A5A5A5A5A5A5AULL;
    sync_packed_code(e->core.program);
    e->core.const_base = e->core.program->functions[0].base + FCODE;
    e->core.resume_pc = e->core.program->functions[0].base + FCODE;
    e->core.single_step = 0;
    int rc = use_asm ? tv_core_run_asm(&e->core) : tv_core_run(&e->core);
    (void)rc;
    e->core.const_base = e->core.program->functions[0].base;
    return e->core.base[REG_D].u64;
}
static int float_same(uint64_t x, uint64_t y, int is_f32) {
    if (is_f32) {
        uint32_t a = (uint32_t)x, b = (uint32_t)y; float fa, fb; memcpy(&fa, &a, 4); memcpy(&fb, &b, 4);
        return a == b || (fa != fa && fb != fb);
    }
    double da, db; memcpy(&da, &x, 8); memcpy(&db, &y, 8);
    return x == y || (da != da && db != db);
}
static int float_commutes(uint8_t rr) { return rr == ADD_F_RR || rr == MUL_F_RR || rr == ADD_D_RR || rr == MUL_D_RR; }
static int run_float_rows(engine *c, engine *a, int *rows_failed) {
    int rows = 0;
    for (size_t r = 0; r < 2 * (sizeof float_rows / sizeof float_rows[0]); r++) {
        const float_row *row = &float_rows[r % (sizeof float_rows / sizeof float_rows[0])];
        int swapped = r >= sizeof float_rows / sizeof float_rows[0];
        if (swapped && !float_commutes(row->rr)) continue;
        int fails = 0, trials = 0;
        rows++;
        for (size_t ki = 0; ki < sizeof KS / sizeof KS[0]; ki++) {
            int K = KS[ki];
            size_t nfixed = sizeof DS / sizeof DS[0];
            for (size_t ai = 0; ai < nfixed + 4 + RANDOM_PER_K; ai++) {
                uint64_t abits;
                if (ai < nfixed) {
                    if (row->is_f32) { float f = (float)DS[ai]; uint32_t b; memcpy(&b, &f, 4); abits = b; }
                    else memcpy(&abits, &DS[ai], 8);
                } else if (ai < nfixed + 4) {
                    static const uint64_t D64[4] = { 0x7FF0000000000000ULL, 0xFFF0000000000000ULL, 0x7FF8000000000000ULL, 0x7FF0000000000001ULL };
                    static const uint32_t F32[4] = { 0x7F800000u, 0xFF800000u, 0x7FC00000u, 0x7F800001u };
                    abits = row->is_f32 ? F32[ai - nfixed] : D64[ai - nfixed];
                } else abits = row->is_f32 ? (uint64_t)(uint32_t)rng64() : rng64();
                build_float_reference(row, K, swapped);
                uint64_t rc_ = run_float(c, 0, abits), ra_ = run_float(a, 1, abits);
                build_float_fused(row, K);
                uint64_t fc_ = run_float(c, 0, abits), fa_ = run_float(a, 1, abits);
                trials++;
                if (!(float_same(rc_, ra_, row->is_f32) && float_same(rc_, fc_, row->is_f32) && float_same(rc_, fa_, row->is_f32))) {
                    fails++;
                    if (fails <= 3)
                        fprintf(stderr, "  MISMATCH %s K=%d A=0x%016" PRIx64 ": reference C=0x%" PRIx64 " ASM=0x%" PRIx64 " | fused C=0x%" PRIx64 " ASM=0x%" PRIx64 "\n",
                                row->name, K, abits, rc_, ra_, fc_, fa_);
                }
            }
        }
        if (fails) { (*rows_failed)++; fprintf(stderr, "  FAIL: %s_RI%s (%d/%d trials)\n", row->name, swapped ? " (K on the left)" : "", fails, trials); }
        else printf("  PASS: %s_RI ≡ %s (%d trials, C and ASM)\n", row->name, swapped ? "K op x, MOV_RK+RR" : "MOV_RK+RR", trials);
    }
    return rows;
}

int main(void) {
    tv_loaded_program *prog = make_program();
    engine c, a;
    engine_init(&c, prog); engine_init(&a, prog);

    {
        code_buf[0] = make_abc(ADD_IU_RR, REG_D, REG_A, REG_K);
        code_buf[1] = make_abc(EXIT, 0, 0, 0);
        code_buf[2] = 0;
        c.core.base[REG_A].i64 = 40; c.core.base[REG_K].i64 = 2; c.core.base[REG_D].u64 = 0;
        a.core.base[REG_A].i64 = 40; a.core.base[REG_K].i64 = 2; a.core.base[REG_D].u64 = 0;
        sync_packed_code(c.core.program);
        c.core.resume_pc = c.core.program->functions[0].base; c.core.single_step = 0;
        tv_core_run(&c.core);
        a.core.resume_pc = a.core.program->functions[0].base;
        tv_core_run_asm(&a.core);
        if (c.core.base[REG_D].u64 != 42 || a.core.base[REG_D].u64 != 42) {
            fprintf(stderr, "CANARY FAILED: mutation not executed (C=%llu ASM=%llu, want 42)\n",
                    (unsigned long long)c.core.base[REG_D].u64,
                    (unsigned long long)a.core.base[REG_D].u64);
            return 1;
        }
        printf("canary: post-init mutation reaches execution on both engines\n");
    }
    int rows_failed = 0, rows = 0;
    for (size_t r = 0; r < 2 * (sizeof cmp_rows / sizeof cmp_rows[0]); r++) {
        const cmp_row *row = &cmp_rows[r % (sizeof cmp_rows / sizeof cmp_rows[0])];
        int swapped = r >= sizeof cmp_rows / sizeof cmp_rows[0];
        if (swapped && row->rr != EQ_IU && row->rr != NE_IU) continue;
        int fails = 0, trials = 0;
        rows++;
        for (size_t ki = 0; ki < sizeof KS / sizeof KS[0]; ki++) {
            int K = KS[ki];
            size_t nfixed = sizeof AS / sizeof AS[0];
            for (size_t ai = 0; ai < nfixed + RANDOM_PER_K; ai++) {
                int64_t A = ai < nfixed ? AS[ai] : (int64_t)rng64();
                if (ai >= nfixed && (rng64() & 1)) A = (int64_t)(int8_t)(uint8_t)rng64();
                build_reference(row->rr, K, swapped);
                uint64_t rc_ = run_witness(&c, 0, A), ra_ = run_witness(&a, 1, A);
                build_fused(row->ri, K);
                uint64_t fc_ = run_witness(&c, 0, A), fa_ = run_witness(&a, 1, A);
                trials++;
                if (!(rc_ == ra_ && rc_ == fc_ && rc_ == fa_)) {
                    fails++;
                    if (fails <= 3)
                        fprintf(stderr, "  MISMATCH %s K=%d A=%" PRId64 " (0x%016" PRIx64 "): reference C=%" PRIu64 " ASM=%" PRIu64
                                        " | fused C=%" PRIu64 " ASM=%" PRIu64 "\n",
                                row->name, K, A, (uint64_t)A, rc_, ra_, fc_, fa_);
                }
            }
        }
        if (fails) { rows_failed++; fprintf(stderr, "  FAIL: %s_RI%s (%d/%d trials)\n", row->name, swapped ? " (K on the left)" : "", fails, trials); }
        else printf("  PASS: %s_RI ≡ %s (%d trials, C and ASM)\n", row->name, swapped ? "K cmp x, MOV_RI+RR" : "MOV_RI+RR", trials);
    }
    rows += run_arith_rows(&c, &a, &rows_failed);
    rows += run_float_rows(&c, &a, &rows_failed);
    engine_destroy(&c); engine_destroy(&a); free_program(prog);
    printf("isel-equiv: %d rows, %d failed\n", rows, rows_failed);
    return rows_failed ? 1 : 0;
}
