/* The optimizer's foundation: effect model + IR validator + pass switches.
 * Transform passes are added one at a time on top of this, each gated by
 * tc_opt_enabled() and followed by tc_ir_validate() — see tc_opt.h for the
 * soundness contract. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "tc_opt.h"

/* ---- switches ----------------------------------------------------------- */

static const char *pass_names[TC_OPT_COUNT] = {
    "fold", "layout", "coalesce", "copyprop", "dce", "b01loads", "cse", "licm", "isel", "forloop",
    "runawait", "mbpost"
};

const char *tc_opt_pass_name(int pass) {
    return (pass >= 0 && pass < TC_OPT_COUNT) ? pass_names[pass] : "?";
}

/* Default-enabled set: passes that have fully landed with their gates green.
 * A pass under development stays out of this mask until it satisfies the goal
 * contract (it can still be turned on explicitly via TYPEC_OPT for testing). */
static unsigned default_mask(void) {
    /* FOLD + LAYOUT + COALESCE: gates green 2026-07-23 (battery at none AND on,
     * mt-check byte-identical both levels, diffgate: 223 set5 programs with
     * byte-identical outputs, self-host validates 1014/0 AND now fits the
     * 256-register budget — the first complete self-host binary). Later passes
     * join here as their gates pass. */
    /* ISEL: family A complete 2026-08-28 -- 33 immediate forms (10 compares, 13 integer, 10 float),
     * each proven fused == unfused on the C interpreter AND both DynASM engines (typev_isel_equiv_test),
     * each with a corpus site (isel-coverage), off-path byte-identical (refactor-identity), and the
     * named diffgate at its known residue and nothing else on x86 AND arm64 for every stage. From
     * here the DEFAULT diffgate run gates it; `TYPEC_OPT=none` is the off path. */
    return (1u << TC_OPT_FOLD) | (1u << TC_OPT_LAYOUT) | (1u << TC_OPT_COALESCE) | (1u << TC_OPT_ISEL)
         | (1u << TC_OPT_FORLOOP)   /* family B: both boxes' OFF-vs-ON gates 2830/2830 (x86 d97599fa1, arm64 a50825567) */
         | (1u << TC_OPT_RUNAWAIT)
         | (1u << TC_OPT_MBPOST)
         | (1u << TC_OPT_DCE);
}

static unsigned opt_mask_ = 0;
static int      opt_mask_init_ = 0;

static void opt_init(void) {
    if (opt_mask_init_) return;
    opt_mask_init_ = 1;
    const char *env = getenv("TYPEC_OPT");
    if (!env || !*env) { opt_mask_ = default_mask(); return; }
    if (strcmp(env, "none") == 0) { opt_mask_ = 0; return; }
    if (strcmp(env, "all") == 0)  { opt_mask_ = (1u << TC_OPT_COUNT) - 1; return; }
    unsigned m = 0;
    const char *p = env;
    while (*p) {
        const char *q = p; while (*q && *q != ',') q++;
        for (int i = 0; i < TC_OPT_COUNT; i++)
            if ((int)strlen(pass_names[i]) == (int)(q - p) && strncmp(p, pass_names[i], (size_t)(q - p)) == 0)
                m |= 1u << i;
        p = *q ? q + 1 : q;
    }
    opt_mask_ = m;
}

/* Eager, single-threaded initialization. MUST be called before any parallel
 * codegen: tc_opt_enabled() is consulted from lower_stmt on worker threads, and
 * the lazy opt_init() below writes opt_mask_/opt_mask_init_ — a data race if two
 * threads reach it first (TSan-confirmed via the stress corpus, intermittent typec
 * SEGV). After this eager call the flags are write-once-before-fork, so every
 * worker read is race-free (happens-before the thread spawn). */
void tc_opt_init(void) { opt_init(); }

/* Unit suite only — tests/unit/test_isel.c needs both states of a switch in one process.
 * The compiler never calls this; the switches are TYPEC_OPT's alone. */
void tc_opt_set_mask(unsigned mask) { opt_mask_ = mask; opt_mask_init_ = 1; }

