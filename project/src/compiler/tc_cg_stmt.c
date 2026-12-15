/**
 * tc_cg_stmt.c - Statements and the two dispatchers: `let`, control flow, loops, `foreach` over arrays / ranges /
 * coroutines / iterator protocol, the block-shaped expressions (`do`, `let … in`, `throw`,
 * `unreachable`), and the ONE "values leave the function" rule shared by `return` and `yield`
 * (lower_ret_values).
 */
#include "tc_cg.h"

/* Lower a tuple `(a, b, …)` into the return/yield window of the current function: `vals` gets one
 * vreg per element and `nb` the per-value BNT null bits, same convention as a CALL's arg_nb
 * (1 = copy the bit, 2 = clear it). Marshalling is a COPY, and a plain MOV_RR drops the bit — so
 * every nullable scalar returned inside a tuple arrived non-null, whatever its value. Each element
 * is lowered AGAINST its declared slot when the function's return type is a matching tuple (a bare
 * `null` into an `int?` slot becomes a BNT null; a plain `int` into it needs the bit CLEARED, which
 * its own type cannot tell us); otherwise the element's own type decides. Returns 0 on failure. */
static int lower_tuple_window(cg_ctx *cg, tc_expr *tup, tc_vreg **vals, signed char **nb) {
    int havetup = cg->ret_sem && cg->ret_sem->kind == TCS_TUPLE && cg->ret_sem->nmembers == tup->nlist;
    *vals = (tc_vreg *)tc_arena_alloc(cg->arena, sizeof(tc_vreg) * (size_t)tup->nlist);
    *nb = NULL;
    int later_writes = 0;
    for (int i = 0; i < tup->nlist; i++) later_writes |= expr_writes_local(tup->list[i]);
    for (int i = 0; i < tup->nlist; i++) {
        tc_sem *slot = havetup ? cg->ret_sem->members[i] : expr_sem(cg, tup->list[i]);
        int held = cg->hold_reads;
        cg->hold_reads = held || later_writes;
        (*vals)[i] = lower_expr_as(cg, tup->list[i], slot);
        cg->hold_reads = held;
        if ((*vals)[i] == TC_VREG_NONE) return 0;
        if (!sem_scalar_nullable(slot)) continue;
        if (!*nb) { *nb = (signed char *)tc_arena_alloc(cg->arena, (size_t)tup->nlist); memset(*nb, 0, (size_t)tup->nlist); }
        (*nb)[i] = cg_is_snull(cg, (*vals)[i]) ? 1 : 2;      /* carry the bit, or clear it */
        cg->fn->has_bnt = 1;
    }
    return 1;
}

/* THE "value(s) leaving the function" rule, shared by `return e` and `yield e`: a tuple literal
 * marshals into the window (lower_tuple_window); anything else is lowered AGAINST the declared
 * return/yield type (lower_expr_as: `null` → a BNT null, a struct/array literal takes the return
 * type as its shape, a `do` marshals into it), a tuple-returning CALL forwards ALL its results,
 * and a single
 * value is coerced to the declared slot (`return 1` from `-> f64`) with its null bit encoded like a
 * CALL's arg_nb (1 = carry, 2 = clear). `tail_ok`: a `return self(args)` may become TAILREC (the
 * call sets cg->did_tail; the caller then emits nothing). Returns 0 on failure. */
static int lower_ret_values(cg_ctx *cg, tc_expr *e, int tail_ok, tc_vreg **vals, int *nvals, signed char **nb) {
    *vals = NULL; *nvals = 0; *nb = NULL;
    if (!e) return 1;
    if (e->kind == TC_E_TUPLE && e->nlist > 1) {
        if (!lower_tuple_window(cg, e, vals, nb)) return 0;
        *nvals = e->nlist;
        return 1;
    }
    if (tail_ok && e->kind == TC_E_CALL) cg->want_tail = 1;     /* candidate `return self(args)` (TC_E_CALL consumes) */
    cg->did_tail = 0;
    cg->last_ndests = 0;
    tc_vreg rv = lower_expr_as(cg, e, cg->ret_sem);
    cg->want_tail = 0;
    if (cg->did_tail) return 1;                                  /* TAILREC emitted — nothing leaves through a RET */
    if (rv == TC_VREG_NONE) return 0;
    if (cg->last_ndests > 1) {                                   /* `return f(…)` / `yield f(…)` for a tuple-returning f */
        tc_sem *rs = expr_sem(cg, e);
        if (rs && rs->kind == TCS_TUPLE && rs->nmembers == cg->last_ndests) {
            *vals = cg->last_dests; *nvals = cg->last_ndests;
            /* …carrying each element's null bit, exactly as the tuple-LITERAL path above does.
             * Forwarding the registers alone left *nb NULL, so the RET copied them into the return
             * window with plain MOVs and a nullable member arrived non-null: `return g()` where
             * `g: fn() -> (int, int?)` yielded a non-null second element (the direct-call form
             * happened to survive, the indirect one did not). */
            for (int i = 0; i < *nvals; i++) {
                if (!sem_scalar_nullable(rs->members[i])) continue;
                if (!*nb) { *nb = (signed char *)tc_arena_alloc(cg->arena, (size_t)*nvals);
                            memset(*nb, 0, (size_t)*nvals); }
                (*nb)[i] = cg_is_snull(cg, (*vals)[i]) ? 1 : 2;   /* carry the bit, or clear it */
                cg->fn->has_bnt = 1;
            }
            return 1;
        }
    }
    if (cg->fn->nrettypes == 1) rv = coerce_scalar(cg, rv, lowered_irtype(cg, e, cg->ret_sem), cg->fn->rettypes[0]);   /* adapt to the declared slot */
    *vals = (tc_vreg *)tc_arena_alloc(cg->arena, sizeof(tc_vreg)); (*vals)[0] = rv; *nvals = 1;
    if (cg->fn->ret_snull) {                                     /* FS_RET_N / CORO_YIELD_NB: definite bit */
        *nb = (signed char *)tc_arena_alloc(cg->arena, 1);
        (*nb)[0] = cg_is_snull(cg, rv) ? 1 : 2;
        cg->fn->has_bnt = 1;
    }
    return 1;
}

/* `TC_E_YIELD`: `yield V` → the value(s) leave through the yield window like a RET */
static tc_vreg lower_e_yield(cg_ctx *cg, tc_expr *e) {
    tc_ir_func *f = cg->fn;
    tc_vreg *vals; int nvals; signed char *nb;
    if (!lower_ret_values(cg, e->a, 0, &vals, &nvals, &nb)) return TC_VREG_NONE;
    if (nvals == 1) vals[0] = bool_norm2(cg, vals[0], expr_irtype(cg, e->a));   /* a yielded bool is 0/1 */
    tc_ir_instr *in = tc_ir_emit(f, TC_IROP_YIELD);
    if (nvals > 1) { in->vals = vals; in->nvals = nvals; in->arg_nb = nb; }
    else if (nvals == 1) { in->a = vals[0]; if (nb) { in->nb = 1 | (nb[0] == 1 ? 2 : 0); f->has_bnt = 1; } }
    tc_sem *rs = expr_sem(cg, e);
    if (cg->drop_yield == e || !rs || rs->kind == TCS_VOID) return TC_VREG_NONE;
    return yield_input_dests(cg, in, rs);
}

/* `return v` in a coroutine: the value leaves like a yield's, and the instance ends (CORO_RETURN) */
static void lower_coro_return(cg_ctx *cg, tc_expr *e) {
    tc_ir_func *f = cg->fn;
    tc_sem *body = e ? expr_sem(cg, e) : NULL;
    tc_vreg *vals = NULL; int nvals = 0; signed char *nb = NULL;
    if (body && body->kind == TCS_VOID) lower_expr(cg, e);
    else if (!lower_ret_values(cg, e, 0, &vals, &nvals, &nb)) return;
    if (nvals == 1) vals[0] = bool_norm2(cg, vals[0], expr_irtype(cg, e));
    tc_ir_instr *in = tc_ir_emit(f, TC_IROP_YIELD);
    in->imm = 1;
    if (nvals > 1) { in->vals = vals; in->nvals = nvals; in->arg_nb = nb; }
    else if (nvals == 1) { in->a = vals[0]; if (nb) { in->nb = 1 | (nb[0] == 1 ? 2 : 0); f->has_bnt = 1; } }
}

