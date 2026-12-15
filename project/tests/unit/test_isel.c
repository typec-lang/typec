/* Unit: instruction selection (TC_OPT_ISEL) — WHEN the compiler fuses, at the word level.
 * Every case hand-builds the IR the compiler lowers for `x <cmp> K`, emits it, and looks at
 * the first words: a fused pair is ONE compare word carrying K in its C byte; a refused pair
 * is MOV_RI followed by the register compare. The VM half of the same claim — that the fused
 * word behaves like the pair on both engines — is src/vm/test/test_isel_equiv.c. */
#include <math.h>      /* NAN, INFINITY: the ISO spellings of the two __builtin_ forms */
#include <stdlib.h>
#include <string.h>
#include "tc_emit.h"
#include "tc_opt.h"
#include "tc_regalloc.h"
#include "tc_unit.h"

static tc_ir_instr ins(tc_ir_op op) {
    tc_ir_instr in; memset(&in, 0, sizeof in);
    in.op = op; in.dest = TC_VREG_NONE; in.a = in.b = in.c = TC_VREG_NONE;
    in.label_true = in.label_false = -1;
    return in;
}
static tc_ir_type ty(int scalar) { tc_ir_type t; memset(&t, 0, sizeof t); t.tag = TC_IRT_SCALAR; t.u.scalar = (tc_ir_scalar)scalar; return t; }

/* %1 = const K ; %2 = cmp %0, %1 ; br %2 → Ltrue / Lfalse ; then two labelled `ret %0` blocks.
 * One parameter (%0), so npredef = 1 and %1 is a temp. Knobs seed one refusal each. */
typedef struct {
    int left;        /* constant as the LEFT operand */
    int gap;         /* a LABEL between the CONST and the compare */
    int extra_use;   /* the CONST's vreg read once more, later */
    int nparams;     /* 2 ⇒ %1 is a parameter slot (npredef = 2) */
    int nb;          /* BNT bit on the CONST */
    int standalone;  /* no BR: the compare materialises a bool (5-word form) */
    int inv_layout;  /* order the labels so the FALSE target follows the BR (inverted test) */
    int is_bool;
} knobs;
typedef struct { tc_ir_func f; tc_ir_instr code[12]; tc_ir_param params[2]; tc_ir_type ret; uint8_t phys[8]; } fixture;

static void mk(fixture *x, tc_ir_op cmp, int scalar, int64_t K, const knobs *kn) {
    memset(x, 0, sizeof *x);
    x->f.name = "isel"; x->f.namelen = 4;
    x->f.nparams = kn->nparams ? kn->nparams : 1; x->f.params = x->params;
    for (int i = 0; i < 2; i++) { x->params[i].name = "p"; x->params[i].namelen = 1; x->params[i].type = ty(TC_IRS_I64); }
    x->ret = ty(TC_IRS_I64); x->f.rettypes = &x->ret; x->f.nrettypes = 1;
    tc_ir_type ot = ty(kn->is_bool ? TC_IRS_BOOL : scalar);
    tc_ir_instr *c = x->code; int n = 0;
    c[n] = ins(kn->is_bool ? TC_IROP_CONST_BOOL : TC_IROP_CONST_INT); c[n].dest = 1; c[n].imm = K; c[n].type = ot; c[n].nb = (unsigned)kn->nb; n++;
    if (kn->gap) { c[n] = ins(TC_IROP_LABEL); c[n].imm = 2; n++; }
    c[n] = ins(cmp); c[n].dest = 2; c[n].a = kn->left ? 1 : 0; c[n].b = kn->left ? 0 : 1; c[n].type = ot; n++;
    if (kn->standalone) {
        c[n] = ins(TC_IROP_RET); c[n].a = 2; n++;
    } else {
        c[n] = ins(TC_IROP_BR); c[n].a = 2; c[n].label_true = kn->inv_layout ? 1 : 0; c[n].label_false = kn->inv_layout ? 0 : 1; n++;
        c[n] = ins(TC_IROP_LABEL); c[n].imm = 0; n++;
        c[n] = ins(TC_IROP_RET); c[n].a = kn->extra_use ? 1 : 0; n++;
        c[n] = ins(TC_IROP_LABEL); c[n].imm = 1; n++;
        c[n] = ins(TC_IROP_RET); c[n].a = 0; n++;
    }
    x->f.code = c; x->f.ncode = n; x->f.nregs = 3; x->f.nlabels = 3;
    for (int i = 0; i < 8; i++) x->phys[i] = (uint8_t)i;
}
static int emit(fixture *x, uint32_t *w, int cap) {
    tc_constpool cp = { 0 };
    int n = tc_emit_func(&x->f, x->phys, w, cap, &cp, 8, NULL, 0, 0, 0, NULL, NULL, NULL);
    tc_constpool_free(&cp);
    return n;
}
#define OPC(w)   ((int)((w) & 0xFF))
#define AF(w)    ((int)(((w) >> 8) & 0xFF))
#define CF(w)    ((int)(((w) >> 16) & 0xFF))
#define DF(w)    ((int)(((w) >> 16) & 0xFFFF))

/* emit with isel ON and OFF; return the ON word count, fill both buffers */
static int both(fixture *x, uint32_t *on, uint32_t *off, int *noff, unsigned extra_mask) {
    tc_opt_set_mask((1u << TC_OPT_ISEL) | extra_mask);
    int non = emit(x, on, 64);
    tc_opt_set_mask(extra_mask);
    *noff = emit(x, off, 64);
    return non;
}