int tc_opt_enabled(int pass) {
    opt_init();
    return pass >= 0 && pass < TC_OPT_COUNT && (opt_mask_ >> pass) & 1u;
}

/* ---- effect model ------------------------------------------------------- */

unsigned tc_opt_effects(const tc_ir_instr *in) {
    switch (in->op) {
        /* pure value producers */
        case TC_IROP_CONST_INT: case TC_IROP_CONST_FLOAT: case TC_IROP_CONST_BOOL:
        case TC_IROP_ADD: case TC_IROP_SUB: case TC_IROP_MUL:
        case TC_IROP_NEG: case TC_IROP_SHL: case TC_IROP_SHR:
        case TC_IROP_BAND: case TC_IROP_BOR: case TC_IROP_BXOR: case TC_IROP_BNOT:
        case TC_IROP_CMP_LT: case TC_IROP_CMP_LE: case TC_IROP_CMP_GT: case TC_IROP_CMP_GE:
        case TC_IROP_CMP_EQ: case TC_IROP_CMP_NE:
        case TC_IROP_NOT: case TC_IROP_AND: case TC_IROP_OR:
        case TC_IROP_WIDEN: case TC_IROP_NARROW: case TC_IROP_CAST:
        case TC_IROP_IS_TRUE: case TC_IROP_IS_FALSE:
            return 0;

        /* Integer DIV/MOD trap on a zero divisor (typev.c DIV_I_RR / DIV_U_RR
         * / MOD_*): the trap is an observable effect, so the first DCE pass
         * that trusted "pure" here would delete a crashing program's crash and
         * turn it into a clean exit. Float division is IEEE (inf/nan) and
         * genuinely pure. Nothing consumes purity yet -- this closes the hole
         * BEFORE the first pass that reads the effect model, not after. */
        case TC_IROP_DIV: case TC_IROP_MOD:
            if (in->type.tag == TC_IRT_SCALAR &&
                (in->type.u.scalar == TC_IRS_F32 || in->type.u.scalar == TC_IRS_F64))
                return 0;
            return TC_EFF_OBSERVABLE;

        /* pure but BNT-coupled: they read/write the null-bit table entry of their
         * operands, so any motion must keep dest/src bit pairing intact */
        case TC_IROP_MOV:                  /* imm=1 variant copies the null bit */
        case TC_IROP_CONST_NULL: case TC_IROP_CLEAR_NULL: case TC_IROP_IS_NULL:
            return TC_EFF_NULLBIT;

        /* memory reads */
        case TC_IROP_ARRAY_GET: case TC_IROP_ARRAY_LENGTH:
        case TC_IROP_STRUCT_GET: case TC_IROP_CLASS_GET:
        case TC_IROP_GLOBAL_GET:
        case TC_IROP_ARRAY_INDEX_OF: case TC_IROP_ARRAY_CONTAINS:
            return TC_EFF_READ_MEM | TC_EFF_NULLBIT;   /* nb variants read elem null bits */
        case TC_IROP_IS_CLASS: case TC_IROP_HAS_METHOD:   /* runtime type tests: read the object header / class shape, null-safe */
        case TC_IROP_PTR_EQ:                                /* reads the two wrappers' native pointers, null-safe */
            return TC_EFF_READ_MEM;

        /* memory writes */
        case TC_IROP_ARRAY_SET: case TC_IROP_STRUCT_SET: case TC_IROP_CLASS_SET:
        case TC_IROP_GLOBAL_SET:
            return TC_EFF_WRITE_MEM | TC_EFF_NULLBIT;
        case TC_IROP_ARRAY_PUSH: case TC_IROP_ARRAY_INSERT: case TC_IROP_ARRAY_REMOVE:
        case TC_IROP_ARRAY_RESIZE: case TC_IROP_ARRAY_RESIZE_V: case TC_IROP_ARRAY_COPYFROM:
            return TC_EFF_WRITE_MEM | TC_EFF_ALLOC | TC_EFF_NULLBIT;   /* may grow */
        case TC_IROP_ARRAY_POP:
            return TC_EFF_WRITE_MEM | TC_EFF_NULLBIT;

        /* allocating value producers (GC-relevant, else pure) */
        case TC_IROP_STR_CONST: case TC_IROP_STR_OP: case TC_IROP_STR_CAT:
        case TC_IROP_STR_FROM_BYTES:
        case TC_IROP_ARRAY_ALLOC: case TC_IROP_ARRAY_SLICE: case TC_IROP_ARRAY_CONCAT:
        case TC_IROP_STRUCT_ALLOC: case TC_IROP_CLASS_ALLOC:
            return TC_EFF_ALLOC | TC_EFF_READ_MEM;   /* str/array ops read their sources */
        case TC_IROP_FUNC_REF:                       /* CLOSURE_ALLOC; a `when` body (imm 1) is built in the
                                                      * process's one scratch image, so it never moves past its send */
            return in->imm == 1 ? (TC_EFF_ALLOC | TC_EFF_READ_MEM | TC_EFF_WRITE_MEM)
                                : (TC_EFF_ALLOC | TC_EFF_READ_MEM);

        /* control */
        case TC_IROP_LABEL: case TC_IROP_JMP: case TC_IROP_BR:
        case TC_IROP_ISTC: case TC_IROP_ISFC:
        case TC_IROP_FOR_PREP: case TC_IROP_FOR_LOOP:   /* FOR_LOOP also writes idx (a); it is never dead: control */
            return TC_EFF_CONTROL;
        case TC_IROP_RET: case TC_IROP_EXIT:
            return TC_EFF_CONTROL | TC_EFF_OBSERVABLE;
        case TC_IROP_TAILREC:
            return TC_EFF_CONTROL | TC_EFF_OBSERVABLE;

        /* observable: calls and everything runtime/concurrency */
        case TC_IROP_CALL: case TC_IROP_CALL_METHOD: case TC_IROP_CALL_CLOSURE:
        case TC_IROP_CALL_INDIRECT: case TC_IROP_FFI_CALL:
        case TC_IROP_CORO_ALLOC: case TC_IROP_YIELD: case TC_IROP_CORO_RESUME:
        case TC_IROP_CORO_STATE:
        case TC_IROP_SPAWN: case TC_IROP_PROC_AWAIT: case TC_IROP_PROC_GET_ERR:
        case TC_IROP_PROC_KILL: case TC_IROP_PROC_PID:
        case TC_IROP_PROC_SELF: case TC_IROP_PROC_YIELD: case TC_IROP_CLOSE_ON_DROP:
        case TC_IROP_PROC_NOTIFY: case TC_IROP_SHARED_SPAWN:
        case TC_IROP_ASK_TOKEN: case TC_IROP_ASK_REPLY: case TC_IROP_ASK_WAIT:
        case TC_IROP_ARENA_BEGIN: case TC_IROP_ARENA_END:
        case TC_IROP_CHAN_NEW: case TC_IROP_CHAN_SEND: case TC_IROP_CHAN_RECV:
        case TC_IROP_CHAN_CLOSE:
        case TC_IROP_SELECT_BEGIN: case TC_IROP_SELECT_ADD_SEND: case TC_IROP_SELECT_ADD_RECV:
        case TC_IROP_SELECT_WAIT:
        case TC_IROP_THROW:
            return TC_EFF_OBSERVABLE | TC_EFF_READ_MEM | TC_EFF_WRITE_MEM | TC_EFF_NULLBIT;

        default:
            return TC_EFF_UNKNOWN | TC_EFF_OBSERVABLE;   /* unclassified: hands off */
    }
}

