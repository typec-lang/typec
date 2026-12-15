
#include "../typev.h"
#include "../tvbc.h"
#include "../tvloader.h"
#include "../vm_asm.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <assert.h>
#include <math.h>


#define NUM_TRIALS 500

static int tests_run = 0;
static int tests_passed = 0;
static int tests_failed = 0;

static uint64_t rng_state = 0xDEADBEEFCAFEBABEULL;

static uint64_t rng64(void) {
    rng_state ^= rng_state << 13;
    rng_state ^= rng_state >> 7;
    rng_state ^= rng_state << 17;
    return rng_state;
}

static tv_loaded_program* create_test_program(uint32_t* code_buf,
                                               uint32_t code_count) {
    tv_loaded_program* prog = calloc(1, sizeof(tv_loaded_program));
    assert(prog);
    prog->version = TVBC_VERSION;
    prog->num_functions = 1;
    prog->functions = calloc(1, sizeof(tv_loaded_function));
    assert(prog->functions);

    tv_loaded_function* fn = &prog->functions[0];
    fn->name_index = 0xFFFF;
    fn->const_pool_slots = 0;
    fn->code_size = code_count;
    fn->num_params = 0;
    fn->num_returns = 1;
    fn->flags = 0;
    fn->max_reg = 255;
    fn->memory = code_buf;
    fn->base = code_buf;

    prog->entry_func_index = 0;
    prog->num_globals = 0;
    prog->num_structs = 0;
    prog->num_classes = 0;
    prog->num_strings = 0;
    return prog;
}

static void free_test_program(tv_loaded_program* prog) {
    prog->functions[0].memory = NULL;
    free(prog->functions);
    free(prog);
}

static void randomize_regs(tv_reg* regs, int count) {
    for (int i = 0; i < count; i++) {
        uint64_t r = rng64();
        uint64_t kind = r & 3;
        if (kind == 0) {
            float f = (float)((int32_t)(rng64() >> 32)) / 1000.0f;
            memcpy(&regs[i].f32, &f, 4);
            regs[i].u64 &= 0xFFFFFFFF;
        } else if (kind == 1) {
            double d = (double)((int64_t)rng64()) / 1000000.0;
            memcpy(&regs[i].f64, &d, 8);
        } else {
            regs[i].u64 = rng64();
        }
    }
}

static int values_match(uint64_t a, uint64_t b) {
    if (a == b) return 1;
    float fa, fb;
    memcpy(&fa, &a, 4);
    memcpy(&fb, &b, 4);
    if (isnan(fa) && isnan(fb)) return 1;
    double da, db;
    memcpy(&da, &a, 8);
    memcpy(&db, &b, 8);
    if (isnan(da) && isnan(db)) return 1;
    return 0;
}


typedef struct {
    const char* name;
    uint8_t     opcode;
    uint8_t     format;
    uint8_t     dst_reg;
    uint8_t     b_reg;
    uint8_t     c_reg;
    int16_t     d_val;
    uint8_t     check_ptr;
    uint8_t     sets_ptr;
    uint8_t     skip_div0;
    uint8_t     is_branch;
} opcode_test_spec;

typedef struct {
    tv_core   c_core;
    tv_core   a_core;
    tv_gc*    c_gc;
    tv_gc*    a_gc;
    tv_regfile c_regfile;
    tv_regfile a_regfile;
} trial_ctx;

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

static void trial_ctx_init(trial_ctx* ctx, tv_loaded_program* prog,
                            uint32_t* code_buf) {
    tv_core_init_embedded(&ctx->c_core, prog);
    ctx->c_gc = tv_gc_init();
    ctx->c_gc->core = &ctx->c_core;
    ctx->c_core.gc = ctx->c_gc;
    tv_regfile_init(&ctx->c_regfile, 256, 0);
    ctx->c_core.base = ctx->c_regfile.regs;
    ctx->c_core.active_regfile = &ctx->c_regfile;
    ctx->c_core.bnt_null_bits_cache = ctx->c_regfile.null_bits;
    ctx->c_core.const_base = prog->functions[0].base;
    ctx->c_core.code = prog->functions[0].base;

    tv_core_init_embedded(&ctx->a_core, prog);
    ctx->a_gc = tv_gc_init();
    ctx->a_gc->core = &ctx->a_core;
    ctx->a_core.gc = ctx->a_gc;
    tv_regfile_init(&ctx->a_regfile, 256, 0);
    ctx->a_core.base = ctx->a_regfile.regs;
    ctx->a_core.active_regfile = &ctx->a_regfile;
    ctx->a_core.bnt_null_bits_cache = ctx->a_regfile.null_bits;
    ctx->a_core.const_base = prog->functions[0].base;
    ctx->a_core.code = prog->functions[0].base;
}