/* `TC_E_THROW`: `throw <expr>` — a runtime trap */
static tc_vreg lower_e_throw(cg_ctx *cg, tc_expr *e) {
    tc_ir_func *f = cg->fn;
    /* Was never lowered at all: the checker types it NEVER (so it satisfies
     * return-completeness and exhaustiveness) but codegen emitted ZERO
     * instructions, so execution simply fell through the throw. */
    tc_vreg m = e->a ? lower_expr(cg, e->a) : TC_VREG_NONE;
    if (m == TC_VREG_NONE) {                              /* no/failed message → still trap */
        m = tc_ir_new_reg(f);
        tc_ir_instr *sc = tc_ir_emit(f, TC_IROP_STR_CONST);
        sc->dest = m; sc->name = "throw"; sc->namelen = 5; sc->type = tc_ir_ptr_t(TC_IRP_STRING);
    } else if (!(expr_irtype(cg, e->a).tag == TC_IRT_PTR &&
                 expr_irtype(cg, e->a).u.ptr == TC_IRP_STRING)) {
        m = stringify_scalar(cg, m, expr_irtype(cg, e->a));   /* THROW takes a string */
    }
    tc_ir_emit(f, TC_IROP_THROW)->a = m;
    return TC_VREG_NONE;
}

/* reaching this point is a bug → trap */
void emit_unreachable(cg_ctx *cg) {
    tc_ir_func *f = cg->fn;
    tc_vreg m = tc_ir_new_reg(f);
    tc_ir_instr *sc = tc_ir_emit(f, TC_IROP_STR_CONST);
    sc->dest = m; sc->name = "unreachable"; sc->namelen = 11; sc->type = tc_ir_ptr_t(TC_IRP_STRING);
    tc_ir_instr *th = tc_ir_emit(f, TC_IROP_THROW); th->a = m; th->imm = TV_TRAP_UNREACHABLE;
}

/* `TC_E_UNREACHABLE` */
static tc_vreg lower_e_unreachable(cg_ctx *cg, tc_expr *e) {
    (void)e;
    emit_unreachable(cg);
    return TC_VREG_NONE;
}

/* A tuple result produced by an `if`, `match`, `let … in` or `do` in the function's tail position:
 * every branch leaves the function itself, since a tuple has no register to merge into. */
static int tail_tuple_branches(cg_ctx *cg, tc_expr *e) {
    if (!e || !cg->ret_sem || cg->ret_sem->kind != TCS_TUPLE) return 0;
    switch (e->kind) {
        case TC_E_IF: {
            int Lthen = tc_ir_new_label(cg->fn), Lelse = tc_ir_new_label(cg->fn);
            int fixed = cg_cond_fixed(cg, e->a);
            if (fixed < 0) lower_cond_br(cg, e->a, Lthen, Lelse);
            else { if (!ast_pure(e->a)) lower_expr(cg, e->a); emit_jmp(cg, fixed ? Lthen : Lelse); }
            emit_label(cg, Lthen);
            lower_return(cg, e->b);
            emit_label(cg, Lelse);
            if (e->c) lower_return(cg, e->c); else emit_unreachable(cg);
            return 1;
        }
        case TC_E_MATCH: lower_tail_match(cg, e); return 1;
        case TC_E_LETIN: {
            int saved = cg->nvars;
            if (e->block) lower_stmt(cg, e->block);
            lower_return(cg, e->a);
            cg->nvars = saved;
            return 1;
        }
        case TC_E_DO: {
            int sv = cg->do_active, saved = cg->nvars, held = cg->hold_reads;
            cg->do_active = 0; cg->hold_reads = 0;
            if (e->block) lower_stmt(cg, e->block);
            cg->hold_reads = held; cg->nvars = saved; cg->do_active = sv;
            return 1;
        }
        default: return 0;
    }
}

/* `TC_E_DO`: do-expression: block whose `return`s produce the value */
static tc_vreg lower_e_do(cg_ctx *cg, tc_expr *e) {
    tc_ir_func *f = cg->fn;
    tc_sem *dsem = expr_sem(cg, e);
    tc_ir_type ty = tc_codegen_irtype(dsem);
    tc_vreg res = tc_ir_new_reg(f);
    int Lend = tc_ir_new_label(f);
    int sv_a = cg->do_active, sv_e = cg->do_end; tc_vreg sv_r = cg->do_res; tc_ir_type sv_t = cg->do_ty; tc_sem *sv_s = cg->do_sem;
    cg->do_active = 1; cg->do_end = Lend; cg->do_res = res; cg->do_ty = ty; cg->do_sem = dsem;
    int saved = cg->nvars, held = cg->hold_reads;
    cg->hold_reads = 0;
    if (e->block) lower_stmt(cg, e->block);
    cg->hold_reads = held;
    cg->nvars = saved;
    cg->do_active = sv_a; cg->do_end = sv_e; cg->do_res = sv_r; cg->do_ty = sv_t; cg->do_sem = sv_s;
    emit_label(cg, Lend);
    return res;
}

/* `TC_E_LETIN`: `let x = … in body` — bind then evaluate the body */
static tc_vreg lower_e_letin(cg_ctx *cg, tc_expr *e) {
    int saved = cg->nvars;
    if (e->block) lower_stmt(cg, e->block);               /* the embedded TC_S_LET binds its vars */
    tc_vreg r2 = e->a ? lower_expr_as(cg, e->a, expr_sem(cg, e)) : TC_VREG_NONE;
    cg->nvars = saved;
    return r2;
}

/* Can `e` keep a local's register in hand while it evaluates a later operand? */
static int holds_operands(const tc_expr *e) {
    switch (e->kind) {
        case TC_E_IDENT: case TC_E_THIS: case TC_E_POSTOP: case TC_E_IF: case TC_E_DO: case TC_E_LETIN:
        case TC_E_LAMBDA: case TC_E_YIELD: case TC_E_THROW:
            return 0;
        case TC_E_UNARY: return e->op != TC_TOK_INC && e->op != TC_TOK_DEC;
        case TC_E_ASSIGN: return !e->a || e->a->kind != TC_E_IDENT;
        default: return 1;
    }
}

static tc_vreg lower_expr_kind(cg_ctx *cg, tc_expr *e);

/* THE expression dispatcher: returns the vreg holding the value, or TC_VREG_NONE for an unsupported form. */
tc_vreg lower_expr(cg_ctx *cg, tc_expr *e) {
    if (!e) return TC_VREG_NONE;
    if (e == cg->prelowered_expr) {            /* `?.` receiver already lowered — don't re-evaluate it */
        cg->prelowered_expr = NULL;
        return cg->prelowered_reg;
    }
    unsigned line = cg->fn->current_line;
    if (e->line) cg->fn->current_line = e->line;
    int hold = cg->hold_reads;
    if (!hold && holds_operands(e) && expr_writes_local(e)) cg->hold_reads = 1;
    tc_vreg r = lower_expr_kind(cg, e);
    cg->hold_reads = hold;
    cg->fn->current_line = line;
    return r;
}

static tc_vreg valued(cg_ctx *cg, tc_expr *e, tc_vreg r) {
    tc_sem *t = expr_sem(cg, e);
    return t && t->kind == TCS_VOID ? TC_VREG_NONE : r;
}

static tc_vreg lower_expr_kind(cg_ctx *cg, tc_expr *e) {
    switch (e->kind) {
        case TC_E_INT: return lower_e_int(cg, e);
        case TC_E_FLOAT: case TC_E_DOUBLE: return lower_e_float(cg, e);
        case TC_E_BOOL: return lower_e_bool(cg, e);
        case TC_E_IDENT: return lower_e_ident(cg, e);
        case TC_E_THIS: return lower_e_this(cg, e);
        case TC_E_NULL: return lower_e_null(cg, e);
        case TC_E_DENULL: return lower_e_denull(cg, e);
        case TC_E_COROUTINE: return lower_e_coroutine(cg, e);
        case TC_E_SPAWN: return lower_e_spawn(cg, e);
        case TC_E_WITH: return lower_e_with(cg, e);
        case TC_E_WHEN: return lower_e_when(cg, e);
        case TC_E_CHANNEL: return lower_e_channel(cg, e);
        case TC_E_YIELD: return lower_e_yield(cg, e);
        case TC_E_LAMBDA: return lower_e_lambda(cg, e);
        case TC_E_NEW: return lower_e_new(cg, e);
        case TC_E_BINARY: return lower_e_binary(cg, e);
        case TC_E_IS: return lower_e_is(cg, e);
        case TC_E_POSTOP: return lower_e_postop(cg, e);
        case TC_E_UNARY: return lower_e_unary(cg, e);
        case TC_E_IF: return valued(cg, e, lower_e_if(cg, e));
        case TC_E_CAST: return lower_e_cast(cg, e);
        case TC_E_MATCH: return valued(cg, e, lower_e_match(cg, e));
        case TC_E_SELECT: return valued(cg, e, lower_e_select(cg, e));
        case TC_E_ASSIGN: return lower_e_assign(cg, e);
        case TC_E_CALL: return lower_e_call(cg, e);
        case TC_E_THROW: return lower_e_throw(cg, e);
        case TC_E_UNREACHABLE: return lower_e_unreachable(cg, e);
        case TC_E_STR: return lower_e_str(cg, e);
        case TC_E_BINSTR: return lower_e_binstr(cg, e);
        case TC_E_DO: return valued(cg, e, lower_e_do(cg, e));
        case TC_E_LETIN: return lower_e_letin(cg, e);
        case TC_E_ARRAY: return lower_e_array(cg, e);
        case TC_E_INDEX: return lower_e_index(cg, e);
        case TC_E_STRUCT: return lower_e_struct(cg, e);
        case TC_E_MEMBER: return lower_e_member(cg, e);
        default:
            return TC_VREG_NONE;                                  /* class methods / closures / coroutines: later slices */
    }
}