/* ---- validator ---------------------------------------------------------- */

#define FAIL(...) do { if (err) snprintf(err, (size_t)errcap, __VA_ARGS__); return 0; } while (0)

static int reg_ok(const tc_ir_func *f, tc_vreg r) {
    return r == TC_VREG_NONE || r < f->nregs;
}

/* An op that ALLOCATES and lands the allocation in a register must type that register as a
 * POINTER. The GC map keys "is this register a root?" off the destination type
 * (tc_tvbc.c write_gc_maps -> tc_ir_dest_type), so a heap object recorded as a scalar is
 * invisible to the collector and freed while still live — a silent use-after-free, reproducible
 * only if a collection lands in the window.
 *
 * The DEFAULT is to require it. That direction is the whole point: a classifier that enumerates
 * pointer-producing ops answers "not a pointer" for the case it forgot and emits wrong code, which
 * is how the same bug reached the reference compiler's array_concat. Here a newly added allocating
 * op is checked until someone justifies it below, and the failure is a refused build.
 *
 * Exempt: ops whose ALLOC effect describes a side allocation rather than the destination. The
 * array mutators may GROW an array that is already rooted through its own register, and their dest
 * is a length or nothing; STR_OP covers sub-ops that return a count or a bool. */
static int alloc_dest_is_side_effect(tc_ir_op op) {
    switch (op) {
        case TC_IROP_ARRAY_PUSH: case TC_IROP_ARRAY_INSERT: case TC_IROP_ARRAY_REMOVE:
        case TC_IROP_ARRAY_RESIZE: case TC_IROP_ARRAY_RESIZE_V: case TC_IROP_ARRAY_COPYFROM:
        case TC_IROP_STR_OP:
            return 1;
        default:
            return 0;
    }
}