void suite_isel(void) {
    fixture x; uint32_t on[64], off[64]; int non, noff;
    knobs k0; memset(&k0, 0, sizeof k0);

    /* ---- the plain case fuses: one word, K in the C byte, exactly one word fewer ---- */
    mk(&x, TC_IROP_CMP_LT, TC_IRS_I64, 5, &k0);
    non = both(&x, on, off, &noff, 0);
    T_ASSERT(non > 0 && noff > 0);
    T_ASSERT_EQ_I(OPC(on[0]), TV_LT_I_RI);  T_ASSERT_EQ_I(AF(on[0]), 0);  T_ASSERT_EQ_I(CF(on[0]), 5);
    T_ASSERT_EQ_I(OPC(off[0]), TV_MOV_RI);  T_ASSERT_EQ_I(DF(off[0]), 5);
    T_ASSERT_EQ_I(OPC(off[1]), TV_LT_I);
    T_ASSERT_EQ_I(non, noff - 1);

    /* ---- the int8 window, both edges in, both edges out ---- */
    mk(&x, TC_IROP_CMP_LT, TC_IRS_I64, 127, &k0);  non = both(&x, on, off, &noff, 0);
    T_ASSERT_EQ_I(OPC(on[0]), TV_LT_I_RI); T_ASSERT_EQ_I(CF(on[0]), 0x7F);
    mk(&x, TC_IROP_CMP_LT, TC_IRS_I64, -128, &k0); non = both(&x, on, off, &noff, 0);
    T_ASSERT_EQ_I(OPC(on[0]), TV_LT_I_RI); T_ASSERT_EQ_I(CF(on[0]), 0x80);
    mk(&x, TC_IROP_CMP_LT, TC_IRS_I64, 128, &k0);  non = both(&x, on, off, &noff, 0);
    T_ASSERT_EQ_I(OPC(on[0]), TV_MOV_RI);  T_ASSERT_EQ_I(non, noff);
    mk(&x, TC_IROP_CMP_LT, TC_IRS_I64, -129, &k0); non = both(&x, on, off, &noff, 0);
    T_ASSERT_EQ_I(OPC(on[0]), TV_MOV_RI);  T_ASSERT_EQ_I(non, noff);

    /* ---- every integer compare has its twin; signedness selects it; bool rides EQ_IU ---- */
    mk(&x, TC_IROP_CMP_LT, TC_IRS_U64, 5, &k0);  both(&x, on, off, &noff, 0); T_ASSERT_EQ_I(OPC(on[0]), TV_LT_U_RI);
    mk(&x, TC_IROP_CMP_LE, TC_IRS_I64, 5, &k0);  both(&x, on, off, &noff, 0); T_ASSERT_EQ_I(OPC(on[0]), TV_LE_I_RI);
    mk(&x, TC_IROP_CMP_GT, TC_IRS_U8,  5, &k0);  both(&x, on, off, &noff, 0); T_ASSERT_EQ_I(OPC(on[0]), TV_GT_U_RI);
    mk(&x, TC_IROP_CMP_GE, TC_IRS_I8,  -1, &k0); both(&x, on, off, &noff, 0); T_ASSERT_EQ_I(OPC(on[0]), TV_GE_I_RI); T_ASSERT_EQ_I(CF(on[0]), 0xFF);
    mk(&x, TC_IROP_CMP_EQ, TC_IRS_I64, 0, &k0);  both(&x, on, off, &noff, 0); T_ASSERT_EQ_I(OPC(on[0]), TV_EQ_IU_RI); T_ASSERT_EQ_I(CF(on[0]), 0);
    mk(&x, TC_IROP_CMP_NE, TC_IRS_U64, 1, &k0);  both(&x, on, off, &noff, 0); T_ASSERT_EQ_I(OPC(on[0]), TV_NE_IU_RI);
    { knobs k = k0; k.is_bool = 1; mk(&x, TC_IROP_CMP_EQ, TC_IRS_BOOL, 1, &k); both(&x, on, off, &noff, 0);
      T_ASSERT_EQ_I(OPC(on[0]), TV_EQ_IU_RI); T_ASSERT_EQ_I(CF(on[0]), 1); }

    /* ---- float compares have no immediate form: refused ---- */
    mk(&x, TC_IROP_CMP_LT, TC_IRS_F64, 5, &k0); non = both(&x, on, off, &noff, 0);
    T_ASSERT_EQ_I(OPC(on[0]), TV_MOV_RI); T_ASSERT_EQ_I(non, noff);

    /* ---- each structural refusal, one knob at a time ---- */
    { knobs k = k0; k.left = 1;      mk(&x, TC_IROP_CMP_LT, TC_IRS_I64, 5, &k); non = both(&x, on, off, &noff, 0);
      T_ASSERT_EQ_I(OPC(on[0]), TV_MOV_RI); T_ASSERT_EQ_I(non, noff); }
    { knobs k = k0; k.gap = 1;       mk(&x, TC_IROP_CMP_LT, TC_IRS_I64, 5, &k); non = both(&x, on, off, &noff, 0);
      T_ASSERT_EQ_I(OPC(on[0]), TV_MOV_RI); T_ASSERT_EQ_I(non, noff); }
    { knobs k = k0; k.extra_use = 1; mk(&x, TC_IROP_CMP_LT, TC_IRS_I64, 5, &k); non = both(&x, on, off, &noff, 0);
      T_ASSERT_EQ_I(OPC(on[0]), TV_MOV_RI); T_ASSERT_EQ_I(non, noff); }
    { knobs k = k0; k.nparams = 2;   mk(&x, TC_IROP_CMP_LT, TC_IRS_I64, 5, &k); non = both(&x, on, off, &noff, 0);
      T_ASSERT_EQ_I(OPC(on[0]), TV_MOV_RI); T_ASSERT_EQ_I(non, noff); }   /* %1 is a parameter slot */
    { knobs k = k0; k.nb = 1;        mk(&x, TC_IROP_CMP_LT, TC_IRS_I64, 5, &k); non = both(&x, on, off, &noff, 0);
      T_ASSERT_EQ_I(OPC(on[0]), TV_MOV_RI); T_ASSERT_EQ_I(non, noff); }

    /* ---- the standalone (materialised) compare fuses too: 5 words, the first is the _RI ---- */
    { knobs k = k0; k.standalone = 1; mk(&x, TC_IROP_CMP_EQ, TC_IRS_I64, 3, &k); non = both(&x, on, off, &noff, 0);
      T_ASSERT_EQ_I(OPC(on[0]), TV_EQ_IU_RI); T_ASSERT_EQ_I(CF(on[0]), 3);
      T_ASSERT_EQ_I(OPC(on[1]), TV_JMP); T_ASSERT_EQ_I(OPC(on[2]), TV_MOV_RI);
      T_ASSERT_EQ_I(OPC(off[0]), TV_MOV_RI); T_ASSERT_EQ_I(OPC(off[1]), TV_EQ_IU); T_ASSERT_EQ_I(non, noff - 1); }

    /* ---- layout's inverted test takes the inverse twin: `x < 5` with the false target next ⇒ GE_I_RI 5 ---- */
    { knobs k = k0; k.inv_layout = 1; mk(&x, TC_IROP_CMP_LT, TC_IRS_I64, 5, &k);
      non = both(&x, on, off, &noff, 1u << TC_OPT_LAYOUT);
      T_ASSERT_EQ_I(OPC(on[0]), TV_GE_I_RI); T_ASSERT_EQ_I(CF(on[0]), 5);
      T_ASSERT_EQ_I(OPC(off[0]), TV_MOV_RI); T_ASSERT_EQ_I(OPC(off[1]), TV_GE_I); T_ASSERT_EQ_I(non, noff - 1); }

    tc_opt_set_mask(0);   /* leave the switches as the next suite expects: all off */
}

/* %1 = const K ; %2 = op %0, %1 ; ret %2 -- one parameter, the result returned (no BR) */
static void mka(fixture *x, tc_ir_op op, int scalar, int64_t K, int left, int is_bool) {
    memset(x, 0, sizeof *x);
    x->f.name = "isel"; x->f.namelen = 4; x->f.nparams = 1; x->f.params = x->params;
    x->params[0].name = "p"; x->params[0].namelen = 1; x->params[0].type = ty(TC_IRS_I64);
    x->ret = ty(TC_IRS_I64); x->f.rettypes = &x->ret; x->f.nrettypes = 1;
    tc_ir_type t = ty(is_bool ? TC_IRS_BOOL : scalar);
    tc_ir_instr *c = x->code; int n = 0;
    c[n] = ins(is_bool ? TC_IROP_CONST_BOOL : TC_IROP_CONST_INT); c[n].dest = 1; c[n].imm = K; c[n].type = t; n++;
    c[n] = ins(op); c[n].dest = 2; c[n].a = left ? 1 : 0; c[n].b = left ? 0 : 1; c[n].type = t; n++;
    c[n] = ins(TC_IROP_RET); c[n].a = 2; n++;
    x->f.code = c; x->f.ncode = n; x->f.nregs = 3; x->f.nlabels = 0;
    for (int i = 0; i < 8; i++) x->phys[i] = (uint8_t)i;
}
#define BF(w)    ((int)(((w) >> 24) & 0xFF))

/* fused: ONE word, dest r2 = r0 op imm; refused: the CONST load then the register form */
static void expect_fused(fixture *x, int ri, int cbyte, uint32_t *on, uint32_t *off) {
    int noff, non = both(x, on, off, &noff, 0);
    T_ASSERT_EQ_I(OPC(on[0]), ri); T_ASSERT_EQ_I(AF(on[0]), 2); T_ASSERT_EQ_I(BF(on[0]), 0); T_ASSERT_EQ_I(CF(on[0]), cbyte);
    T_ASSERT(OPC(off[0]) == TV_MOV_RI || OPC(off[0]) == TV_MOV_RK_32 || OPC(off[0]) == TV_MOV_RK_64);   /* the unfused load: imm16, or the pool for floats */
    T_ASSERT_EQ_I(non, noff - 1);
}
static void expect_refused(fixture *x, int rr, uint32_t *on, uint32_t *off) {
    int noff, non = both(x, on, off, &noff, 0);
    T_ASSERT(OPC(on[0]) == TV_MOV_RI || OPC(on[0]) == TV_MOV_RK_64 || OPC(on[0]) == TV_MOV_RK_32); T_ASSERT_EQ_I(OPC(on[1]), rr); T_ASSERT_EQ_I(non, noff);
}