/* Record a function's IR return slots. A tuple return is N slots, not one — TCS_TUPLE maps
 * to IR VOID, so recording it as a single VOID slot mis-described the arity.
 * Shared by the fn / method / lambda entry points. */
void set_ret_types(cg_ctx *cg, tc_ir_func *f, tc_sem *rs) {
    if (!rs || rs->kind == TCS_VOID || rs->kind == TCS_ERROR) return;
    int n = (rs->kind == TCS_TUPLE && rs->nmembers > 1) ? rs->nmembers : 1;
    tc_ir_type *rt = (tc_ir_type *)tc_arena_alloc(cg->arena, sizeof(tc_ir_type) * (size_t)n);
    if (n > 1) for (int i = 0; i < n; i++) rt[i] = tc_codegen_irtype(rs->members[i]);
    else       rt[0] = tc_codegen_irtype(rs);
    f->rettypes = rt; f->nrettypes = n;
    if (n == 1 && sem_scalar_nullable(rs)) { f->ret_snull = 1; f->has_bnt = 1; }   /* ⇒ FS_RET_N */
}

/* Emit RET of one value (or none). Bool returns stay RAW (truthy-encoding crosses
 * functions; callers treat bool params/results as maybe-raw — the fail-safe default polarity). */
void emit_ret(cg_ctx *cg, tc_vreg r) {
    tc_ir_instr *in = tc_ir_emit(cg->fn, TC_IROP_RET);
    if (r != TC_VREG_NONE) {
        in->vals = (tc_vreg *)tc_arena_alloc(cg->arena, sizeof(tc_vreg));
        in->vals[0] = r; in->nvals = 1;
        if (cg->fn->ret_snull) set_nb_bits(cg, in, r);   /* FS_RET_N (+CLR_NULL if non-null) */
    }
}

/* return a value or a tuple (`return (a, b)` → multi-value RET); the bool polarity rule is emit_ret's */
void lower_return(cg_ctx *cg, tc_expr *e) {
    if (tail_tuple_branches(cg, e)) return;
    if (cg->fn->is_coroutine) { lower_coro_return(cg, e); return; }
    tc_sem *body = expr_sem(cg, e);
    if (body && body->kind == TCS_VOID) { lower_expr(cg, e); emit_ret(cg, TC_VREG_NONE); return; }
    tc_vreg *vals; int nvals; signed char *nb;
    if (!lower_ret_values(cg, e, 1, &vals, &nvals, &nb)) return;
    if (cg->did_tail) { cg->did_tail = 0; return; }             /* TAILREC emitted — the frame is reused, no RET */
    tc_ir_instr *in = tc_ir_emit(cg->fn, TC_IROP_RET);
    in->vals = vals; in->nvals = nvals;
    if (nvals == 1 && nb) in->nb = 1 | (nb[0] == 1 ? 2 : 0);   /* single: nb encodes carry(2)/clear on FS_RET_N */
    else in->arg_nb = nb;                                       /* tuple: per-value bits like a CALL's arg_nb */
}

/* `TC_S_BLOCK` */
static void lower_s_block(cg_ctx *cg, tc_stmt *s) {
    for (int i = 0; i < s->nstmts; i++) lower_stmt(cg, s->stmts[i]);
}

/* `TC_S_RETURN` */
static void lower_s_return(cg_ctx *cg, tc_stmt *s) {
    if (cg->do_active) {                       /* a do-expr's `return v` yields the do VALUE */
        tc_vreg v = s->expr ? lower_expr_as(cg, s->expr, cg->do_sem) : TC_VREG_NONE;   /* `return null` into an `int?` do */
        if (v != TC_VREG_NONE) {
            v = coerce_scalar(cg, v, lowered_irtype(cg, s->expr, cg->do_sem), cg->do_ty);
            emit_mov_into(cg, cg->do_res, v, cg->do_ty, cg->do_sem);
        }
        emit_jmp(cg, cg->do_end);
        return;
    }
    lower_return(cg, s->expr);
}

/* one shape of `let`: `let (a, b) = <call>` — any call lowers like an expression, its shaped dests bind the names. Returns 1 when the declaration was this shape (handled), 0 to try the next. */
/* `let (tx, rx) = inbox<T>(cap)`: one channel with a ring (CHAN_NEW, C = 1), bound twice: the
 * sender and the receive end are views of it. */
static int lower_let_inbox(cg_ctx *cg, tc_vardecl *v) {
    if (!(v->dkind == '(' && v->ndelems == 2 && v->init && v->init->kind == TC_E_CHANNEL && v->init->mode == 2)) return 0;
    tc_ir_func *f = cg->fn;
    tc_vreg ch = lower_e_channel(cg, v->init);
    if (ch == TC_VREG_NONE) return 1;
    tc_vreg rx = tc_ir_new_reg(f);
    tc_ir_instr *mv = tc_ir_emit(f, TC_IROP_MOV); mv->dest = rx; mv->a = ch; mv->type = tc_ir_ptr_t(TC_IRP_RECEIVER);
    cg_bind(cg, v->delems[0], v->delemlens[0], ch);
    cg_bind(cg, v->delems[1], v->delemlens[1], rx);
    return 1;
}

static int lower_let_call_tuple(cg_ctx *cg, tc_vardecl *v) {
    if (v->dkind == '(' && v->ndelems > 0 && v->init && (v->init->kind == TC_E_CALL || v->init->kind == TC_E_YIELD)) {
        /* `let (a, b) = <call>` — the call lowers like ANY expression (free fn, method, coroutine
         * resume, extern: each produces N shaped dests through alloc_dests_sem, arguments typed
         * against their parameters, defaults filled, null bits plumbed) and the names bind to
         * those dests. Four hand-rolled copies of the call paths used to live here; the method
         * one lowered its arguments without parameter types (`let (a, _) = c.f(null)` arrived
         * non-null) and by bare name (an overloaded method's slot was -1). */
        cg->last_dests = NULL; cg->last_ndests = 0;
        tc_vreg r0 = lower_expr(cg, v->init);
        if (r0 == TC_VREG_NONE) return 1;
        if (cg->last_ndests != v->ndelems || !cg->last_dests) {
            tc_diag_print(TC_RULE_TCE900, "destructuring expects %d values but the call produced %d (in '%.*s')\n",
                    v->ndelems, cg->last_ndests, cg->fn->namelen, cg->fn->name);
            cg->fn->errors++;
            return 1;
        }
        for (int j = 0; j < v->ndelems; j++) cg_bind(cg, v->delems[j], v->delemlens[j], cg->last_dests[j]);
        return 1;
    }
    return 0;
}