int tc_ir_validate(const tc_ir_func *f, char *err, int errcap) {
    if (!f) FAIL("null function");
    int nl = f->nlabels;
    signed char *ldef = NULL;
    unsigned char *rdef = NULL;
    if (nl > 0) { ldef = (signed char *)calloc((size_t)nl, 1); }
    if (f->nregs > 0) rdef = (unsigned char *)calloc((size_t)f->nregs, 1);
    int base_defined = tc_ir_func_npredef(f);            /* params + injected upvalues pre-defined */
    for (int i = 0; i < base_defined && rdef && (tc_vreg)i < f->nregs; i++) rdef[i] = 1;

    #undef FAIL
    #define FAIL(...) do { if (err) snprintf(err, (size_t)errcap, __VA_ARGS__); free(ldef); free(rdef); return 0; } while (0)

    for (int i = 0; i < f->ncode; i++) {
        const tc_ir_instr *in = &f->code[i];
        /* label definitions: exactly once, id in range */
        if (in->op == TC_IROP_LABEL) {
            if (in->imm < 0 || in->imm >= nl) FAIL("[%d] label id %lld out of range (nlabels=%d)", i, (long long)in->imm, nl);
            if (ldef[in->imm]) FAIL("[%d] label L%lld defined twice", i, (long long)in->imm);
            ldef[in->imm] = 1;
            continue;
        }
        /* operand register sanity + linear def-before-use */
        if (!reg_ok(f, in->a) || !reg_ok(f, in->b) || !reg_ok(f, in->c) || !reg_ok(f, in->dest))
            FAIL("[%d] op %s: vreg out of range (nregs=%u)", i, tc_ir_op_name((int)in->op), (unsigned)f->nregs);
        if (rdef) {
            tc_vreg uses[3] = { in->a, in->b, in->c };
            for (int u = 0; u < 3; u++)
                if (uses[u] != TC_VREG_NONE && !rdef[uses[u]])
                    FAIL("[%d] op %s: use of %%%u before any definition", i, tc_ir_op_name((int)in->op), (unsigned)uses[u]);
            for (int v = 0; v < in->nvals; v++)
                if (in->vals[v] != TC_VREG_NONE && !reg_ok(f, in->vals[v]))
                    FAIL("[%d] op %s: val[%d] out of range", i, tc_ir_op_name((int)in->op), v);
            for (int v = 0; v < in->nvals; v++)
                if (in->vals[v] != TC_VREG_NONE && !rdef[in->vals[v]])
                    FAIL("[%d] op %s: val %%%u used before definition", i, tc_ir_op_name((int)in->op), (unsigned)in->vals[v]);
            if (in->dest != TC_VREG_NONE) rdef[in->dest] = 1;
            for (int d = 0; d < in->ndests; d++)
                if (in->dests[d] != TC_VREG_NONE && reg_ok(f, in->dests[d])) rdef[in->dests[d]] = 1;
        }
        /* branch targets must be real labels */
        if (in->op == TC_IROP_BR || in->op == TC_IROP_ISTC || in->op == TC_IROP_ISFC) {
            if (in->label_true < 0 || in->label_true >= nl)   FAIL("[%d] branch true-target L%d invalid", i, in->label_true);
            if (in->label_false < 0 || in->label_false >= nl) FAIL("[%d] branch false-target L%d invalid", i, in->label_false);
        }
        if (in->op == TC_IROP_FOR_PREP && (in->label_false < 0 || in->label_false >= nl)) FAIL("[%d] for_prep end-target L%d invalid", i, in->label_false);
        if (in->op == TC_IROP_FOR_LOOP && (in->label_true  < 0 || in->label_true  >= nl)) FAIL("[%d] for_loop body-target L%d invalid", i, in->label_true);
        if (in->op == TC_IROP_JMP && (in->imm < 0 || in->imm >= nl))
            FAIL("[%d] jmp target L%lld invalid", i, (long long)in->imm);
        /* BNT discipline: null-bit ops only appear in functions flagged has_bnt */
        if (!f->has_bnt &&
            (in->op == TC_IROP_CONST_NULL || in->op == TC_IROP_CLEAR_NULL || in->op == TC_IROP_IS_NULL ||
             (in->op == TC_IROP_MOV && in->imm == 1) || in->nb != 0))
            FAIL("[%d] op %s uses BNT null bits but the function is not has_bnt", i, tc_ir_op_name((int)in->op));
        /* no unclassified effects may exist: the model must know every op we emit */
        if (tc_opt_effects(in) & TC_EFF_UNKNOWN)
            FAIL("[%d] op %s (%d) has no effect classification", i, tc_ir_op_name((int)in->op), (int)in->op);
        /* an allocation must land in a POINTER-typed register, or the GC map cannot root it */
        if ((tc_opt_effects(in) & TC_EFF_ALLOC) && in->dest != TC_VREG_NONE &&
            !alloc_dest_is_side_effect(in->op) && tc_ir_dest_type(in).tag != TC_IRT_PTR)
            FAIL("[%d] op %s allocates into %%%u but does not type it as a pointer — the GC map "
                 "would not root it, and the object is collected while live",
                 i, tc_ir_op_name((int)in->op), (unsigned)in->dest);
    }
    /* every referenced label must have been defined somewhere */
    for (int i = 0; i < f->ncode; i++) {
        const tc_ir_instr *in = &f->code[i];
        if (in->op == TC_IROP_BR || in->op == TC_IROP_ISTC || in->op == TC_IROP_ISFC) {
            if (!ldef[in->label_true])  FAIL("[%d] branch true-target L%d never defined", i, in->label_true);
            if (!ldef[in->label_false]) FAIL("[%d] branch false-target L%d never defined", i, in->label_false);
        }
        if (in->op == TC_IROP_JMP && !ldef[in->imm]) FAIL("[%d] jmp target L%lld never defined", i, (long long)in->imm);
        if (in->op == TC_IROP_FOR_PREP && !ldef[in->label_false]) FAIL("[%d] for_prep end-target L%d never defined", i, in->label_false);
        if (in->op == TC_IROP_FOR_LOOP && !ldef[in->label_true])  FAIL("[%d] for_loop body-target L%d never defined", i, in->label_true);
    }
    /* the function must not fall off its end */
    if (f->ncode > 0) {
        const tc_ir_instr *last = &f->code[f->ncode - 1];
        if (!(last->op == TC_IROP_RET || last->op == TC_IROP_EXIT ||
              last->op == TC_IROP_JMP || last->op == TC_IROP_TAILREC || last->op == TC_IROP_THROW))
            FAIL("[last] function can fall off its end (last op %s)", tc_ir_op_name((int)last->op));
    }
    free(ldef); free(rdef);
    return 1;
}
#undef FAIL

