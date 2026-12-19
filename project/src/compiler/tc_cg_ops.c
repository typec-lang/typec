/**
 * tc_cg_ops.c - Operators: arithmetic / comparison / bitwise / logical binaries and unaries, compound assignment
 * operators, `++`/`--`, casts (`as`, `as?`, `as!`) and `is`.
 */
#include "tc_cg.h"
#include <stddef.h>
#include "tc_chk.h"

/* the source text of an overloadable binary operator (for `fn +(…)` method dispatch) */
static const char *binop_name(tc_token_kind k, int *len) {
    *len = 1;
    switch ((int)k) {
        case TC_TOK_PLUS:    return "+";
        case TC_TOK_MINUS:   return "-";
        case TC_TOK_STAR:    return "*";
        case TC_TOK_SLASH:   return "/";
        case TC_TOK_PERCENT: return "%";
        case TC_TOK_LT:      return "<";
        case TC_TOK_GT:      return ">";
        case TC_TOK_LE:      *len = 2; return "<=";
        case TC_TOK_GE:      *len = 2; return ">=";
        case TC_TOK_AMP:     return "&";
        case TC_TOK_PIPE:    return "|";
        case TC_TOK_CARET:   return "^";
        case TC_TOK_SHL:     *len = 2; return "<<";
        case TC_OP_SHR:      *len = 2; return ">>";
        default: return NULL;
    }
}

/* compound-assignment token → the IR opcode of its base operator (`x op= y` ≡ `x = x op y`).
 * The bitwise and shift forms went missing from five copies of an inline ternary chain, so
 * `a &= 15u` materialised the 15, matched no case, and RETURNED — storing nothing at all
 * (layered corpus: the compound / bit / shf families). One table now, and an unknown token is
 * a hard error at the caller, never a silent no-op. */
tc_ir_op compound_binop(tc_token_kind op) {
    switch ((int)op) {
        case TC_TOK_PLUS_ASSIGN:    return TC_IROP_ADD;
        case TC_TOK_MINUS_ASSIGN:   return TC_IROP_SUB;
        case TC_TOK_STAR_ASSIGN:    return TC_IROP_MUL;
        case TC_TOK_SLASH_ASSIGN:   return TC_IROP_DIV;
        case TC_TOK_PERCENT_ASSIGN: return TC_IROP_MOD;
        case TC_TOK_AMP_ASSIGN:     return TC_IROP_BAND;
        case TC_TOK_PIPE_ASSIGN:    return TC_IROP_BOR;
        case TC_TOK_CARET_ASSIGN:   return TC_IROP_BXOR;
        case TC_TOK_SHL_ASSIGN:     return TC_IROP_SHL;
        case TC_TOK_SHR_ASSIGN:     return TC_IROP_SHR;
        default:                    return TC_IROP_KIND_COUNT;
    }
}

/* operator token → IR opcode (arithmetic / comparison / bitwise) */
static tc_ir_op binop(tc_token_kind op) {
    switch ((int)op) {
        case TC_TOK_PLUS:    return TC_IROP_ADD;
        case TC_TOK_MINUS:   return TC_IROP_SUB;
        case TC_TOK_STAR:    return TC_IROP_MUL;
        case TC_TOK_SLASH:   return TC_IROP_DIV;
        case TC_TOK_PERCENT: return TC_IROP_MOD;
        case TC_TOK_LT:      return TC_IROP_CMP_LT;
        case TC_TOK_GT:      return TC_IROP_CMP_GT;
        case TC_TOK_LE:      return TC_IROP_CMP_LE;
        case TC_TOK_GE:      return TC_IROP_CMP_GE;
        case TC_TOK_EQ:      return TC_IROP_CMP_EQ;
        case TC_TOK_NE:      return TC_IROP_CMP_NE;
        case TC_TOK_AMP:     return TC_IROP_BAND;
        case TC_TOK_PIPE:    return TC_IROP_BOR;
        case TC_TOK_CARET:   return TC_IROP_BXOR;
        case TC_TOK_SHL:     return TC_IROP_SHL;
        case TC_OP_SHR:      return TC_IROP_SHR;
        default:             return TC_IROP_KIND_COUNT;            /* unsupported */
    }
}

static int is_byte(tc_ir_type ty) { return ty.tag == TC_IRT_SCALAR && ty.u.scalar == TC_IRS_U8; }

/* `dest = v & 0xFF`, typed `ty`: a byte kept to 8 bits in its 64-bit register */
static void emit_byte_mask(cg_ctx *cg, tc_vreg dest, tc_vreg v, tc_ir_type ty) {
    tc_vreg mask = tc_ir_new_reg(cg->fn);
    tc_ir_instr *mc = tc_ir_emit(cg->fn, TC_IROP_CONST_INT); mc->dest = mask; mc->imm = 0xFF; mc->type = tc_ir_scalar_t(TC_IRS_I64);
    tc_ir_instr *ba = tc_ir_emit(cg->fn, TC_IROP_BAND); ba->dest = dest; ba->a = v; ba->b = mask; ba->type = ty;
}

/* the result `v` of `op` typed `ty`, reduced mod 256 when the type is byte and the op can carry past 8 bits */
tc_vreg byte_wrap(cg_ctx *cg, tc_vreg v, tc_ir_op op, tc_ir_type ty) {
    if (v == TC_VREG_NONE || !is_byte(ty)) return v;
    if (op != TC_IROP_ADD && op != TC_IROP_SUB && op != TC_IROP_MUL && op != TC_IROP_SHL) return v;
    tc_vreg d = tc_ir_new_reg(cg->fn);
    emit_byte_mask(cg, d, v, ty);
    return d;
}

/* the constant 1 of scalar type `ty` (1.0 for floats — an integer-bits 1 typed f64 is a denormal) */
static tc_vreg emit_unit(cg_ctx *cg, tc_ir_type ty) {
    tc_vreg u = tc_ir_new_reg(cg->fn);
    if (tc_ir_is_float(ty)) { tc_ir_instr *c = tc_ir_emit(cg->fn, TC_IROP_CONST_FLOAT); c->dest = u; c->fimm = 1.0; c->type = ty; }
    else { tc_ir_instr *c = tc_ir_emit(cg->fn, TC_IROP_CONST_INT); c->dest = u; c->imm = 1; c->type = ty; }
    return u;
}

/* `++x` / `--x` / `x++` / `x--` on any assignable target (local, field, array element, static
 * attr): rewritten as the compound assignment `x += 1` and lowered through THAT path, which already
 * evaluates the receiver/index once and stores through the right opcode. Its value is the NEW value;
 * the post forms hand back `new ∓ 1` (exact for every integer, wrapping included). Class receivers
 * with a `fn ++()` overload are dispatched by the callers before reaching here. The pre forms were
 * not lowered at all — `let a = ++i` bound an undefined register and failed IR validation (layered
 * iar_pre_increment, unmx_pre_inc_in_expr, unmx_compound_on_field, unmx_pre_dec_array_index). */
static tc_vreg lower_incdec(cg_ctx *cg, tc_expr *e, tc_expr *target, int is_inc, int is_pre) {
    tc_sem *tsem = expr_sem(cg, target);
    tc_ir_type ty = expr_irtype(cg, target);
    tc_expr *one = (tc_expr *)tc_arena_alloc(cg->arena, sizeof(tc_expr));
    memset(one, 0, sizeof(*one));
    one->kind = tc_ir_is_float(ty) ? TC_E_DOUBLE : TC_E_INT;
    one->tok.start = tc_ir_is_float(ty) ? "1.0" : "1"; one->tok.len = tc_ir_is_float(ty) ? 3 : 1;
    one->sem = tsem; one->line = e->line; one->col = e->col;
    tc_expr *asg = (tc_expr *)tc_arena_alloc(cg->arena, sizeof(tc_expr));
    memset(asg, 0, sizeof(*asg));
    asg->kind = TC_E_ASSIGN; asg->op = is_inc ? TC_TOK_PLUS_ASSIGN : TC_TOK_MINUS_ASSIGN;
    asg->a = target; asg->b = one; asg->sem = tsem; asg->line = e->line; asg->col = e->col;
    if (e->rstore) { asg->rmethod = e->rstore->rmethod; asg->targs = e->rstore->targs; asg->ntargs = e->rstore->ntargs; }
    tc_vreg nv = lower_expr(cg, asg);
    if (nv == TC_VREG_NONE || is_pre) return nv;
    tc_vreg unit = emit_unit(cg, ty);                           /* post: the value BEFORE the bump = new ∓ 1 (exact for every
                                                                 * integer, wrapping included) */
    tc_vreg old = tc_ir_new_reg(cg->fn);
    tc_ir_instr *back = tc_ir_emit(cg->fn, is_inc ? TC_IROP_SUB : TC_IROP_ADD);
    back->dest = old; back->a = nv; back->b = unit; back->type = ty; back->imm = tc_ir_is_signed_int(ty);
    return byte_wrap(cg, old, back->op, ty);
}