/* one shape of `let`: `let [a, b, ...rest] = arr`. Returns 1 when the declaration was this shape (handled), 0 to try the next. */
static int lower_let_array_pattern(cg_ctx *cg, tc_vardecl *v) {
    if (v->dkind == '[' && v->init) {   /* let [a, b, c] = arr  /  let [first, ...rest] = arr (rest = arr[k..len] via ARRAY_SLICE) */
        tc_vreg arr = lower_expr(cg, v->init);
        if (arr == TC_VREG_NONE) return 1;
        tc_sem *at = expr_sem(cg, v->init);
        if (at && at->kind == TCS_NULLABLE) at = at->elem;
        tc_sem *desem = (at && at->kind == TCS_ARRAY) ? at->elem : NULL;
        tc_ir_type ety = desem ? tc_codegen_irtype(desem) : tc_ir_scalar_t(TC_IRS_I64);
        int denull = sem_scalar_nullable(desem);      /* int?[]: each element read carries its null bit */
        for (int j = 0; j < v->ndelems; j++) {
            if (!v->delems[j]) continue;
            if (j == v->drest) {                          /* rest = arr[j .. length] via ARRAY_SLICE */
                tc_vreg len = tc_ir_new_reg(cg->fn);
                tc_ir_instr *ln = tc_ir_emit(cg->fn, TC_IROP_ARRAY_LENGTH); ln->dest = len; ln->a = arr; ln->type = tc_ir_scalar_t(TC_IRS_U64);
                tc_vreg start = tc_ir_new_reg(cg->fn);
                tc_ir_instr *st = tc_ir_emit(cg->fn, TC_IROP_CONST_INT); st->dest = start; st->imm = j; st->type = tc_ir_scalar_t(TC_IRS_U64);
                tc_vreg rest = tc_ir_new_reg(cg->fn);
                tc_ir_instr *sl = tc_ir_emit(cg->fn, TC_IROP_ARRAY_SLICE); sl->dest = rest; sl->a = arr; sl->b = start; sl->c = len; sl->type = tc_ir_ptr_t(TC_IRP_ARRAY);
                cg_bind(cg, v->delems[j], v->delemlens[j], rest);
                continue;
            }
            tc_vreg idx = tc_ir_new_reg(cg->fn);
            tc_ir_instr *ci = tc_ir_emit(cg->fn, TC_IROP_CONST_INT); ci->dest = idx; ci->imm = j; ci->type = tc_ir_scalar_t(TC_IRS_U64);
            tc_vreg d = tc_ir_new_reg(cg->fn);
            tc_ir_instr *g = tc_ir_emit(cg->fn, TC_IROP_ARRAY_GET); g->dest = d; g->a = arr; g->b = idx; g->type = ety;
            if (denull) { mark_nb_read(cg, g, d); }   /* ARRAY_GET_NB (layered nullables_array_destructure_with_bnt) */
            cg_bind(cg, v->delems[j], v->delemlens[j], d);
        }
        return 1;
    }
    return 0;
}

/* `...rest` of a struct: a NEW struct of the fields of `obj` not named in `taken`, in field order. */
tc_vreg lower_struct_rest(cg_ctx *cg, tc_vreg obj, tc_sem *st, int is_class, const char **taken, const int *takenlen, int ntaken) {
    int nsf = struct_field_count(st), nrem = 0;
    int *keep = tc_arena_alloc(cg->arena, sizeof(int) * (size_t)(nsf > 0 ? nsf : 1));
    for (int fi = 0; fi < nsf; fi++) {
        int flen = 0; const char *fname = struct_field_name_at(st, fi, &flen);
        int hit = 0;
        for (int o = 0; o < ntaken && fname && !hit; o++)
            hit = taken[o] && takenlen[o] == flen && memcmp(taken[o], fname, (size_t)flen) == 0;
        if (!hit) keep[nrem++] = fi;
    }
    tc_vreg rs = tc_ir_new_reg(cg->fn);
    tc_ir_instr *sa = tc_ir_emit(cg->fn, TC_IROP_STRUCT_ALLOC);
    sa->dest = rs; sa->imm = nrem; sa->type = tc_ir_ptr_t(TC_IRP_STRUCT);
    sa->field_types = alloc_field_array(cg, nrem);
    sa->field_null = (signed char *)tc_arena_alloc(cg->arena, (size_t)(nrem > 0 ? nrem : 1));
    for (int ri = 0; ri < nrem; ri++) {
        int fi = keep[ri], flen = 0;
        const char *fname = struct_field_name_at(st, fi, &flen);
        tc_sem *fsem = struct_field_sem_at(cg, st, fi);
        tc_ir_type fty = fsem ? tc_codegen_irtype(fsem) : tc_ir_scalar_t(TC_IRS_I64);
        if (sa->field_types) sa->field_types[ri] = fty;
        sa->field_null[ri] = sem_scalar_nullable(fsem);
        tc_vreg d = tc_ir_new_reg(cg->fn);
        tc_ir_instr *g = tc_ir_emit(cg->fn, is_class ? TC_IROP_CLASS_GET : TC_IROP_STRUCT_GET);
        g->dest = d; g->a = obj; g->imm = fi; g->type = fty; g->name = fname; g->namelen = flen;
        int fnull = sem_scalar_nullable(fsem);   /* an int? field keeps its null bit across the copy */
        if (fnull) { mark_nb_read(cg, g, d); }
        d = bool_norm2(cg, d, fty);   /* bool store boundary: 0/1 */
        tc_ir_instr *ss = tc_ir_emit(cg->fn, TC_IROP_STRUCT_SET); ss->a = rs; ss->b = d;
        ss->imm = ri; ss->type = fty; ss->name = fname; ss->namelen = flen;
        if (fnull) { ss->nb = 1 | 2; }
    }
    return rs;
}

/* one shape of `let`: `let { x, y, ...rest } = struct/class`. Returns 1 when the declaration was this shape (handled), 0 to try the next. */
static int lower_let_struct_pattern(cg_ctx *cg, tc_vardecl *v) {
    if (v->dkind == '{' && v->init) {                 /* let { x, y } = struct/class */
        tc_vreg obj = lower_expr(cg, v->init);
        if (obj == TC_VREG_NONE) return 1;
        tc_sem *st = expr_sem(cg, v->init);
        tc_ir_type ot = tc_codegen_irtype(st);
        int is_class = ot.tag == TC_IRT_PTR && ot.u.ptr == TC_IRP_CLASS;
        for (int j = 0; j < v->ndelems; j++) {
            if (!v->delems[j] || j == v->drest) continue;
            const char *fname = (v->dfields && v->dfields[j]) ? v->dfields[j] : v->delems[j];
            int flen = (v->dfields && v->dfields[j]) ? v->dfieldlens[j] : v->delemlens[j];
            int fidx = field_index(st, fname, flen);
            if (fidx < 0) continue;
            tc_sem *fsem = struct_field_sem(cg, st, fname, flen);
            tc_ir_type fty = fsem ? tc_codegen_irtype(fsem) : tc_ir_scalar_t(TC_IRS_I64);
            tc_vreg d = tc_ir_new_reg(cg->fn);
            tc_ir_instr *g = tc_ir_emit(cg->fn, is_class ? TC_IROP_CLASS_GET : TC_IROP_STRUCT_GET);
            g->dest = d; g->a = obj; g->imm = fidx;
            g->type = fty; g->name = fname; g->namelen = flen;
            if (sem_scalar_nullable(fsem)) { mark_nb_read(cg, g, d); }
            cg_bind(cg, v->delems[j], v->delemlens[j], d);
        }
        if (v->drest >= 0 && v->drest < v->ndelems && v->delems[v->drest]) {
            size_t tcap = (size_t)(v->ndelems > 0 ? v->ndelems : 1);
            const char **taken = tc_arena_alloc(cg->arena, sizeof(*taken) * tcap);
            int *takenlen = tc_arena_alloc(cg->arena, sizeof(*takenlen) * tcap), ntaken = 0;
            for (int o = 0; o < v->ndelems; o++) {
                if (o == v->drest) continue;
                taken[ntaken] = (v->dfields && v->dfields[o]) ? v->dfields[o] : v->delems[o];
                takenlen[ntaken++] = (v->dfields && v->dfields[o]) ? v->dfieldlens[o] : v->delemlens[o];
            }
            tc_vreg rs = lower_struct_rest(cg, obj, st, is_class, taken, takenlen, ntaken);
            cg_bind(cg, v->delems[v->drest], v->delemlens[v->drest], rs);
        }
        return 1;
    }
    return 0;
}