/* ---- pass driver -------------------------------------------------------- */

static int validate_all(tc_ir_program *p, const char *when) {
    int bad = 0;
    for (int i = 0; i < p->nfuncs; i++) {
        char err[200];
        if (!tc_ir_validate(p->funcs[i], err, sizeof err)) {
            fprintf(stderr, "typec: IR VALIDATION FAILED (%s) in '%.*s': %s\n",
                    when, p->funcs[i]->namelen, p->funcs[i]->name, err);
            if (getenv("TYPEC_OPT_VERBOSE"))
                tc_ir_func_dump(p->funcs[i], stderr);
            p->funcs[i]->errors++;                     /* hard failure: build refuses to emit */
            bad++;
        }
    }
    return bad;
}

/* ---- constant evaluation (semantic, always on) --------------------------- */

/* Fold integer arithmetic over compile-time constants, propagating through single-definition
 * registers (`let mn: int = -9223372036854775807 - 1` then `mn / -1`). NOT an optimization and
 * not switchable: the reference evaluates constant integer expressions at compile time with
 * arbitrary precision and truncates the result to 64 bits, so `INT_MIN / -1` is INT_MIN and
 * `INT_MIN % -1` is 0 — while the same operation on runtime values traps by the machine. A
 * program's meaning must not depend on the optimization level, so this runs at every level
 * (layered iar_div_min_negone, iar_mod_edges, iarx_neg_div_edge, idmex_int_min_*,
 * idm_sdiv_min_neg_one_corner, shfx_shl_overflow_zero).
 * Rules: 64-bit two's-complement wrap for + - * and unary -; division by a constant zero is left
 * to the runtime; a shift takes the count's low six bits, as the engines do (`1u << 64u` is 1);
 * floats and comparisons are untouched. Every wrap is computed in the UNSIGNED domain (`0 - a`,
 * never `-(int64_t)a`): signed overflow is undefined in C, and INT_MIN is exactly the corner
 * this evaluator exists to pin.
 * Soundness: knowledge propagates only through registers with exactly ONE definition — and a
 * register defined at frame entry (param / upvalue, see tc_ir_func_npredef) already has one, so
 * a `mut` parameter written in one branch (or in a coroutine body, whose param slots are
 * re-delivered on every resume) is never treated as a constant. */