static tc_expr *expr_copy(cg_ctx *cg, const tc_expr *t) {
    tc_expr *m = (tc_expr *)tc_arena_alloc(cg->arena, sizeof(tc_expr));
    size_t at = offsetof(tc_expr, writes_local), past = at + sizeof m->writes_local;
    memcpy(m, t, at);
    memcpy((char *)m + past, (const char *)t + past, sizeof(tc_expr) - past);
    atomic_init(&m->writes_local, 0);
    return m;
}

/* One shape of `a <op> b`: an OPERATOR OVERLOAD — the operand is a class or a prototype'd struct whose body
 * declares `fn <op>(…)`, so the operator lowers to a static call of that method, or an interface
 * declaring it (virtual). `lv` is the left operand's register when the caller already holds it (a
 * compound assignment's loaded target, evaluated once), else TC_VREG_NONE. CG_UNHANDLED when the
 * left operand has no such operator. */
tc_vreg binary_operator_on(cg_ctx *cg, tc_expr *e, tc_vreg lv) {
    int opl = 0; const char *opn = binop_name(e->op, &opl);
    int onl = 0; const char *onm = NULL;
    const tc_method *pick = opn ? repick_operator_overload(cg, e, expr_sem(cg, e->a), expr_sem(cg, e->b), opn, opl) : NULL;
    if (pick && pick != (const tc_method *)e->rmethod) { e = expr_copy(cg, e); e->rmethod = (tc_method *)pick; }
    int okind = opn ? op_dispatch(cg, e, expr_sem(cg, e->a), opn, opl, 1, &onm, &onl) : 0;
    if (!okind) return CG_UNHANDLED;
    const tc_method *om = (const tc_method *)e->rmethod;    /* `v + 2` with `fn +(o: f64)`: the literal adapts to the overload's param */
    tc_sem *ps = om && om->nparams == 1 && om->params[0].type ? cg_decl_type(cg, om->lexical_owner, om->params[0].type) : NULL;
    if (!ps) ps = operator_param_sem(cg, e, expr_sem(cg, e->a), opn, opl, 1, 0);
    if (lv == TC_VREG_NONE) lv = lower_expr(cg, e->a);
    tc_vreg rv = lower_expr_as(cg, e->b, ps);
    if (lv == TC_VREG_NONE || rv == TC_VREG_NONE) return TC_VREG_NONE;
    tc_vreg *args = (tc_vreg *)tc_arena_alloc(cg->arena, sizeof(tc_vreg) * 2);
    args[0] = lv; args[1] = rv;
    return op_call_result(cg, emit_op_call(cg, e, expr_sem(cg, e->a), okind, onm, onl, opn, opl, args, 2, expr_irtype(cg, e)), e);
}

static tc_vreg binary_operator_method(cg_ctx *cg, tc_expr *e) { return binary_operator_on(cg, e, TC_VREG_NONE); }

/* One shape of `a <op> b`: `a ?? b` — evaluate `b` only when `a` is null, and give the result the
 * non-null type (the null bit is cleared on the `a` path, not inherited). */
static tc_vreg binary_coalesce(cg_ctx *cg, tc_expr *e) {
    tc_ir_func *f = cg->fn;
    if (e->op == TC_TOK_COALESCE) {                         /* `a ?? b` — evaluate b only when a is null */
        tc_vreg av = lower_expr(cg, e->a);
        if (av == TC_VREG_NONE) return TC_VREG_NONE;
        tc_sem *left = expr_sem(cg, e->a);
        if (left) switch (left->kind) {
            case TCS_INT: case TCS_UINT: case TCS_BYTE: case TCS_F32: case TCS_F64:
            case TCS_BOOL: case TCS_STRING: case TCS_ARRAY: case TCS_TUPLE:
            case TCS_FUNCTION: case TCS_STRUCT: case TCS_NOMINAL: case TCS_JOIN:
                return av;
            default: break;
        }
        tc_vreg isn = emit_null_test(cg, av, expr_irtype(cg, e->a));
        tc_ir_type rty = expr_irtype(cg, e);
        tc_sem *want = expr_sem(cg, e);
        int clr = rty.tag != TC_IRT_PTR && !sem_scalar_nullable(want);   /* non-nullable scalar result ⇒ no stale bit */
        tc_vreg res = tc_ir_new_reg(f);
        int Lb = tc_ir_new_label(f), La = tc_ir_new_label(f), Lend = tc_ir_new_label(f);
        emit_br(cg, isn, Lb, La);
        emit_label(cg, Lb);                                 /* a is null → take b */
        tc_vreg bv = lower_expr_as(cg, e->b, want);        /* `a ?? null` into an `int?`: a BNT null (layered nullables_edge_coalesce_rhs_null) */
        if (bv != TC_VREG_NONE) emit_mov_into(cg, res, bv, rty, want);   /* THE copy-into-slot rule: the bit comes from b's REGISTER
                                                                          * (`?? do { return null }` is typed `null`, its register is marked) */
        if (clr) tc_ir_emit(f, TC_IROP_CLEAR_NULL)->dest = res;
        emit_jmp(cg, Lend);
        emit_label(cg, La);                                 /* a is non-null → take a */
        emit_mov_into(cg, res, av, rty, want);              /* a's bit is clear here; a nullable result still carries the bit */
        if (clr) tc_ir_emit(f, TC_IROP_CLEAR_NULL)->dest = res;
        emit_label(cg, Lend);
        return res;
    }
    return CG_UNHANDLED;
}

/* One shape of `a <op> b`: `x == null` / `x != null` — a REPRESENTATION test (IS_NULL on the null bit or a
 * pointer compare), never a value comparison, for every nullable representation. */
static tc_vreg binary_null_compare(cg_ctx *cg, tc_expr *e) {
    tc_ir_func *f = cg->fn;
    if (e->op == TC_TOK_EQ || e->op == TC_TOK_NE) {         /* scalar-nullable `== null` / `!= null` → IS_NULL */
        tc_expr *other = e->a && e->a->kind == TC_E_NULL ? e->b : (e->b && e->b->kind == TC_E_NULL ? e->a : NULL);
        if (other && sem_scalar_nullable(expr_sem(cg, other))) {
            tc_vreg v = lower_expr(cg, other);
            if (v == TC_VREG_NONE) return TC_VREG_NONE;
            tc_vreg d = tc_ir_new_reg(f);
            tc_ir_instr *isn = tc_ir_emit(f, TC_IROP_IS_NULL); isn->dest = d; isn->a = v; isn->type = tc_ir_scalar_t(TC_IRS_BOOL);
            f->has_bnt = 1;
            if (e->op == TC_TOK_NE) {                       /* != null → !is_null */
                tc_vreg n = tc_ir_new_reg(f);
                tc_ir_instr *no = tc_ir_emit(f, TC_IROP_NOT); no->dest = n; no->a = d; no->type = tc_ir_scalar_t(TC_IRS_BOOL);
                return n;
            }
            return d;
        }
        /* Flow proved it present. A scalar read this way has no null bit to test, and 0 is not null. */
        if (other && other->kind != TC_E_NULL && tc_codegen_irtype(expr_sem(cg, other)).tag == TC_IRT_SCALAR &&
            expr_sem(cg, other)->kind != TCS_NULL) {
            lower_expr(cg, other);
            tc_vreg d = tc_ir_new_reg(f);
            tc_ir_instr *c = tc_ir_emit(f, TC_IROP_CONST_INT); c->dest = d; c->imm = e->op == TC_TOK_NE; c->type = tc_ir_scalar_t(TC_IRS_BOOL);
            return d;
        }
        /* A nullable scalar compared against a VALUE (not the `null` literal) must test
         * the null bit FIRST. Null is stored as 0 and so is `false`/`0`/`0.0`, so a
         * plain integer compare reported `null == false` as TRUE — three-valued logic
         * built on `if current == false` could never reach its "unknown" case
         * (stress: nul_012_optional_accumulate).
         *
         * This is not a new rule: typec's lowering tests the null bit FIRST, so the
         * [null == 0] conflation does not exist here — that is why typec ACCEPTS
         * `if count` on an `int?` where the reference rejects it. Equality had simply
         * never been brought in line, so the reference agreeing with the old behaviour
         * is not evidence.
         *
         *   one side nullable   →  present AND values equal
         *   both sides nullable →  both null, or both present with equal values */
        int an = sem_scalar_nullable(expr_sem(cg, e->a));
        int bn = sem_scalar_nullable(expr_sem(cg, e->b));
        if (an || bn) {
            tc_vreg va = lower_expr(cg, e->a), vb = lower_expr(cg, e->b);
            if (va == TC_VREG_NONE || vb == TC_VREG_NONE) return TC_VREG_NONE;
            tc_ir_type bt = tc_ir_scalar_t(TC_IRS_BOOL);
            tc_ir_type oty = expr_irtype(cg, an ? e->a : e->b);
            va = coerce_scalar(cg, va, expr_irtype(cg, e->a), oty);
            vb = coerce_scalar(cg, vb, expr_irtype(cg, e->b), oty);
            /* IS_NULL yields a real 0/1 value, so AND/OR/NOT over those is fine — but a
             * COMPARISON feeds a branch (the emitter fuses CMP+BR), so `ve` is only ever
             * used as a branch condition here, never as a value. Getting that wrong made
             * a present ZERO compare unequal to 0 while non-zero values worked. */
            tc_vreg na = TC_VREG_NONE, nb2 = TC_VREG_NONE;
            if (an) { na = tc_ir_new_reg(f); tc_ir_instr *i1 = tc_ir_emit(f, TC_IROP_IS_NULL);
                      i1->dest = na; i1->a = va; i1->type = bt; }
            if (bn) { nb2 = tc_ir_new_reg(f); tc_ir_instr *i2 = tc_ir_emit(f, TC_IROP_IS_NULL);
                      i2->dest = nb2; i2->a = vb; i2->type = bt; }
            f->has_bnt = 1;
            int Lcmp = tc_ir_new_label(f), Ltrue = tc_ir_new_label(f),
                Lfalse = tc_ir_new_label(f), Lend = tc_ir_new_label(f),
                Lcmp_b = tc_ir_new_label(f);
            if (an && bn) {
                /* Branch on the two null tests DIRECTLY. Deriving `both = na AND nb2`
                 * and then reading `na` again for `any` let the AND's destination be
                 * allocated over `na`, so the second read saw the wrong value —
                 * the same clobbering that broke the comparison ordering above. */
                int Lbnull = tc_ir_new_label(f);
                emit_br(cg, na, Lbnull, Lcmp_b);              /* a null? */
                emit_label(cg, Lbnull);
                emit_br(cg, nb2, Ltrue, Lfalse);              /* both null -> equal; only a -> not */
                emit_label(cg, Lcmp_b);
                emit_br(cg, nb2, Lfalse, Lcmp);               /* only b null -> not; neither -> compare */
            } else {
                emit_br(cg, an ? na : nb2, Lfalse, Lcmp);     /* null on one side -> not equal */
            }
            emit_label(cg, Lcmp);
            tc_vreg ve = tc_ir_new_reg(f);
            { tc_ir_instr *c = tc_ir_emit(f, TC_IROP_CMP_EQ); c->dest = ve; c->a = va; c->b = vb;
              c->type = oty; c->imm = tc_ir_is_signed_int(oty); }
            emit_br(cg, ve, Ltrue, Lfalse);
            tc_vreg res = tc_ir_new_reg(f);
            int want = (e->op == TC_TOK_EQ) ? 1 : 0;
            emit_label(cg, Ltrue);
            { tc_ir_instr *m = tc_ir_emit(f, TC_IROP_CONST_INT); m->dest = res; m->imm = want; m->type = bt; }
            emit_jmp(cg, Lend);
            emit_label(cg, Lfalse);
            { tc_ir_instr *m = tc_ir_emit(f, TC_IROP_CONST_INT); m->dest = res; m->imm = !want; m->type = bt; }
            emit_label(cg, Lend);
            cg_mark_b01(cg, res);
            return res;
        }
    }
    return CG_UNHANDLED;
}