static void trial_ctx_destroy(trial_ctx* ctx) {
    tv_gc_destroy(ctx->c_gc);
    tv_regfile_free(&ctx->c_regfile);
    tv_gc_destroy(ctx->a_gc);
    tv_regfile_free(&ctx->a_regfile);
}

#define BRANCH_RESULT_REG 15

static int run_one_trial(trial_ctx* ctx, uint32_t* code_buf,
                          const opcode_test_spec* spec, int trial) {
    uint32_t inst;
    if (spec->format == 0) {
        inst = make_abc(spec->opcode, spec->dst_reg, spec->b_reg, spec->c_reg);
    } else {
        inst = make_ad(spec->opcode, spec->dst_reg, (uint16_t)spec->d_val);
    }

    if (spec->is_branch) {
        code_buf[0] = inst;
        code_buf[1] = make_ad(MOV_RI, BRANCH_RESULT_REG, 0);
        code_buf[2] = make_abc(EXIT, 0, 0, 0);
        code_buf[3] = 0;
    } else {
        code_buf[0] = inst;
        code_buf[1] = make_abc(EXIT, 0, 0, 0);
        code_buf[2] = 0;
        code_buf[3] = 0;
    }

    tv_reg* c_regs = ctx->c_core.base;
    tv_reg* a_regs = ctx->a_core.base;

    tv_reg saved_regs[256];
    randomize_regs(c_regs, 256);

    if (spec->skip_div0) {
        if (spec->format == 0) {
            if (c_regs[spec->c_reg].u64 == 0)
                c_regs[spec->c_reg].u64 = 1;
        }
    }

    if (spec->is_branch) {
        c_regs[BRANCH_RESULT_REG].u64 = 1;
    }

    memcpy(saved_regs, c_regs, sizeof(saved_regs));

    sync_packed_code(ctx->c_core.program);
    ctx->c_core.resume_pc = ctx->c_core.program->functions[0].base;
    ctx->c_core.single_step = 0;

    int c_rc = tv_core_run(&ctx->c_core);
    (void)c_rc;

    uint8_t check_reg = spec->is_branch ? BRANCH_RESULT_REG : spec->dst_reg;
    uint64_t c_dst_val = c_regs[check_reg].u64;

    memcpy(a_regs, saved_regs, sizeof(saved_regs));

    if (spec->is_branch) {
        a_regs[BRANCH_RESULT_REG].u64 = 1;
    }

    sync_packed_code(ctx->a_core.program);
    ctx->a_core.resume_pc = ctx->a_core.program->functions[0].base;
    int a_rc = tv_core_run_asm(&ctx->a_core);
    (void)a_rc;

    uint64_t a_dst_val = a_regs[check_reg].u64;

    int mismatch = 0;

    if (!values_match(c_dst_val, a_dst_val)) {
        fprintf(stderr, "  MISMATCH %s trial %d: R[%u] C=0x%016llx ASM=0x%016llx\n",
                spec->name, trial, check_reg,
                (unsigned long long)c_dst_val,
                (unsigned long long)a_dst_val);
        if (spec->is_branch) {
            fprintf(stderr, "    R[%u]=0x%016llx R[%u]=0x%016llx (branch test)\n",
                    spec->dst_reg, (unsigned long long)saved_regs[spec->dst_reg].u64,
                    spec->b_reg, (unsigned long long)saved_regs[spec->b_reg].u64);
        } else if (spec->format == 0) {
            fprintf(stderr, "    R[%u]=0x%016llx R[%u]=0x%016llx\n",
                    spec->b_reg, (unsigned long long)saved_regs[spec->b_reg].u64,
                    spec->c_reg, (unsigned long long)saved_regs[spec->c_reg].u64);
        } else {
            fprintf(stderr, "    R[%u]=0x%016llx D=%d (0x%04x)\n",
                    spec->dst_reg, (unsigned long long)saved_regs[spec->dst_reg].u64,
                    spec->d_val, (uint16_t)spec->d_val);
        }
        mismatch = 1;
    }

    return mismatch;
}