int tc_opt_consteval(tc_ir_op op, int is_signed, uint64_t a, uint64_t b, uint64_t *out) {
    switch (op) {
        case TC_IROP_ADD:  *out = a + b; return 1;
        case TC_IROP_SUB:  *out = a - b; return 1;
        case TC_IROP_MUL:  *out = a * b; return 1;
        case TC_IROP_NEG:  *out = (uint64_t)0 - a; return 1;
        case TC_IROP_BAND: *out = a & b; return 1;
        case TC_IROP_BOR:  *out = a | b; return 1;
        case TC_IROP_BXOR: *out = a ^ b; return 1;
        case TC_IROP_DIV:
            if (b == 0) return 0;                                    /* runtime's to report */
            if (is_signed) { if ((int64_t)b == -1) { *out = (uint64_t)0 - a; return 1; }   /* INT_MIN / -1 wraps to INT_MIN */
                             *out = (uint64_t)((int64_t)a / (int64_t)b); return 1; }
            *out = a / b; return 1;
        case TC_IROP_MOD:
            if (b == 0) return 0;
            if (is_signed) { if ((int64_t)b == -1) { *out = 0; return 1; }
                             *out = (uint64_t)((int64_t)a % (int64_t)b); return 1; }
            *out = a % b; return 1;
        case TC_IROP_SHL:
            *out = a << (b & 63); return 1;
        case TC_IROP_SHR:
            *out = is_signed ? (uint64_t)((int64_t)a >> (b & 63)) : a >> (b & 63);
            return 1;
        default: return 0;
    }
}