/* One shape of `a <op> b`: `&&` / `||` — short-circuit control flow with a merged 0/1 result. */
static tc_vreg binary_logical(cg_ctx *cg, tc_expr *e) {
    tc_ir_func *f = cg->fn;
    if (e->op == TC_TOK_ANDAND || e->op == TC_TOK_OROR) {
        /* BOOL-OUT typing, TRUTHY-ENCODED lowering (user clarification on 2026-07-23g):
         * the register may carry the deciding operand's RAW bits (ISTC/ISFC — LuaJIT);
         * bool_norm2() materializes 0/1 at observation boundaries only. Raw copies are
         * limited to bit-faithful falsy encodings: int/bool/pointer (falsy ⇔ bits 0).
         * A truthy DECIDER is raw-safe for any type (it passed the nonzero value test);
         * float RHS (-0.0) and nullable-scalar RHS (garbage under null) normalize. */
        int is_or = e->op == TC_TOK_OROR;
        if (cg_cond_fixed(cg, e->a) == is_or) {
            if (!ast_pure(e->a)) lower_expr(cg, e->a);
            return const_bool(cg, is_or);
        }
        tc_ir_type bt = tc_ir_scalar_t(TC_IRS_BOOL);
        tc_vreg res = tc_ir_new_reg(f);
        tc_sem *asem = expr_sem(cg, e->a);
        tc_ir_type aty = expr_irtype(cg, e->a);
        int a_snull2 = sem_scalar_nullable(asem);
        int a_int = aty.tag == TC_IRT_SCALAR && !tc_ir_is_float(aty) && !a_snull2;
        int a_ptr = aty.tag == TC_IRT_PTR;
        tc_vreg ra = lower_expr(cg, e->a);
        if (ra == TC_VREG_NONE) return TC_VREG_NONE;
        int Lrhs = tc_ir_new_label(f), Lend = tc_ir_new_label(f);
        int raw_used = 0;
        if (a_int) {                                      /* fused test-and-copy (falsy int = bits 0) */
            tc_ir_instr *in = tc_ir_emit(f, is_or ? TC_IROP_ISTC : TC_IROP_ISFC);
            in->dest = res; in->a = ra; in->label_true = Lend; in->label_false = Lrhs; in->type = bt;
            raw_used = 1;
        } else {
            int Lcopy = tc_ir_new_label(f);
            truthy_reg_br(cg, ra, asem, aty,
                          is_or ? Lcopy : Lrhs,           /* ||: truthy a decides */
                          is_or ? Lrhs : Lcopy);          /* &&: falsy a decides */
            emit_label(cg, Lcopy);
            if (is_or || a_ptr) {                         /* truthy decider (any type) or falsy ptr (null=0) */
                tc_ir_instr *mv = tc_ir_emit(f, TC_IROP_MOV); mv->dest = res; mv->a = ra; mv->type = bt;
                raw_used = 1;
            } else {                                      /* falsy float/nullable-scalar: bits unreliable */
                tc_ir_instr *c0 = tc_ir_emit(f, TC_IROP_CONST_BOOL); c0->dest = res; c0->imm = 0; c0->type = bt;
            }
            emit_jmp(cg, Lend);
        }
        emit_label(cg, Lrhs);
        tc_sem *bsem = expr_sem(cg, e->b);
        tc_ir_type bty = expr_irtype(cg, e->b);
        tc_vreg rb = lower_expr(cg, e->b);
        if (rb != TC_VREG_NONE) {
            int b_snull2 = sem_scalar_nullable(bsem);
            int b_bitfaithful = (bty.tag == TC_IRT_PTR) ||
                                (bty.tag == TC_IRT_SCALAR && !tc_ir_is_float(bty) && !b_snull2);
            if (b_bitfaithful) {                          /* falsy RHS ⇒ bits 0 ⇒ raw copy is exact */
                tc_ir_instr *mv = tc_ir_emit(f, TC_IROP_MOV); mv->dest = res; mv->a = rb; mv->type = bt;
                raw_used = 1;
            } else {                                      /* float (-0.0) / nullable-scalar RHS: normalize */
                int Lt = tc_ir_new_label(f), Lf = tc_ir_new_label(f);
                truthy_reg_br(cg, rb, bsem, bty, Lt, Lf);
                emit_label(cg, Lt);
                tc_ir_instr *c1 = tc_ir_emit(f, TC_IROP_CONST_BOOL); c1->dest = res; c1->imm = 1; c1->type = bt;
                emit_jmp(cg, Lend);
                emit_label(cg, Lf);
                tc_ir_instr *c0 = tc_ir_emit(f, TC_IROP_CONST_BOOL); c0->dest = res; c0->imm = 0; c0->type = bt;
            }
        }
        emit_label(cg, Lend);
        if (!raw_used) cg_mark_b01(cg, res);   /* every path wrote CONST_BOOL → provably 0/1 */
        return res;
    }
    return CG_UNHANDLED;
}

/* One shape of `a <op> b`: `+` where either side is a string — STR_CAT (the other side is stringified). */
/* `lv` is the left operand's register when the caller already holds it (a compound assignment's
 * loaded target), else TC_VREG_NONE. */
