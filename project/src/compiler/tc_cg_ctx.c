/**
 * tc_cg_ctx.c - Lowering context primitives: registers, scope bindings, marks (BNT null bit, provably-0/1 bools),
 * the elementary emitters (labels, jumps, moves INTO slots, null tests, traps), numeric coercion,
 * THE slot rule (lower_expr_as: a value against the type of the slot it lands in), truthiness and
 * condition branching, scalar stringification, the TC_OPT_FOLD literal oracles, and the semantic-type
 * helpers every module reads.
 */
#include "tc_cg.h"

/* mark/query whether a vreg holds a scalar-nullable value (carries a runtime null bit) */
void cg_mark_snull(cg_ctx *cg, tc_vreg r) {
    if (r == TC_VREG_NONE) return;
    if ((int)r >= cg->snull_cap) {
        int nc = cg->snull_cap ? cg->snull_cap * 2 : 64;
        while ((int)r >= nc) nc *= 2;
        cg->snull = (unsigned char *)realloc(cg->snull, (size_t)nc);
        memset(cg->snull + cg->snull_cap, 0, (size_t)(nc - cg->snull_cap));
        cg->snull_cap = nc;
    }
    cg->snull[r] = 1;
}

void cg_mark_b01(cg_ctx *cg, tc_vreg r) {
    if (r == TC_VREG_NONE) return;
    if ((int)r >= cg->b01_cap) {
        int nc = cg->b01_cap ? cg->b01_cap * 2 : 64;
        while ((int)r >= nc) nc *= 2;
        cg->b01 = (unsigned char *)realloc(cg->b01, (size_t)nc);
        memset(cg->b01 + cg->b01_cap, 0, (size_t)(nc - cg->b01_cap));
        cg->b01_cap = nc;
    }
    cg->b01[r] = 1;
}

int cg_is_b01(cg_ctx *cg, tc_vreg r) {
    return r != TC_VREG_NONE && (int)r < cg->b01_cap && cg->b01[r];
}

/* Withdraw the "provably 0/1" claim. Needed at a MERGE: the mark propagates along copies
 * (emit_mov), so moving several arms into one register UNIONS their marks — but the merged
 * value is provably 0/1 only if EVERY arm was. One clean arm (a comparison) beside one raw
 * truthy arm (`&&`/`||`'s ISTC/ISFC path) otherwise leaves the merge falsely marked, and
 * bool_norm2 then skips normalisation and lets a raw 256 reach a bool slot. */
void cg_clear_b01(cg_ctx *cg, tc_vreg r) {
    if (r != TC_VREG_NONE && (int)r < cg->b01_cap) cg->b01[r] = 0;
}

int cg_is_snull(cg_ctx *cg, tc_vreg r) {
    return r != TC_VREG_NONE && (int)r < cg->snull_cap && cg->snull[r];
}

void emit_label(cg_ctx *cg, int id) { tc_ir_emit(cg->fn, TC_IROP_LABEL)->imm = id; }

void emit_jmp(cg_ctx *cg, int id)   { tc_ir_emit(cg->fn, TC_IROP_JMP)->imm = id; }

void emit_br(cg_ctx *cg, tc_vreg c, int t, int f) {
    tc_ir_instr *in = tc_ir_emit(cg->fn, TC_IROP_BR); in->a = c; in->label_true = t; in->label_false = f;
}

void emit_mov(cg_ctx *cg, tc_vreg dst, tc_vreg src, tc_ir_type ty) {
    tc_ir_instr *in = tc_ir_emit(cg->fn, TC_IROP_MOV); in->dest = dst; in->a = src; in->type = ty;
    if (cg_is_b01(cg, src)) cg_mark_b01(cg, dst);      /* provable cleanliness follows copies */
    if (cg_is_snull(cg, src)) {                        /* null-ness follows copies too: imm=1 → MOV_RR_N.
                                                        * Without this every if/match merge of a nullable
                                                        * scalar silently dropped null */
        in->imm = 1; cg_mark_snull(cg, dst); cg->fn->has_bnt = 1;
    }
}

/* emit_mov into a SLOT of declared type `slot`: a nullable-scalar slot keeps a definite null bit —
 * a source without one has the bit CLEARED (its register may hold a stale bit from an earlier
 * occupant), and the slot is marked as carrying a bit either way. */
void emit_mov_into(cg_ctx *cg, tc_vreg dst, tc_vreg src, tc_ir_type ty, tc_sem *slot) {
    if (!sem_scalar_nullable(slot)) {                  /* a NON-nullable slot: a plain copy — the value is definite; its
                                                        * register's bit is meaningless and must NOT be inherited as a
                                                        * mark (a merge of `x!` and a param would otherwise be "carrying
                                                        * a bit" that is stale on the param's path) */
        tc_ir_instr *in = tc_ir_emit(cg->fn, TC_IROP_MOV); in->dest = dst; in->a = src; in->type = ty;
        if (cg_is_b01(cg, src)) cg_mark_b01(cg, dst);
        return;
    }
    emit_mov(cg, dst, src, ty);
    if (!cg_is_snull(cg, src)) tc_ir_emit(cg->fn, TC_IROP_CLEAR_NULL)->dest = dst;
    cg_mark_snull(cg, dst); cg->fn->has_bnt = 1;
}