/* the plain shape of `let`: `let x[: T] [= init]` — one slot, the SAME rules as an assignment; `let p = spawn f()` binds the spawn register directly */
static void lower_let_simple(cg_ctx *cg, tc_vardecl *v) {
    if (v->dkind) return;                           /* tuple/spread destructuring: later */
    if (!v->name) { if (v->init) lower_expr(cg, v->init); return; }   /* `let _ = init` */
    /* `let p = spawn f()` binds the process handle DIRECTLY to the spawn's register
     * instead of copying it into a fresh one. Not an optimisation — a correctness
     * requirement. typev's PROC_GET_ERR allocates but never sets `core->gc_saved_pc`
     * (one of only two opcodes that don't), so a collection there maps the frame at
     * the last setter's pc — PROC_START, from this very spawn. That map marks the
     * register the handle occupied THEN; a copy moves it, and the handle is no longer
     * a root, so the error message it owns is collected. Coalescing happens to merge
     * the two at default opt, which is the only reason that level worked; at
     * `TYPEC_OPT=none` it did not. */
    /* An annotation cannot change the representation here — a spawn yields a
     * process handle and `process<T>` is the only type that accepts it — so the
     * direct bind is safe with or without one. */
    if (v->init && v->init->kind == TC_E_SPAWN) {
        tc_vreg sr = lower_expr(cg, v->init);
        if (sr != TC_VREG_NONE) { cg_bind(cg, v->name, v->namelen, sr); return; }
    }
    tc_vreg r = tc_ir_new_reg(cg->fn);
    if (v->init) {                                    /* `let x: T = init` — the SAME slot rules as an assignment:
                                                       * the value against the declared (else inferred) type, copied
                                                       * into the slot with a definite null bit */
        tc_sem *bt = v->type ? tc_lower_type_scoped(cg->cc->sem, cg_scope(cg), v->type) : expr_sem(cg, v->init);
        if (cg->ngbinds > 0 && bt) bt = tc_subst(cg->cc->sem, bt, cg->gbinds, cg->ngbinds);
        tc_ir_type slot_t = bt ? tc_codegen_irtype(bt) : expr_irtype(cg, v->init);
        tc_vreg iv = coerce_scalar(cg, lower_expr_as(cg, v->init, bt), lowered_irtype(cg, v->init, bt), slot_t);   /* a literal adapted to the slot */
        if (iv != TC_VREG_NONE) emit_mov_into(cg, r, iv, slot_t, bt);
    }
    cg_bind(cg, v->name, v->namelen, r);
    if (cg->ngbinds > 0 && !v->type && v->init && v->init->kind == TC_E_CALL) {
        tc_sem *it = expr_sem(cg, v->init);      /* re-picked for THIS instantiation */
        if (it && it != (tc_sem *)v->init->sem) cg_bind_sem(cg, v->name, v->namelen, it);
    }
}

/* A global destructuring: the pattern binds its names as locals of the prologue, each then
 * stored into its global. */
void lower_global_pattern(cg_ctx *cg, tc_vardecl *v) {
    int nvars = cg->nvars;
    if (lower_let_inbox(cg, v) || lower_let_call_tuple(cg, v) ||
        lower_let_array_pattern(cg, v) || lower_let_struct_pattern(cg, v)) {
        for (int k = 0; k < v->ndelems; k++) {
            tc_vardecl *ev = &v->dvars[k];
            int gi = ev->name ? global_of_decl(cg, ev) : -1;
            tc_vreg r = gi >= 0 ? cg_lookup(cg, ev->name, ev->namelen) : TC_VREG_NONE;
            if (r == TC_VREG_NONE) continue;
            r = bool_norm2(cg, r, cg->prog->globals[gi].type);
            cg_global_store(cg, gi, r);
        }
    }
    cg->nvars = nvars;
}

/* `TC_S_LET`: each declared variable is lowered by the first shape that claims it */
static void lower_s_let(cg_ctx *cg, tc_stmt *s) {
    for (int i = 0; i < s->nvars; i++) {
        tc_vardecl *v = &s->vars[i];
        if (lower_let_inbox(cg, v) || lower_let_call_tuple(cg, v) ||
            lower_let_array_pattern(cg, v) || lower_let_struct_pattern(cg, v)) continue;
        lower_let_simple(cg, v);
    }
}

/* `TC_S_EXPR` */
static void lower_s_expr(cg_ctx *cg, tc_stmt *s) {
    if (!s->expr) return;
    if (s->expr->kind == TC_E_YIELD) cg->drop_yield = s->expr;
    lower_expr(cg, s->expr);
}

/* `TC_S_IF` */
static void lower_s_if(cg_ctx *cg, tc_stmt *s) {
    int cst_t;                             /* TC_OPT_FOLD: literal-proven outcome → dead branch never lowered */
    if (tc_opt_enabled(TC_OPT_FOLD) && (cst_t = lit_truth(s->cond)) >= 0) {
        if (!ast_pure(s->cond)) lower_expr(cg, s->cond);   /* keep the condition's effects, drop the test */
        if (cst_t) lower_stmt(cg, s->then_s);
        else if (s->else_s) lower_stmt(cg, s->else_s);
        return;
    }
    int fixed = cg_cond_fixed(cg, s->cond);
    if (fixed >= 0) {                      /* the path this instance cannot take does not exist */
        if (!ast_pure(s->cond)) lower_expr(cg, s->cond);
        if (fixed) lower_stmt(cg, s->then_s);
        else if (s->else_s) lower_stmt(cg, s->else_s);
        return;
    }
    int Lthen = tc_ir_new_label(cg->fn), Lelse = tc_ir_new_label(cg->fn), Lend = tc_ir_new_label(cg->fn);
    lower_cond_br(cg, s->cond, Lthen, s->else_s ? Lelse : Lend);
    emit_label(cg, Lthen);
    lower_stmt(cg, s->then_s);
    if (s->else_s) { emit_jmp(cg, Lend); emit_label(cg, Lelse); lower_stmt(cg, s->else_s); }
    emit_label(cg, Lend);
}

/* `TC_S_WHILE` */
static void lower_s_while(cg_ctx *cg, tc_stmt *s) {
    int cst_t;                             /* TC_OPT_FOLD: `while true` loses its per-iteration test entirely */
    if (tc_opt_enabled(TC_OPT_FOLD) && (cst_t = lit_truth(s->cond)) >= 0) {
        if (!cst_t) {                                      /* never entered: effects once, no loop */
            if (!ast_pure(s->cond)) lower_expr(cg, s->cond);
            return;
        }
        int Lc2 = tc_ir_new_label(cg->fn), Le2 = tc_ir_new_label(cg->fn);
        emit_label(cg, Lc2);
        if (!ast_pure(s->cond)) lower_expr(cg, s->cond);   /* effects still run each iteration */
        if (cg->nloops < 32) { cg->loops[cg->nloops].brk = Le2; cg->loops[cg->nloops].cont = Lc2; cg->nloops++; }
        lower_stmt(cg, s->then_s);
        if (cg->nloops > 0) cg->nloops--;
        emit_jmp(cg, Lc2);
        emit_label(cg, Le2);
        return;
    }
    int Lcond = tc_ir_new_label(cg->fn), Lbody = tc_ir_new_label(cg->fn), Lend = tc_ir_new_label(cg->fn);
    emit_label(cg, Lcond);
    lower_cond_br(cg, s->cond, Lbody, Lend);
    emit_label(cg, Lbody);
    if (cg->nloops < 32) { cg->loops[cg->nloops].brk = Lend; cg->loops[cg->nloops].cont = Lcond; cg->nloops++; }
    lower_stmt(cg, s->then_s);
    if (cg->nloops > 0) cg->nloops--;
    emit_jmp(cg, Lcond);
    emit_label(cg, Lend);
}

/* `TC_S_DOWHILE`: body runs once, then while cond */
static void lower_s_dowhile(cg_ctx *cg, tc_stmt *s) {
    int Lbody = tc_ir_new_label(cg->fn), Lcond = tc_ir_new_label(cg->fn), Lend = tc_ir_new_label(cg->fn);
    emit_label(cg, Lbody);
    if (cg->nloops < 32) { cg->loops[cg->nloops].brk = Lend; cg->loops[cg->nloops].cont = Lcond; cg->nloops++; }
    lower_stmt(cg, s->then_s);
    if (cg->nloops > 0) cg->nloops--;
    emit_label(cg, Lcond);
    lower_cond_br(cg, s->cond, Lbody, Lend);
    emit_label(cg, Lend);
}

/* `TC_S_FOR` */
static void lower_s_for(cg_ctx *cg, tc_stmt *s) {
    if (s->init) lower_stmt(cg, s->init);
    int Lcond = tc_ir_new_label(cg->fn), Lbody = tc_ir_new_label(cg->fn),
        Lstep = tc_ir_new_label(cg->fn), Lend = tc_ir_new_label(cg->fn);
    emit_label(cg, Lcond);
    if (s->cond) lower_cond_br(cg, s->cond, Lbody, Lend);
    else emit_jmp(cg, Lbody);
    emit_label(cg, Lbody);
    if (cg->nloops < 32) { cg->loops[cg->nloops].brk = Lend; cg->loops[cg->nloops].cont = Lstep; cg->nloops++; }
    lower_stmt(cg, s->then_s);
    if (cg->nloops > 0) cg->nloops--;
    emit_label(cg, Lstep);
    if (s->update) lower_expr(cg, s->update);
    emit_jmp(cg, Lcond);
    emit_label(cg, Lend);
}