tc_vreg string_concat_on(cg_ctx *cg, tc_expr *e, tc_vreg lv) {
    tc_ir_func *f = cg->fn;
    if (e->op == TC_TOK_PLUS) {                            /* string concatenation → STR_CAT_*_R */
        tc_ir_type rty = expr_irtype(cg, e), lty = expr_irtype(cg, e->a);
        /* the LHS decides: inside a generic body `a + b` under `T || (T + T) -> T` carries no
         * concrete result sem, but the substituted operand is a string — an integer ADD over
         * two string pointers crashed the VM (layered gfn_add_string, gcl_pair_same_type_sum) */
        if ((rty.tag == TC_IRT_PTR && rty.u.ptr == TC_IRP_STRING) || (lty.tag == TC_IRT_PTR && lty.u.ptr == TC_IRP_STRING)) {
            rty = tc_ir_ptr_t(TC_IRP_STRING);
            tc_vreg lhs = lv != TC_VREG_NONE ? lv : lower_expr(cg, e->a), rhs = lower_expr(cg, e->b);
            if (lhs == TC_VREG_NONE || rhs == TC_VREG_NONE) return TC_VREG_NONE;
            /* STR_CAT's variant describes the RHS, so the opcode assumes the LHS already IS a
             * string — but this branch fires when EITHER side is one. `42i + " items"` therefore
             * handed the integer 42 over as the string pointer and the VM dereferenced it:
             * SIGSEGV, on a two-line program both compilers type-check and the reference runs
             * clean. Stringify the left operand first; it is identity when already a string, so
             * the ordinary `"count: " + 42i` direction is untouched. */
            lhs = stringify_scalar(cg, lhs, lty);
            tc_ir_type rt2 = expr_irtype(cg, e->b);        /* rhs-type variant: S/I/U/F/D/PTR */
            if (rt2.tag == TC_IRT_SCALAR && rt2.u.scalar == TC_IRS_BOOL) { rhs = bool_to_string(cg, rhs); rt2 = tc_ir_ptr_t(TC_IRP_STRING); }
            int variant = (rt2.tag == TC_IRT_PTR && rt2.u.ptr == TC_IRP_STRING) ? 0
                        : (rt2.tag == TC_IRT_SCALAR && (rt2.u.scalar == TC_IRS_I64 || rt2.u.scalar == TC_IRS_I8)) ? 1
                        : (rt2.tag == TC_IRT_SCALAR && (rt2.u.scalar == TC_IRS_U64 || rt2.u.scalar == TC_IRS_U8)) ? 2
                        : (rt2.tag == TC_IRT_SCALAR && rt2.u.scalar == TC_IRS_F32) ? 3
                        : (rt2.tag == TC_IRT_SCALAR && rt2.u.scalar == TC_IRS_F64) ? 4 : 5;
            tc_vreg d = tc_ir_new_reg(f);
            tc_ir_instr *in = tc_ir_emit(f, TC_IROP_STR_CAT); in->dest = d; in->a = lhs; in->b = rhs; in->imm = variant; in->type = rty;
            return d;
        }
    }
    return CG_UNHANDLED;
}

static tc_vreg binary_string_concat(cg_ctx *cg, tc_expr *e) { return string_concat_on(cg, e, TC_VREG_NONE);
}

/* `TC_E_BINARY` */
tc_vreg lower_e_binary(cg_ctx *cg, tc_expr *e) {
    tc_ir_func *f = cg->fn;
    { tc_vreg r = binary_operator_method(cg, e); if (r != CG_UNHANDLED) return r; }
    { tc_vreg r = binary_coalesce(cg, e); if (r != CG_UNHANDLED) return r; }
    { tc_vreg r = binary_null_compare(cg, e); if (r != CG_UNHANDLED) return r; }
    { tc_vreg r = binary_logical(cg, e); if (r != CG_UNHANDLED) return r; }
    { tc_vreg r = binary_string_concat(cg, e); if (r != CG_UNHANDLED) return r; }
    tc_ir_op op = binop(e->op);
    if (op == TC_IROP_KIND_COUNT) return TC_VREG_NONE;
    tc_vreg a = lower_expr(cg, e->a), b = lower_expr(cg, e->b);
    if (a == TC_VREG_NONE || b == TC_VREG_NONE) return TC_VREG_NONE;
    if ((op == TC_IROP_CMP_EQ || op == TC_IROP_CMP_NE) &&
        !(e->a && e->a->kind == TC_E_NULL) && !(e->b && e->b->kind == TC_E_NULL)) {
        tc_ir_type ta = expr_irtype(cg, e->a), tb = expr_irtype(cg, e->b);
        if (ta.tag == TC_IRT_PTR && ta.u.ptr == TC_IRP_FFI && tb.tag == TC_IRT_PTR && tb.u.ptr == TC_IRP_FFI) {
            tc_ir_type bt = tc_ir_scalar_t(TC_IRS_BOOL);
            tc_vreg d = tc_ir_new_reg(f);
            tc_ir_instr *pe = tc_ir_emit(f, TC_IROP_PTR_EQ); pe->dest = d; pe->a = a; pe->b = b; pe->type = bt;
            cg_mark_b01(cg, d);
            if (op == TC_IROP_CMP_EQ) return d;
            tc_vreg n = tc_ir_new_reg(f);
            tc_ir_instr *no = tc_ir_emit(f, TC_IROP_NOT); no->dest = n; no->a = d; no->type = bt;
            cg_mark_b01(cg, n);
            return n;
        }
    }
    if (op == TC_IROP_CMP_EQ || op == TC_IROP_CMP_NE) {   /* bool equality observes the bit pattern */
        a = bool_norm2(cg, a, expr_irtype(cg, e->a));
        b = bool_norm2(cg, b, expr_irtype(cg, e->b));
    }
    int mark_cmp01 = op >= TC_IROP_CMP_LT && op <= TC_IROP_CMP_NE;
    int is_cmp = op >= TC_IROP_CMP_LT && op <= TC_IROP_CMP_NE;
    tc_ir_type rt = expr_irtype(cg, e), at = expr_irtype(cg, e->a), bt = expr_irtype(cg, e->b);
    {   /* an unsuffixed literal takes the other operand's type */
        tc_ir_type opt = at;
        if (is_cmp) {
            if (is_int_literal(e->a) || (is_float_literal(e->a) && !is_int_literal(e->b))) opt = bt;
        } else if (rt.tag == TC_IRT_SCALAR) opt = rt;
        a = coerce_scalar(cg, a, at, opt);
        b = coerce_scalar(cg, b, bt, opt);
        if (is_cmp) at = opt;
    }
    tc_vreg d = tc_ir_new_reg(f);
    tc_ir_instr *in = tc_ir_emit(f, op);
    in->dest = d; in->a = a; in->b = b;
    /* compares carry the operand type (for opcode selection); arithmetic uses the result
     * scalar when concrete, else the (substituted) operand type — needed under monomorphization,
     * where a generic `a+b`'s result sem is unresolved (`any`) but the operands are concrete. */
    in->type = is_cmp ? at : (rt.tag == TC_IRT_SCALAR ? rt : at);
    if (is_cmp && ((e->a && e->a->kind == TC_E_NULL) || (e->b && e->b->kind == TC_E_NULL)) &&
        in->type.tag == TC_IRT_PTR)
        in->type = tc_ir_scalar_t(TC_IRS_U64);            /* null tests are pointer IDENTITY (never EQ_S) */
    in->imm = tc_ir_is_signed_int(in->type);              /* signedness for div/mod/shr */
    if (mark_cmp01 || is_cmp) cg_mark_b01(cg, d);         /* comparisons produce exact 0/1 */
    return is_cmp ? d : byte_wrap(cg, d, op, in->type);
}

static is_answer lowered_is_answer(cg_ctx *cg, tc_expr *e) {
    tc_sem *tt = e->type ? tc_lower_type_scoped(cg->cc->sem, cg_scope(cg), e->type) : NULL;
    if (tt && cg->ngbinds > 0) tt = tc_subst(cg->cc->sem, tt, cg->gbinds, cg->ngbinds);
    return is_answer_of(cg->cc, expr_sem(cg, e->a), tt);
}

/* The answer of a condition its `is` tests decide for this instance: 1, 0, or -1 when it runs. */
int cg_cond_fixed(cg_ctx *cg, tc_expr *e) {
    if (!e) return -1;
    if (e->kind == TC_E_IS) {
        is_answer a = lowered_is_answer(cg, e);
        return a == IS_ALWAYS ? 1 : a == IS_NEVER ? 0 : -1;
    }
    if (e->kind == TC_E_UNARY && e->op == TC_TOK_BANG && !e->rmethod) {
        int a = cg_cond_fixed(cg, e->a);
        return a < 0 ? -1 : !a;
    }
    if (e->kind == TC_E_BINARY && (e->op == TC_TOK_ANDAND || e->op == TC_TOK_OROR)) {
        int stop = e->op == TC_TOK_OROR;
        int a = cg_cond_fixed(cg, e->a), b = cg_cond_fixed(cg, e->b);
        if (a == stop || b == stop) return stop;
        return a < 0 || b < 0 ? -1 : !stop;
    }
    return -1;
}

static tc_decl *strenum_decl_of(tc_sem *t) {
    if (t && t->kind == TCS_NULLABLE) t = t->elem;
    tc_decl *d = t && t->kind == TCS_NOMINAL ? (tc_decl *)t->decl : NULL;
    return d && d->kind == TC_D_TYPE && d->aliased && d->aliased->kind == TC_T_STRENUM ? d : NULL;
}