static void constfold_func(tc_ir_func *f) {
    int nv = (int)f->nregs;
    if (nv <= 0 || f->ncode <= 0) return;
    unsigned char *ndefs = calloc((size_t)nv, 1), *known = calloc((size_t)nv, 1);
    uint64_t *kval = calloc((size_t)nv, sizeof(uint64_t));
    #define CF_REG(r) ((r) != TC_VREG_NONE && (int)(r) < nv)
    #define CF_DEF(r) do { if (CF_REG(r) && ndefs[r] < 2) ndefs[r]++; } while (0)
    for (int i = 0; i < tc_ir_func_npredef(f) && i < nv; i++) ndefs[i] = 1;   /* defined at frame entry */
    for (int i = 0; i < f->ncode; i++) {                       /* definition counts: a register written once holds one value */
        tc_ir_instr *in = &f->code[i];
        CF_DEF(in->dest);
        for (int k = 0; k < in->ndests; k++) CF_DEF(in->dests[k]);
    }
    for (int i = 0; i < f->ncode; i++) {
        tc_ir_instr *in = &f->code[i];
        if (!CF_REG(in->dest) || !tc_ir_is_int(in->type)) continue;
        int single = ndefs[in->dest] == 1;
        uint64_t v; int folded = 0;
        switch (in->op) {
            case TC_IROP_CONST_INT: v = (uint64_t)in->imm; folded = 1; break;
            case TC_IROP_MOV:                                    /* a plain copy propagates knowledge (a null-bit copy does not) */
                if (in->imm == 0 && CF_REG(in->a) && known[in->a]) { v = kval[in->a]; folded = 1; }
                break;
            case TC_IROP_NEG:
                if (CF_REG(in->a) && known[in->a] && tc_opt_consteval(in->op, 1, kval[in->a], 0, &v)) folded = 2;
                break;
            case TC_IROP_ADD: case TC_IROP_SUB: case TC_IROP_MUL: case TC_IROP_DIV: case TC_IROP_MOD:
            case TC_IROP_SHL: case TC_IROP_SHR: case TC_IROP_BAND: case TC_IROP_BOR: case TC_IROP_BXOR:
                if (CF_REG(in->a) && CF_REG(in->b) && known[in->a] && known[in->b] &&
                    tc_opt_consteval(in->op, tc_ir_is_signed_int(in->type), kval[in->a], kval[in->b], &v)) folded = 2;
                break;
            default: break;
        }
        if (folded == 2) {                                        /* rewrite in place: same dest, same type */
            in->op = TC_IROP_CONST_INT; in->a = in->b = in->c = TC_VREG_NONE; in->imm = (int64_t)v;
        }
        if (folded && single) { known[in->dest] = 1; kval[in->dest] = v; }
    }
    #undef CF_DEF
    #undef CF_REG
    free(ndefs); free(known); free(kval);
}

typedef struct {
    const tc_ir_func *fn;
    int index;
} dce_name;

static int dce_name_order(const tc_ir_func *f, const char *name, int n) {
    int len = f->namelen < n ? f->namelen : n;
    int cmp = memcmp(f->name, name, (size_t)len);
    return cmp ? cmp : f->namelen - n;
}

static int dce_compare(const void *a, const void *b) {
    const tc_ir_func *x = ((const dce_name *)a)->fn;
    const tc_ir_func *y = ((const dce_name *)b)->fn;
    return dce_name_order(x, y->name, y->namelen);
}

static int dce_target(const tc_ir_instr *in) {
    switch (in->op) {
        case TC_IROP_CALL: case TC_IROP_TAILREC: case TC_IROP_FUNC_REF:
        case TC_IROP_CLASS_ALLOC:
            return 1;
        case TC_IROP_CORO_ALLOC: case TC_IROP_SPAWN:
            return in->a == TC_VREG_NONE;
        default:
            return 0;
    }
}

static int dce_lower_bound(const dce_name *names, int n, const char *key, int len) {
    int lo = 0, hi = n;
    while (lo < hi) {
        int mid = lo + (hi - lo) / 2;
        if (dce_name_order(names[mid].fn, key, len) < 0) lo = mid + 1;
        else hi = mid;
    }
    return lo;
}

