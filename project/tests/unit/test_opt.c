/* Unit: the optimizer's foundation — effect classification and the IR validator.
 * The validator's job is to catch a broken pass before the bytecode does; each
 * seeded corruption here is one class of breakage a transform could introduce. */
#include <string.h>
#include "tc_opt.h"
#include "tc_unit.h"

static tc_ir_instr ins(tc_ir_op op) {
    tc_ir_instr in;
    memset(&in, 0, sizeof in);
    in.op = op;
    in.dest = TC_VREG_NONE;
    in.a = in.b = in.c = TC_VREG_NONE;
    in.label_true = in.label_false = -1;
    return in;
}

/* a minimal sound function:  L0: %0 = const_int 7; %1 = add %0 %0; ret %1 */
static void mkfunc(tc_ir_func *f, tc_ir_instr *code) {
    memset(f, 0, sizeof *f);
    f->name = "unit"; f->namelen = 4;
    code[0] = ins(TC_IROP_LABEL);     code[0].imm = 0;
    code[1] = ins(TC_IROP_CONST_INT); code[1].dest = 0; code[1].imm = 7;
    code[2] = ins(TC_IROP_ADD);       code[2].dest = 1; code[2].a = 0; code[2].b = 0;
    code[3] = ins(TC_IROP_RET);       code[3].a = 1;
    f->code = code; f->ncode = 4;
    f->nregs = 2; f->nlabels = 1;
}