/* Jump to `Lmatch` when the string `v` is a member of the union; fall through when it is not. */
static void emit_strenum_branch(cg_ctx *cg, tc_vreg v, const tc_type *se, int Lmatch) {
    tc_ir_func *f = cg->fn;
    tc_ir_type sty = tc_ir_ptr_t(TC_IRP_STRING);
    for (int i = 0; i < se->nsenum; i++) {
        tc_vreg mc = tc_ir_new_reg(f);
        const char *mtxt = se->senum[i]; int mtl = se->senumlens[i];
        if (mtl >= 2 && mtxt[0] == '"') { mtxt++; mtl -= 2; }   /* parser keeps the quotes */
        tc_ir_instr *sc = tc_ir_emit(f, TC_IROP_STR_CONST);
        sc->dest = mc; sc->name = mtxt; sc->namelen = mtl; sc->type = sty;
        tc_vreg eqr = tc_ir_new_reg(f);
        tc_ir_instr *eq = tc_ir_emit(f, TC_IROP_CMP_EQ); eq->dest = eqr; eq->a = v; eq->b = mc; eq->type = sty;
        int Ln = tc_ir_new_label(f);
        emit_br(cg, eqr, Lmatch, Ln);
        emit_label(cg, Ln);
    }
}

static tc_vreg emit_strenum_test(cg_ctx *cg, tc_vreg v, tc_ir_type vt, tc_sem *src, const tc_type *se) {
    tc_ir_func *f = cg->fn;
    tc_vreg d = tc_ir_new_reg(f);
    int Lyes = tc_ir_new_label(f), Lno = tc_ir_new_label(f), Lend = tc_ir_new_label(f);
    if (src && src->kind == TCS_NULLABLE) {
        int Lnn = tc_ir_new_label(f);
        emit_br(cg, emit_null_test(cg, v, vt), Lno, Lnn);
        emit_label(cg, Lnn);
    }
    emit_strenum_branch(cg, v, se, Lyes);
    emit_label(cg, Lno);
    tc_ir_instr *c0 = tc_ir_emit(f, TC_IROP_CONST_BOOL); c0->dest = d; c0->imm = 0; c0->type = tc_ir_scalar_t(TC_IRS_BOOL);
    emit_jmp(cg, Lend);
    emit_label(cg, Lyes);
    tc_ir_instr *c1 = tc_ir_emit(f, TC_IROP_CONST_BOOL); c1->dest = d; c1->imm = 1; c1->type = tc_ir_scalar_t(TC_IRS_BOOL);
    emit_label(cg, Lend);
    cg_mark_b01(cg, d);
    return d;
}

/* `TC_E_IS`: `x is T`, answered here when the operand's type decides it */
tc_vreg lower_e_is(cg_ctx *cg, tc_expr *e) {
    tc_vreg v = lower_expr(cg, e->a);
    if (v == TC_VREG_NONE) return TC_VREG_NONE;
    tc_ir_type vt = expr_irtype(cg, e->a);
    tc_sem *tt = e->type ? tc_lower_type_scoped(cg->cc->sem, cg_scope(cg), e->type) : NULL;
    if (tt && tt->kind == TCS_NULL) return emit_null_test(cg, v, vt);      /* `x is null` */
    is_answer ans = lowered_is_answer(cg, e);
    if (ans == IS_ALWAYS || ans == IS_NEVER) {
        tc_vreg d = tc_ir_new_reg(cg->fn);
        tc_ir_instr *c = tc_ir_emit(cg->fn, TC_IROP_CONST_BOOL);
        c->dest = d; c->imm = ans == IS_ALWAYS; c->type = tc_ir_scalar_t(TC_IRS_BOOL);
        cg_mark_b01(cg, d);
        return d;
    }
    if (ans == IS_UNLESS_NULL) {
        tc_vreg isn = emit_null_test(cg, v, vt), d = tc_ir_new_reg(cg->fn);
        tc_ir_instr *in = tc_ir_emit(cg->fn, TC_IROP_NOT);
        in->dest = d; in->a = isn; in->type = tc_ir_scalar_t(TC_IRS_BOOL);
        cg_mark_b01(cg, d);
        return d;
    }
    tc_sem *tsub = cg->ngbinds > 0 ? tc_subst(cg->cc->sem, tt, cg->gbinds, cg->ngbinds) : tt;
    tc_decl *sd = strenum_decl_of(tsub);
    if (sd) return emit_strenum_test(cg, v, vt, expr_sem(cg, e->a), sd->aliased);
    int invl = 0;
    const tc_type *ivt = variant_type_of_n(expr_sem(cg, e->a), &invl);     /* `x is V.Ctor` → tag check */
    if (ivt && e->type && e->type->kind == TC_T_NAME) {
        const char *cn = e->type->name; int cl = e->type->namelen;
        for (int k = cl - 1; k >= 0; k--) if (cn[k] == '.') { cn += k + 1; cl -= k + 1; break; }   /* `ns.V.Ctor`: the last segment */
        int ci = variant_ctor_index(ivt, cn, cl, NULL);
        if (ci >= 0) return emit_ctor_tag_eq(cg, v, vt, invl, cg_ctor_tag(cg, ivt, ci));   /* null → false, never a tag load */
    }
    if (vt.tag == TC_IRT_PTR && (vt.u.ptr == TC_IRP_CLASS || vt.u.ptr == TC_IRP_INTERFACE))   /* `x is Class` / `x is Iface` */
        return emit_type_test(cg, v, expr_sem(cg, e->a), e->type);
    tc_diag_print(TC_RULE_TCE900, "internal: no lowering for 'is' on a value of this type (in '%.*s')\n",
            cg->fn ? cg->fn->namelen : 0, cg->fn ? cg->fn->name : "");
    cg->fn->errors++;
    return TC_VREG_NONE;
}


/* A synthetic identifier bound to a register already lowered, so an expression is rebuilt around a
 * value evaluated once (`x++` with a custom operator: the operand's base, its index, the result). */
static tc_expr *reg_ident(cg_ctx *cg, tc_vreg r, tc_sem *sem, tc_expr *like) {
    char *nm = (char *)tc_arena_alloc(cg->arena, 16);
    int nl = snprintf(nm, 16, "$r%d", (int)r);
    tc_expr *id = (tc_expr *)tc_arena_alloc(cg->arena, sizeof(tc_expr));
    memset(id, 0, sizeof *id);
    id->kind = TC_E_IDENT; id->name = nm; id->namelen = nl; id->sem = sem; id->line = like->line; id->col = like->col;
    cg_bind(cg, nm, nl, r);
    return id;
}

/* `x++` / `++x` with a custom operator, or (`okind` 0) the built-in step of a number: the operand is
 * evaluated once, the result is stored back into it, and the value is the one before (post) or after
 * (pre) the step. */
static tc_vreg step_operator(cg_ctx *cg, tc_expr *e, int okind, const char *onm, int onl, const char *opn, int is_pre) {
    tc_expr *t = e->a;
    if (t->kind == TC_E_MEMBER && t->a && t->a->kind != TC_E_IDENT && t->a->kind != TC_E_THIS) {
        tc_vreg bv = lower_expr(cg, t->a);
        if (bv == TC_VREG_NONE) return TC_VREG_NONE;
        tc_expr *m = expr_copy(cg, t);
        m->a = reg_ident(cg, bv, expr_sem(cg, t->a), t->a); t = m;
    } else if (t->kind == TC_E_INDEX && t->a && t->nlist >= 1 && expr_sem(cg, t->a)) {
        tc_sem *rsem = expr_sem(cg, t->a);
        int rev = t->rmethod && tc_method_answers_to((const tc_method *)t->rmethod, "[-]", 3);
        tc_vreg bv = lower_expr(cg, t->a);
        if (bv == TC_VREG_NONE) return TC_VREG_NONE;
        tc_expr *m = expr_copy(cg, t);
        m->a = reg_ident(cg, bv, rsem, t->a);
        m->list = (tc_expr **)tc_arena_alloc(cg->arena, sizeof(tc_expr *) * (size_t)t->nlist);
        for (int i = 0; i < t->nlist; i++) {
            tc_expr *ix = rev ? t->list[i]->a : t->list[i];
            tc_sem *ps = t->rmethod ? operator_param_sem(cg, t, rsem, rev ? "[-]" : "[]", rev ? 3 : 2, t->nlist, i) : NULL;
            tc_vreg iv = lower_expr_as(cg, ix, ps);
            if (iv == TC_VREG_NONE) return TC_VREG_NONE;
            m->list[i] = reg_ident(cg, iv, ps ? ps : expr_sem(cg, ix), ix);
            if (rev) { tc_expr *u = expr_copy(cg, t->list[i]); u->a = m->list[i]; m->list[i] = u; }
        }
        t = m;
    }
    tc_vreg cur = lower_expr(cg, t);
    if (cur == TC_VREG_NONE) return TC_VREG_NONE;
    tc_vreg old = tc_ir_new_reg(cg->fn);                       /* a local's own register is overwritten by the store */
    emit_mov(cg, old, cur, expr_irtype(cg, t));
    tc_vreg nv;
    if (okind) {
        tc_vreg *args = (tc_vreg *)tc_arena_alloc(cg->arena, sizeof(tc_vreg)); args[0] = old;
        nv = op_call_result(cg, emit_op_call(cg, e, NULL, okind, onm, onl, opn, 2, args, 1, expr_irtype(cg, e)), e);
    } else {
        tc_ir_type ty = expr_irtype(cg, t);
        tc_vreg unit = emit_unit(cg, ty);
        nv = tc_ir_new_reg(cg->fn);
        tc_ir_instr *step = tc_ir_emit(cg->fn, e->op == TC_TOK_INC ? TC_IROP_ADD : TC_IROP_SUB);
        step->dest = nv; step->a = old; step->b = unit; step->type = ty;
    }
    if (nv == TC_VREG_NONE) return TC_VREG_NONE;
    tc_expr *asg = (tc_expr *)tc_arena_alloc(cg->arena, sizeof(tc_expr));
    memset(asg, 0, sizeof *asg);
    asg->kind = TC_E_ASSIGN; asg->op = TC_TOK_ASSIGN; asg->a = t; asg->b = reg_ident(cg, nv, expr_sem(cg, e), e);
    if (t->kind == TC_E_INDEX && t->rmethod) {
        tc_expr *w = expr_copy(cg, t), *st = e->rstore;
        w->rmethod = st ? st->rmethod : NULL; w->targs = st ? st->targs : NULL; w->ntargs = st ? st->ntargs : 0;
        asg->a = w;
    }
    asg->sem = expr_sem(cg, t); asg->line = e->line; asg->col = e->col;
    if (lower_expr(cg, asg) == TC_VREG_NONE) return TC_VREG_NONE;
    return is_pre ? nv : old;
}