void suite_isel_arith(void) {
    fixture x; uint32_t on[64], off[64];
    /* ---- the sign-extended rows: window -128..127, both edges ---- */
    mka(&x, TC_IROP_ADD, TC_IRS_I64, 5, 0, 0);    expect_fused(&x, TV_ADD_IU_RI, 5, on, off);
    mka(&x, TC_IROP_SUB, TC_IRS_U64, -1, 0, 0);   expect_fused(&x, TV_SUB_IU_RI, 0xFF, on, off);
    mka(&x, TC_IROP_MUL, TC_IRS_I64, -128, 0, 0); expect_fused(&x, TV_MUL_IU_RI, 0x80, on, off);
    mka(&x, TC_IROP_MUL, TC_IRS_I64, 128, 0, 0);  expect_refused(&x, TV_MUL_IU_RR, on, off);
    mka(&x, TC_IROP_ADD, TC_IRS_I64, 200, 0, 0);  expect_refused(&x, TV_ADD_IU_RR, on, off);
    mka(&x, TC_IROP_BAND, TC_IRS_I64, -1, 0, 0);  expect_fused(&x, TV_BAND_RI, 0xFF, on, off);
    mka(&x, TC_IROP_BAND, TC_IRS_U8, 255, 0, 0);  expect_refused(&x, TV_BAND_RR, on, off);   /* 255 is not int8 */
    mka(&x, TC_IROP_BOR, TC_IRS_U64, 7, 0, 0);    expect_fused(&x, TV_BOR_RI, 7, on, off);
    mka(&x, TC_IROP_BXOR, TC_IRS_I64, 127, 0, 0); expect_fused(&x, TV_BXOR_RI, 0x7F, on, off);
    mka(&x, TC_IROP_BAND, TC_IRS_BOOL, 1, 0, 1);  expect_fused(&x, TV_BAND_RI, 1, on, off);
    /* ---- signed div/mod: -1 rides the VM's own wrap guard, 0 never fuses ---- */
    mka(&x, TC_IROP_DIV, TC_IRS_I64, -1, 0, 0);   expect_fused(&x, TV_DIV_I_RI, 0xFF, on, off);
    mka(&x, TC_IROP_DIV, TC_IRS_I64, 0, 0, 0);    expect_refused(&x, TV_DIV_I_RR, on, off);
    mka(&x, TC_IROP_MOD, TC_IRS_I64, 3, 0, 0);    expect_fused(&x, TV_MOD_I_RI, 3, on, off);
    mka(&x, TC_IROP_MOD, TC_IRS_I64, 0, 0, 0);    expect_refused(&x, TV_MOD_I_RR, on, off);
    /* ---- unsigned div/mod: zero-extended, so 200 fuses here and nowhere else; 0 and -1 never ---- */
    mka(&x, TC_IROP_DIV, TC_IRS_U64, 200, 0, 0);  expect_fused(&x, TV_DIV_U_RI, 0xC8, on, off);
    mka(&x, TC_IROP_DIV, TC_IRS_U64, 255, 0, 0);  expect_fused(&x, TV_DIV_U_RI, 0xFF, on, off);
    mka(&x, TC_IROP_DIV, TC_IRS_U64, 256, 0, 0);  expect_refused(&x, TV_DIV_U_RR, on, off);
    mka(&x, TC_IROP_DIV, TC_IRS_U64, 0, 0, 0);    expect_refused(&x, TV_DIV_U_RR, on, off);
    mka(&x, TC_IROP_DIV, TC_IRS_U64, -1, 0, 0);   expect_refused(&x, TV_DIV_U_RR, on, off);
    mka(&x, TC_IROP_MOD, TC_IRS_U64, 255, 0, 0);  expect_fused(&x, TV_MOD_U_RI, 0xFF, on, off);
    /* ---- shifts: 0..63 exactly, signedness picks the right-shift twin ---- */
    mka(&x, TC_IROP_SHL, TC_IRS_U64, 63, 0, 0);   expect_fused(&x, TV_SHL_RI, 63, on, off);
    mka(&x, TC_IROP_SHL, TC_IRS_U64, 0, 0, 0);    expect_fused(&x, TV_SHL_RI, 0, on, off);
    mka(&x, TC_IROP_SHL, TC_IRS_U64, 64, 0, 0);   expect_refused(&x, TV_SHL_RR, on, off);
    mka(&x, TC_IROP_SHL, TC_IRS_I64, -1, 0, 0);   expect_refused(&x, TV_SHL_RR, on, off);
    mka(&x, TC_IROP_SHR, TC_IRS_I64, 1, 0, 0);    expect_fused(&x, TV_SHR_I_RI, 1, on, off);
    mka(&x, TC_IROP_SHR, TC_IRS_U64, 1, 0, 0);    expect_fused(&x, TV_SHR_U_RI, 1, on, off);
    /* ---- no immediate form yet (float), and the constant on the left ---- */
    mka(&x, TC_IROP_ADD, TC_IRS_F64, 5, 0, 0);    expect_refused(&x, TV_ADD_D_RR, on, off);
    tc_opt_set_mask(0);
}

/* Stage 2b: the constant on the LEFT. Fused only for the commutative set, with the register
 * operand (b) in the B field; everything non-commutative stays the register pair. */
static void mkf(fixture *x, tc_ir_op op, int scalar, double F);   /* the float fixture, defined with the float suite below */
static void expect_fused_left(fixture *x, int ri, int cbyte, uint32_t *on, uint32_t *off) {
    int noff, non = both(x, on, off, &noff, 0);
    T_ASSERT_EQ_I(OPC(on[0]), ri); T_ASSERT_EQ_I(AF(on[0]), 2); T_ASSERT_EQ_I(BF(on[0]), 0); T_ASSERT_EQ_I(CF(on[0]), cbyte);   /* b = r0, the parameter */
    T_ASSERT(OPC(off[0]) == TV_MOV_RI || OPC(off[0]) == TV_MOV_RK_32 || OPC(off[0]) == TV_MOV_RK_64); T_ASSERT_EQ_I(non, noff - 1);
}
void suite_isel_left(void) {
    fixture x; uint32_t on[64], off[64];
    /* commutative: fused, register operand from b */
    mka(&x, TC_IROP_ADD,  TC_IRS_I64, 5, 1, 0);    expect_fused_left(&x, TV_ADD_IU_RI, 5, on, off);
    mka(&x, TC_IROP_MUL,  TC_IRS_I64, -3, 1, 0);   expect_fused_left(&x, TV_MUL_IU_RI, 0xFD, on, off);
    mka(&x, TC_IROP_BAND, TC_IRS_U64, 15, 1, 0);   expect_fused_left(&x, TV_BAND_RI, 15, on, off);
    mka(&x, TC_IROP_BOR,  TC_IRS_U64, 1, 1, 0);    expect_fused_left(&x, TV_BOR_RI, 1, on, off);
    mka(&x, TC_IROP_BXOR, TC_IRS_I64, -1, 1, 0);   expect_fused_left(&x, TV_BXOR_RI, 0xFF, on, off);
    /* not commutative: refused, by op */
    mka(&x, TC_IROP_SUB, TC_IRS_I64, 5, 1, 0);     expect_refused(&x, TV_SUB_IU_RR, on, off);
    mka(&x, TC_IROP_DIV, TC_IRS_U64, 200, 1, 0);   expect_refused(&x, TV_DIV_U_RR, on, off);
    mka(&x, TC_IROP_DIV, TC_IRS_I64, -1, 1, 0);    expect_refused(&x, TV_DIV_I_RR, on, off);
    mka(&x, TC_IROP_MOD, TC_IRS_I64, 3, 1, 0);     expect_refused(&x, TV_MOD_I_RR, on, off);
    mka(&x, TC_IROP_SHL, TC_IRS_U64, 1, 1, 0);     expect_refused(&x, TV_SHL_RR, on, off);     /* `1u << n`: the constant is the value, not the count */
    mka(&x, TC_IROP_SHR, TC_IRS_I64, 1, 1, 0);     expect_refused(&x, TV_SHR_I_RR, on, off);
    /* the window still applies on the left */
    mka(&x, TC_IROP_ADD, TC_IRS_I64, 200, 1, 0);   expect_refused(&x, TV_ADD_IU_RR, on, off);
    /* floats: IEEE + and * commute; - and / do not */
    mkf(&x, TC_IROP_ADD, TC_IRS_F64, 2.0);  x.code[1].a = 1; x.code[1].b = 0;  expect_fused_left(&x, TV_ADD_D_RI, 2, on, off);
    mkf(&x, TC_IROP_MUL, TC_IRS_F32, 3.0);  x.code[1].a = 1; x.code[1].b = 0;  expect_fused_left(&x, TV_MUL_F_RI, 3, on, off);
    mkf(&x, TC_IROP_SUB, TC_IRS_F64, 1.0);  x.code[1].a = 1; x.code[1].b = 0;  expect_refused(&x, TV_SUB_D_RR, on, off);
    mkf(&x, TC_IROP_DIV, TC_IRS_F32, 4.0);  x.code[1].a = 1; x.code[1].b = 0;  expect_refused(&x, TV_DIV_F_RR, on, off);
    mkf(&x, TC_IROP_MOD, TC_IRS_F64, 3.0);  x.code[1].a = 1; x.code[1].b = 0;  expect_refused(&x, TV_MOD_D_RR, on, off);
    /* compares: EQ/NE are symmetric; the ordered four are not fused from the left */
    { knobs k; memset(&k, 0, sizeof k); k.left = 1;
      mk(&x, TC_IROP_CMP_EQ, TC_IRS_I64, 7, &k);  { int noff, non = both(&x, on, off, &noff, 0); T_ASSERT_EQ_I(OPC(on[0]), TV_EQ_IU_RI); T_ASSERT_EQ_I(AF(on[0]), 0); T_ASSERT_EQ_I(CF(on[0]), 7); T_ASSERT_EQ_I(non, noff - 1); }
      mk(&x, TC_IROP_CMP_NE, TC_IRS_U64, 0, &k);  { int noff, non = both(&x, on, off, &noff, 0); T_ASSERT_EQ_I(OPC(on[0]), TV_NE_IU_RI); T_ASSERT_EQ_I(AF(on[0]), 0); T_ASSERT_EQ_I(non, noff - 1); }
      mk(&x, TC_IROP_CMP_LT, TC_IRS_I64, 5, &k);  { int noff, non = both(&x, on, off, &noff, 0); T_ASSERT_EQ_I(OPC(on[0]), TV_MOV_RI); T_ASSERT_EQ_I(non, noff); }
      mk(&x, TC_IROP_CMP_GE, TC_IRS_I64, 5, &k);  { int noff, non = both(&x, on, off, &noff, 0); T_ASSERT_EQ_I(OPC(on[0]), TV_MOV_RI); T_ASSERT_EQ_I(non, noff); }
      /* inverted layout with a symmetric compare from the left: NE -> EQ, register still b */
      k.inv_layout = 1; mk(&x, TC_IROP_CMP_NE, TC_IRS_I64, 9, &k);
      { int noff, non = both(&x, on, off, &noff, 1u << TC_OPT_LAYOUT); T_ASSERT_EQ_I(OPC(on[0]), TV_EQ_IU_RI); T_ASSERT_EQ_I(AF(on[0]), 0); T_ASSERT_EQ_I(CF(on[0]), 9); T_ASSERT_EQ_I(non, noff - 1); }
    }
    tc_opt_set_mask(0);
}