/* the four labels every `foreach` shape shares: cond → body → step → cond, end */
typedef struct { int cond, body, step, end; } foreach_labels;

/* one shape of `foreach`: over a coroutine — `while co.alive { v = co(args); body }`, the instance and arguments saved */
static void lower_foreach_coro(cg_ctx *cg, tc_stmt *s, const foreach_labels *lb) {
    tc_ir_func *f = cg->fn;
    /* foreach over a coroutine: `while co.alive { v = co(); body }` — checks alive
     * BEFORE each resume, so every value (incl. the returned one) is visited and an
     * already-Completed coroutine iterates zero times */
    tc_expr *call = s->iter;
    tc_sem *inst = (tc_sem *)s->coro_inst;
    tc_vreg co = lower_saved(cg, call->a);
    if (co == TC_VREG_NONE) return;
    tc_vreg *args = NULL; signed char *anb = NULL; int nargs = 0;
    if (!lower_coro_saved_args(cg, call, &args, &anb, &nargs)) return;
    tc_vreg cidx = tc_ir_new_reg(f);                  /* `foreach i, v`: i = 0-based counter */
    tc_ir_instr *cz = tc_ir_emit(f, TC_IROP_CONST_INT); cz->dest = cidx; cz->imm = 0; cz->type = tc_ir_scalar_t(TC_IRS_U64);
    emit_label(cg, lb->cond);
    tc_vreg st = tc_ir_new_reg(f);
    tc_ir_instr *si = tc_ir_emit(f, TC_IROP_CORO_STATE); si->dest = st; si->a = co; si->type = tc_ir_scalar_t(TC_IRS_U64);
    tc_vreg three = tc_ir_new_reg(f);
    tc_ir_instr *c3 = tc_ir_emit(f, TC_IROP_CONST_INT); c3->dest = three; c3->imm = 3; c3->type = tc_ir_scalar_t(TC_IRS_U64);
    tc_vreg alive = tc_ir_new_reg(f);
    tc_ir_instr *ne = tc_ir_emit(f, TC_IROP_CMP_NE); ne->dest = alive; ne->a = st; ne->b = three; ne->type = tc_ir_scalar_t(TC_IRS_U64);
    emit_br(cg, alive, lb->body, lb->end);
    emit_label(cg, lb->body);
    int csaved = cg->nvars;
    cg->last_dests = NULL; cg->last_ndests = 0;
    tc_vreg v = emit_coro_saved_resume(cg, co, inst, args, anb, nargs);   /* THE resume (yield type, null bit) */
    if (v == TC_VREG_NONE) return;
    for (int i = 0; i < s->ntnames && i < cg->last_ndests; i++)
        if (!(s->tlens[i] == 1 && s->tnames[i][0] == '_')) cg_bind(cg, s->tnames[i], s->tlens[i], cg->last_dests[i]);
    if (s->var1) cg_bind(cg, s->var1, s->var1len, v);
    if (s->var2) cg_bind(cg, s->var2, s->var2len, cidx);
    if (cg->nloops < 32) { cg->loops[cg->nloops].brk = lb->end; cg->loops[cg->nloops].cont = lb->step; cg->nloops++; }
    lower_stmt(cg, s->then_s);
    if (cg->nloops > 0) cg->nloops--;
    cg->nvars = csaved;
    emit_label(cg, lb->step);
    tc_vreg cone = tc_ir_new_reg(f);
    tc_ir_instr *ic = tc_ir_emit(f, TC_IROP_CONST_INT); ic->dest = cone; ic->imm = 1; ic->type = tc_ir_scalar_t(TC_IRS_U64);
    tc_ir_instr *ca = tc_ir_emit(f, TC_IROP_ADD); ca->dest = cidx; ca->a = cidx; ca->b = cone; ca->type = tc_ir_scalar_t(TC_IRS_U64);
    emit_jmp(cg, lb->cond);
    emit_label(cg, lb->end);
}

/* one shape of `foreach`: over a class / interface — the `Iterable<U, V>` protocol (getIterator / hasNext / next), all virtual dispatch */
static void lower_foreach_iterable(cg_ctx *cg, tc_stmt *s, const foreach_labels *lb) {
    tc_ir_func *f = cg->fn;
    /* the `Iterable<U, V>` protocol: it = coll.getIterator();
     * while it.hasNext() { let (k, v) = it.next(); body } — all virtual dispatch */
    tc_vreg coll = lower_saved(cg, s->iter);
    if (coll == TC_VREG_NONE) return;
    int direct_iter = 0;                 /* the collection IS the iterator (hasNext/next, no getIterator) */
    {
        tc_sem *isem = expr_sem(cg, s->iter);
        if (isem && isem->kind == TCS_NULLABLE) isem = isem->elem;
        if (isem && isem->kind == TCS_NOMINAL && isem->decl) {
            tc_decl *idc = (tc_decl *)isem->decl;
            if (idc->kind == TC_D_TYPE && idc->aliased && idc->aliased->kind == TC_T_CLASS) {
                int has_gi = 0, has_next = 0;
                for (int q = 0; q < idc->aliased->nmethods; q++) {
                    tc_method *mm = &idc->aliased->methods[q];
                    if (mm->namelen == 11 && memcmp(mm->name, "getIterator", 11) == 0) has_gi = 1;
                    if (mm->namelen == 4 && memcmp(mm->name, "next", 4) == 0) has_next = 1;
                }
                direct_iter = !has_gi && has_next;
            }
        }
    }
    /* the protocol's three calls dispatch like any method call: the receiver's method by name
     * (through impls / super interfaces), keyed by its DISPATCH name — a class overloading
     * `next` by type elsewhere in the program must not turn every foreach into slot -1 */
    tc_sem *csem = expr_sem(cg, s->iter);
    tc_vreg it;
    if (direct_iter) it = coll;          /* reference protocol: iterate the object itself */
    else {
        it = tc_ir_new_reg(f);
        tc_ir_instr *in = emit_protocol_call(cg, coll, csem, "getIterator", 11, tc_ir_ptr_t(TC_IRP_CLASS));
        if (!in) return;
        in->dests = (tc_vreg *)tc_arena_alloc(cg->arena, sizeof(tc_vreg)); in->dests[0] = it; in->ndests = 1;
    }
    tc_sem *itsem = direct_iter ? csem : NULL;   /* the iterator's static type: getIterator's declared result */
    if (!direct_iter) {
        const tc_method *gim = resolved_method(cg, NULL, csem, "getIterator", 11, 0);
        tc_gbind cgb2[TC_MAX_GENERICS]; method_ctx cmc2 = { cgb2, recv_class_binds(csem, cgb2, TC_MAX_GENERICS), NULL, 0, class_decl_of(csem) };
        itsem = gim ? method_ret_sem_at(cg, gim, &cmc2) : NULL;
    }
    emit_label(cg, lb->cond);
    tc_vreg hn = tc_ir_new_reg(f);
    {
        tc_ir_instr *in = emit_protocol_call(cg, it, itsem, "hasNext", 7, tc_ir_scalar_t(TC_IRS_BOOL));
        if (!in) return;
        in->dests = (tc_vreg *)tc_arena_alloc(cg->arena, sizeof(tc_vreg)); in->dests[0] = hn; in->ndests = 1;
    }
    emit_br(cg, hn, lb->body, lb->end);
    emit_label(cg, lb->body);
    int isaved = cg->nvars;
    tc_vreg kv0 = tc_ir_new_reg(f), kv1 = tc_ir_new_reg(f);
    {
        tc_ir_instr *in = emit_protocol_call(cg, it, itsem, "next", 4, tc_ir_scalar_t(TC_IRS_I64));
        if (!in) return;
        in->dests = (tc_vreg *)tc_arena_alloc(cg->arena, sizeof(tc_vreg) * 2);
        in->dests[0] = kv0; in->dests[1] = kv1; in->ndests = 2;   /* (key, value) tuple copy-out */
        /* Type the tuple dests from next()'s return sem — hand-rolled dests
         * without desttypes inherit the call's scalar type, and a ptr-typed
         * key/value then never reaches a GC map (collected while live). */
        const tc_method *nm = resolved_method(cg, NULL, itsem, "next", 4, 0);
        tc_gbind ngb[TC_MAX_GENERICS]; method_ctx nmc = { ngb, recv_class_binds(itsem, ngb, TC_MAX_GENERICS), NULL, 0, class_decl_of(itsem) };
        tc_sem *nrs = nm ? method_ret_sem_at(cg, nm, &nmc) : NULL;
        if (nrs) call_shape_dests(cg, in, nrs);
    }
    if (s->var1) cg_bind(cg, s->var1, s->var1len, kv1);   /* value */
    if (s->var2) cg_bind(cg, s->var2, s->var2len, kv0);   /* key/index */
    if (cg->nloops < 32) { cg->loops[cg->nloops].brk = lb->end; cg->loops[cg->nloops].cont = lb->cond; cg->nloops++; }
    lower_stmt(cg, s->then_s);
    if (cg->nloops > 0) cg->nloops--;
    cg->nvars = isaved;
    emit_jmp(cg, lb->cond);
    emit_label(cg, lb->end);
}