/* THE nullable-scalar READ rule (field / element get, call / resume result): the instruction
 * delivers the slot's null bit into `d` (the _NB opcode variant) and `d` is marked as carrying one. */
void mark_nb_read(cg_ctx *cg, tc_ir_instr *in, tc_vreg d) {
    in->nb = 1; cg_mark_snull(cg, d); cg->fn->has_bnt = 1;
}

/* THE nullable-scalar STORE rule (field / element / global set): the slot's null bit follows the
 * value's REGISTER mark — SET_NB (bit copied) when the value carries one, SET_NB_NN (bit cleared)
 * when it does not; nothing for a slot that is not a nullable scalar. */
void set_nb_bits(cg_ctx *cg, tc_ir_instr *st, tc_vreg val) {
    st->nb = 1 | (cg_is_snull(cg, val) ? 2 : 0);
    cg->fn->has_bnt = 1;
}

void set_nb_store(cg_ctx *cg, tc_ir_instr *st, tc_vreg val, tc_sem *slot) {
    if (sem_scalar_nullable(slot)) set_nb_bits(cg, st, val);
}

/* Materialize a semantic 0/1 bool from a possibly truthy-encoded register at an
 * OBSERVATION BOUNDARY. No-op unless the value is bool-typed AND raw-flagged.
 * Branch-free: double logical-NOT (2 words). */
tc_vreg bool_norm2(cg_ctx *cg, tc_vreg v, tc_ir_type ty) {
    if (v == TC_VREG_NONE) return v;
    if (!(ty.tag == TC_IRT_SCALAR && ty.u.scalar == TC_IRS_BOOL)) return v;
    if (cg_is_b01(cg, v)) return v;                    /* provably clean: free */
    /* A null-bit-carrying (bool?) register must NOT be normalized: the double-NOT computes
     * a FRESH register that carries no BNT bit, destroying null-ness
     * (`bool?[] b; b[0] = null` read back as false). Such registers are already 0/1 by
     * induction: every nullable-bool value originates from CONST_NULL (0) or from a store
     * that was itself normalized while still a plain bool. */
    if (cg_is_snull(cg, v)) return v;
    tc_ir_type bt = tc_ir_scalar_t(TC_IRS_BOOL);
    tc_vreg t = tc_ir_new_reg(cg->fn), d = tc_ir_new_reg(cg->fn);
    tc_ir_instr *n1 = tc_ir_emit(cg->fn, TC_IROP_NOT); n1->dest = t; n1->a = v; n1->type = bt;
    tc_ir_instr *n2 = tc_ir_emit(cg->fn, TC_IROP_NOT); n2->dest = d; n2->a = t; n2->type = bt;
    cg_mark_b01(cg, d);
    return d;
}

/* A struct slot of an f32 holds zero above its low 4 bytes (spec 2.7.2); an f32 register may not. */
tc_vreg f32_slot(cg_ctx *cg, tc_vreg v, tc_ir_type ty) {
    if (v == TC_VREG_NONE || !(ty.tag == TC_IRT_SCALAR && ty.u.scalar == TC_IRS_F32) || cg_is_snull(cg, v)) return v;
    tc_ir_type wide = tc_ir_scalar_t(TC_IRS_I64);
    tc_vreg mask = tc_ir_new_reg(cg->fn), d = tc_ir_new_reg(cg->fn);
    tc_ir_instr *mc = tc_ir_emit(cg->fn, TC_IROP_CONST_INT); mc->dest = mask; mc->imm = 0xFFFFFFFFll; mc->type = wide;
    tc_ir_instr *ba = tc_ir_emit(cg->fn, TC_IROP_BAND); ba->dest = d; ba->a = v; ba->b = mask; ba->type = wide;
    return d;
}

/* Call/spawn/FFI argument boundary: bool bits cross the ABI as 0/1. */
tc_vreg lower_arg(cg_ctx *cg, tc_expr *x) {
    tc_vreg v = lower_expr(cg, x);
    return v == TC_VREG_NONE ? v : bool_norm2(cg, v, expr_irtype(cg, x));
}

tc_vreg cg_lookup(cg_ctx *cg, const char *name, int len) {
    for (int i = cg->nvars - 1; i >= cg->vars_floor; i--)         /* last binding wins (shadowing) */
        if (cg->vars[i].len == len && memcmp(cg->vars[i].name, name, (size_t)len) == 0) return cg->vars[i].reg;
    return TC_VREG_NONE;
}

/* Does evaluating `e` assign a local of this frame? A lambda body is another frame: captures are copies. */
int expr_writes_local(tc_expr *e) {
    if (!e || e->kind == TC_E_LAMBDA) return 0;
    int memo = atomic_load_explicit(&e->writes_local, memory_order_relaxed);
    if (memo) return memo == 2;
    int w = (e->kind == TC_E_ASSIGN || e->kind == TC_E_POSTOP ||
             (e->kind == TC_E_UNARY && (e->op == TC_TOK_INC || e->op == TC_TOK_DEC))) && e->a && e->a->kind == TC_E_IDENT;
    w = w || expr_writes_local(e->a) || expr_writes_local(e->b) || expr_writes_local(e->c) || stmt_writes_local(e->block);
    for (int i = 0; i < e->nlist && !w; i++) w = expr_writes_local(e->list[i]);
    for (int i = 0; i < e->ncases && !w; i++) w = expr_writes_local(e->cases[i].guard) || expr_writes_local(e->cases[i].body);
    atomic_store_explicit(&e->writes_local, w ? 2 : 1, memory_order_relaxed);
    return w;
}