/* %1 = const_float F ; %2 = op %0, %1 ; ret %2 -- the float rows, immediate = (float|double)(int8)F */
static void mkf(fixture *x, tc_ir_op op, int scalar, double F) {
    memset(x, 0, sizeof *x);
    x->f.name = "isel"; x->f.namelen = 4; x->f.nparams = 1; x->f.params = x->params;
    x->params[0].name = "p"; x->params[0].namelen = 1; x->params[0].type = ty(scalar);
    x->ret = ty(scalar); x->f.rettypes = &x->ret; x->f.nrettypes = 1;
    tc_ir_type t = ty(scalar);
    tc_ir_instr *c = x->code; int n = 0;
    c[n] = ins(TC_IROP_CONST_FLOAT); c[n].dest = 1; c[n].fimm = F; c[n].type = t; n++;
    c[n] = ins(op); c[n].dest = 2; c[n].a = 0; c[n].b = 1; c[n].type = t; n++;
    c[n] = ins(TC_IROP_RET); c[n].a = 2; n++;
    x->f.code = c; x->f.ncode = n; x->f.nregs = 3; x->f.nlabels = 0;
    for (int i = 0; i < 8; i++) x->phys[i] = (uint8_t)i;
}
void suite_isel_float(void) {
    fixture x; uint32_t on[64], off[64];
    /* ---- integral constants in the int8 window, both widths, every op ---- */
    mkf(&x, TC_IROP_ADD, TC_IRS_F64, 2.0);     expect_fused(&x, TV_ADD_D_RI, 2, on, off);
    mkf(&x, TC_IROP_SUB, TC_IRS_F64, -1.0);    expect_fused(&x, TV_SUB_D_RI, 0xFF, on, off);
    mkf(&x, TC_IROP_MUL, TC_IRS_F32, 3.0);     expect_fused(&x, TV_MUL_F_RI, 3, on, off);
    mkf(&x, TC_IROP_DIV, TC_IRS_F32, 4.0);     expect_fused(&x, TV_DIV_F_RI, 4, on, off);
    mkf(&x, TC_IROP_MOD, TC_IRS_F64, 3.0);     expect_fused(&x, TV_MOD_D_RI, 3, on, off);
    mkf(&x, TC_IROP_MOD, TC_IRS_F32, 2.0);     expect_fused(&x, TV_MOD_F_RI, 2, on, off);
    mkf(&x, TC_IROP_ADD, TC_IRS_F64, 127.0);   expect_fused(&x, TV_ADD_D_RI, 0x7F, on, off);
    mkf(&x, TC_IROP_ADD, TC_IRS_F64, -128.0);  expect_fused(&x, TV_ADD_D_RI, 0x80, on, off);
    mkf(&x, TC_IROP_ADD, TC_IRS_F64, 0.0);     expect_fused(&x, TV_ADD_D_RI, 0, on, off);   /* +0.0: (double)0 is the same value */
    /* ---- refusals: outside the window, fractional, negative zero, NaN, infinity ---- */
    mkf(&x, TC_IROP_ADD, TC_IRS_F64, 128.0);   expect_refused(&x, TV_ADD_D_RR, on, off);
    mkf(&x, TC_IROP_ADD, TC_IRS_F64, -129.0);  expect_refused(&x, TV_ADD_D_RR, on, off);
    mkf(&x, TC_IROP_MUL, TC_IRS_F64, 2.5);     expect_refused(&x, TV_MUL_D_RR, on, off);
    mkf(&x, TC_IROP_ADD, TC_IRS_F64, -0.0);    expect_refused(&x, TV_ADD_D_RR, on, off);
    mkf(&x, TC_IROP_ADD, TC_IRS_F32, -0.0);    expect_refused(&x, TV_ADD_F_RR, on, off);
    mkf(&x, TC_IROP_ADD, TC_IRS_F64, (double)NAN);  expect_refused(&x, TV_ADD_D_RR, on, off);
    mkf(&x, TC_IROP_ADD, TC_IRS_F64, (double)INFINITY);     expect_refused(&x, TV_ADD_D_RR, on, off);
    mkf(&x, TC_IROP_ADD, TC_IRS_F64, -(double)INFINITY);    expect_refused(&x, TV_ADD_D_RR, on, off);
    tc_opt_set_mask(0);
}

/* Stage F: array access with an immediate index / value. Fixtures: %0 = the array (a pointer
 * parameter), %1 = a scalar parameter used as the register index or value. */