/* `TC_E_POSTOP`: `x++` / `x--` — value BEFORE the bump; class receivers dispatch */
tc_vreg lower_e_postop(cg_ctx *cg, tc_expr *e) {
    tc_ir_func *f = cg->fn;
    const char *opn2 = e->op == TC_TOK_INC ? "++" : "--";
    int onl = 0; const char *onm = NULL;
    int okind = op_dispatch(cg, e, expr_sem(cg, e->a), opn2, 2, 0, &onm, &onl);
    if (okind) return step_operator(cg, e, okind, onm, onl, opn2, 0);
    if (e->a && e->a->kind == TC_E_IDENT) {           /* scalar local: old = x; x = x ± 1; → old */
        tc_vreg xv = cg_lookup(cg, e->a->name, e->a->namelen);
        if (xv == TC_VREG_NONE) return TC_VREG_NONE;
        tc_ir_type ty = expr_irtype(cg, e->a);
        tc_vreg old = tc_ir_new_reg(f);
        emit_mov(cg, old, xv, ty);
        tc_vreg one = emit_unit(cg, ty);
        tc_ir_instr *ad = tc_ir_emit(f, e->op == TC_TOK_INC ? TC_IROP_ADD : TC_IROP_SUB);
        ad->dest = xv; ad->a = xv; ad->b = one; ad->type = ty; ad->imm = tc_ir_is_signed_int(ty);
        if (is_byte(ty)) emit_byte_mask(cg, xv, xv, ty);
        return old;
    }
    if (tc_ir_is_float(expr_irtype(cg, e->a))) return step_operator(cg, e, 0, NULL, 0, opn2, 0);
    return lower_incdec(cg, e, e->a, e->op == TC_TOK_INC, 0);   /* field / element / static attr */
}

/* Value-form logical not of a scalar register: floats compare against 0.0 (a bit
 * test would make -0.0 truthy); everything else is TV_NOT (full nonzero test). */
static tc_vreg logical_not_val(cg_ctx *cg, tc_vreg v, tc_ir_type ty) {
    tc_ir_func *f = cg->fn;
    tc_vreg d = tc_ir_new_reg(f);
    if (ty.tag == TC_IRT_SCALAR && (ty.u.scalar == TC_IRS_F32 || ty.u.scalar == TC_IRS_F64)) {
        tc_vreg z = tc_ir_new_reg(f);
        tc_ir_instr *c0 = tc_ir_emit(f, TC_IROP_CONST_FLOAT); c0->dest = z; c0->fimm = 0.0; c0->type = ty;
        tc_ir_instr *cp = tc_ir_emit(f, TC_IROP_CMP_EQ); cp->dest = d; cp->a = v; cp->b = z; cp->type = ty;
        return d;
    }
    tc_ir_instr *in = tc_ir_emit(f, TC_IROP_NOT); in->dest = d; in->a = v; in->type = tc_ir_scalar_t(TC_IRS_BOOL);
    cg_mark_b01(cg, d);                                /* NOT materializes exact 0/1 */
    return d;
}

/* `TC_E_UNARY` */
tc_vreg lower_e_unary(cg_ctx *cg, tc_expr *e) {
    tc_ir_func *f = cg->fn;
    if (e->op == TC_TOK_MINUS || e->op == TC_TOK_PLUS || e->op == TC_TOK_TILDE ||
        e->op == TC_TOK_BANG || e->op == TC_TOK_HASH) {   /* the operand's own operator: a class, an interface (virtual) or a prototype'd struct */
        const char *uop = e->op == TC_TOK_MINUS ? "-" : e->op == TC_TOK_PLUS ? "+"
                        : e->op == TC_TOK_TILDE ? "~" : e->op == TC_TOK_BANG ? "!" : "#";
        tc_sem *us = expr_sem(cg, e->a);
        if (us && us->kind != TCS_NULLABLE) {
            int onl = 0; const char *onm = NULL;
            int okind = op_dispatch(cg, e, us, uop, 1, 0, &onm, &onl);
            if (okind) {
                tc_vreg uv = lower_expr(cg, e->a);
                if (uv == TC_VREG_NONE) return TC_VREG_NONE;
                tc_vreg *args = (tc_vreg *)tc_arena_alloc(cg->arena, sizeof(tc_vreg)); args[0] = uv;
                return op_call_result(cg, emit_op_call(cg, e, us, okind, onm, onl, uop, 1, args, 1, expr_irtype(cg, e)), e);
            }
        }
    }
    if (e->op == TC_TOK_HASH) {          /* `#x` stringify */
        tc_sem *hs = expr_sem(cg, e->a);
        if (hs && hs->kind == TCS_NULL) {
            tc_vreg d = tc_ir_new_reg(f);
            tc_ir_instr *sc = tc_ir_emit(f, TC_IROP_STR_CONST); sc->dest = d; sc->name = "null"; sc->namelen = 4; sc->type = tc_ir_ptr_t(TC_IRP_STRING);
            return d;
        }
        tc_vreg a = lower_expr(cg, e->a);
        if (a == TC_VREG_NONE) return TC_VREG_NONE;
        return stringify_scalar(cg, a, expr_irtype(cg, e->a));
    }
    if (e->op == TC_TOK_MINUS) {
        tc_vreg a = lower_expr(cg, e->a);
        if (a == TC_VREG_NONE) return TC_VREG_NONE;
        tc_vreg d = tc_ir_new_reg(f);
        tc_ir_instr *in = tc_ir_emit(f, TC_IROP_NEG);
        in->dest = d; in->a = a; in->type = expr_irtype(cg, e);
        return d;
    }
    if (e->op == TC_TOK_BANG) {                           /* TS truthiness */
        tc_sem *asem = expr_sem(cg, e->a);
        tc_ir_type aty = expr_irtype(cg, e->a);
        tc_vreg a = lower_expr(cg, e->a);
        if (a == TC_VREG_NONE) return TC_VREG_NONE;
        if (asem && asem->kind == TCS_NULLABLE) {
            tc_vreg isn = emit_null_test(cg, a, aty);
            if (aty.tag == TC_IRT_PTR) return isn;        /* `!p` on a nullable pointer = "is null" */
            tc_vreg nv = logical_not_val(cg, a, aty);     /* nullable scalar: null OR zero/false */
            tc_vreg d = tc_ir_new_reg(f);
            tc_ir_instr *orr = tc_ir_emit(f, TC_IROP_BOR);
            orr->dest = d; orr->a = isn; orr->b = nv; orr->type = tc_ir_scalar_t(TC_IRS_BOOL);
            return d;
        }
        return logical_not_val(cg, a, aty);               /* bools + numbers (float-aware) */
    }
    if (e->op == TC_TOK_TILDE) {         /* `~x` — typev has no BNOT opcode: lower as x ^ ~0 */
        tc_vreg a = lower_expr(cg, e->a);
        if (a == TC_VREG_NONE) return TC_VREG_NONE;
        tc_ir_type ut = expr_irtype(cg, e);
        tc_vreg ones = tc_ir_new_reg(f);
        tc_ir_instr *k = tc_ir_emit(f, TC_IROP_CONST_INT); k->dest = ones; k->type = ut;
        /* a byte complements within 8 bits: registers are 64-bit, so `~0x0F as byte` must stay
         * 0xF0, not 0xFF…F0 (layered bit_byte_not) */
        k->imm = (ut.tag == TC_IRT_SCALAR && ut.u.scalar == TC_IRS_U8) ? 0xFF : -1;
        tc_vreg d = tc_ir_new_reg(f);
        tc_ir_instr *in = tc_ir_emit(f, TC_IROP_BXOR); in->dest = d; in->a = a; in->b = ones; in->type = ut;
        return d;
    }
    if (e->op == TC_TOK_PLUS) return lower_expr(cg, e->a);
    if (e->op == TC_TOK_INC || e->op == TC_TOK_DEC) {     /* `++x` / `--x`: class overload, else read-modify-write */
        const char *popn = e->op == TC_TOK_INC ? "++" : "--";
        int onl = 0; const char *onm = NULL;
        int okind = op_dispatch(cg, e, expr_sem(cg, e->a), popn, 2, 0, &onm, &onl);
        if (okind) return step_operator(cg, e, okind, onm, onl, popn, 1);
        return lower_incdec(cg, e, e->a, e->op == TC_TOK_INC, 1);
    }
    return TC_VREG_NONE;
}