/* branch on a fresh comparison: a compare result is only ever read by the branch right after it */
static void emit_cmp_br(cg_ctx *cg, tc_ir_op op, tc_vreg a, tc_vreg b, tc_ir_type ty, int Ltrue, int Lfalse) {
    tc_vreg cond = tc_ir_new_reg(cg->fn);
    tc_ir_instr *c = tc_ir_emit(cg->fn, op); c->dest = cond; c->a = a; c->b = b; c->type = ty;
    emit_br(cg, cond, Ltrue, Lfalse);
}

static tc_vreg emit_const_u64(cg_ctx *cg, int64_t v) {
    tc_vreg d = tc_ir_new_reg(cg->fn);
    tc_ir_instr *c = tc_ir_emit(cg->fn, TC_IROP_CONST_INT); c->dest = d; c->imm = v; c->type = tc_ir_scalar_t(TC_IRS_U64);
    return d;
}

static tc_vreg emit_sub_u64(cg_ctx *cg, tc_vreg a, tc_vreg b) {
    tc_vreg d = tc_ir_new_reg(cg->fn);
    tc_ir_instr *s = tc_ir_emit(cg->fn, TC_IROP_SUB); s->dest = d; s->a = a; s->b = b; s->type = tc_ir_scalar_t(TC_IRS_U64);
    return d;
}

/* idx + step cannot pass the type's limit on a VM FORL back edge, whose add wraps */
static int range_add_is_safe(const tc_stmt *s, uint64_t step, int is_signed, int is_byte) {
    if (step == 1u || is_byte) return 1;
    if (!s->iter_end || s->iter_end->kind != TC_E_INT) return 0;
    uint64_t room = (is_signed ? (uint64_t)INT64_MAX : UINT64_MAX) - (step - 1u);
    return tc_int_literal(s->iter_end->tok.start) <= room;
}

/* one shape of `foreach`: an integer range (spec 2.10.7.2). Start, end and step are saved once, a zero step
 * fails before the first test, and the next value is taken only when it stays strictly before the end,
 * measured in unsigned distance so that it cannot wrap. */
static void lower_foreach_range(cg_ctx *cg, tc_stmt *s, const foreach_labels *lb) {
    tc_ir_func *f = cg->fn;
    tc_sem *rs = (tc_sem *)s->range_sem;
    if (!rs) {
        tc_diag_print(TC_RULE_TCE900, "internal: range foreach has no checker-stamped loop-variable type — refusing to "
                        "guess the compare signedness\n");
        cg->fn->errors++;
        return;
    }
    if (rs->kind == TCS_NULLABLE) rs = rs->elem;
    tc_ir_type ety = tc_codegen_irtype(rs);
    int is_signed = tc_ir_is_signed_int(ety), is_byte = rs->kind == TCS_BYTE;
    tc_ir_type cty = tc_ir_scalar_t(is_signed ? TC_IRS_I64 : TC_IRS_U64), u64 = tc_ir_scalar_t(TC_IRS_U64);
    tc_expr *se = s->iter_step;
    tc_expr *lit = se && se->kind == TC_E_UNARY && se->op == TC_TOK_MINUS ? se->a : se;
    int literal = !se || (lit && lit->kind == TC_E_INT);
    int positive = !se || se->kind == TC_E_INT || (!literal && expr_sem(cg, se) && expr_sem(cg, se)->kind != TCS_INT);
    int negative = literal && !positive;
    uint64_t stepk = se ? (literal ? tc_int_literal(lit->tok.start) : 0u) : 1u;

    tc_vreg idx = tc_ir_new_reg(f);
    tc_vreg st = lower_expr(cg, s->iter);
    if (st == TC_VREG_NONE) return;
    emit_mov(cg, idx, st, ety);
    tc_vreg limit = lower_saved(cg, s->iter_end);
    if (limit == TC_VREG_NONE) return;
    tc_vreg stepv = se ? lower_saved(cg, se) : emit_const_u64(cg, 1);
    if (stepv == TC_VREG_NONE) return;

    int use_for = positive && literal && tc_opt_enabled(TC_OPT_FORLOOP) && stepk <= (uint64_t)INT64_MAX &&
                  range_add_is_safe(s, stepk, is_signed, is_byte);
    tc_vreg stepreg = stepv, magnitude = TC_VREG_NONE, zero = TC_VREG_NONE;
    if (use_for) {
        stepreg = emit_const_u64(cg, (int64_t)stepk);
        tc_ir_instr *fp = tc_ir_emit(f, TC_IROP_FOR_PREP); fp->a = idx; fp->b = limit; fp->c = stepreg; fp->type = cty;
        fp->label_false = lb->end; fp->label_true = lb->body;
    } else {
        zero = emit_const_u64(cg, 0);
        if (!literal) {
            tc_vreg z = tc_ir_new_reg(f);
            tc_ir_instr *eq = tc_ir_emit(f, TC_IROP_CMP_EQ); eq->dest = z; eq->a = stepv; eq->b = zero; eq->type = u64;
            emit_trap_if(cg, z, "range step is zero", TV_TRAP_ZERO_STEP);
        }
        if (!positive) magnitude = emit_sub_u64(cg, zero, stepv);
        int Lup = tc_ir_new_label(f), Ldown = tc_ir_new_label(f);
        if (!positive && !negative) emit_cmp_br(cg, TC_IROP_CMP_LT, stepv, zero, tc_ir_scalar_t(TC_IRS_I64), Ldown, Lup);
        if (!negative) {
            emit_label(cg, Lup);
            emit_cmp_br(cg, TC_IROP_CMP_LT, idx, limit, cty, lb->body, lb->end);
        }
        if (!positive) {
            emit_label(cg, Ldown);
            emit_cmp_br(cg, TC_IROP_CMP_GT, idx, limit, cty, lb->body, lb->end);
        }
    }
    emit_label(cg, lb->body);
    int saved = cg->nvars;
    if (s->var1) cg_bind(cg, s->var1, s->var1len, idx);
    if (s->var2) cg_bind(cg, s->var2, s->var2len, idx);
    if (cg->nloops < 32) { cg->loops[cg->nloops].brk = lb->end; cg->loops[cg->nloops].cont = lb->step; cg->nloops++; }
    lower_stmt(cg, s->then_s);
    if (cg->nloops > 0) cg->nloops--;
    cg->nvars = saved;
    emit_label(cg, lb->step);
    if (use_for) {                                        /* FORL: idx += step; if (idx < limit) goto body */
        tc_ir_instr *fl = tc_ir_emit(f, TC_IROP_FOR_LOOP); fl->dest = idx; fl->a = idx; fl->b = limit; fl->c = stepreg; fl->type = cty;
        /* dest = idx as well as a = idx: FORL WRITES the induction variable. Without the def every
         * def-use pass sees one definition (the MOV from the start value) and folds the loop
         * variable to a constant -- `i * j` became `#0` in a nested loop. */
        fl->label_true = lb->body; fl->label_false = lb->end;
        emit_label(cg, lb->end);
        return;
    }
    int Lup = tc_ir_new_label(f), Ldown = tc_ir_new_label(f), Lnext = tc_ir_new_label(f);
    if (!positive && !negative) emit_cmp_br(cg, TC_IROP_CMP_LT, stepv, zero, tc_ir_scalar_t(TC_IRS_I64), Ldown, Lup);
    if (!negative) {
        emit_label(cg, Lup);
        emit_cmp_br(cg, TC_IROP_CMP_GT, emit_sub_u64(cg, limit, idx), stepv, u64, Lnext, lb->end);
    }
    if (!positive) {
        emit_label(cg, Ldown);
        emit_cmp_br(cg, TC_IROP_CMP_GT, emit_sub_u64(cg, idx, limit), magnitude, u64, Lnext, lb->end);
    }
    emit_label(cg, Lnext);
    tc_ir_instr *ad = tc_ir_emit(f, TC_IROP_ADD); ad->dest = idx; ad->a = idx; ad->b = stepv; ad->type = u64;
    emit_jmp(cg, lb->body);
    emit_label(cg, lb->end);
}