static tc_ir_type tyP(int kind) { tc_ir_type t; memset(&t, 0, sizeof t); t.tag = TC_IRT_PTR; t.u.ptr = kind; return t; }
static void mk_arr_base(fixture *x, tc_ir_type elem) {
    memset(x, 0, sizeof *x);
    x->f.name = "isel"; x->f.namelen = 4; x->f.nparams = 2; x->f.params = x->params;
    x->params[0].name = "a"; x->params[0].namelen = 1; x->params[0].type = tyP(TC_IRP_ARRAY);
    x->params[1].name = "v"; x->params[1].namelen = 1; x->params[1].type = ty(TC_IRS_I64);
    x->ret = elem; x->f.rettypes = &x->ret; x->f.nrettypes = 1;
    x->f.code = x->code; x->f.nregs = 4; x->f.nlabels = 0;
    for (int i = 0; i < 8; i++) x->phys[i] = (uint8_t)i;
}
/* %2 = const K ; %3 = array_get %0[%2] ; ret %3 */
static void mkg(fixture *x, tc_ir_type elem, int64_t K, int nb) {
    mk_arr_base(x, elem); tc_ir_instr *c = x->code; int n = 0;
    c[n] = ins(TC_IROP_CONST_INT); c[n].dest = 2; c[n].imm = K; c[n].type = ty(TC_IRS_U64); n++;
    c[n] = ins(TC_IROP_ARRAY_GET); c[n].dest = 3; c[n].a = 0; c[n].b = 2; c[n].type = elem; c[n].nb = (unsigned)nb; n++;
    c[n] = ins(TC_IROP_RET); c[n].a = 3; n++;
    x->f.ncode = n;
}
/* array_set %0[idx] = val ; ret %1 -- idx/val each a CONST (K) or the register parameter %1 */
static void mks(fixture *x, tc_ir_type elem, int idx_const, int64_t Kidx, int val_const, int64_t Kval, int val_first) {
    mk_arr_base(x, elem); tc_ir_instr *c = x->code; int n = 0;
    tc_vreg vi = 1, vv = 1;
    if (val_first && val_const) { c[n] = ins(TC_IROP_CONST_INT); c[n].dest = 3; c[n].imm = Kval; c[n].type = ty(TC_IRS_I64); n++; vv = 3; }
    if (idx_const)              { c[n] = ins(TC_IROP_CONST_INT); c[n].dest = 2; c[n].imm = Kidx; c[n].type = ty(TC_IRS_U64); n++; vi = 2; }
    if (!val_first && val_const){ c[n] = ins(TC_IROP_CONST_INT); c[n].dest = 3; c[n].imm = Kval; c[n].type = ty(TC_IRS_I64); n++; vv = 3; }
    c[n] = ins(TC_IROP_ARRAY_SET); c[n].a = 0; c[n].b = vi; c[n].c = vv; c[n].type = elem; n++;
    c[n] = ins(TC_IROP_RET); c[n].a = 1; n++;
    x->f.ncode = n;
}
/* %2 = const K ; array_resize %0, %2 ; ret %1 */
static void mkr(fixture *x, int64_t K) {
    mk_arr_base(x, ty(TC_IRS_I64)); tc_ir_instr *c = x->code; int n = 0;
    c[n] = ins(TC_IROP_CONST_INT); c[n].dest = 2; c[n].imm = K; c[n].type = ty(TC_IRS_U64); n++;
    c[n] = ins(TC_IROP_ARRAY_RESIZE); c[n].a = 0; c[n].b = 2; n++;
    c[n] = ins(TC_IROP_RET); c[n].a = 1; n++;
    x->f.ncode = n;
}
void suite_isel_array(void) {
    fixture x; uint32_t on[64], off[64]; int non, noff;
    tc_ir_type I64 = ty(TC_IRS_I64), U8 = ty(TC_IRS_U8), F64 = ty(TC_IRS_F64), STR = tyP(TC_IRP_STRING);
    /* ---- GET: index in the C byte, dst/arr in A/B; 255 in, 256 out; nullable elements refuse ---- */
    mkg(&x, I64, 3, 0);   non = both(&x, on, off, &noff, 0);
    T_ASSERT_EQ_I(OPC(on[0]), TV_ARRAY_GET_N_I); T_ASSERT_EQ_I(AF(on[0]), 3); T_ASSERT_EQ_I(BF(on[0]), 0); T_ASSERT_EQ_I(CF(on[0]), 3);
    T_ASSERT_EQ_I(OPC(off[0]), TV_MOV_RI); T_ASSERT_EQ_I(OPC(off[1]), TV_ARRAY_GET_N_R); T_ASSERT_EQ_I(non, noff - 1);
    mkg(&x, U8, 255, 0);  non = both(&x, on, off, &noff, 0); T_ASSERT_EQ_I(OPC(on[0]), TV_ARRAY_GET_N_I); T_ASSERT_EQ_I(CF(on[0]), 255);
    mkg(&x, I64, 256, 0); non = both(&x, on, off, &noff, 0); T_ASSERT_EQ_I(OPC(on[0]), TV_MOV_RI); T_ASSERT_EQ_I(OPC(on[1]), TV_ARRAY_GET_N_R); T_ASSERT_EQ_I(non, noff);
    mkg(&x, STR, 2, 0);   non = both(&x, on, off, &noff, 0); T_ASSERT_EQ_I(OPC(on[0]), TV_ARRAY_GET_N_I);   /* pointer elements load fine by index */
    mkg(&x, I64, 3, 1);   non = both(&x, on, off, &noff, 0); T_ASSERT_EQ_I(OPC(on[0]), TV_MOV_RI); T_ASSERT_EQ_I(OPC(on[1]), TV_ARRAY_GET_NB_R); T_ASSERT_EQ_I(non, noff);
    /* ---- SET with an immediate index: N_RI for scalars, PTR_RI (barrier kept) for pointers ---- */
    mks(&x, I64, 1, 3, 0, 0, 0);  non = both(&x, on, off, &noff, 0);
    T_ASSERT_EQ_I(OPC(on[0]), TV_ARRAY_SET_N_RI); T_ASSERT_EQ_I(AF(on[0]), 0); T_ASSERT_EQ_I(BF(on[0]), 3); T_ASSERT_EQ_I(CF(on[0]), 1);
    T_ASSERT_EQ_I(OPC(off[1]), TV_ARRAY_SET_N_RR); T_ASSERT_EQ_I(non, noff - 1);
    mks(&x, STR, 1, 4, 0, 0, 0);  non = both(&x, on, off, &noff, 0);
    T_ASSERT_EQ_I(OPC(on[0]), TV_ARRAY_SET_PTR_RI); T_ASSERT_EQ_I(BF(on[0]), 4); T_ASSERT_EQ_I(OPC(off[1]), TV_ARRAY_SET_PTR_RR);
    mks(&x, I64, 1, 256, 0, 0, 0); non = both(&x, on, off, &noff, 0); T_ASSERT_EQ_I(OPC(on[1]), TV_ARRAY_SET_N_RR); T_ASSERT_EQ_I(non, noff);
    /* ---- SET with an immediate VALUE: integer elements only, 0..255 ---- */
    mks(&x, I64, 0, 0, 1, 7, 0);   non = both(&x, on, off, &noff, 0);
    T_ASSERT_EQ_I(OPC(on[0]), TV_ARRAY_SET_IR); T_ASSERT_EQ_I(AF(on[0]), 0); T_ASSERT_EQ_I(BF(on[0]), 1); T_ASSERT_EQ_I(CF(on[0]), 7); T_ASSERT_EQ_I(non, noff - 1);
    mks(&x, U8, 0, 0, 1, 255, 0);  non = both(&x, on, off, &noff, 0); T_ASSERT_EQ_I(OPC(on[0]), TV_ARRAY_SET_IR); T_ASSERT_EQ_I(CF(on[0]), 255);
    mks(&x, I64, 0, 0, 1, 300, 0); non = both(&x, on, off, &noff, 0); T_ASSERT_EQ_I(OPC(on[1]), TV_ARRAY_SET_N_RR); T_ASSERT_EQ_I(non, noff);
    mks(&x, I64, 0, 0, 1, -1, 0);  non = both(&x, on, off, &noff, 0); T_ASSERT_EQ_I(OPC(on[1]), TV_ARRAY_SET_N_RR); T_ASSERT_EQ_I(non, noff);   /* -1 is not 0..255 in a wide element */
    mks(&x, F64, 0, 0, 1, 7, 0);   non = both(&x, on, off, &noff, 0); T_ASSERT_EQ_I(OPC(on[1]), TV_ARRAY_SET_N_RR); T_ASSERT_EQ_I(non, noff);   /* a float element never takes an integer byte */
    /* ---- both immediate: II, both CONSTs gone, either order ---- */
    mks(&x, I64, 1, 2, 1, 7, 0);   non = both(&x, on, off, &noff, 0);
    T_ASSERT_EQ_I(OPC(on[0]), TV_ARRAY_SET_II); T_ASSERT_EQ_I(AF(on[0]), 0); T_ASSERT_EQ_I(BF(on[0]), 2); T_ASSERT_EQ_I(CF(on[0]), 7); T_ASSERT_EQ_I(non, noff - 2);
    mks(&x, I64, 1, 2, 1, 7, 1);   non = both(&x, on, off, &noff, 0);
    T_ASSERT_EQ_I(OPC(on[0]), TV_ARRAY_SET_II); T_ASSERT_EQ_I(BF(on[0]), 2); T_ASSERT_EQ_I(CF(on[0]), 7); T_ASSERT_EQ_I(non, noff - 2);
    mks(&x, I64, 1, 2, 1, 300, 0); non = both(&x, on, off, &noff, 0);      /* value out of window: the index still fuses alone */
    T_ASSERT_EQ_I(OPC(on[1]), TV_ARRAY_SET_N_RI); T_ASSERT_EQ_I(non, noff - 1);
    mks(&x, STR, 1, 2, 1, 7, 0);   non = both(&x, on, off, &noff, 0);      /* pointer elements: no II, index-only PTR_RI */
    T_ASSERT_EQ_I(OPC(on[1]), TV_ARRAY_SET_PTR_RI); T_ASSERT_EQ_I(non, noff - 1);
    /* ---- RESIZE with an immediate length ---- */
    mkr(&x, 5);   non = both(&x, on, off, &noff, 0); T_ASSERT_EQ_I(OPC(on[0]), TV_ARRAY_EXTEND_I); T_ASSERT_EQ_I(AF(on[0]), 0); T_ASSERT_EQ_I(BF(on[0]), 5); T_ASSERT_EQ_I(non, noff - 1);
    mkr(&x, 300); non = both(&x, on, off, &noff, 0); T_ASSERT_EQ_I(OPC(on[1]), TV_ARRAY_EXTEND_R); T_ASSERT_EQ_I(non, noff);
    tc_opt_set_mask(0);
}