static tc_vreg cast_null(cg_ctx *cg, tc_sem *result) {
    tc_ir_type type = tc_codegen_irtype(result);
    tc_vreg value = tc_ir_new_reg(cg->fn);
    if (type.tag == TC_IRT_SCALAR) {
        tc_ir_instr *null = tc_ir_emit(cg->fn, TC_IROP_CONST_NULL);
        null->dest = value; null->type = type;
        cg_mark_snull(cg, value); cg->fn->has_bnt = 1;
    } else {
        tc_ir_instr *null = tc_ir_emit(cg->fn, TC_IROP_CONST_INT);
        null->dest = value; null->imm = 0; null->type = type;
    }
    return value;
}

/* Checked variants retain only constructor rows with identical payload storage. */
static tc_vreg lower_checked_variant_cast(cg_ctx *cg, tc_expr *e) {
    if (e->cast_op == TC_CAST_AS) return CG_UNHANDLED;
    tc_sem *from = expr_sem(cg, e->a), *result = expr_sem(cg, e);
    if (!from || !result) return CG_UNHANDLED;
    tc_sem *source = from->kind == TCS_NULLABLE ? from->elem : from;
    tc_sem *target = result->kind == TCS_NULLABLE ? result->elem : result;
    if (!nominal_decl_of(target, TC_T_VARIANT, NULL)) return CG_UNHANDLED;
    if (source->kind == TCS_NULL) {
        if (lower_expr_as(cg, e->a, from) == TC_VREG_NONE) return TC_VREG_NONE;
        return cast_null(cg, result);
    }
    const tc_type *variant = variant_type_of(source);
    if (!variant) return CG_UNHANDLED;
    tc_variant_rows rows;
    int matched = prove_variant_rows_readonly(cg->cc, source, target, &rows);
    if (matched < 0) {
        tc_diag_print(TC_RULE_TCE900, "internal: unavailable checked variant payload at %u:%u (in '%.*s')\n",
                e->line, e->col, cg->fn->namelen, cg->fn->name);
        cg->fn->errors++;
        return TC_VREG_NONE;
    }
    tc_vreg value = lower_expr_as(cg, e->a, from);
    if (value == TC_VREG_NONE) { free(rows.matches); return TC_VREG_NONE; }
    if (matched == rows.considered) {
        free(rows.matches);
        return value;
    }
    tc_ir_func *f = cg->fn;
    tc_vreg converted = tc_ir_new_reg(f);
    tc_ir_type type = tc_codegen_irtype(result);
    int keep = tc_ir_new_label(f), reject = tc_ir_new_label(f), end = tc_ir_new_label(f);
    int null = from->kind == TCS_NULLABLE ? tc_ir_new_label(f) : -1;
    if (null >= 0) {
        int nonnull = tc_ir_new_label(f);
        emit_br(cg, emit_null_test(cg, value, tc_codegen_irtype(from)), null, nonnull);
        emit_label(cg, nonnull);
    }
    if (matched) {
        tc_vreg tag = tc_ir_new_reg(f);
        tc_ir_instr *load = tc_ir_emit(f, TC_IROP_STRUCT_GET);
        load->dest = tag; load->a = value; load->imm = 0; load->type = tc_ir_scalar_t(TC_IRS_I64);
        for (int i = 0; i < rows.count; i++) if (rows.matches[i]) {
            tc_vreg expected = tc_ir_new_reg(f), equal = tc_ir_new_reg(f);
            tc_ir_instr *constant = tc_ir_emit(f, TC_IROP_CONST_INT);
            constant->dest = expected; constant->imm = cg_ctor_tag(cg, variant, i);
            constant->type = tc_ir_scalar_t(TC_IRS_I64);
            tc_ir_instr *compare = tc_ir_emit(f, TC_IROP_CMP_EQ);
            compare->dest = equal; compare->a = tag; compare->b = expected;
            compare->type = tc_ir_scalar_t(TC_IRS_I64);
            int next = tc_ir_new_label(f);
            emit_br(cg, equal, keep, next);
            emit_label(cg, next);
        }
    }
    free(rows.matches);
    emit_jmp(cg, reject);
    emit_label(cg, keep);
    emit_mov(cg, converted, value, type);
    emit_jmp(cg, end);
    emit_label(cg, reject);
    emit_mov(cg, converted, cast_null(cg, result), type);
    emit_jmp(cg, end);
    if (null >= 0) {
        emit_label(cg, null);
        emit_mov(cg, converted, cast_null(cg, result), type);
    }
    emit_label(cg, end);
    return converted;
}

/* Checked callable views are decided on substituted contracts, without adapting stored values. */
static tc_vreg lower_checked_callable_cast(cg_ctx *cg, tc_expr *e) {
    if (e->cast_op == TC_CAST_AS) return CG_UNHANDLED;
    tc_sem *from = expr_sem(cg, e->a), *result = expr_sem(cg, e);
    if (!from || !result) return CG_UNHANDLED;
    tc_sem *source = from->kind == TCS_NULLABLE ? from->elem : from;
    tc_sem *target = result->kind == TCS_NULLABLE ? result->elem : result;
    int shape = source->kind == TCS_FUNCTION || target->kind == TCS_FUNCTION ||
        (source->kind == target->kind &&
         (source->kind == TCS_ARRAY || source->kind == TCS_STRUCT || source->kind == TCS_TUPLE ||
          (source->kind == TCS_NOMINAL && source->decl == target->decl)));
    if (target->kind != TCS_NULL && (!shape || (!source->contains_function && !target->contains_function)))
        return CG_UNHANDLED;
    if (target->kind == TCS_NULL) {
        tc_vreg value = lower_expr_as(cg, e->a, from);
        if (value == TC_VREG_NONE) return TC_VREG_NONE;
        return cast_null(cg, result);
    }
    if (source->kind == TCS_NULL) {
        if (lower_expr_as(cg, e->a, from) == TC_VREG_NONE) return TC_VREG_NONE;
        return cast_null(cg, result);
    }
    int fits = prove_checked_type_readonly(cg->cc, source, target, TC_REL_CONVERSION_FREE);
    if (fits < 0) {
        tc_diag_print(TC_RULE_TCE900, "internal: unavailable checked-cast contract at %u:%u (in '%.*s')\n",
                e->line, e->col, cg->fn->namelen, cg->fn->name);
        cg->fn->errors++;
        return TC_VREG_NONE;
    }
    tc_vreg value = lower_expr_as(cg, e->a, from);
    if (value == TC_VREG_NONE) return TC_VREG_NONE;
    if (fits) {
        return value;
    }
    return cast_null(cg, result);
}

/* `n as? E`: the case of E whose value is n, else null. */
static tc_vreg lower_number_to_enum(cg_ctx *cg, tc_expr *e, tc_sem *from, tc_sem *result, const tc_type *et) {
    tc_ir_func *f = cg->fn;
    tc_vreg value = lower_expr_as(cg, e->a, from);
    if (value == TC_VREG_NONE) return TC_VREG_NONE;
    tc_ir_type vt = tc_codegen_irtype(from), rt = tc_codegen_irtype(result);
    int is_float = tc_ir_is_float(vt), is_b = is_byte(vt);
    int is_unsigned = vt.tag == TC_IRT_SCALAR && vt.u.scalar == TC_IRS_U64;
    tc_vreg res = tc_ir_new_reg(f);
    int reject = tc_ir_new_label(f), end = tc_ir_new_label(f);
    if (from->kind == TCS_NULLABLE) {
        int nonnull = tc_ir_new_label(f);
        emit_br(cg, emit_null_test(cg, value, vt), reject, nonnull);
        emit_label(cg, nonnull);
    }
    for (int i = 0; i < et->necases; i++) {
        int64_t cv = enum_case_value(et, et->ecases[i].name, et->ecases[i].namelen);
        if ((is_unsigned && cv < 0) || (is_b && (cv < 0 || cv > 255))) continue;
        tc_vreg k = tc_ir_new_reg(f), eq = tc_ir_new_reg(f);
        tc_ir_instr *ci = tc_ir_emit(f, is_float ? TC_IROP_CONST_FLOAT : TC_IROP_CONST_INT);
        ci->dest = k; ci->type = vt;
        if (is_float) ci->fimm = (double)cv; else ci->imm = cv;
        tc_ir_instr *cmp = tc_ir_emit(f, TC_IROP_CMP_EQ); cmp->dest = eq; cmp->a = value; cmp->b = k; cmp->type = vt;
        int hit = tc_ir_new_label(f), next = tc_ir_new_label(f);
        emit_br(cg, eq, hit, next);
        emit_label(cg, hit);
        tc_ir_instr *ok = tc_ir_emit(f, TC_IROP_CONST_INT); ok->dest = res; ok->imm = cv; ok->type = rt;
        tc_ir_emit(f, TC_IROP_CLEAR_NULL)->dest = res;
        emit_jmp(cg, end);
        emit_label(cg, next);
    }
    emit_jmp(cg, reject);
    emit_label(cg, reject);
    tc_ir_instr *null = tc_ir_emit(f, TC_IROP_CONST_NULL); null->dest = res; null->type = rt;
    emit_label(cg, end);
    cg_mark_snull(cg, res); f->has_bnt = 1;
    return res;
}