int stmt_writes_local(tc_stmt *s) {
    if (!s) return 0;
    for (int i = 0; i < s->nstmts; i++) if (stmt_writes_local(s->stmts[i])) return 1;
    for (int i = 0; i < s->nvars; i++) if (expr_writes_local(s->vars[i].init)) return 1;
    for (int i = 0; i < s->nscases; i++)
        if (expr_writes_local(s->scases[i].guard) || expr_writes_local(s->scases[i].body_expr) ||
            stmt_writes_local(s->scases[i].body_block)) return 1;
    return expr_writes_local(s->expr) || expr_writes_local(s->cond) || expr_writes_local(s->update) ||
           expr_writes_local(s->iter) || expr_writes_local(s->iter_end) || expr_writes_local(s->iter_step) ||
           stmt_writes_local(s->then_s) || stmt_writes_local(s->else_s) || stmt_writes_local(s->init);
}

/* the value of the local register `r` for an operand: its own register, or a copy while reads are held */
tc_vreg cg_held_read(cg_ctx *cg, tc_vreg r, tc_ir_type ty) {
    if (!cg->hold_reads || r == TC_VREG_NONE) return r;
    tc_vreg d = tc_ir_new_reg(cg->fn);
    emit_mov(cg, d, r, ty);
    return d;
}

/* lower `e` to a value later code cannot change through a local */
tc_vreg lower_saved(cg_ctx *cg, tc_expr *e) {
    int held = cg->hold_reads;
    cg->hold_reads = 1;
    tc_vreg r = lower_expr(cg, e);
    cg->hold_reads = held;
    return r;
}

void cg_bind(cg_ctx *cg, const char *name, int len, tc_vreg r) {
    if (cg->nvars < 256) { cg->vars[cg->nvars].name = name; cg->vars[cg->nvars].len = len; cg->vars[cg->nvars].reg = r;
                           cg->vars[cg->nvars].sem = NULL; cg->nvars++; }
}

/* Record the type an inferred local ACTUALLY has in this instantiation. `let s = addT(a, b)`
 * takes its type from an overloaded call, and the checker stamped whichever overload it picked
 * while T was abstract; codegen re-picks per instantiation, so the stamp can be the wrong
 * overload's return. Reading `s` later must see the corrected type, or the NEXT overloaded call
 * it feeds re-picks against a bogus argument type. */
void cg_bind_sem(cg_ctx *cg, const char *name, int len, tc_sem *sem) {
    for (int i = cg->nvars - 1; i >= cg->vars_floor; i--)
        if (cg->vars[i].len == len && memcmp(cg->vars[i].name, name, (size_t)len) == 0) { cg->vars[i].sem = sem; return; }
}

static tc_sem *cg_lookup_sem(cg_ctx *cg, const char *name, int len) {
    for (int i = cg->nvars - 1; i >= cg->vars_floor; i--)
        if (cg->vars[i].len == len && memcmp(cg->vars[i].name, name, (size_t)len) == 0) return cg->vars[i].sem;
    return NULL;
}

static void cg_set_ovr(cg_ctx *cg, tc_expr *e, tc_sem *sem) {
    for (int i = 0; i < cg->novr; i++) if (cg->ovr_e[i] == e) { cg->ovr_s[i] = sem; return; }
    if (cg->novr == cg->ovr_cap) {
        cg->ovr_cap = cg->ovr_cap ? cg->ovr_cap * 2 : 8;
        cg->ovr_e = (tc_expr **)realloc(cg->ovr_e, sizeof(tc_expr *) * (size_t)cg->ovr_cap);
        cg->ovr_s = (tc_sem **)realloc(cg->ovr_s, sizeof(tc_sem *) * (size_t)cg->ovr_cap);
    }
    cg->ovr_e[cg->novr] = e; cg->ovr_s[cg->novr] = sem; cg->novr++;
}