/* Family C: `s ++ constant`. Fixture: %0 = the lhs string parameter; %1 = the rhs constant;
 * %2 = str_cat %0, %1 with `variant` in imm (0 string, 1 signed, 2 unsigned, 3 f32, 4 f64). */
static void mkc(fixture *x, int variant, tc_ir_op cop, int64_t K, double F, int left) {
    memset(x, 0, sizeof *x);
    x->f.name = "isel"; x->f.namelen = 4; x->f.nparams = 1; x->f.params = x->params;
    x->params[0].name = "s"; x->params[0].namelen = 1; x->params[0].type = tyP(TC_IRP_STRING);
    x->ret = tyP(TC_IRP_STRING); x->f.rettypes = &x->ret; x->f.nrettypes = 1;
    tc_ir_instr *c = x->code; int n = 0;
    c[n] = ins(cop); c[n].dest = 1; c[n].imm = K; c[n].fimm = F;
    c[n].type = cop == TC_IROP_STR_CONST ? tyP(TC_IRP_STRING) : cop == TC_IROP_CONST_FLOAT ? ty(variant == 3 ? TC_IRS_F32 : TC_IRS_F64) : ty(variant == 2 ? TC_IRS_U64 : TC_IRS_I64);
    if (cop == TC_IROP_STR_CONST) { c[n].name = "lit"; c[n].namelen = 3; }
    n++;
    c[n] = ins(TC_IROP_STR_CAT); c[n].dest = 2; c[n].a = left ? 1 : 0; c[n].b = left ? 0 : 1; c[n].imm = variant; c[n].type = tyP(TC_IRP_STRING); n++;
    c[n] = ins(TC_IROP_RET); c[n].a = 2; n++;
    x->f.code = c; x->f.ncode = n; x->f.nregs = 3; x->f.nlabels = 0;
    for (int i = 0; i < 8; i++) x->phys[i] = (uint8_t)i;
}
static void expect_cat_k(fixture *x, int k_op, int r_op, uint32_t *on, uint32_t *off) {
    int noff, non = both(x, on, off, &noff, 0);
    T_ASSERT_EQ_I(OPC(on[0]), k_op); T_ASSERT_EQ_I(AF(on[0]), 2); T_ASSERT_EQ_I(BF(on[0]), 0); T_ASSERT_EQ_I(CF(on[0]), 1);   /* the first pool key */
    T_ASSERT_EQ_I(OPC(off[1]), r_op); T_ASSERT_EQ_I(non, noff - 1);
}
static void expect_cat_r(fixture *x, int r_op, uint32_t *on, uint32_t *off) {
    int noff, non = both(x, on, off, &noff, 0);
    T_ASSERT_EQ_I(OPC(on[1]), r_op); T_ASSERT_EQ_I(non, noff);
}
void suite_isel_strcat(void) {
    fixture x; uint32_t on[64], off[64];
    /* the literal: STR_ALLOC + S_R becomes one S_K word -- and one allocation fewer */
    mkc(&x, 0, TC_IROP_STR_CONST, 0, 0, 0);            expect_cat_k(&x, TV_STR_CAT_S_K, TV_STR_CAT_S_R, on, off);
    { int noff, non = both(&x, on, off, &noff, 0); T_ASSERT_EQ_I(OPC(off[0]), TV_STR_ALLOC); (void)non; (void)noff; }
    /* the deleted literal is a POINTER vreg: the map hook must see it as dead */
    { uint8_t dead[3] = { 9, 9, 9 }; tc_constpool cp = { 0 }; uint32_t w[16];
      tc_opt_set_mask(1u << TC_OPT_ISEL);
      int n = tc_emit_func(&x.f, x.phys, w, 16, &cp, 8, NULL, 0, 0, 0, NULL, NULL, dead);
      T_ASSERT(n > 0); T_ASSERT_EQ_I(dead[0], 0); T_ASSERT_EQ_I(dead[1], 1); T_ASSERT_EQ_I(dead[2], 0);
      tc_constpool_free(&cp); tc_opt_set_mask(0); }
    /* integers: int32 / uint32 windows, the handlers' own formatting width */
    mkc(&x, 1, TC_IROP_CONST_INT, 42, 0, 0);            expect_cat_k(&x, TV_STR_CAT_I_K, TV_STR_CAT_I_R, on, off);
    mkc(&x, 1, TC_IROP_CONST_INT, -2147483647 - 1, 0, 0); expect_cat_k(&x, TV_STR_CAT_I_K, TV_STR_CAT_I_R, on, off);
    mkc(&x, 1, TC_IROP_CONST_INT, 2147483648LL, 0, 0);  expect_cat_r(&x, TV_STR_CAT_I_R, on, off);
    mkc(&x, 2, TC_IROP_CONST_INT, 4294967295LL, 0, 0);  expect_cat_k(&x, TV_STR_CAT_U_K, TV_STR_CAT_U_R, on, off);
    mkc(&x, 2, TC_IROP_CONST_INT, 4294967296LL, 0, 0);  expect_cat_r(&x, TV_STR_CAT_U_R, on, off);
    mkc(&x, 2, TC_IROP_CONST_INT, -1, 0, 0);            expect_cat_r(&x, TV_STR_CAT_U_R, on, off);
    /* floats: any value, exact bits */
    mkc(&x, 3, TC_IROP_CONST_FLOAT, 0, 1.5, 0);         expect_cat_k(&x, TV_STR_CAT_F_K, TV_STR_CAT_F_R, on, off);
    mkc(&x, 4, TC_IROP_CONST_FLOAT, 0, 2.25, 0);        expect_cat_k(&x, TV_STR_CAT_D_K, TV_STR_CAT_D_R, on, off);
    /* concat does not commute: a literal on the LEFT stays STR_ALLOC + S_R */
    mkc(&x, 0, TC_IROP_STR_CONST, 0, 0, 1);
    { int noff, non = both(&x, on, off, &noff, 0); T_ASSERT_EQ_I(OPC(on[0]), TV_STR_ALLOC); T_ASSERT_EQ_I(OPC(on[1]), TV_STR_CAT_S_R); T_ASSERT_EQ_I(non, noff); }
    /* the pool-key bound: a function that mints too many keys before the concat keeps the register form */
    { static tc_ir_instr big[140]; static fixture bx; mkc(&bx, 1, TC_IROP_CONST_INT, 42, 0, 0);
      int n = 0;
      for (int j = 0; j < 130; j++) { big[n] = ins(TC_IROP_CONST_INT); big[n].dest = 3 + (tc_vreg)j; big[n].imm = 100000 + j; big[n].type = ty(TC_IRS_I64); n++; }   /* wide: MOV_RK_64, two keys each */
      big[n++] = bx.code[0]; big[n++] = bx.code[1]; big[n++] = bx.code[2];
      bx.f.code = big; bx.f.ncode = n; bx.f.nregs = 3 + 130;
      static uint8_t bphys[140]; for (int j = 0; j < 140; j++) bphys[j] = (uint8_t)j;
      tc_opt_set_mask(1u << TC_OPT_ISEL); tc_constpool cp = { 0 }; static uint32_t w[400];
      int nw = tc_emit_func(&bx.f, bphys, w, 400, &cp, 200, NULL, 0, 0, 0, NULL, NULL, NULL);
      T_ASSERT(nw > 0); T_ASSERT_EQ_I(OPC(w[130]), TV_MOV_RI); T_ASSERT_EQ_I(OPC(w[131]), TV_STR_CAT_I_R);
      tc_constpool_free(&cp); tc_opt_set_mask(0); }
    tc_opt_set_mask(0);
}