static void test_opcode(tv_loaded_program* prog, uint32_t* code_buf,
                         const opcode_test_spec* spec) {
    tests_run++;
    trial_ctx ctx;
    trial_ctx_init(&ctx, prog, code_buf);
    int failures = 0;
    for (int trial = 0; trial < NUM_TRIALS; trial++) {
        if (run_one_trial(&ctx, code_buf, spec, trial)) {
            failures++;
            if (failures >= 3) {
                fprintf(stderr, "  ... (stopping after 3 failures)\n");
                break;
            }
        }
    }
    trial_ctx_destroy(&ctx);
    if (failures == 0) {
        printf("  PASS: %s\n", spec->name);
        tests_passed++;
    } else {
        tests_failed++;
        fprintf(stderr, "  FAIL: %s (%d/%d trials failed)\n",
                spec->name, failures, NUM_TRIALS);
    }
}


#define A  10
#define B  11
#define C_ 12

static const opcode_test_spec scalar_specs[] = {
    {"MOV_RR",      MOV_RR,      0, A, B, 0,    0,  0, 0, 0, 0},
    {"MOV_RI",      MOV_RI,      1, A, 0, 0,    42, 0, 0, 0, 0},
    {"MOV_RI neg",  MOV_RI,      1, A, 0, 0,   -17, 0, 0, 0, 0},
    {"MOV_ZERO",    MOV_ZERO,    1, A, 0, 0,    0,  1, 0, 0, 0},

    {"LT_I",  LT_I,  0, A, B, 0, 0, 0, 0, 0, 1},
    {"LT_U",  LT_U,  0, A, B, 0, 0, 0, 0, 0, 1},
    {"LT_F",  LT_F,  0, A, B, 0, 0, 0, 0, 0, 1},
    {"LT_D",  LT_D,  0, A, B, 0, 0, 0, 0, 0, 1},
    {"GE_I",  GE_I,  0, A, B, 0, 0, 0, 0, 0, 1},
    {"GE_U",  GE_U,  0, A, B, 0, 0, 0, 0, 0, 1},
    {"GE_F",  GE_F,  0, A, B, 0, 0, 0, 0, 0, 1},
    {"GE_D",  GE_D,  0, A, B, 0, 0, 0, 0, 0, 1},
    {"LE_I",  LE_I,  0, A, B, 0, 0, 0, 0, 0, 1},
    {"LE_U",  LE_U,  0, A, B, 0, 0, 0, 0, 0, 1},
    {"LE_F",  LE_F,  0, A, B, 0, 0, 0, 0, 0, 1},
    {"LE_D",  LE_D,  0, A, B, 0, 0, 0, 0, 0, 1},
    {"GT_I",  GT_I,  0, A, B, 0, 0, 0, 0, 0, 1},
    {"GT_U",  GT_U,  0, A, B, 0, 0, 0, 0, 0, 1},
    {"GT_F",  GT_F,  0, A, B, 0, 0, 0, 0, 0, 1},
    {"GT_D",  GT_D,  0, A, B, 0, 0, 0, 0, 0, 1},
    {"EQ_IU", EQ_IU, 0, A, B, 0, 0, 0, 0, 0, 1},
    {"EQ_F",  EQ_F,  0, A, B, 0, 0, 0, 0, 0, 1},
    {"EQ_D",  EQ_D,  0, A, B, 0, 0, 0, 0, 0, 1},
    {"NE_IU", NE_IU, 0, A, B, 0, 0, 0, 0, 0, 1},
    {"NE_F",  NE_F,  0, A, B, 0, 0, 0, 0, 0, 1},
    {"NE_D",  NE_D,  0, A, B, 0, 0, 0, 0, 0, 1},
    {"ISTRUE", ISTRUE, 0, A, B, 0, 0, 0, 0, 0, 1},
    {"ISFALSE",ISFALSE,0, A, B, 0, 0, 0, 0, 0, 1},

    {"NOT",   NOT,   0, A, B, 0, 0, 0, 0, 0, 0},
    {"NEG_I", NEG_I, 0, A, B, 0, 0, 0, 0, 0, 0},
    {"NEG_F", NEG_F, 0, A, B, 0, 0, 0, 0, 0, 0},
    {"NEG_D", NEG_D, 0, A, B, 0, 0, 0, 0, 0, 0},
    {"BNOT",  BNOT,  0, A, B, 0, 0, 0, 0, 0, 0},

    {"ADD_IU_RR", ADD_IU_RR, 0, A, B, C_, 0, 0, 0, 0, 0},
    {"ADD_F_RR",  ADD_F_RR,  0, A, B, C_, 0, 0, 0, 0, 0},
    {"ADD_D_RR",  ADD_D_RR,  0, A, B, C_, 0, 0, 0, 0, 0},
    {"SUB_IU_RR", SUB_IU_RR, 0, A, B, C_, 0, 0, 0, 0, 0},
    {"SUB_F_RR",  SUB_F_RR,  0, A, B, C_, 0, 0, 0, 0, 0},
    {"SUB_D_RR",  SUB_D_RR,  0, A, B, C_, 0, 0, 0, 0, 0},
    {"MUL_IU_RR", MUL_IU_RR, 0, A, B, C_, 0, 0, 0, 0, 0},
    {"MUL_F_RR",  MUL_F_RR,  0, A, B, C_, 0, 0, 0, 0, 0},
    {"MUL_D_RR",  MUL_D_RR,  0, A, B, C_, 0, 0, 0, 0, 0},
    {"DIV_I_RR",  DIV_I_RR,  0, A, B, C_, 0, 0, 0, 1, 0},
    {"DIV_U_RR",  DIV_U_RR,  0, A, B, C_, 0, 0, 0, 1, 0},
    {"DIV_F_RR",  DIV_F_RR,  0, A, B, C_, 0, 0, 0, 0, 0},
    {"DIV_D_RR",  DIV_D_RR,  0, A, B, C_, 0, 0, 0, 0, 0},
    {"MOD_I_RR",  MOD_I_RR,  0, A, B, C_, 0, 0, 0, 1, 0},
    {"MOD_U_RR",  MOD_U_RR,  0, A, B, C_, 0, 0, 0, 1, 0},
    {"MOD_F_RR",  MOD_F_RR,  0, A, B, C_, 0, 0, 0, 0, 0},
    {"MOD_D_RR",  MOD_D_RR,  0, A, B, C_, 0, 0, 0, 0, 0},

    {"ADD_IU_RI", ADD_IU_RI, 1, A, 0, 0,  7, 0, 0, 0, 0},
    {"ADD_IU_RI neg",ADD_IU_RI,1,A,0, 0, -3, 0, 0, 0, 0},
    {"ADD_F_RI",  ADD_F_RI,  1, A, 0, 0,  5, 0, 0, 0, 0},
    {"ADD_D_RI",  ADD_D_RI,  1, A, 0, 0,  5, 0, 0, 0, 0},
    {"SUB_IU_RI", SUB_IU_RI, 1, A, 0, 0,  3, 0, 0, 0, 0},
    {"SUB_F_RI",  SUB_F_RI,  1, A, 0, 0,  3, 0, 0, 0, 0},
    {"SUB_D_RI",  SUB_D_RI,  1, A, 0, 0,  3, 0, 0, 0, 0},
    {"MUL_IU_RI", MUL_IU_RI, 1, A, 0, 0,  4, 0, 0, 0, 0},
    {"MUL_F_RI",  MUL_F_RI,  1, A, 0, 0,  4, 0, 0, 0, 0},
    {"MUL_D_RI",  MUL_D_RI,  1, A, 0, 0,  4, 0, 0, 0, 0},
    {"DIV_I_RI",  DIV_I_RI,  1, A, 0, 0,  7, 0, 0, 0, 0},
    {"DIV_U_RI",  DIV_U_RI,  1, A, 0, 0,  7, 0, 0, 0, 0},
    {"DIV_F_RI",  DIV_F_RI,  1, A, 0, 0,  3, 0, 0, 0, 0},
    {"DIV_D_RI",  DIV_D_RI,  1, A, 0, 0,  3, 0, 0, 0, 0},
    {"MOD_I_RI",  MOD_I_RI,  1, A, 0, 0,  7, 0, 0, 0, 0},
    {"MOD_U_RI",  MOD_U_RI,  1, A, 0, 0,  7, 0, 0, 0, 0},
    {"MOD_F_RI",  MOD_F_RI,  1, A, 0, 0,  3, 0, 0, 0, 0},
    {"MOD_D_RI",  MOD_D_RI,  1, A, 0, 0,  3, 0, 0, 0, 0},

    {"SHL_RR",   SHL_RR,   0, A, B, C_, 0, 0, 0, 0, 0},
    {"SHL_RI",   SHL_RI,   1, A, 0, 0, 3,  0, 0, 0, 0},
    {"SHR_I_RR", SHR_I_RR, 0, A, B, C_, 0, 0, 0, 0, 0},
    {"SHR_I_RI", SHR_I_RI, 1, A, 0, 0, 3,  0, 0, 0, 0},
    {"SHR_U_RR", SHR_U_RR, 0, A, B, C_, 0, 0, 0, 0, 0},
    {"SHR_U_RI", SHR_U_RI, 1, A, 0, 0, 3,  0, 0, 0, 0},

    {"AND_RR", AND_RR, 0, A, B, C_, 0, 0, 0, 0, 0},
    {"OR_RR",  OR_RR,  0, A, B, C_, 0, 0, 0, 0, 0},

    {"BAND_RR", BAND_RR, 0, A, B, C_, 0, 0, 0, 0, 0},
    {"BAND_RI", BAND_RI, 1, A, 0, 0, 0xFF, 0, 0, 0, 0},
    {"BOR_RR",  BOR_RR,  0, A, B, C_, 0, 0, 0, 0, 0},
    {"BOR_RI",  BOR_RI,  1, A, 0, 0, 0xFF, 0, 0, 0, 0},
    {"BXOR_RR", BXOR_RR, 0, A, B, C_, 0, 0, 0, 0, 0},
    {"BXOR_RI", BXOR_RI, 1, A, 0, 0, 0xFF, 0, 0, 0, 0},

    {"CAST.i_f", CAST, 0, A, B, 0,  0, 0, 0, 0, 0},
    {"CAST.f_i", CAST, 0, A, B, 1,  0, 0, 0, 0, 0},
    {"CAST.u_f", CAST, 0, A, B, 2,  0, 0, 0, 0, 0},
    {"CAST.f_u", CAST, 0, A, B, 3,  0, 0, 0, 0, 0},
    {"CAST.i_d", CAST, 0, A, B, 4,  0, 0, 0, 0, 0},
    {"CAST.d_i", CAST, 0, A, B, 5,  0, 0, 0, 0, 0},
    {"CAST.u_d", CAST, 0, A, B, 6,  0, 0, 0, 0, 0},
    {"CAST.d_u", CAST, 0, A, B, 7,  0, 0, 0, 0, 0},
    {"CAST.i_u", CAST, 0, A, B, 8,  0, 0, 0, 0, 0},
    {"CAST.u_i", CAST, 0, A, B, 9,  0, 0, 0, 0, 0},
    {"CAST.f_d", CAST, 0, A, B, 10, 0, 0, 0, 0, 0},
    {"CAST.d_f", CAST, 0, A, B, 11, 0, 0, 0, 0, 0},
};