tc_sem *expr_sem(cg_ctx *cg, tc_expr *e) {
    if (e == cg->expected_expr) return cg->expected_sem;
    if (e->kind == TC_E_THIS && cg->this_sem) return cg->this_sem;   /* impl-bundle body lowered for a class */
    for (int i = 0; i < cg->novr; i++) if (cg->ovr_e[i] == e) return cg->ovr_s[i];   /* memoized (below) */
    if (e->kind == TC_E_IDENT && cg->ngbinds > 0) {          /* inferred local whose overload we re-picked */
        tc_sem *bs = cg_lookup_sem(cg, e->name, e->namelen);
        if (bs) return bs;
    }
    tc_sem *s = e->sem ? (tc_sem *)e->sem : tc_type_of(cg->cc, e);
    if (cg->ngbinds > 0 && s) s = tc_subst(cg->cc->sem, s, cg->gbinds, cg->ngbinds);   /* monomorphize T → concrete */
    /* An overloaded call inside a generic body may resolve to a DIFFERENT overload for this
     * instantiation than the checker stamped (see reresolve_overload) — in which case the
     * stamped result type belongs to the wrong overload. Compute it here, not at lowering
     * time: callers routinely pass lower_expr(e) and expr_irtype(e) as sibling ARGUMENTS,
     * whose evaluation order C leaves unspecified, so the type must not depend on the call
     * having been lowered first (regression on gen_002/015/076/077). */
    int ovr_busy = cg->novr_stack >= (int)(sizeof cg->ovr_stack / sizeof cg->ovr_stack[0]);
    for (int i = 0; i < cg->novr_stack && !ovr_busy; i++) if (cg->ovr_stack[i] == e) ovr_busy = 1;
    if (e->kind == TC_E_CALL && e->rdecl && cg->ngbinds > 0 && !ovr_busy) {
        cg->ovr_stack[cg->novr_stack++] = e;             /* re-entrancy guard: args call expr_sem */
        tc_decl *cd = reresolve_overload(cg, e, (tc_decl *)e->rdecl);
        cg->novr_stack--;
        if (cd && (cd != (tc_decl *)e->rdecl || (tc_sem_is_deferred(s) && !cd->ngenerics))) {
            tc_sem *crs = cd->ret ? cg_decl_type(cg, cd, cd->ret) : (tc_sem *)cd->sem_ret;
            if (crs) crs = tc_subst(cg->cc->sem, crs, cg->gbinds, cg->ngbinds);
            if (crs) s = crs;
        }
        cg_set_ovr(cg, e, s);                            /* memoize: re-resolution is not cheap */
    } else if ((e->kind == TC_E_CALL || e->kind == TC_E_INDEX) && e->rmethod && cg->ngbinds > 0 && !ovr_busy) {
        cg->ovr_stack[cg->novr_stack++] = e;             /* the same for a method or `[]` overload (reresolve_method) */
        tc_sem *mrs = reresolved_method_ret(cg, e);
        cg->novr_stack--;
        if (mrs) { s = mrs; cg_set_ovr(cg, e, s); }
    }
    return s;
}

tc_ir_type expr_irtype(cg_ctx *cg, tc_expr *e) { return tc_codegen_irtype(expr_sem(cg, e)); }

tc_scope *cg_ns_scope(cg_ctx *cg, const tc_decl *ns) {
    if (!ns) return cg->cc->scope;
    for (int i = 0; i < cg->nns_scopes; i++) if (cg->ns_scopes[i].ns == ns) return cg->ns_scopes[i].scope;
    tc_decl member = { .parent_ns = (tc_decl *)ns };
    tc_scope *s = tc_scope_decl_home(cg->arena, cg->cc->scope, cg->cc->scope, &member);
    int at = cg->nns_scopes < 4 ? cg->nns_scopes++ : 0;
    cg->ns_scopes[at].ns = ns; cg->ns_scopes[at].scope = s;
    return s;
}

tc_scope *cg_scope(cg_ctx *cg) { return cg_ns_scope(cg, cg->ns); }

tc_sem *cg_body_type(cg_ctx *cg, const tc_type *t) {
    tc_sem *s = t ? tc_lower_type_scoped(cg->cc->sem, cg_scope(cg), t) : NULL;
    if (cg->ngbinds > 0 && s) s = tc_subst(cg->cc->sem, s, cg->gbinds, cg->ngbinds);
    return s;
}

/* lower an AST type to an IR type, applying the active generic substitution */
tc_ir_type lower_irtype(cg_ctx *cg, tc_type *t) { return tc_codegen_irtype(cg_body_type(cg, t)); }

/* ordered field-type array for a STRUCT_ALLOC/CLASS_ALLOC (drives the typed shape + ptrbm) */
tc_ir_type *alloc_field_array(cg_ctx *cg, int n) {
    if (n <= 0) return NULL;
    return (tc_ir_type *)tc_arena_alloc(cg->arena, sizeof(tc_ir_type) * (size_t)n);
}

/* Literal-only condition truth for TC_OPT_FOLD: 1 proven-true, 0 proven-false,
 * -1 unknown. Deliberately NO sym/sem tiers — the checker's richer oracle
 * (tc_cond_static_truth) reads flow-narrowing stamps that are only valid at
 * CHECK time; consulting them here folded a runtime `d is Line` to a constant
 * (caught by the differential gate on set5/opc_07). Literals cannot go stale. */
int lit_truth(const tc_expr *e) {
    if (!e) return -1;
    switch (e->kind) {
        case TC_E_BOOL: return (e->tok.len == 4 && memcmp(e->tok.start, "true", 4) == 0) ? 1 : 0;
        case TC_E_INT:  return tc_int_literal(e->tok.start) != 0;   /* base 0 alone misreads `0b…` as 0 */
        case TC_E_NULL: return 0;
        case TC_E_STR:  return 1;                          /* content-blind: "" is truthy */
        case TC_E_UNARY:
            if (e->op == TC_TOK_BANG) { int t = lit_truth(e->a); return t < 0 ? -1 : !t; }
            return -1;
        case TC_E_BINARY:
            if (e->op == TC_TOK_ANDAND) { int l = lit_truth(e->a); if (l == 0) return 0;
                                          int r = lit_truth(e->b); return (l == 1 && r >= 0) ? r : -1; }
            if (e->op == TC_TOK_OROR)   { int l = lit_truth(e->a); if (l == 1) return 1;
                                          int r = lit_truth(e->b); return (l == 0 && r >= 0) ? r : -1; }
            return -1;
        default: return -1;
    }
}