/* `process.exit(code)` -> EXIT A: one word, A = the code register. */
void suite_emit_exit(void) {
    fixture x; memset(&x, 0, sizeof x);
    x.f.name = "isel"; x.f.namelen = 4; x.f.nparams = 1; x.f.params = x.params;
    x.params[0].name = "c"; x.params[0].namelen = 1; x.params[0].type = ty(TC_IRS_I64);
    x.ret = ty(TC_IRS_I64); x.f.rettypes = &x.ret; x.f.nrettypes = 1;
    x.code[0] = ins(TC_IROP_EXIT); x.code[0].a = 0;
    x.f.code = x.code; x.f.ncode = 1; x.f.nregs = 1;
    for (int i = 0; i < 8; i++) x.phys[i] = (uint8_t)i;
    uint32_t w[8]; tc_constpool cp = { 0 }; tc_opt_set_mask(0);
    int n = tc_emit_func(&x.f, x.phys, w, 8, &cp, 8, NULL, 0, 0, 0, NULL, NULL, NULL);
    T_ASSERT_EQ_I(n, 1); T_ASSERT_EQ_I(OPC(w[0]), TV_EXIT); T_ASSERT_EQ_I(AF(w[0]), 0);
    tc_constpool_free(&cp);
}

/* A function holds at most 65535 constant slots (16-bit D field): one f64 constant (two slots) fits
 * on 65533 and is refused on 65534 (TCE05038). */
void suite_emit_const_limit(void) {
    fixture x; uint32_t w[16];
    for (int full = 65533; full <= 65534; full++) {
        mkf(&x, TC_IROP_MUL, TC_IRS_F64, 2.5);
        tc_constpool cp = { 0 }; tc_opt_set_mask(0);
        for (int i = 0; i < full; i++) tc_constpool_add32(&cp, 0);
        int n = tc_emit_func(&x.f, x.phys, w, 16, &cp, 8, NULL, 0, 0, 0, NULL, NULL, NULL);
        T_ASSERT_EQ_I(cp.nk, full + 2);
        if (full == 65533) T_ASSERT(n > 0); else T_ASSERT_EQ_I(n, -1);
        tc_constpool_free(&cp);
    }
}

/* Family B: FOR_PREP / FOR_LOOP. Fixture: %0 idx, %1 limit, %2 step, %3 tmp; two labels (0 = body, 1 = end):
 *   [0] const_int %2 = 1   [1] for_prep %0,%1,%2 -> L1   [2] label L0   [3] add %3 = %0 + %0
 *   [4] for_loop %0,%1,%2 -> L0   [5] label L1   [6] ret %3 */