/* one shape of `foreach`: over an array — the reference and its length are saved, `elem = arr[idx]` per turn */
static void lower_foreach_array(cg_ctx *cg, tc_stmt *s, const foreach_labels *lb) {
    tc_ir_func *f = cg->fn;
    tc_ir_type u64 = tc_ir_scalar_t(TC_IRS_U64), ety = tc_ir_scalar_t(TC_IRS_I64);
    tc_vreg idx = tc_ir_new_reg(f);
    tc_vreg arr = lower_saved(cg, s->iter);
    if (arr == TC_VREG_NONE) return;
    tc_sem *as = expr_sem(cg, s->iter);
    if (as && as->kind == TCS_NULLABLE) as = as->elem;
    if (as && as->kind == TCS_ARRAY) ety = tc_codegen_irtype(as->elem);
    tc_ir_instr *z = tc_ir_emit(f, TC_IROP_CONST_INT); z->dest = idx; z->imm = 0; z->type = u64;
    tc_vreg limit = tc_ir_new_reg(f);
    tc_ir_instr *ln = tc_ir_emit(f, TC_IROP_ARRAY_LENGTH); ln->dest = limit; ln->a = arr; ln->type = u64;
    emit_label(cg, lb->cond);
    emit_cmp_br(cg, TC_IROP_CMP_LT, idx, limit, u64, lb->body, lb->end);
    emit_label(cg, lb->body);
    int saved = cg->nvars;
    tc_vreg elem = tc_ir_new_reg(f);
    tc_ir_instr *gg = tc_ir_emit(f, TC_IROP_ARRAY_GET); gg->dest = elem; gg->a = arr; gg->b = idx; gg->type = ety;
    if (as && as->kind == TCS_ARRAY && sem_scalar_nullable(as->elem)) {   /* foreach over T?[]: the element read carries its null bit */
        gg->nb = 1; f->has_bnt = 1; cg_mark_snull(cg, elem);
    }
    if (s->var1) cg_bind(cg, s->var1, s->var1len, elem);
    if (s->var2) cg_bind(cg, s->var2, s->var2len, idx);   /* `foreach i, x in arr`: i = the index */
    if (cg->nloops < 32) { cg->loops[cg->nloops].brk = lb->end; cg->loops[cg->nloops].cont = lb->step; cg->nloops++; }
    lower_stmt(cg, s->then_s);
    if (cg->nloops > 0) cg->nloops--;
    cg->nvars = saved;
    emit_label(cg, lb->step);
    tc_vreg one = emit_const_u64(cg, 1);
    tc_ir_instr *ad = tc_ir_emit(f, TC_IROP_ADD); ad->dest = idx; ad->a = idx; ad->b = one; ad->type = u64;
    emit_jmp(cg, lb->cond);
    emit_label(cg, lb->end);
}

/* `foreach c in str`: a byte cursor over the saved string, one code point at a time. Linear. */
static void lower_foreach_string(cg_ctx *cg, tc_stmt *s, const foreach_labels *lb) {
    tc_ir_func *f = cg->fn;
    tc_ir_type u64 = tc_ir_scalar_t(TC_IRS_U64);
    tc_vreg idx = tc_ir_new_reg(f), cursor = tc_ir_new_reg(f), limit = tc_ir_new_reg(f);
    tc_vreg str = lower_saved(cg, s->iter);
    if (str == TC_VREG_NONE) return;
    tc_ir_instr *z = tc_ir_emit(f, TC_IROP_CONST_INT); z->dest = idx; z->imm = 0; z->type = u64;
    tc_ir_instr *y = tc_ir_emit(f, TC_IROP_CONST_INT); y->dest = cursor; y->imm = 0; y->type = u64;
    tc_ir_instr *ln = tc_ir_emit(f, TC_IROP_STR_OP); ln->dest = limit; ln->a = str; ln->imm = TC_STR_BYTES_LENGTH; ln->type = u64;
    emit_label(cg, lb->cond);
    emit_cmp_br(cg, TC_IROP_CMP_LT, cursor, limit, u64, lb->body, lb->end);
    emit_label(cg, lb->body);
    int saved = cg->nvars;
    tc_vreg ch = tc_ir_new_reg(f), width = tc_ir_new_reg(f);
    tc_ir_instr *cp = tc_ir_emit(f, TC_IROP_STR_OP);
    cp->dest = ch; cp->a = str; cp->b = cursor; cp->imm = (1 << 6) | TC_STR_CP_AT_BYTE; cp->type = tc_ir_ptr_t(TC_IRP_STRING);
    tc_ir_instr *wd = tc_ir_emit(f, TC_IROP_STR_OP); wd->dest = width; wd->a = ch; wd->imm = TC_STR_BYTES_LENGTH; wd->type = u64;
    tc_ir_instr *ad = tc_ir_emit(f, TC_IROP_ADD); ad->dest = cursor; ad->a = cursor; ad->b = width; ad->type = u64;
    if (s->var1) cg_bind(cg, s->var1, s->var1len, ch);
    if (s->var2) cg_bind(cg, s->var2, s->var2len, idx);
    if (cg->nloops < 32) { cg->loops[cg->nloops].brk = lb->end; cg->loops[cg->nloops].cont = lb->step; cg->nloops++; }
    lower_stmt(cg, s->then_s);
    if (cg->nloops > 0) cg->nloops--;
    cg->nvars = saved;
    emit_label(cg, lb->step);
    tc_vreg one = emit_const_u64(cg, 1);
    tc_ir_instr *inc = tc_ir_emit(f, TC_IROP_ADD); inc->dest = idx; inc->a = idx; inc->b = one; inc->type = u64;
    emit_jmp(cg, lb->cond);
    emit_label(cg, lb->end);
}

/* `TC_S_FOREACH`: `foreach x in arr` / `foreach i in a..b` / `foreach v in co(args)` / `foreach k, v in iterable` */
static void lower_s_foreach(cg_ctx *cg, tc_stmt *s) {
    tc_ir_func *f = cg->fn;
    foreach_labels lb = { tc_ir_new_label(f), tc_ir_new_label(f), tc_ir_new_label(f), tc_ir_new_label(f) };
    tc_ir_type cit = (!s->is_range && s->iter) ? expr_irtype(cg, s->iter) : tc_ir_scalar_t(TC_IRS_I64);
    if (s->coro_inst) lower_foreach_coro(cg, s, &lb);
    else if (!s->is_range && cit.tag == TC_IRT_PTR && (cit.u.ptr == TC_IRP_CLASS || cit.u.ptr == TC_IRP_INTERFACE)) lower_foreach_iterable(cg, s, &lb);
    else if (s->is_range) lower_foreach_range(cg, s, &lb);
    else if (cit.tag == TC_IRT_PTR && cit.u.ptr == TC_IRP_STRING) lower_foreach_string(cg, s, &lb);
    else lower_foreach_array(cg, s, &lb);
}

void lower_stmt(cg_ctx *cg, tc_stmt *s) {
    if (!s) return;
    unsigned line = cg->fn->current_line;
    if (s->line) cg->fn->current_line = s->line;
    switch (s->kind) {
        case TC_S_BLOCK: lower_s_block(cg, s); break;
        case TC_S_FNDECL: lower_s_fndecl(cg, s); break;
        case TC_S_RETURN: lower_s_return(cg, s); break;
        case TC_S_LET: lower_s_let(cg, s); break;
        case TC_S_EXPR: lower_s_expr(cg, s); break;
        case TC_S_IF: lower_s_if(cg, s); break;
        case TC_S_WHILE: lower_s_while(cg, s); break;
        case TC_S_DOWHILE: lower_s_dowhile(cg, s); break;
        case TC_S_FOR: lower_s_for(cg, s); break;
        case TC_S_BREAK:    if (cg->nloops > 0) emit_jmp(cg, cg->loops[cg->nloops - 1].brk);  break;
        case TC_S_CONTINUE: if (cg->nloops > 0) emit_jmp(cg, cg->loops[cg->nloops - 1].cont); break;
        case TC_S_FOREACH: lower_s_foreach(cg, s); break;
        case TC_S_MATCH: lower_s_match(cg, s); break;
        case TC_S_SELECT: lower_s_select(cg, s); break;
        default:
            break;                                                 /* foreach: later slice */
    }
    cg->fn->current_line = line;
}