static void prune_functions(tc_ir_program *p) {
    int n = p->nfuncs, entry = -1;
    if (n < 2 || p->nffi) return;
    for (int i = 0; i < n; i++) {
        const tc_ir_func *f = p->funcs[i];
        if (f->errors || !f->name || f->namelen <= 0) return;
        if (!f->is_entry) continue;
        if (entry >= 0) return;
        entry = i;
    }
    if (entry < 0) return;

    dce_name *names = malloc((size_t)n * sizeof *names);
    int *queue = malloc((size_t)n * sizeof *queue);
    unsigned char *live = calloc((size_t)n, 1);
    if (!names || !queue || !live) goto cleanup;
    for (int i = 0; i < n; i++) names[i] = (dce_name){ p->funcs[i], i };
    qsort(names, (size_t)n, sizeof *names, dce_compare);

    live[entry] = 1;
    queue[0] = entry;
    int count = 1;
    for (int i = 0; i < count; i++) {
        const tc_ir_func *f = p->funcs[queue[i]];
        for (int j = 0; j < f->ncode; j++) {
            const tc_ir_instr *in = &f->code[j];
            if (!dce_target(in)) continue;
            const char *key = in->name;
            int len = in->namelen;
            if (!key || len <= 0) goto cleanup;
            for (int k = dce_lower_bound(names, n, key, len); k < n; k++) {
                const tc_ir_func *g = names[k].fn;
                if (g->namelen < len || memcmp(g->name, key, (size_t)len)) break;
                if (in->op == TC_IROP_CLASS_ALLOC) {
                    if (g->namelen - len <= 1 || g->name[len] != '.') continue;
                } else if (g->namelen != len) break;
                int next = names[k].index;
                if (!live[next]) {
                    live[next] = 1;
                    queue[count++] = next;
                }
            }
        }
    }

    p->nfuncs = 0;
    for (int i = 0; i < n; i++) if (live[i]) p->funcs[p->nfuncs++] = p->funcs[i];
cleanup:
    free(live);
    free(queue);
    free(names);
}

int tc_opt_run(tc_ir_program *p) {
    opt_init();
    int bad = validate_all(p, "post-lowering");        /* baseline: the lowerer itself must be sound */
    /* Semantic constant evaluation — every opt level; it changes what the program MEANS, so it is
     * not a TYPEC_OPT pass. TYPEC_NO_CONSTEVAL=1 is a diagnosis-only escape hatch (a wrong VALUE
     * that vanishes with it points here, not at lowering). */
    if (!bad && !getenv("TYPEC_NO_CONSTEVAL")) {
        for (int i = 0; i < p->nfuncs; i++) constfold_func(p->funcs[i]);
        bad = validate_all(p, "after consteval");
    }
    {   /* TYPEC_DUMP_FN=<name>: dump one function's final IR to stderr (debug aid) */
        const char *dfn = getenv("TYPEC_DUMP_FN");
        if (dfn && *dfn)
            for (int i = 0; i < p->nfuncs; i++)
                if (p->funcs[i]->namelen == (int)strlen(dfn) &&
                    memcmp(p->funcs[i]->name, dfn, (size_t)p->funcs[i]->namelen) == 0)
                    tc_ir_func_dump(p->funcs[i], stderr);
    }
    if (!bad && tc_opt_enabled(TC_OPT_DCE)) {
        int before = p->nfuncs;
        prune_functions(p);
        if (p->nfuncs != before) bad = validate_all(p, "after function reachability");
        if (getenv("TYPEC_OPT_VERBOSE"))
            fprintf(stderr, "typec: opt: dce: retained %d of %d functions\n", p->nfuncs, before);
    }
    if (getenv("TYPEC_OPT_VERBOSE"))
        fprintf(stderr, "typec: opt: validated %d function(s), %d violation(s), passes:%s\n",
                p->nfuncs, bad, opt_mask_ ? "" : " (none)");
    return bad;
}