void suite_opt(void) {
    char err[200];
    tc_ir_func f; tc_ir_instr code[8];

    /* ---- effect model spot checks ---- */
    tc_ir_instr in = ins(TC_IROP_CONST_INT);
    T_ASSERT_EQ_I(tc_opt_effects(&in), 0);                          /* pure */
    in.op = TC_IROP_CMP_EQ;
    T_ASSERT_EQ_I(tc_opt_effects(&in), 0);
    in.op = TC_IROP_ARRAY_SET;
    T_ASSERT(tc_opt_effects(&in) & TC_EFF_WRITE_MEM);
    in.op = TC_IROP_ARRAY_GET;
    T_ASSERT(tc_opt_effects(&in) & TC_EFF_READ_MEM);
    T_ASSERT(!(tc_opt_effects(&in) & TC_EFF_WRITE_MEM));
    in.op = TC_IROP_CALL;
    T_ASSERT(tc_opt_effects(&in) & TC_EFF_OBSERVABLE);              /* never removed */
    in.op = TC_IROP_STR_CAT;
    T_ASSERT(tc_opt_effects(&in) & TC_EFF_ALLOC);                   /* safepoint carrier */
    in.op = TC_IROP_BR;
    T_ASSERT(tc_opt_effects(&in) & TC_EFF_CONTROL);
    in.op = TC_IROP_MOV;
    T_ASSERT(tc_opt_effects(&in) & TC_EFF_NULLBIT);                 /* imm=1 copies the null bit */
    in.op = (tc_ir_op)TC_IROP_KIND_COUNT;                           /* future op: hands-off tripwire */
    T_ASSERT(tc_opt_effects(&in) & TC_EFF_UNKNOWN);

    /* ---- validator: sound baseline ---- */
    mkfunc(&f, code);
    T_ASSERT(tc_ir_validate(&f, err, sizeof err));

    /* ---- seeded corruption: out-of-range vreg ---- */
    mkfunc(&f, code); code[2].b = 9;
    T_ASSERT(!tc_ir_validate(&f, err, sizeof err));

    /* ---- seeded corruption: use before any definition ---- */
    mkfunc(&f, code); code[2].a = 1;                                /* %1 not yet defined */
    T_ASSERT(!tc_ir_validate(&f, err, sizeof err));

    /* ---- seeded corruption: dangling branch label ---- */
    mkfunc(&f, code);
    code[3] = ins(TC_IROP_BR); code[3].a = 1;
    code[3].label_true = 0; code[3].label_false = 3;                /* L3 doesn't exist */
    T_ASSERT(!tc_ir_validate(&f, err, sizeof err));

    /* ---- seeded corruption: label defined twice ---- */
    mkfunc(&f, code); code[2] = ins(TC_IROP_LABEL); code[2].imm = 0;
    code[3] = ins(TC_IROP_RET); code[3].a = 0;
    T_ASSERT(!tc_ir_validate(&f, err, sizeof err));

    /* ---- seeded corruption: referenced label never defined ---- */
    mkfunc(&f, code); f.nlabels = 2;
    code[3] = ins(TC_IROP_JMP); code[3].imm = 1;                    /* L1 in range but no LABEL */
    T_ASSERT(!tc_ir_validate(&f, err, sizeof err));

    /* ---- seeded corruption: function falls off its end ---- */
    mkfunc(&f, code); f.ncode = 3;                                  /* drop the ret */
    T_ASSERT(!tc_ir_validate(&f, err, sizeof err));

    /* ---- seeded corruption: BNT op in a non-has_bnt function ---- */
    mkfunc(&f, code); code[2] = ins(TC_IROP_IS_NULL);
    code[2].dest = 1; code[2].a = 0;
    T_ASSERT(!tc_ir_validate(&f, err, sizeof err));
    f.has_bnt = 1;                                                  /* flagged: now legal */
    T_ASSERT(tc_ir_validate(&f, err, sizeof err));

    /* ---- constant evaluator: the reference's wrap corners, table-driven ---- */
    {
        const uint64_t MN = (uint64_t)1 << 63;                      /* INT_MIN */
        struct { tc_ir_op op; int sg; uint64_t a, b; int ok; uint64_t want; } tbl[] = {
            { TC_IROP_DIV, 1, MN, (uint64_t)-1, 1, MN },            /* INT_MIN / -1 = INT_MIN */
            { TC_IROP_MOD, 1, MN, (uint64_t)-1, 1, 0 },             /* INT_MIN % -1 = 0 */
            { TC_IROP_NEG, 1, MN, 0, 1, MN },                       /* -INT_MIN wraps */
            { TC_IROP_DIV, 1, 7, 0, 0, 0 },                         /* /0 is the runtime's */
            { TC_IROP_MOD, 0, 7, 0, 0, 0 },
            { TC_IROP_SHL, 0, 1, 64, 1, 1 },                        /* 1u << 64u = 1 (count mod 64) */
            { TC_IROP_SHR, 1, (uint64_t)-16, 100, 1, (uint64_t)-1 },/* -16 >> 36 */
            { TC_IROP_SHR, 0, 0xFF, 70, 1, 3 },                     /* 0xFF >> 6 */
            { TC_IROP_SHR, 0, MN, 64, 1, MN },
            { TC_IROP_SHR, 1, MN, 63, 1, (uint64_t)-1 },            /* arithmetic */
            { TC_IROP_SHR, 0, MN, 63, 1, 1 },                       /* logical */
            { TC_IROP_SHL, 1, 1, (uint64_t)-1, 1, MN },             /* 1 << -1 = 1 << 63 */
            { TC_IROP_SHR, 1, (uint64_t)-16, (uint64_t)-60, 1, (uint64_t)-1 },  /* -16 >> 4 */
            { TC_IROP_ADD, 0, (uint64_t)-1, 2, 1, 1 },              /* unsigned wrap */
            { TC_IROP_MUL, 1, (uint64_t)-3, 3, 1, (uint64_t)-9 },
            { TC_IROP_CMP_EQ, 1, 1, 1, 0, 0 },                      /* comparisons untouched */
        };
        for (size_t i = 0; i < sizeof tbl / sizeof tbl[0]; i++) {
            uint64_t out = 0xDEAD;
            int ok = tc_opt_consteval(tbl[i].op, tbl[i].sg, tbl[i].a, tbl[i].b, &out);
            T_ASSERT_EQ_I(ok, tbl[i].ok);
            if (ok) T_ASSERT(out == tbl[i].want);
        }
    }

    /* ---- frame-predefined registers are definitions (constfold soundness) ---- */
    mkfunc(&f, code);
    T_ASSERT_EQ_I(tc_ir_func_npredef(&f), 0);
    f.nparams = 1; f.nupvals = 2;
    T_ASSERT_EQ_I(tc_ir_func_npredef(&f), 3);
    f.nparams = f.nupvals = 0;

    /* ---- switches: pass names stable (TYPEC_OPT parses against these) ---- */
    T_ASSERT_EQ_S(tc_opt_pass_name(TC_OPT_FOLD),   "fold");
    T_ASSERT_EQ_S(tc_opt_pass_name(TC_OPT_LAYOUT), "layout");
    T_ASSERT_EQ_S(tc_opt_pass_name(TC_OPT_DCE),    "dce");
    T_ASSERT_EQ_S(tc_opt_pass_name(TC_OPT_LICM),   "licm");
}