/* Effect-free at the AST level? Conservative: only shapes that cannot call, allocate,
 * or trap. Used by TC_OPT_FOLD to decide whether a proven-constant condition still
 * needs its evaluation kept for effects. */
int ast_pure(tc_expr *e) {
    if (!e) return 1;
    switch (e->kind) {
        case TC_E_INT: case TC_E_FLOAT: case TC_E_DOUBLE: case TC_E_BOOL:
        case TC_E_STR: case TC_E_NULL: case TC_E_IDENT: case TC_E_THIS:
            return 1;
        case TC_E_UNARY:  return ast_pure(e->a);
        case TC_E_BINARY: return ast_pure(e->a) && ast_pure(e->b);
        case TC_E_IS:     return ast_pure(e->a);
        default:          return 0;   /* calls, indexing (trap), member (get), …: keep */
    }
}

int sem_is_array(tc_sem *t) { return t && (t->kind == TCS_ARRAY || (t->kind == TCS_NULLABLE && t->elem && t->elem->kind == TCS_ARRAY)); }

/* Give a multi-dest instruction explicit per-DEST types. Without this the GC map types every
 * dest from the single `in->type`, so the STRING half of a mixed result (PROC_GET_ERR's
 * `(code, msg)`, CHAN_RECV's `(value, status)`) went unmarked and the collector freed a live
 * object out from under the program. */
tc_ir_type *dest_types(cg_ctx *cg, tc_ir_instr *in, int n) {
    in->desttypes = (tc_ir_type *)tc_arena_alloc(cg->arena, sizeof(tc_ir_type) * (size_t)(n > 0 ? n : 1));
    for (int i = 0; i < n; i++) in->desttypes[i] = in->type;      /* caller overrides the ones that differ */
    return in->desttypes;
}

int sem_nullable(tc_sem *t) { return t && t->kind == TCS_NULLABLE; }   /* `T?` in either representation */

/* a nullable of a scalar (int?/uint?/byte?/bool?/f32?/f64?, and integer-backed ENUMS), where null≠0
 * needs the BNT null bit. Pointer nullables (class?/array?/string?/…) keep the simpler null=0
 * representation.
 *
 * Enums encode to a plain u64 (tc_codegen_irtype: "enums encode to integers"), so `Color?` is a
 * nullable SCALAR. Treating it as a pointer nullable allocated no null bit and made null the
 * all-zero value — the exact encoding of the FIRST enum case — so `let c: Color? = Color.Red` read
 * back as null (every later case was accidentally fine). STRING enums stay out: they lower to a
 * string pointer. This is the codegen half of is_bnt (tc_chk_relate.c); the two must agree, or a
 * type gets a null bit that nothing maintains, or restrictions that nothing needs. */
int sem_scalar_nullable(tc_sem *t) {
    if (!t || t->kind != TCS_NULLABLE || !t->elem) return 0;
    switch (t->elem->kind) {
        case TCS_INT: case TCS_UINT: case TCS_BYTE: case TCS_BOOL: case TCS_F32: case TCS_F64: return 1;
        case TCS_NOMINAL: {
            if (nominal_decl_of(t->elem, TC_T_ENUM, NULL)) return 1;
            tc_decl *od = nominal_decl_of(t->elem, TC_T_OPAQUE, NULL);
            return od != NULL && !od->aliased->is_ptr;
        }
        default: return 0;
    }
}

/* typev CAST conversion code for from→to scalar types; -1 if no conversion needed (same family) */
int cast_code(tc_ir_type from, tc_ir_type to) {
    #define ISF32(t) ((t).tag == TC_IRT_SCALAR && (t).u.scalar == TC_IRS_F32)
    #define ISF64(t) ((t).tag == TC_IRT_SCALAR && (t).u.scalar == TC_IRS_F64)
    #define ISU(t)   ((t).tag == TC_IRT_SCALAR && ((t).u.scalar == TC_IRS_U64 || (t).u.scalar == TC_IRS_U8 || (t).u.scalar == TC_IRS_BOOL))
    #define ISS(t)   ((t).tag == TC_IRT_SCALAR && ((t).u.scalar == TC_IRS_I64 || (t).u.scalar == TC_IRS_I8))
    if (ISF32(from)) { if (ISS(to)) return 0; if (ISU(to)) return 2; if (ISF64(to)) return 10; }
    if (ISF64(from)) { if (ISS(to)) return 4; if (ISU(to)) return 6; if (ISF32(to)) return 11; }
    if (ISS(from))   { if (ISF32(to)) return 1; if (ISF64(to)) return 5; if (ISU(to)) return 8; }
    if (ISU(from))   { if (ISF32(to)) return 3; if (ISF64(to)) return 7; if (ISS(to)) return 9; }
    return -1;
    #undef ISF32
    #undef ISF64
    #undef ISU
    #undef ISS
}

/* The single funnel that adapts a scalar to its slot's representation. Typed values never
 * convert implicitly, so what reaches here with a different scalar kind is a literal adapted
 * to its context (let-init, assignment, call argument, return, array element, struct field)
 * or a mixed comparison operand; it gets the same CAST the explicit `as` path uses
 * (int-family ↔ float, f32 ↔ f64). Same-family int moves and pointers pass through:
 * they share a register representation and need no conversion. */