#define DFIELD(w) ((int)(((w) >> 16) & 0xFFFFu))
#define JFIELD(w) (DFIELD(w) - 0x8000)
static void mkfor(fixture *x, tc_ir_scalar sc) {
    memset(x, 0, sizeof *x);
    x->f.name = "isel"; x->f.namelen = 4; x->f.nparams = 0; x->f.params = x->params;
    x->ret = ty(sc); x->f.rettypes = &x->ret; x->f.nrettypes = 1;
    tc_ir_instr *c = x->code; int n = 0;
    c[n] = ins(TC_IROP_CONST_INT); c[n].dest = 2; c[n].imm = 1; c[n].type = ty(sc); n++;
    c[n] = ins(TC_IROP_FOR_PREP); c[n].a = 0; c[n].b = 1; c[n].c = 2; c[n].type = ty(sc); c[n].label_false = 1; c[n].label_true = 0; n++;
    c[n] = ins(TC_IROP_LABEL); c[n].imm = 0; n++;
    c[n] = ins(TC_IROP_ADD); c[n].dest = 3; c[n].a = 0; c[n].b = 0; c[n].type = ty(sc); n++;
    c[n] = ins(TC_IROP_FOR_LOOP); c[n].dest = 0; c[n].a = 0; c[n].b = 1; c[n].c = 2; c[n].type = ty(sc); c[n].label_true = 0; c[n].label_false = 1; n++;
    c[n] = ins(TC_IROP_LABEL); c[n].imm = 1; n++;
    c[n] = ins(TC_IROP_RET); c[n].a = 3; n++;
    x->f.code = c; x->f.ncode = n; x->f.nregs = 4; x->f.nlabels = 2;
    for (int i = 0; i < 8; i++) x->phys[i] = (uint8_t)i;
}
static int emit_for(fixture *x, uint32_t *w, int cap) {
    tc_constpool cp = { 0 }; tc_opt_set_mask(0);
    int n = tc_emit_func(&x->f, x->phys, w, cap, &cp, 8, NULL, 0, 0, 0, NULL, NULL, NULL);
    tc_constpool_free(&cp); return n;
}
void suite_forloop(void) {
    fixture x; uint32_t w[16];
    /* unsigned, contiguous triple: FORIU / FORLU, one word each, offsets relative to the incremented pc */
    mkfor(&x, TC_IRS_U64);
    int n = emit_for(&x, w, 16);
    T_ASSERT_EQ_I(n, 5);
    T_ASSERT_EQ_I(OPC(w[0]), TV_MOV_RI);
    T_ASSERT_EQ_I(OPC(w[1]), TV_FORIU); T_ASSERT_EQ_I(AF(w[1]), 0); T_ASSERT_EQ_I(JFIELD(w[1]), 2);    /* -> word 4 (end) */
    T_ASSERT_EQ_I(OPC(w[2]), TV_ADD_IU_RR);
    T_ASSERT_EQ_I(OPC(w[3]), TV_FORLU); T_ASSERT_EQ_I(AF(w[3]), 0); T_ASSERT_EQ_I(JFIELD(w[3]), -2);   /* -> word 2 (body) */
    /* signed: FORII / FORLI, picked from the loop variable's type */
    mkfor(&x, TC_IRS_I64);
    n = emit_for(&x, w, 16);
    T_ASSERT_EQ_I(n, 5); T_ASSERT_EQ_I(OPC(w[1]), TV_FORII); T_ASSERT_EQ_I(OPC(w[3]), TV_FORLI);
    /* the triple broken (limit in r5): the classic words, and the same labels resolve */
    mkfor(&x, TC_IRS_U64); x.phys[1] = 5;
    n = emit_for(&x, w, 16);
    T_ASSERT_EQ_I(n, 8);
    T_ASSERT_EQ_I(OPC(w[1]), TV_LT_U); T_ASSERT_EQ_I(AF(w[1]), 0); T_ASSERT_EQ_I(BF(w[1]), 5);
    T_ASSERT_EQ_I(OPC(w[2]), TV_JMP); T_ASSERT_EQ_I(JFIELD(w[2]), 4);                                /* -> word 7 (end) */
    T_ASSERT_EQ_I(OPC(w[3]), TV_ADD_IU_RR);
    T_ASSERT_EQ_I(OPC(w[4]), TV_ADD_IU_RR); T_ASSERT_EQ_I(AF(w[4]), 0); T_ASSERT_EQ_I(BF(w[4]), 0); T_ASSERT_EQ_I(CF(w[4]), 2);
    T_ASSERT_EQ_I(OPC(w[5]), TV_GE_U); T_ASSERT_EQ_I(AF(w[5]), 0); T_ASSERT_EQ_I(BF(w[5]), 5);
    T_ASSERT_EQ_I(OPC(w[6]), TV_JMP); T_ASSERT_EQ_I(JFIELD(w[6]), -4);                               /* -> word 3 (body) */
    mkfor(&x, TC_IRS_I64); x.phys[1] = 5;
    n = emit_for(&x, w, 16);
    T_ASSERT_EQ_I(OPC(w[1]), TV_LT_I); T_ASSERT_EQ_I(OPC(w[5]), TV_GE_I);
    /* the allocator places the triple contiguously, with and without coalescing; two loops get two blocks */
    { mkfor(&x, TC_IRS_U64); uint8_t ph[8] = { 0 };
      tc_opt_set_mask(0); int m = tc_regalloc_func(&x.f, ph);
      T_ASSERT(m > 0); T_ASSERT_EQ_I(ph[1], ph[0] + 1); T_ASSERT_EQ_I(ph[2], ph[0] + 2);
      tc_opt_set_mask(1u << TC_OPT_COALESCE); m = tc_regalloc_func(&x.f, ph);
      T_ASSERT(m > 0); T_ASSERT_EQ_I(ph[1], ph[0] + 1); T_ASSERT_EQ_I(ph[2], ph[0] + 2); tc_opt_set_mask(0); }
    { /* nested: an inner FOR_PREP/FOR_LOOP inside the outer body -- %4 %5 %6 must not overlap %0 %1 %2 */
      static tc_ir_instr code[14]; static fixture nx; memset(&nx, 0, sizeof nx);
      nx.f.name = "isel"; nx.f.namelen = 4; nx.f.params = nx.params; nx.ret = ty(TC_IRS_U64); nx.f.rettypes = &nx.ret; nx.f.nrettypes = 1;
      int n2 = 0; tc_ir_type u = ty(TC_IRS_U64);
      code[n2] = ins(TC_IROP_CONST_INT); code[n2].dest = 2; code[n2].imm = 1; code[n2].type = u; n2++;
      code[n2] = ins(TC_IROP_FOR_PREP); code[n2].a = 0; code[n2].b = 1; code[n2].c = 2; code[n2].type = u; code[n2].label_false = 3; code[n2].label_true = 0; n2++;
      code[n2] = ins(TC_IROP_LABEL); code[n2].imm = 0; n2++;
      code[n2] = ins(TC_IROP_CONST_INT); code[n2].dest = 6; code[n2].imm = 1; code[n2].type = u; n2++;
      code[n2] = ins(TC_IROP_FOR_PREP); code[n2].a = 4; code[n2].b = 5; code[n2].c = 6; code[n2].type = u; code[n2].label_false = 2; code[n2].label_true = 1; n2++;
      code[n2] = ins(TC_IROP_LABEL); code[n2].imm = 1; n2++;
      code[n2] = ins(TC_IROP_ADD); code[n2].dest = 3; code[n2].a = 0; code[n2].b = 4; code[n2].type = u; n2++;
      code[n2] = ins(TC_IROP_FOR_LOOP); code[n2].dest = 4; code[n2].a = 4; code[n2].b = 5; code[n2].c = 6; code[n2].type = u; code[n2].label_true = 1; code[n2].label_false = 2; n2++;
      code[n2] = ins(TC_IROP_LABEL); code[n2].imm = 2; n2++;
      code[n2] = ins(TC_IROP_FOR_LOOP); code[n2].dest = 0; code[n2].a = 0; code[n2].b = 1; code[n2].c = 2; code[n2].type = u; code[n2].label_true = 0; code[n2].label_false = 3; n2++;
      code[n2] = ins(TC_IROP_LABEL); code[n2].imm = 3; n2++;
      code[n2] = ins(TC_IROP_RET); code[n2].a = 3; n2++;
      nx.f.code = code; nx.f.ncode = n2; nx.f.nregs = 7; nx.f.nlabels = 4;
      uint8_t ph[8] = { 0 }; tc_opt_set_mask(1u << TC_OPT_COALESCE); int m = tc_regalloc_func(&nx.f, ph); tc_opt_set_mask(0);
      T_ASSERT(m > 0);
      T_ASSERT_EQ_I(ph[1], ph[0] + 1); T_ASSERT_EQ_I(ph[2], ph[0] + 2);
      T_ASSERT_EQ_I(ph[5], ph[4] + 1); T_ASSERT_EQ_I(ph[6], ph[4] + 2);
      T_ASSERT(ph[4] > ph[2] || ph[4] + 2 < ph[0]);                 /* the two blocks are disjoint */
      T_ASSERT(ph[3] < ph[0] || ph[3] > ph[2]); T_ASSERT(ph[3] < ph[4] || ph[3] > ph[6]);   /* the temp is outside both */
    }
    tc_opt_set_mask(0);
}

/* A body past a jump's 16-bit reach: [0] jmp L1, L0, N moves, jmp L0, L1, ret. Both long jumps
 * land on their labels through jump islands; a buffer that is too small asks for the size. */
static int follow(const uint32_t *w, int n, int pc) {
    for (int hops = 0; hops < 16 && pc >= 0 && pc < n && OPC(w[pc]) == TV_JMP; hops++) pc += 1 + JFIELD(w[pc]);
    return pc;
}
void suite_long_jumps(void) {
    enum { N = 40000 };
    static tc_ir_instr c[N + 8]; static fixture x; memset(&x, 0, sizeof x);
    x.f.name = "long"; x.f.namelen = 4; x.f.nparams = 1; x.f.params = x.params;
    x.params[0].name = "p"; x.params[0].namelen = 1; x.params[0].type = ty(TC_IRS_I64);
    x.ret = ty(TC_IRS_I64); x.f.rettypes = &x.ret; x.f.nrettypes = 1;
    int k = 0;
    c[k] = ins(TC_IROP_JMP); c[k].imm = 1; k++;
    c[k] = ins(TC_IROP_LABEL); c[k].imm = 0; k++;
    for (int j = 0; j < N; j++) { c[k] = ins(TC_IROP_MOV); c[k].dest = 2; c[k].a = 1; c[k].type = ty(TC_IRS_I64); k++; }
    c[k] = ins(TC_IROP_JMP); c[k].imm = 0; k++;
    c[k] = ins(TC_IROP_LABEL); c[k].imm = 1; k++;
    c[k] = ins(TC_IROP_RET); c[k].a = 0; k++;
    x.f.code = c; x.f.ncode = k; x.f.nregs = 3; x.f.nlabels = 2;
    for (int i = 0; i < 8; i++) x.phys[i] = (uint8_t)i;
    tc_opt_set_mask(0);
    static uint32_t w[N + 1000]; tc_constpool cp = { 0 };
    int n = tc_emit_func(&x.f, x.phys, w, 16, &cp, 8, NULL, 0, 0, 0, NULL, NULL, NULL);
    T_ASSERT_EQ_I(n, -2 - (N + 3));                               /* the plain words first */
    int cap = 16, tries = 0;
    while (n < -1 && tries++ < 4) { cap = -n - 2; T_ASSERT(cap <= N + 1000); n = tc_emit_func(&x.f, x.phys, w, cap, &cp, 8, NULL, 0, 0, 0, NULL, NULL, NULL); }
    T_ASSERT_EQ_I(n, cap);
    T_ASSERT_EQ_I(cp.nk, 0);
    int moves = 0, jumps = 0, first = -1, last = -1;
    for (int i = 0; i < n; i++) {
        if (OPC(w[i]) == TV_JMP) jumps++;
        if (OPC(w[i]) == TV_MOV_RR && AF(w[i]) == 2) { moves++; if (first < 0) first = i; last = i; }
    }
    T_ASSERT_EQ_I(moves, N);
    T_ASSERT(jumps > 2);                                          /* islands were laid down */
    T_ASSERT_EQ_I(OPC(w[follow(w, n, 0)]), TV_FS_RET);            /* the long forward jump reaches L1 */
    T_ASSERT_EQ_I(follow(w, n, last + 1), first);                 /* the long back edge reaches L0 */
    tc_constpool_free(&cp);
}