#define NUM_SPECS (sizeof(scalar_specs) / sizeof(scalar_specs[0]))


int main(void) {
    printf("=== ASM Parity Fuzzer (scalar opcodes) ===\n");
    printf("Testing %zu opcodes × %d trials each\n\n", NUM_SPECS, NUM_TRIALS);

    uint32_t code_buf[4];
    memset(code_buf, 0, sizeof(code_buf));

    tv_loaded_program* prog = create_test_program(code_buf, 4);

    {
        trial_ctx ctx;
        trial_ctx_init(&ctx, prog, code_buf);
        ctx.c_core.base[1].u64 = 40; ctx.c_core.base[2].u64 = 2;
        ctx.a_core.base[1].u64 = 40; ctx.a_core.base[2].u64 = 2;
        code_buf[0] = make_abc(ADD_IU_RR, 7, 1, 2);
        code_buf[1] = make_abc(EXIT, 0, 0, 0);
        sync_packed_code(prog);
        ctx.c_core.resume_pc = prog->functions[0].base;
        ctx.c_core.single_step = 0;
        tv_core_run(&ctx.c_core);
        ctx.a_core.resume_pc = prog->functions[0].base;
        tv_core_run_asm(&ctx.a_core);
        if (ctx.c_core.base[7].u64 != 42 || ctx.a_core.base[7].u64 != 42) {
            fprintf(stderr, "CANARY FAILED: post-init mutation not executed "
                    "(C=%llu ASM=%llu, want 42) -- all parity below would be vacuous\n",
                    (unsigned long long)ctx.c_core.base[7].u64,
                    (unsigned long long)ctx.a_core.base[7].u64);
            return 1;
        }
        trial_ctx_destroy(&ctx);
        printf("canary: post-init mutation reaches execution on both engines\n");
    }

    for (size_t i = 0; i < NUM_SPECS; i++) {
        test_opcode(prog, code_buf, &scalar_specs[i]);
    }

    {   /* UOBJ_EQ: the two registers hold wrappers, so no random operands; five fixed cases on both engines */
        tv_uobj wa, wb, wc;
        memset(&wa, 0, sizeof wa); memset(&wb, 0, sizeof wb); memset(&wc, 0, sizeof wc);
        wa.ptr = 0x1234; wb.ptr = 0x1234; wc.ptr = 0x5678;
        struct { uintptr_t b, c; uint64_t want; } cases[] = {
            { (uintptr_t)&wa, (uintptr_t)&wb, 1 },
            { (uintptr_t)&wa, (uintptr_t)&wc, 0 },
            { (uintptr_t)&wa, 0, 0 },
            { 0, (uintptr_t)&wc, 0 },
            { 0, 0, 1 },
        };
        tests_run++;
        int bad = 0;
        for (size_t i = 0; i < sizeof cases / sizeof cases[0]; i++) {
            trial_ctx ctx;
            trial_ctx_init(&ctx, prog, code_buf);
            ctx.c_core.base[A].u64 = 77; ctx.c_core.base[B].u64 = cases[i].b; ctx.c_core.base[C_].u64 = cases[i].c;
            ctx.a_core.base[A].u64 = 77; ctx.a_core.base[B].u64 = cases[i].b; ctx.a_core.base[C_].u64 = cases[i].c;
            code_buf[0] = make_abc(UOBJ_EQ, A, B, C_);
            code_buf[1] = make_abc(EXIT, 0, 0, 0);
            code_buf[2] = 0; code_buf[3] = 0;
            sync_packed_code(prog);
            ctx.c_core.resume_pc = prog->functions[0].base;
            ctx.c_core.single_step = 0;
            tv_core_run(&ctx.c_core);
            ctx.a_core.resume_pc = prog->functions[0].base;
            tv_core_run_asm(&ctx.a_core);
            if (ctx.c_core.base[A].u64 != cases[i].want || ctx.a_core.base[A].u64 != cases[i].want) {
                fprintf(stderr, "  FAIL: UOBJ_EQ case %zu: C=%llu ASM=%llu want %llu\n", i,
                        (unsigned long long)ctx.c_core.base[A].u64, (unsigned long long)ctx.a_core.base[A].u64,
                        (unsigned long long)cases[i].want);
                bad = 1;
            }
            trial_ctx_destroy(&ctx);
        }
        if (bad) tests_failed++;
        else { tests_passed++; printf("  PASS: UOBJ_EQ\n"); }
    }

    free_test_program(prog);

    printf("\n=== Results: %d passed, %d failed (of %d) ===\n",
           tests_passed, tests_failed, tests_run);

    return tests_failed > 0 ? 1 : 0;
}