/* Read a global; a nullable scalar brings its null bit. */
tc_vreg cg_global_load(cg_ctx *cg, int gi) {
    tc_ir_global *g = &cg->prog->globals[gi];
    tc_vreg d = tc_ir_new_reg(cg->fn);
    tc_ir_instr *in = tc_ir_emit(cg->fn, TC_IROP_GLOBAL_GET);
    in->dest = d; in->imm = gi; in->type = g->type; in->nb = (unsigned)g->snull;
    if (g->snull) { cg_mark_snull(cg, d); cg->fn->has_bnt = 1; }
    return d;
}

/* Store into a global; a nullable scalar takes the value's null bit, which must be definite. */
void cg_global_store(cg_ctx *cg, int gi, tc_vreg v) {
    tc_ir_global *g = &cg->prog->globals[gi];
    if (g->snull) {
        cg->fn->has_bnt = 1;
        if (!cg_is_snull(cg, v)) {
            tc_vreg t = tc_ir_new_reg(cg->fn);
            tc_ir_instr *mv = tc_ir_emit(cg->fn, TC_IROP_MOV); mv->dest = t; mv->a = v; mv->type = g->type;
            tc_ir_emit(cg->fn, TC_IROP_CLEAR_NULL)->dest = t;
            v = t;
        }
    }
    tc_ir_instr *st = tc_ir_emit(cg->fn, TC_IROP_GLOBAL_SET);
    st->a = v; st->imm = gi; st->type = g->type; st->nb = (unsigned)g->snull;
}

tc_vreg coerce_scalar(cg_ctx *cg, tc_vreg v, tc_ir_type from, tc_ir_type to) {
    if (v == TC_VREG_NONE) return v;
    if (from.tag == TC_IRT_SCALAR && from.u.scalar == TC_IRS_BOOL &&
        !(to.tag == TC_IRT_SCALAR && to.u.scalar == TC_IRS_BOOL))
        v = bool_norm2(cg, v, from);                  /* bool → numeric observes the bits */
    if (from.tag != TC_IRT_SCALAR || to.tag != TC_IRT_SCALAR) return v;
    if (from.u.scalar == to.u.scalar) return v;
    int from_f = from.u.scalar == TC_IRS_F32 || from.u.scalar == TC_IRS_F64;
    int to_f   = to.u.scalar == TC_IRS_F32 || to.u.scalar == TC_IRS_F64;
    if (!from_f && !to_f) return v;
    int code = cast_code(from, to);
    if (code < 0) return v;
    tc_vreg d = tc_ir_new_reg(cg->fn);
    tc_ir_instr *in = tc_ir_emit(cg->fn, TC_IROP_CAST); in->dest = d; in->a = v; in->imm = code; in->type = to;
    return d;
}

/* Lower `e` as a value of the expected type `want`. A bare `null` literal carries no type
 * of its own, so only the target type can tell us it must become a BNT null (CONST_NULL +
 * null-bit mark) rather than the default pointer-0 lowering. Used wherever an expected type
 * is known: if/match arms, returns, literal fields. */
static int contextual_result(const tc_expr *e) {
    return e && (e->kind == TC_E_IF || e->kind == TC_E_MATCH || e->kind == TC_E_SELECT ||
                 e->kind == TC_E_DO || e->kind == TC_E_LETIN);
}

static int float_literal_into_float(tc_expr *e, tc_sem *want) {
    if (want && want->kind == TCS_NULLABLE) want = want->elem;
    if (!e || !want || (want->kind != TCS_F32 && want->kind != TCS_F64)) return 0;
    if (e->kind == TC_E_UNARY && (e->op == TC_TOK_MINUS || e->op == TC_TOK_PLUS)) e = e->a;
    return e && (e->kind == TC_E_FLOAT || e->kind == TC_E_DOUBLE) && e->tok.num_suffix == 0;
}

tc_vreg lower_expr_as(cg_ctx *cg, tc_expr *e, tc_sem *want) {
    if (want && contextual_result(e)) {
        const tc_expr *saved_expr = cg->expected_expr;
        tc_sem *saved_sem = cg->expected_sem;
        cg->expected_expr = e; cg->expected_sem = want;
        tc_vreg result = lower_expr(cg, e);
        cg->expected_expr = saved_expr; cg->expected_sem = saved_sem;
        return result;
    }
    if (want && e && e->kind == TC_E_CALL) {
        tc_sem *own = expr_sem(cg, e), *target = want->kind == TCS_NULLABLE ? want->elem : want;
        if (own && own->kind == TCS_NOMINAL && own->ctor && target->kind == TCS_NOMINAL && target->decl == own->decl) {
            const tc_expr *saved_expr = cg->expected_expr;
            tc_sem *saved_sem = cg->expected_sem;
            cg->expected_expr = e; cg->expected_sem = target;
            tc_vreg result = lower_expr(cg, e);
            cg->expected_expr = saved_expr; cg->expected_sem = saved_sem;
            return result;
        }
    }
    if (e && e->kind == TC_E_NULL && sem_scalar_nullable(want)) {
        tc_vreg d = tc_ir_new_reg(cg->fn);
        tc_ir_emit(cg->fn, TC_IROP_CONST_NULL)->dest = d;
        cg_mark_snull(cg, d); cg->fn->has_bnt = 1;
        return d;
    }
    if (e && (e->kind == TC_E_STRUCT || e->kind == TC_E_ARRAY) && want && !cg->struct_hint)
        cg->struct_hint = want;
    if (int_literal_into_float(e, want) || float_literal_into_float(e, want))
        return coerce_scalar(cg, lower_expr(cg, e), expr_irtype(cg, e), tc_codegen_irtype(want));
    return lower_expr(cg, e);
}