/* An `as?` its operand's type decides for this instance, or tested by value. */
static tc_vreg lower_decided_cast(cg_ctx *cg, tc_expr *e) {
    if (e->cast_op != TC_CAST_AS_QUESTION) return CG_UNHANDLED;
    tc_sem *from = expr_sem(cg, e->a), *result = expr_sem(cg, e);
    if (!from || !result) return CG_UNHANDLED;
    tc_sem *source = from->kind == TCS_NULLABLE ? from->elem : from;
    tc_sem *target = result->kind == TCS_NULLABLE ? result->elem : result;
    tc_decl *ed = nominal_decl_of(target, TC_T_ENUM, NULL);
    if (ed && is_num(source->kind)) return lower_number_to_enum(cg, e, from, result, ed->aliased);
    if (is_answer_of(cg->cc, from, target) != IS_NEVER ||
        prove_checked_type_readonly(cg->cc, source, target, TC_REL_CONVERSION_FREE) > 0) return CG_UNHANDLED;
    if (lower_expr_as(cg, e->a, from) == TC_VREG_NONE) return TC_VREG_NONE;
    return cast_null(cg, result);
}

/* `TC_E_CAST`: numeric `as`, or variant/class `as?`/`as!` */
tc_vreg lower_e_cast(cg_ctx *cg, tc_expr *e) {
    tc_ir_func *f = cg->fn;
    tc_vreg checked = lower_checked_variant_cast(cg, e);
    if (checked != CG_UNHANDLED) return checked;
    checked = lower_checked_callable_cast(cg, e);
    if (checked != CG_UNHANDLED) return checked;
    checked = lower_decided_cast(cg, e);
    if (checked != CG_UNHANDLED) return checked;
    tc_vreg src = int_literal_into_float(e->a, expr_sem(cg, e)) ? lower_expr(cg, e->a)   /* `3 as f64`: the cast itself converts */
               : lower_expr_as(cg, e->a, expr_sem(cg, e));   /* `null as int?` → a BNT null (layered nullables_basic_null_cast_bnt) */
    if (src == TC_VREG_NONE) return TC_VREG_NONE;
    if (e->a->kind == TC_E_NULL) return src;              /* nothing to convert: the literal already has the target's shape */
    if (e->cast_op != TC_CAST_AS) {                       /* runtime downcast */
        const tc_type *vt = variant_type_of(expr_sem(cg, e->a));
        {   /* `s as? "A"|"B"` (string-enum MEMBERSHIP): chained content compares → value or null */
            tc_sem *tsem = expr_sem(cg, e);
            if (tsem && tsem->kind == TCS_NULLABLE) tsem = tsem->elem;
            tc_decl *sd = (tsem && tsem->kind == TCS_NOMINAL) ? (tc_decl *)tsem->decl : NULL;
            const tc_type *se = (sd && sd->kind == TC_D_TYPE && sd->aliased && sd->aliased->kind == TC_T_STRENUM)
                              ? sd->aliased : NULL;
            if (se && se->nsenum > 0 && e->cast_op == TC_CAST_AS_QUESTION) {
                tc_ir_type sty2 = tc_ir_ptr_t(TC_IRP_STRING);
                tc_vreg res = tc_ir_new_reg(f);
                int Lm = tc_ir_new_label(f), Lend = tc_ir_new_label(f);
                tc_ir_instr *zr = tc_ir_emit(f, TC_IROP_CONST_INT); zr->dest = res; zr->imm = 0; zr->type = tc_ir_scalar_t(TC_IRS_U64);
                emit_strenum_branch(cg, src, se, Lm);
                emit_jmp(cg, Lend);                        /* no member matched → res stays null */
                emit_label(cg, Lm);
                emit_mov(cg, res, src, sty2);
                emit_label(cg, Lend);
                return res;
            }
        }
        tc_ir_type st = expr_irtype(cg, e->a);             /* class/interface `x as!/as? Class` → uid check */
        if (!vt && e->cast_op == TC_CAST_AS_QUESTION && st.tag == TC_IRT_PTR &&
            (st.u.ptr == TC_IRP_CLASS || st.u.ptr == TC_IRP_INTERFACE) && e->type && e->type->kind == TC_T_NAME) {
            tc_vreg cmp = emit_type_test(cg, src, expr_sem(cg, e->a), e->type);   /* the class NAME travels; the uid resolves at (sequential) emit */
            if (cmp == TC_VREG_NONE) return TC_VREG_NONE;
            tc_vreg res = tc_ir_new_reg(f);
            int Lm = tc_ir_new_label(f), Lend = tc_ir_new_label(f), Le = tc_ir_new_label(f);
            emit_br(cg, cmp, Lm, Le);
            emit_label(cg, Lm); emit_mov(cg, res, src, tc_ir_ptr_t(TC_IRP_CLASS)); emit_jmp(cg, Lend);
            emit_label(cg, Le);
            tc_ir_instr *z = tc_ir_emit(f, TC_IROP_CONST_INT); z->dest = res; z->imm = 0; z->type = tc_ir_ptr_t(TC_IRP_CLASS);
            emit_label(cg, Lend);
            return res;
        }
        return src;                                       /* as! (passthrough) / other downcasts: later */
    }
    tc_ir_type from = expr_irtype(cg, e->a);
    tc_ir_type to = expr_irtype(cg, e);
    int code = cast_code(from, to);
    tc_vreg cur = src;
    cur = bool_norm2(cg, cur, from);                      /* bool source: the cast observes the bits */
    if (code >= 0) {                                      /* numeric family conversion (float↔int, signedness) */
        tc_vreg d = tc_ir_new_reg(f);
        tc_ir_instr *in = tc_ir_emit(f, TC_IROP_CAST); in->dest = d; in->a = cur; in->imm = code; in->type = to;
        cur = d;
    }
    if (is_byte(to) && tc_ir_is_float(from)) {            /* float → byte: the saturated uint, clamped to 255 */
        tc_ir_type ut = tc_ir_scalar_t(TC_IRS_U64);
        tc_vreg res = tc_ir_new_reg(f);
        emit_mov(cg, res, cur, to);
        tc_vreg top = tc_ir_new_reg(f);
        tc_ir_instr *k = tc_ir_emit(f, TC_IROP_CONST_INT); k->dest = top; k->imm = 0xFF; k->type = ut;
        tc_vreg over = tc_ir_new_reg(f);
        tc_ir_instr *gt = tc_ir_emit(f, TC_IROP_CMP_GT); gt->dest = over; gt->a = cur; gt->b = top; gt->type = ut;
        int Lclamp = tc_ir_new_label(f), Lend = tc_ir_new_label(f);
        emit_br(cg, over, Lclamp, Lend);
        emit_label(cg, Lclamp);
        tc_ir_instr *mx = tc_ir_emit(f, TC_IROP_CONST_INT); mx->dest = res; mx->imm = 0xFF; mx->type = to;
        emit_label(cg, Lend);
        cur = res;
    } else if (is_byte(to) && !is_byte(from)) {           /* integer → byte: typev has no narrowing cast, so the low 8 bits */
        tc_vreg d2 = tc_ir_new_reg(f);
        emit_byte_mask(cg, d2, cur, to);
        cur = d2;
    }
    if (sem_scalar_nullable(expr_sem(cg, e)) && !cg_is_snull(cg, cur)) {   /* `0 as int?`: a lifted value carries a CLEAR bit */
        tc_vreg d = tc_ir_new_reg(f);                     /* (its register may still hold a stale null bit) */
        tc_ir_instr *mv = tc_ir_emit(f, TC_IROP_MOV); mv->dest = d; mv->a = cur; mv->type = to;
        tc_ir_emit(f, TC_IROP_CLEAR_NULL)->dest = d;
        cg_mark_snull(cg, d); f->has_bnt = 1;
        cur = d;
    }
    return cur;
}