int int_literal_into_float(tc_expr *e, tc_sem *want) {
    if (want && want->kind == TCS_NULLABLE) want = want->elem;
    if (!e || !want || (want->kind != TCS_F32 && want->kind != TCS_F64)) return 0;
    tc_expr *x = e;
    if (x->kind == TC_E_UNARY && (x->op == TC_TOK_MINUS || x->op == TC_TOK_PLUS)) x = x->a;
    return x && x->kind == TC_E_INT && x->tok.num_suffix == 0;
}

tc_ir_type lowered_irtype(cg_ctx *cg, tc_expr *e, tc_sem *want) {
    return (want && contextual_result(e)) || int_literal_into_float(e, want) || float_literal_into_float(e, want)
        ? tc_codegen_irtype(want) : expr_irtype(cg, e);
}

tc_vreg const_bool(cg_ctx *cg, int v) {
    tc_vreg d = tc_ir_new_reg(cg->fn);
    tc_ir_instr *c = tc_ir_emit(cg->fn, TC_IROP_CONST_BOOL); c->dest = d; c->imm = v; c->type = tc_ir_scalar_t(TC_IRS_BOOL);
    cg_mark_b01(cg, d);
    return d;
}

/* Scalar → string via concat onto an empty string (STR_CAT variant per type);
 * bools go through bool_to_string, strings are identity. */
tc_vreg stringify_scalar(cg_ctx *cg, tc_vreg a, tc_ir_type at) {
    tc_ir_func *f = cg->fn;
    if (at.tag == TC_IRT_PTR && at.u.ptr == TC_IRP_STRING) return a;
    if (at.tag == TC_IRT_SCALAR && at.u.scalar == TC_IRS_BOOL) return bool_to_string(cg, a);
    tc_ir_type sty = tc_ir_ptr_t(TC_IRP_STRING);
    tc_vreg empty = tc_ir_new_reg(f);
    tc_ir_instr *sc = tc_ir_emit(f, TC_IROP_STR_CONST);
    sc->dest = empty; sc->name = ""; sc->namelen = 0; sc->type = sty;
    int variant = (at.tag == TC_IRT_SCALAR && (at.u.scalar == TC_IRS_I64 || at.u.scalar == TC_IRS_I8)) ? 1
                : (at.tag == TC_IRT_SCALAR && (at.u.scalar == TC_IRS_U64 || at.u.scalar == TC_IRS_U8)) ? 2
                : (at.tag == TC_IRT_SCALAR && at.u.scalar == TC_IRS_F32) ? 3
                : (at.tag == TC_IRT_SCALAR && at.u.scalar == TC_IRS_F64) ? 4 : 5;
    tc_vreg d = tc_ir_new_reg(f);
    tc_ir_instr *cat = tc_ir_emit(f, TC_IROP_STR_CAT);
    cat->dest = d; cat->a = empty; cat->b = a; cat->imm = variant; cat->type = sty;
    return d;
}

/* Materialize a bool as the string "true"/"false" (`""+b` and `#b` printed 1/0). */
tc_vreg bool_to_string(cg_ctx *cg, tc_vreg v) {
    tc_ir_func *f = cg->fn;
    tc_ir_type sty = tc_ir_ptr_t(TC_IRP_STRING);
    tc_vreg res = tc_ir_new_reg(f);
    int Lt = tc_ir_new_label(f), Lf = tc_ir_new_label(f), Lend = tc_ir_new_label(f);
    emit_br(cg, v, Lt, Lf);
    emit_label(cg, Lt);
    { tc_ir_instr *sc = tc_ir_emit(f, TC_IROP_STR_CONST); sc->dest = res; sc->name = "true"; sc->namelen = 4; sc->type = sty; }
    emit_jmp(cg, Lend);
    emit_label(cg, Lf);
    { tc_ir_instr *sc = tc_ir_emit(f, TC_IROP_STR_CONST); sc->dest = res; sc->name = "false"; sc->namelen = 5; sc->type = sty; }
    emit_label(cg, Lend);
    return res;
}

/* Branch on an ALREADY-LOWERED register's truthiness: nullable scalars test the
 * null bit then the value, nullable pointers test only null, floats compare
 * against 0.0 (bit tests would make -0.0 truthy), everything else is one ISTRUE. */
void truthy_reg_br(cg_ctx *cg, tc_vreg v, tc_sem *sem, tc_ir_type ty, int Ltrue, int Lfalse) {
    tc_ir_func *f = cg->fn;
    if (sem && sem->kind == TCS_NULLABLE) {
        tc_vreg isn = emit_null_test(cg, v, ty);
        if (ty.tag == TC_IRT_PTR) { emit_br(cg, isn, Lfalse, Ltrue); return; }   /* pointer: null test only */
        int Lval = tc_ir_new_label(f);
        emit_br(cg, isn, Lfalse, Lval);              /* null → false; else test the value */
        emit_label(cg, Lval);
    }
    if (ty.tag == TC_IRT_SCALAR && (ty.u.scalar == TC_IRS_F32 || ty.u.scalar == TC_IRS_F64)) {
        tc_vreg z = tc_ir_new_reg(f);
        tc_ir_instr *c0 = tc_ir_emit(f, TC_IROP_CONST_FLOAT); c0->dest = z; c0->fimm = 0.0; c0->type = ty;
        tc_vreg ne = tc_ir_new_reg(f);
        tc_ir_instr *cp = tc_ir_emit(f, TC_IROP_CMP_NE); cp->dest = ne; cp->a = v; cp->b = z; cp->type = ty;
        emit_br(cg, ne, Ltrue, Lfalse);
        return;
    }
    emit_br(cg, v, Ltrue, Lfalse);                   /* ISTRUE: 64-bit nonzero — bools, ints, comparisons */
}

/* Branch on `e` as a CONDITION under Type-C truthiness:
 * scalars test zero/false directly (ISTRUE — no materialized 0, no compare),
 * nullable values add the null test first (null → false), floats compare against
 * 0.0, pointer kinds test ONLY null (content is never consulted). `!` swaps the
 * labels and `&&`/`||` restructure branches, so their operands inherit the same
 * treatment and short-circuit for free. */
void lower_cond_br(cg_ctx *cg, tc_expr *e, int Ltrue, int Lfalse) {
    tc_ir_func *f = cg->fn;
    if (!e) { emit_jmp(cg, Ltrue); return; }
    if (e->kind == TC_E_UNARY && e->op == TC_TOK_BANG && !e->rmethod) { lower_cond_br(cg, e->a, Lfalse, Ltrue); return; }   /* a custom `!` is a call: tested below */
    if (e->kind == TC_E_BINARY && (e->op == TC_TOK_ANDAND || e->op == TC_TOK_OROR)) {
        int stop = e->op == TC_TOK_OROR;
        if (cg_cond_fixed(cg, e->a) == stop) {            /* the right side belongs to a path this instance cannot take */
            if (!ast_pure(e->a)) lower_expr(cg, e->a);
            emit_jmp(cg, stop ? Ltrue : Lfalse);
            return;
        }
        int Lmid = tc_ir_new_label(f);
        if (e->op == TC_TOK_ANDAND) lower_cond_br(cg, e->a, Lmid, Lfalse);
        else                        lower_cond_br(cg, e->a, Ltrue, Lmid);
        emit_label(cg, Lmid);
        lower_cond_br(cg, e->b, Ltrue, Lfalse);
        return;
    }
    tc_sem *sem = expr_sem(cg, e);
    tc_ir_type ty = expr_irtype(cg, e);
    tc_vreg v = lower_expr(cg, e);
    if (v == TC_VREG_NONE) { emit_jmp(cg, Lfalse); return; }
    truthy_reg_br(cg, v, sem, ty, Ltrue, Lfalse);
}

/* Trap when `cond` is true: branch to a STR_CONST + THROW sequence (the reference's
 * exact shape for denull / as! failures), else fall through. */
void emit_trap_if(cg_ctx *cg, tc_vreg cond, const char *msg, int code) {
    tc_ir_func *f = cg->fn;
    int Lfail = tc_ir_new_label(f), Lok = tc_ir_new_label(f);
    emit_br(cg, cond, Lfail, Lok);
    emit_label(cg, Lfail);
    tc_vreg m = tc_ir_new_reg(f);
    tc_ir_instr *sc = tc_ir_emit(f, TC_IROP_STR_CONST);
    sc->dest = m; sc->name = msg; sc->namelen = (int)strlen(msg); sc->type = tc_ir_ptr_t(TC_IRP_STRING);
    tc_ir_instr *th = tc_ir_emit(f, TC_IROP_THROW); th->a = m; th->imm = code;
    emit_label(cg, Lok);
}

/* Null test matching the representation: a nullable *reference* is a 0 pointer; a nullable *scalar*
 * carries the BNT null bit. Using the wrong one silently reads a null pointer / a stale bit. */
tc_vreg emit_null_test(cg_ctx *cg, tc_vreg v, tc_ir_type ty) {
    tc_ir_func *f = cg->fn;
    tc_vreg d = tc_ir_new_reg(f);
    if (ty.tag == TC_IRT_PTR) {
        /* raw pointer-identity compare vs 0 — typed u64 so the emitter never selects a
         * value compare (ptr<string> would pick EQ_S, which DEREFERENCES both sides:
         * content equality against a null constant → segfault) */
        tc_vreg z = tc_ir_new_reg(f);
        tc_ir_instr *c0 = tc_ir_emit(f, TC_IROP_CONST_INT); c0->dest = z; c0->imm = 0; c0->type = tc_ir_scalar_t(TC_IRS_U64);
        tc_ir_instr *eq = tc_ir_emit(f, TC_IROP_CMP_EQ); eq->dest = d; eq->a = v; eq->b = z; eq->type = tc_ir_scalar_t(TC_IRS_U64);
    } else {
        tc_ir_instr *in = tc_ir_emit(f, TC_IROP_IS_NULL); in->dest = d; in->a = v; in->type = tc_ir_scalar_t(TC_IRS_BOOL);
        f->has_bnt = 1;
    }
    cg_mark_b01(cg, d);
    return d;
}
