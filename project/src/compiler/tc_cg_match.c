/**
 * tc_cg_match.c - Patterns and type tests: `match` (statement and expression) over variants, enums, scalars, strings,
 * arrays and structs, `select`, if-expressions, and the runtime type tests behind `is` / `as?` / type arms.
 */
#include "tc_cg.h"
#include "tc_chk.h"

/* `x is I` for an INTERFACE (or join of interfaces) target — the reference's emitIsTypeCheck:
 *   - the subject's static type is a class → decided at compile time (structural satisfaction);
 *   - the subject already satisfies the target statically → true;
 *   - otherwise a runtime test: the object's class must carry EVERY method the target requires
 *     (OP_I_HAS_M_I over the class's method-name bitmap, one HAS_METHOD per name, all must hold).
 * `x is Iface` used to emit the class-uid test with the interface's NAME, which allocated a fresh
 * uid nobody carries — always false (layered gfnx_generic_multi_constraint). Returns TC_VREG_NONE
 * when `tsem` is not an interface target. */
/* does the class or interface type `from` have every method of the interface type `to`, each side's type arguments put in? */
static int iface_fits_at(cg_ctx *cg, tc_sem *from, tc_sem *to) {
    if (from && from->kind == TCS_NULLABLE) from = from->elem;
    if (to && to->kind == TCS_NULLABLE) to = to->elem;
    if (from && cg->ngbinds > 0) from = tc_subst(cg->cc->sem, from, cg->gbinds, cg->ngbinds);
    if (to && cg->ngbinds > 0) to = tc_subst(cg->cc->sem, to, cg->gbinds, cg->ngbinds);
    if (!from || !to || from->kind != TCS_NOMINAL || to->kind != TCS_NOMINAL) return 0;
    tc_binds fb, ib;
    tc_binds_of_v(&fb, (tc_decl *)from->decl, from);
    tc_binds_of_v(&ib, (tc_decl *)to->decl, to);
    int ok = tc_satisfies_iface_inst(cg->cc->sem, cg->cc->scope, (tc_decl *)from->decl, fb.p, fb.n, (tc_decl *)to->decl, ib.p, ib.n, 1);
    tc_binds_free(&fb); tc_binds_free(&ib);
    return ok;
}

static tc_vreg lower_is_iface(cg_ctx *cg, tc_vreg v, tc_sem *ssem, tc_sem *tsem) {
    tc_ir_func *f = cg->fn;
    enum { MAX_JOIN = 32, MAX_NAMES = 256 };
    tc_decl *targets[MAX_JOIN]; tc_sem *tsems[MAX_JOIN]; int nt = 0;   /* the interface DECLS, each target normalized once (`I?` → I) */
    if (tsem && tsem->kind == TCS_JOIN) {
        if (tsem->nmembers > MAX_JOIN) { tc_diag_print(TC_RULE_TCE900, "internal: `is` target joins more than %d types\n", MAX_JOIN); f->errors++; return TC_VREG_NONE; }
        for (int i = 0; i < tsem->nmembers; i++) { tsems[nt] = tsem->members[i]; targets[nt++] = nominal_decl_of(tsem->members[i], TC_T_INTERFACE, NULL); }
    } else { tsems[nt] = tsem; targets[nt++] = nominal_decl_of(tsem, TC_T_INTERFACE, NULL); }
    for (int i = 0; i < nt; i++) if (!targets[i]) return TC_VREG_NONE;   /* not an interface target */
    /* the requirement: every dispatch name the target(s) declare — ONE rule for both answers below;
     * an interface that requires nothing (`interface {}`) is satisfied by every object */
    const char *names[MAX_NAMES]; int lens[MAX_NAMES]; int n = 0;
    for (int i = 0; i < nt && n >= 0; i++) n = iface_method_names(cg, tsems[i], names, lens, MAX_NAMES, n);
    if (n < 0) { tc_diag_print(TC_RULE_TCE900, "internal: `is` target requires more than %d methods\n", MAX_NAMES); f->errors++; return TC_VREG_NONE; }
    if (n == 0) return const_bool(cg, 1);
    int snullable = 0;
    tc_decl *sc = nominal_decl_of(ssem, TC_T_CLASS, &snullable);
    if (sc && !snullable) {                                       /* a (non-null) class subject: decided at compile time, by the
                                                                   * checker's own assignability rule (declared implementation
                                                                   * or strict structural satisfaction) */
        int ok = 1;
        for (int i = 0; i < nt && ok; i++) ok = iface_fits_at(cg, ssem, tsems[i]);
        return const_bool(cg, ok);
    }
    tc_decl *si = nominal_decl_of(ssem, TC_T_INTERFACE, &snullable);   /* a (non-null) interface subject already covering the target */
    if (si && !snullable) {
        int ok = 1;
        for (int i = 0; i < nt && ok; i++) ok = iface_fits_at(cg, ssem, tsems[i]);
        if (ok) return const_bool(cg, 1);
    }
    /* runtime (a nullable subject too — the test is null-safe): the object's class must carry EVERY
     * required method (OP_I_HAS_M_I over the class's method-name bitmap, one HAS_METHOD per name) */
    tc_vreg d = tc_ir_new_reg(f);
    int Lfail = tc_ir_new_label(f), Lend = tc_ir_new_label(f);
    for (int i = 0; i < n; i++) {
        int mid = cg->prog ? tc_ir_method_name_id(cg->prog, names[i], lens[i]) : -1;   /* the NAME id, not the color */
        int noted = dispatch_key_noted(cg, names[i], lens[i]);
        if (mid < 0 && !noted) { emit_jmp(cg, Lfail); break; }    /* no class in the program carries it → never satisfied */
        tc_vreg h = tc_ir_new_reg(f);
        tc_ir_instr *hm = tc_ir_emit(f, TC_IROP_HAS_METHOD); hm->dest = h; hm->a = v; hm->imm = mid; hm->type = tc_ir_scalar_t(TC_IRS_BOOL);
        if (noted) { hm->name = names[i]; hm->namelen = lens[i]; }
        int Lnext = tc_ir_new_label(f);
        emit_br(cg, h, Lnext, Lfail);
        emit_label(cg, Lnext);
    }
    tc_ir_instr *c1 = tc_ir_emit(f, TC_IROP_CONST_BOOL); c1->dest = d; c1->imm = 1; c1->type = tc_ir_scalar_t(TC_IRS_BOOL);
    emit_jmp(cg, Lend);
    emit_label(cg, Lfail);
    tc_ir_instr *c0 = tc_ir_emit(f, TC_IROP_CONST_BOOL); c0->dest = d; c0->imm = 0; c0->type = tc_ir_scalar_t(TC_IRS_BOOL);
    emit_label(cg, Lend);
    cg_mark_b01(cg, d);
    return d;
}

/* Runtime test "object `v` (static type `ssem`) is an instance of `target`" — ONE lowering for `is`,
 * `as?`, `as!` and match type-arms:
 *   - interface / join target → lower_is_iface (static when decidable, else method presence);
 *   - class target → the class-uid test against the target's MONO name: the uid namespace is keyed
 *     by mono class name (`Cell$u`), so `x as? Cell<uint>` tested against bare `Cell` and always
 *     failed (layered fcs_generic_class_asq_success / _asbang).
 * NONE when the target lowers to neither. */
tc_vreg emit_type_test(cg_ctx *cg, tc_vreg v, tc_sem *ssem, tc_type *target) {
    tc_sem *ts = target ? tc_lower_type_scoped(cg->cc->sem, cg_scope(cg), target) : NULL;
    if (ts && cg->ngbinds > 0) ts = tc_subst(cg->cc->sem, ts, cg->gbinds, cg->ngbinds);
    tc_vreg r = lower_is_iface(cg, v, ssem, ts);
    if (r != TC_VREG_NONE || cg->fn->errors) return r;
    tc_decl *cls = class_decl_of(ts);
    if (cls) {
        tc_gbind gb[TC_MAX_GENERICS]; int cl = 0;
        int ngb = recv_class_binds(ts, gb, TC_MAX_GENERICS);
        const char *cn = ngb ? struct_mono_name(cg, cls, gb, ngb, &cl) : type_ir_name(cls, &cl);
        if (cn) {
            tc_vreg d = tc_ir_new_reg(cg->fn);
            tc_ir_instr *ck = tc_ir_emit(cg->fn, TC_IROP_IS_CLASS);
            ck->dest = d; ck->a = v; ck->name = cn; ck->namelen = cl; ck->type = tc_ir_scalar_t(TC_IRS_BOOL);
            return d;
        }
    }
    /* the checker validated the target as runtime-tagged (class / interface / join); a target that
     * lowers to neither here is an internal inconsistency — never a silent `false` */
    char tb[96]; tc_sem_to_string(ts, tb, sizeof tb);
    tc_diag_print(TC_RULE_TCE900, "internal: type test against '%s' has no lowering (in '%.*s')\n", tb, cg->fn->namelen, cg->fn->name);
    cg->fn->errors++;
    return TC_VREG_NONE;
}

/* The raw tag compare: a variant object stores its constructor's program-wide identity (cg_ctor_tag) in field 0. */
static tc_vreg raw_ctor_tag_eq(cg_ctx *cg, tc_vreg v, int tag_id) {
    tc_ir_func *f = cg->fn;
    tc_vreg tag = tc_ir_new_reg(f);
    tc_ir_instr *g = tc_ir_emit(f, TC_IROP_STRUCT_GET); g->dest = tag; g->a = v; g->imm = 0; g->type = tc_ir_scalar_t(TC_IRS_I64);
    tc_vreg cr = tc_ir_new_reg(f);
    tc_ir_instr *ic = tc_ir_emit(f, TC_IROP_CONST_INT); ic->dest = cr; ic->imm = tag_id; ic->type = tc_ir_scalar_t(TC_IRS_I64);
    tc_vreg d = tc_ir_new_reg(f);
    tc_ir_instr *eq = tc_ir_emit(f, TC_IROP_CMP_EQ); eq->dest = d; eq->a = tag; eq->b = cr; eq->type = tc_ir_scalar_t(TC_IRS_I64);
    return d;
}

/* "`v` carries constructor tag `tag_id`" (cg_ctor_tag), as a 0/1 register — the ONE lowering behind every ctor test:
 * `x is V.C`, `x as? V.C`, `x as! V.C`, and match arms (expression, statement, nested pattern).
 *
 * On a NULLABLE scrutinee the tag load must be guarded: field 0 of a null pointer is not readable,
 * so `null is P.A` trapped ("illegal access: null dereference") — for EVERY constructor, through
 * every one of those six forms, whether the null came from a literal, a call, a field or an array
 * element. A null variant simply HAS no constructor, so the answer is false and no memory is
 * touched. Callers derive the rest from that: `as?` yields null, `as!` throws, a match arm falls
 * through to the next one (so an explicit `null` arm still wins, wherever it sits in the order).
 *
 * This is the constructor twin of two rules already in force here: emit_scalar_pat_branch's
 * "on a nullable scrutinee a value arm never matches while null", and lower_is_iface's null-safe
 * runtime test. The reference has the identical bug
 * (a SHARED gap, so no corpus could have caught it). */
tc_vreg emit_ctor_tag_eq(cg_ctx *cg, tc_vreg v, tc_ir_type vty, int nullable, int tag_id) {
    if (!nullable) return raw_ctor_tag_eq(cg, v, tag_id);    /* byte-identical to the old inline sequence */
    tc_ir_func *f = cg->fn;
    tc_vreg d = tc_ir_new_reg(f);
    int Lnull = tc_ir_new_label(f), Ltag = tc_ir_new_label(f), Lend = tc_ir_new_label(f);
    emit_br(cg, emit_null_test(cg, v, vty), Lnull, Ltag);
    emit_label(cg, Ltag);
    emit_mov(cg, d, raw_ctor_tag_eq(cg, v, tag_id), tc_ir_scalar_t(TC_IRS_BOOL));
    emit_jmp(cg, Lend);
    emit_label(cg, Lnull);
    tc_ir_instr *c0 = tc_ir_emit(f, TC_IROP_CONST_BOOL); c0->dest = d; c0->imm = 0; c0->type = tc_ir_scalar_t(TC_IRS_BOOL);
    emit_label(cg, Lend);
    cg_mark_b01(cg, d);                                      /* both arms are exactly 0 or 1 */
    return d;
}

/* `Zoo { … }` on a class/interface scrutinee: a bare pattern name that resolves to a CLASS or an
 * INTERFACE is a runtime type test (`x is Zoo`), not a binding — the reference dispatches such
 * arms through its emitIsTypeCheck. It fell into "bare name: always matches", so the first such
 * arm fired for every object (layered matchstmt_var_z_edge). NONE when the name is not a type. */
static tc_vreg lower_type_pattern(cg_ctx *cg, tc_vreg v, tc_sem *ssem, tc_expr *pat) {
    if (!pat || (pat->kind != TC_E_IDENT && !(pat->kind == TC_E_MEMBER && pat->op != TC_TOK_QDOT))) return TC_VREG_NONE;
    tc_decl *d = pat->kind == TC_E_IDENT ? (tc_decl *)pat->rdecl : cg_type_decl_of_path(cg, pat);
    if (!d || d->kind != TC_D_TYPE || !d->aliased) return TC_VREG_NONE;
    const tc_expr *first = pat;
    while (first->kind == TC_E_MEMBER && first->a) first = first->a;
    if (first->kind != TC_E_IDENT || !first->name || !pat->name) return TC_VREG_NONE;
    tc_type written; memset(&written, 0, sizeof written);
    written.kind = TC_T_NAME; written.line = pat->line; written.col = pat->col;
    int total = 0, depth = 0;
    for (const tc_expr *q = pat; q; q = q->kind == TC_E_MEMBER ? q->a : NULL) { total += q->namelen + 1; depth++; }
    char *dotted = (char *)tc_arena_alloc(cg->arena, (size_t)total + 1);
    int at = total - 1;
    for (const tc_expr *q = pat; q; q = q->kind == TC_E_MEMBER ? q->a : NULL) {
        at -= q->namelen; memcpy(dotted + at, q->name, (size_t)q->namelen);
        if (--depth > 0) dotted[--at] = '.';
    }
    written.name = dotted; written.namelen = total - 1;
    written.gargs = pat->tlist; written.ngargs = pat->ntlist;
    tc_sem *ts = cg_body_type(cg, &written);
    if (!class_decl_of(ts) && !nominal_decl_of(ts, TC_T_INTERFACE, NULL) && !(ts && ts->kind == TCS_JOIN)) return TC_VREG_NONE;
    return emit_type_test(cg, v, ssem, &written);
}

/* `pat if cond` — the guard runs AFTER the pattern matched and its payload bound;
 * false falls through to the next arm (guards were never read at runtime). */
static int emit_arm_guard(cg_ctx *cg, tc_expr *guard, int Lnext) {
    if (!guard) return 1;
    int Lok = tc_ir_new_label(cg->fn);
    lower_cond_br(cg, guard, Lok, Lnext);
    emit_label(cg, Lok);
    return 1;
}

/* One value-pattern arm on a scalar / enum / string scrutinee `v` (of IR type `sct`, `nullable` when
 * its sem is `T?` in either representation): branch to `Lhit` when `v` matches pattern `pk`, else to
 * `Lmiss`. A `null` arm is the null test by REPRESENTATION (bit for a scalar, identity-vs-0 for a
 * pointer — never a content compare against a null string), and on a nullable scrutinee a value arm
 * never matches while null (a plain compare let `0` match a null scrutinee and `null` match a present
 * 0; a null pointer must not reach EQ_S — layered bptx_bnt_null_in_match, interfaces_bnt_method_arg). */
static void emit_scalar_pat_branch(cg_ctx *cg, tc_vreg v, tc_ir_type sct, tc_sem *sem, tc_expr *pk, int Lhit, int Lmiss) {
    tc_ir_func *f = cg->fn;
    if (pk->kind == TC_E_NULL) { emit_br(cg, emit_null_test(cg, v, sct), Lhit, Lmiss); return; }
    if (sem_nullable(sem)) {
        int Lval = tc_ir_new_label(f);
        emit_br(cg, emit_null_test(cg, v, sct), Lmiss, Lval);
        emit_label(cg, Lval);
    }
    tc_sem *base = sem && sem->kind == TCS_NULLABLE ? sem->elem : sem;
    tc_vreg pv = base && is_num(base->kind) ? lower_expr_as(cg, pk, base) : lower_expr(cg, pk);
    if (pv == TC_VREG_NONE) { emit_jmp(cg, Lmiss); return; }
    tc_vreg cond = tc_ir_new_reg(f);
    tc_ir_instr *eq = tc_ir_emit(f, TC_IROP_CMP_EQ); eq->dest = cond; eq->a = v; eq->b = pv; eq->type = sct;
    emit_br(cg, cond, Lhit, Lmiss);
}

/* The names a pattern bound, with the registers holding them. */
typedef struct pat_binds {
    struct { const char *name; int len; tc_vreg reg; tc_sem *sem; tc_ir_type ty; } b[128];
    int n;
} pat_binds;

static void pat_bind(cg_ctx *cg, pat_binds *pb, const char *name, int len, tc_vreg reg, tc_sem *sem, tc_ir_type ty) {
    if (pb->n == 128) { tc_diag_print(TC_RULE_TCE900, "internal: a pattern binds more than 128 names\n"); cg->fn->errors++; return; }
    pb->b[pb->n].name = name; pb->b[pb->n].len = len; pb->b[pb->n].reg = reg; pb->b[pb->n].sem = sem; pb->b[pb->n].ty = ty; pb->n++;
}

/* The IR type a pattern compares a value of `sem` with: a string union is a string at runtime. */
static tc_ir_type pat_value_type(tc_sem *sem) {
    if (!sem) return tc_ir_scalar_t(TC_IRS_I64);
    tc_sem *base = sem->kind == TCS_NULLABLE ? sem->elem : sem;
    if (base && base->kind == TCS_NOMINAL && base->decl && tc_is_strenum_decl((tc_decl *)base->decl)) return tc_ir_ptr_t(TC_IRP_STRING);
    return tc_codegen_irtype(sem);
}

static tc_vreg pat_read_slot(cg_ctx *cg, tc_vreg v, int slot, tc_sem *sem, const char *name, int namelen) {
    tc_vreg r = tc_ir_new_reg(cg->fn);
    tc_ir_instr *g = tc_ir_emit(cg->fn, TC_IROP_STRUCT_GET);
    g->dest = r; g->a = v; g->imm = slot; g->type = sem ? tc_codegen_irtype(sem) : tc_ir_scalar_t(TC_IRS_I64); g->name = name; g->namelen = namelen;
    if (sem_scalar_nullable(sem)) mark_nb_read(cg, g, r);
    return r;
}

static void lower_pat(cg_ctx *cg, tc_vreg v, tc_sem *sem, tc_ir_type vty, tc_expr *pat, int Lmiss, pat_binds *pb);

static void pat_test(cg_ctx *cg, tc_vreg cond, int Lmiss) {
    int Lok = tc_ir_new_label(cg->fn);
    emit_br(cg, cond, Lok, Lmiss);
    emit_label(cg, Lok);
}

/* `[]` / `[x, y]` / `[first, ...rest]`: the length test comes before any element read. */
static void lower_array_pat(cg_ctx *cg, tc_vreg v, tc_sem *sem, tc_expr *pat, int Lmiss, pat_binds *pb) {
    tc_ir_func *f = cg->fn;
    tc_sem *esem = sem && sem->kind == TCS_ARRAY ? sem->elem : NULL;
    tc_ir_type ety = esem ? tc_codegen_irtype(esem) : tc_ir_scalar_t(TC_IRS_I64);
    int k = 0, has_rest = 0;
    for (int i = 0; i < pat->nlist; i++) {
        if (pat->list[i] && pat->list[i]->kind == TC_E_UNARY && pat->list[i]->op == TC_TOK_ELLIPSIS) has_rest = 1;
        else k++;
    }
    tc_vreg len = tc_ir_new_reg(f);
    tc_ir_instr *ln = tc_ir_emit(f, TC_IROP_ARRAY_LENGTH); ln->dest = len; ln->a = v; ln->type = tc_ir_scalar_t(TC_IRS_U64);
    tc_vreg want = tc_ir_new_reg(f);
    tc_ir_instr *wc = tc_ir_emit(f, TC_IROP_CONST_INT); wc->dest = want; wc->imm = k; wc->type = tc_ir_scalar_t(TC_IRS_U64);
    tc_vreg cond = tc_ir_new_reg(f);
    tc_ir_instr *cp = tc_ir_emit(f, has_rest ? TC_IROP_CMP_GE : TC_IROP_CMP_EQ);
    cp->dest = cond; cp->a = len; cp->b = want; cp->type = tc_ir_scalar_t(TC_IRS_U64);
    pat_test(cg, cond, Lmiss);
    int pos = 0;
    for (int i = 0; i < pat->nlist; i++) {
        tc_expr *el = pat->list[i];
        if (!el) continue;
        if (el->kind == TC_E_UNARY && el->op == TC_TOK_ELLIPSIS) {     /* rest = v[pos .. len] */
            if (el->a && el->a->kind == TC_E_IDENT) {
                tc_vreg st = tc_ir_new_reg(f);
                tc_ir_instr *sc = tc_ir_emit(f, TC_IROP_CONST_INT); sc->dest = st; sc->imm = pos; sc->type = tc_ir_scalar_t(TC_IRS_U64);
                tc_vreg rest = tc_ir_new_reg(f);
                tc_ir_instr *sl = tc_ir_emit(f, TC_IROP_ARRAY_SLICE); sl->dest = rest; sl->a = v; sl->b = st; sl->c = len; sl->type = tc_ir_ptr_t(TC_IRP_ARRAY);
                pat_bind(cg, pb, el->a->name, el->a->namelen, rest, sem, tc_ir_ptr_t(TC_IRP_ARRAY));
            }
            continue;
        }
        if (el->kind != TC_E_WILDCARD) {
            tc_vreg ix = tc_ir_new_reg(f);
            tc_ir_instr *ci = tc_ir_emit(f, TC_IROP_CONST_INT); ci->dest = ix; ci->imm = pos; ci->type = tc_ir_scalar_t(TC_IRS_U64);
            tc_vreg ev = tc_ir_new_reg(f);
            tc_ir_instr *g = tc_ir_emit(f, TC_IROP_ARRAY_GET); g->dest = ev; g->a = v; g->b = ix; g->type = ety;
            if (sem_scalar_nullable(esem)) mark_nb_read(cg, g, ev);   /* int?[]: the element read carries its null bit */
            lower_pat(cg, ev, esem, ety, el, Lmiss, pb);
        }
        pos++;
    }
}

/* `{x: a, y: 1, p: {q: b}, ...rest}`: a struct always fits its pattern's shape, the fields are tested. */
static void lower_struct_pat(cg_ctx *cg, tc_vreg v, tc_sem *sem, tc_expr *pat, int Lmiss, pat_binds *pb) {
    size_t tcap = (size_t)(pat->nlist > 0 ? pat->nlist : 1);
    const char **taken = tc_arena_alloc(cg->arena, sizeof(*taken) * tcap);
    int *takenlen = tc_arena_alloc(cg->arena, sizeof(*takenlen) * tcap), ntaken = 0;
    for (int i = 0; i < pat->nlist; i++) {
        tc_expr *fe = pat->list[i];
        if (!fe) continue;
        if (pat->fspread && pat->fspread[i]) {
            if (fe->kind == TC_E_IDENT) {
                tc_vreg rs = lower_struct_rest(cg, v, sem, 0, taken, takenlen, ntaken);
                pat_bind(cg, pb, fe->name, fe->namelen, rs, NULL, tc_ir_ptr_t(TC_IRP_STRUCT));
            }
            continue;
        }
        int named = pat->fnames && pat->fnames[i] && !tc_struct_item_bare(pat, i);
        const char *fn2 = named ? pat->fnames[i] : (fe->kind == TC_E_IDENT ? fe->name : NULL);
        int fl = named ? pat->fnamelens[i] : (fn2 ? fe->namelen : 0);
        if (!fn2) continue;
        taken[ntaken] = fn2; takenlen[ntaken++] = fl;
        int fidx = field_index(sem, fn2, fl);
        if (fidx < 0) continue;
        if (fe->kind == TC_E_WILDCARD) continue;
        tc_sem *fsem = sem && sem->kind == TCS_STRUCT && fidx < sem->nmembers ? sem->members[fidx] : struct_field_sem(cg, sem, fn2, fl);
        tc_vreg fv = pat_read_slot(cg, v, fidx, fsem, fn2, fl);
        tc_ir_type fty = fsem ? tc_codegen_irtype(fsem) : tc_ir_scalar_t(TC_IRS_I64);
        if (named) lower_pat(cg, fv, fsem, fty, fe, Lmiss, pb);
        else pat_bind(cg, pb, fn2, fl, fv, fsem, fty);        /* shorthand `{x}` binds, whatever `x` names */
    }
}

/* The payload of constructor `ci` of `vsem`, already tested: slot 1+j holds parameter j. */
static void lower_ctor_payload(cg_ctx *cg, tc_vreg v, tc_sem *vsem, const tc_type *vt, int ci, tc_expr *pat, int Lmiss, pat_binds *pb) {
    tc_gbind vb[TC_MAX_GENERICS]; int nvb = 0;
    tc_sem *sb = vsem && vsem->kind == TCS_NULLABLE ? vsem->elem : vsem;
    tc_decl *vd = sb && sb->kind == TCS_NOMINAL ? (tc_decl *)sb->decl : NULL;
    if (vd && vd->ngenerics > 0)
        for (int g2 = 0; g2 < vd->ngenerics && g2 < sb->nmembers && nvb < TC_MAX_GENERICS; g2++) {
            vb[nvb].name = vd->generics[g2].name; vb[nvb].len = vd->generics[g2].namelen;
            vb[nvb].type = sb->members[g2]; nvb++;
        }
    for (int j = 0; j < pat->nlist; j++) {
        tc_expr *pb1 = pat->list[j];
        if (!pb1 || pb1->kind == TC_E_WILDCARD) continue;
        tc_sem *psem = j < vt->ctors[ci].nparams && vt->ctors[ci].params[j].type
                     ? cg_decl_type(cg, vd, vt->ctors[ci].params[j].type) : NULL;
        if (nvb > 0 && psem) psem = tc_subst(cg->cc->sem, psem, vb, nvb);
        if (cg->ngbinds > 0 && psem) psem = tc_subst(cg->cc->sem, psem, cg->gbinds, cg->ngbinds);
        tc_vreg fr = pat_read_slot(cg, v, 1 + j, psem, NULL, 0);
        lower_pat(cg, fr, psem, psem ? tc_codegen_irtype(psem) : tc_ir_scalar_t(TC_IRS_I64), pb1, Lmiss, pb);
    }
}

/* Test `v` against `pat`: code falls through when it matches and jumps to `Lmiss` otherwise; the names
 * it binds land in `pb`. The test order is the pattern's reading order. */
static void lower_pat(cg_ctx *cg, tc_vreg v, tc_sem *sem, tc_ir_type vty, tc_expr *pat, int Lmiss, pat_binds *pb) {
    if (!pat || pat->kind == TC_E_WILDCARD) return;
    int vnull = 0;
    const tc_type *vt = sem ? variant_type_of_n(sem, &vnull) : NULL;
    switch (pat->kind) {
        case TC_E_NULL:
            pat_test(cg, emit_null_test(cg, v, vty), Lmiss);
            return;
        case TC_E_ARRAY:
            lower_array_pat(cg, v, sem, pat, Lmiss, pb);
            return;
        case TC_E_STRUCT:
            lower_struct_pat(cg, v, sem, pat, Lmiss, pb);
            return;
        case TC_E_IDENT: {
            tc_vreg tp = vt ? TC_VREG_NONE : lower_type_pattern(cg, v, sem, pat);
            if (tp != TC_VREG_NONE) pat_test(cg, tp, Lmiss);
            else if (!pat->rdecl) pat_bind(cg, pb, pat->name, pat->namelen, v, sem, vty);
            return;
        }
        case TC_E_CALL: case TC_E_MEMBER: {
            tc_vreg tp = vt || pat->kind == TC_E_CALL ? TC_VREG_NONE : lower_type_pattern(cg, v, sem, pat);
            if (tp != TC_VREG_NONE) { pat_test(cg, tp, Lmiss); return; }
            tc_expr *callee = pat->kind == TC_E_CALL ? pat->a : pat;
            int ci = vt && callee ? variant_ctor_index(vt, callee->name, callee->namelen, NULL) : -1;
            if (ci >= 0) {
                pat_test(cg, emit_ctor_tag_eq(cg, v, vty, vnull, cg_ctor_tag(cg, vt, ci)), Lmiss);
                if (pat->kind == TC_E_CALL) lower_ctor_payload(cg, v, sem, vt, ci, pat, Lmiss, pb);
                return;
            }
            if (vt || pat->kind == TC_E_CALL) return;
            break;
        }
        default: break;
    }
    int Lok = tc_ir_new_label(cg->fn);
    emit_scalar_pat_branch(cg, bool_norm2(cg, v, vty), sem ? pat_value_type(sem) : vty, sem, pat, Lok, Lmiss);
    emit_label(cg, Lok);
}

/* One arm's patterns: tried left to right, each jumps to the next on a miss, the last to `Lnext`. Code
 * falls through with the arm's names bound. Alternatives bind the same names, so each hands its
 * registers to one shared set before the body. */
static void lower_arm_pats(cg_ctx *cg, tc_vreg v, tc_sem *sem, tc_ir_type vty, tc_expr *pat, tc_expr **alts, int nalts, int Lnext) {
    pat_binds pb; pb.n = 0;
    if (nalts == 0) {
        lower_pat(cg, v, sem, vty, pat, Lnext, &pb);
        for (int i = 0; i < pb.n; i++) cg_bind(cg, pb.b[i].name, pb.b[i].len, pb.b[i].reg);
        return;
    }
    tc_vreg shared[128]; const char *names[128]; int lens[128]; int nshared = 0;
    int Lbody = tc_ir_new_label(cg->fn);
    for (int k = -1; k < nalts; k++) {
        tc_expr *alt = k < 0 ? pat : alts[k];
        int Ltry = k < nalts - 1 ? tc_ir_new_label(cg->fn) : Lnext;
        pb.n = 0;
        lower_pat(cg, v, sem, vty, alt, Ltry, &pb);
        if (k < 0) {
            nshared = pb.n;
            for (int i = 0; i < pb.n; i++) { shared[i] = tc_ir_new_reg(cg->fn); names[i] = pb.b[i].name; lens[i] = pb.b[i].len; }
        }
        for (int i = 0; i < pb.n; i++)
            for (int j = 0; j < nshared; j++)
                if (lens[j] == pb.b[i].len && memcmp(names[j], pb.b[i].name, (size_t)lens[j]) == 0)
                    emit_mov_into(cg, shared[j], pb.b[i].reg, pb.b[i].ty, pb.b[i].sem);
        emit_jmp(cg, Lbody);
        if (k < nalts - 1) emit_label(cg, Ltry);
    }
    emit_label(cg, Lbody);
    for (int i = 0; i < nshared; i++) cg_bind(cg, names[i], lens[i], shared[i]);
}

/* The subject of a match: its value with a bool reduced to 0/1, and the type patterns compare it with. */
static tc_ir_type match_subject_type(cg_ctx *cg, tc_expr *subject) {
    tc_sem *sem = expr_sem(cg, subject);
    tc_ir_type t = expr_irtype(cg, subject);
    tc_sem *base = sem && sem->kind == TCS_NULLABLE ? sem->elem : sem;
    if (base && base->kind == TCS_NOMINAL && base->decl && tc_is_strenum_decl((tc_decl *)base->decl)) return tc_ir_ptr_t(TC_IRP_STRING);
    return t;
}

/* `TC_E_IF`: if-expression: merge branch values into one reg */
tc_vreg lower_e_if(cg_ctx *cg, tc_expr *e) {
    tc_ir_func *f = cg->fn;
    tc_ir_type ty = expr_irtype(cg, e);
    tc_sem *want = expr_sem(cg, e);        /* the merged type drives each arm's lowering */
    tc_vreg res = tc_ir_new_reg(f);
    int Lthen = tc_ir_new_label(f), Lelse = tc_ir_new_label(f), Lend = tc_ir_new_label(f);
    int fixed = cg_cond_fixed(cg, e->a);
    if (fixed < 0) lower_cond_br(cg, e->a, Lthen, Lelse);
    else {
        if (!ast_pure(e->a)) lower_expr(cg, e->a);
        emit_jmp(cg, fixed ? Lthen : Lelse);
    }
    int wnull = sem_scalar_nullable(want);
    int allb01 = 1;                        /* the merge is provably 0/1 only if EVERY arm is */
    emit_label(cg, Lthen);
    tc_vreg tv = fixed != 0 ? lower_expr_as(cg, e->b, want) : TC_VREG_NONE;
    if (tv != TC_VREG_NONE) { emit_mov_into(cg, res, tv, ty, want); allb01 &= cg_is_b01(cg, tv); }
    else if (fixed != 0) allb01 = 0;
    emit_jmp(cg, Lend);
    emit_label(cg, Lelse);
    tc_vreg ev = e->c && fixed != 1 ? lower_expr_as(cg, e->c, want) : TC_VREG_NONE;
    if (ev != TC_VREG_NONE) { emit_mov_into(cg, res, ev, ty, want); allb01 &= cg_is_b01(cg, ev); }
    else if (fixed != 1) allb01 = 0;
    emit_label(cg, Lend);
    /* emit_mov UNIONS the b01 mark along each copy, so a clean arm alone would leave the merge
     * claiming to be 0/1 while the other arm carries a raw truthy value from `&&`/`||`'s
     * ISTC/ISFC path — bool_norm2 then skips normalisation and a 256 reaches a bool slot.
     * The claim must be the CONJUNCTION. */
    if (!allb01) cg_clear_b01(cg, res);
    if (wnull) { cg_mark_snull(cg, res); f->has_bnt = 1; }
    return res;
}


static tc_sem *sel_chan_elem(cg_ctx *cg, tc_expr *chexpr) {
    tc_sem *cs = expr_sem(cg, chexpr);
    return (cs && cs->kind == TCS_NOMINAL && cs->nmembers > 0) ? cs->members[0] : NULL;
}

static void sel_nb_recv(cg_ctx *cg, tc_sem *chsem, tc_vreg dst) {
    if (chsem && chsem->kind == TCS_NOMINAL && chsem->nmembers > 0 && sem_scalar_nullable(chsem->members[0])) {
        cg_mark_snull(cg, dst); cg->fn->has_bnt = 1;
    }
}

/* The prefix a select send arm needs, as SELECT_ADD_SEND's imm: 1 = a nullable basic (its null flag
 * travels), 2 = a lightweight object (a string, a flat struct or variant: copied into a packet),
 * 0 = a plain scalar. Judged per instantiation, like chan_send_prefix. */
static int sel_nb_send(cg_ctx *cg, tc_expr *chexpr, tc_vreg val) {
    tc_sem *el = sel_chan_elem(cg, chexpr);
    if (!el) return 0;
    if (cg->ngbinds > 0) el = tc_subst(cg->cc->sem, el, cg->gbinds, cg->ngbinds);
    if (sem_scalar_nullable(el)) {
        if (!cg_is_snull(cg, val)) tc_ir_emit(cg->fn, TC_IROP_CLEAR_NULL)->dest = val;
        cg->fn->has_bnt = 1;
        return 1;
    }
    if (tc_codegen_irtype(el).tag != TC_IRT_PTR) return 0;
    if (tc_lightweight(cg->cc, el) == 1) return 2;
    char tb[96]; tc_sem_to_string(el, tb, sizeof tb);
    tc_diag_print(TC_RULE_CHANNEL_NOT_LIGHTWEIGHT, "a channel message must be a lightweight value; this instantiation sends a '%s' (in '%.*s')\n",
            tb, cg->fn->namelen, cg->fn->name);
    cg->fn->errors++;
    return 0;
}

/* Every arm's channel and message is evaluated, and copied, before SELECT_BEGIN, so no code runs
 * between it and SELECT_WAIT. `pats` are the channel arms, `pidx` their arm indexes. Fills the
 * receive destinations and arm indexes in case order; returns the handle. */
static tc_vreg sel_begin(cg_ctx *cg, tc_expr **pats, int *pidx, int npats, int ncase, tc_vreg *rdst, int *armidx, int *nk) {
    size_t n = (size_t)(npats > 0 ? npats : 1);
    tc_vreg *ch = (tc_vreg *)tc_arena_alloc(cg->arena, sizeof(tc_vreg) * n), *val = (tc_vreg *)tc_arena_alloc(cg->arena, sizeof(tc_vreg) * n);
    int *nbs = (int *)tc_arena_alloc(cg->arena, sizeof(int) * n); tc_sem **chsem = (tc_sem **)tc_arena_alloc(cg->arena, sizeof(tc_sem *) * n); int k = 0;
    for (int i = 0; i < npats; i++) {
        tc_expr *pat = pats[i], *che = pat->op == TC_TOK_SHL ? pat->b : pat->a;
        tc_vreg c0 = lower_expr(cg, che); if (c0 == TC_VREG_NONE) continue;
        tc_ir_type cty = expr_irtype(cg, che);
        ch[k] = tc_ir_new_reg(cg->fn); emit_mov(cg, ch[k], c0, cty);
        if (pat->op == TC_TOK_SHL) {                                               /* recv: v << ch */
            chsem[k] = expr_sem(cg, pat->b); val[k] = TC_VREG_NONE; nbs[k] = 0;
        } else {                                                                   /* send: ch >> val */
            tc_vreg v0 = lower_arg(cg, pat->b); if (v0 == TC_VREG_NONE) continue;
            val[k] = tc_ir_new_reg(cg->fn); emit_mov(cg, val[k], v0, expr_irtype(cg, pat->b));
            chsem[k] = NULL; nbs[k] = sel_nb_send(cg, pat->a, val[k]);
        }
        armidx[k] = pidx[i]; k++;
    }
    tc_vreg handle = tc_ir_new_reg(cg->fn);               /* opaque VM-refcounted token → scalar (not GC-traced) */
    tc_ir_instr *sb = tc_ir_emit(cg->fn, TC_IROP_SELECT_BEGIN); sb->dest = handle; sb->imm = ncase; sb->type = tc_ir_scalar_t(TC_IRS_U64);
    for (int c = 0; c < k; c++) {
        if (val[c] == TC_VREG_NONE) {                      /* channel<T> → dst is T (matters for GC ptr-map) */
            tc_ir_type ety = (chsem[c] && chsem[c]->kind == TCS_NOMINAL && chsem[c]->nmembers > 0) ? tc_codegen_irtype(chsem[c]->members[0]) : tc_ir_scalar_t(TC_IRS_I64);
            tc_vreg dst = tc_ir_new_reg(cg->fn);
            tc_ir_instr *ad = tc_ir_emit(cg->fn, TC_IROP_SELECT_ADD_RECV); ad->a = handle; ad->b = ch[c]; ad->dest = dst; ad->type = ety;
            sel_nb_recv(cg, chsem[c], dst);
            rdst[c] = dst;
        } else {
            tc_ir_instr *ad = tc_ir_emit(cg->fn, TC_IROP_SELECT_ADD_SEND); ad->a = handle; ad->b = ch[c]; ad->c = val[c]; ad->imm = nbs[c];
            rdst[c] = TC_VREG_NONE;
        }
    }
    *nk = k;
    return handle;
}

/* A match in the function's tail position whose arms produce a tuple: each arm returns on its own,
 * there is no merge register. The checker proved the arms exhaustive. */
void lower_tail_match(cg_ctx *cg, tc_expr *e) {
    tc_vreg v = lower_expr(cg, e->a);
    if (v == TC_VREG_NONE) return;
    v = bool_norm2(cg, v, expr_irtype(cg, e->a));
    tc_sem *msem = expr_sem(cg, e->a);
    tc_ir_type mst = match_subject_type(cg, e->a);
    for (int i = 0; i < e->ncases; i++) {
        tc_case *arm = &e->cases[i];
        int Lnext = tc_ir_new_label(cg->fn);
        int saved = cg->nvars;
        lower_arm_pats(cg, v, msem, mst, arm->pat, arm->alts, arm->nalts, Lnext);
        emit_arm_guard(cg, arm->guard, Lnext);
        lower_return(cg, arm->body);
        cg->nvars = saved;
        emit_label(cg, Lnext);
    }
    emit_unreachable(cg);
}

/* `TC_E_MATCH`: match-expression: arms in order, merge arm values */
tc_vreg lower_e_match(cg_ctx *cg, tc_expr *e) {
    tc_ir_func *f = cg->fn;
    tc_ir_type ty = expr_irtype(cg, e);
    tc_sem *mwant = expr_sem(cg, e);                       /* merged type: drives arm lowering + BNT merge */
    tc_vreg res = tc_ir_new_reg(f);
    int mallb01 = 1;                    /* provably 0/1 only if EVERY arm is — see lower_e_if */
    tc_vreg v = lower_expr(cg, e->a);
    if (v == TC_VREG_NONE) return TC_VREG_NONE;
    v = bool_norm2(cg, v, expr_irtype(cg, e->a));          /* bool scrutinee compares its bits */
    tc_sem *msem = expr_sem(cg, e->a);
    tc_ir_type mst = match_subject_type(cg, e->a);
    int catch_all = 0;
    for (int i = 0; i < e->ncases && !catch_all; i++) {
        tc_expr *pat = e->cases[i].pat;
        catch_all = !pat || pat->kind == TC_E_WILDCARD || (pat->kind == TC_E_IDENT && !pat->rdecl);
    }
    if (!catch_all) { tc_ir_instr *z = tc_ir_emit(f, TC_IROP_CONST_INT); z->dest = res; z->imm = 0; z->type = ty; }
    int Lend = tc_ir_new_label(f);
    for (int i = 0; i < e->ncases; i++) {
        tc_case *arm = &e->cases[i];
        int Lnext = tc_ir_new_label(f);
        int saved = cg->nvars;
        lower_arm_pats(cg, v, msem, mst, arm->pat, arm->alts, arm->nalts, Lnext);
        emit_arm_guard(cg, arm->guard, Lnext);
        tc_vreg bv = arm->body ? lower_expr_as(cg, arm->body, mwant) : TC_VREG_NONE;
        if (bv != TC_VREG_NONE) { emit_mov_into(cg, res, bv, ty, mwant); mallb01 &= cg_is_b01(cg, bv); }
        else mallb01 = 0;
        cg->nvars = saved;
        emit_jmp(cg, Lend);
        emit_label(cg, Lnext);
    }
    emit_label(cg, Lend);
    if (!mallb01) cg_clear_b01(cg, res);   /* the merge is 0/1 only if every arm was — see lower_e_if */
    return res;
}

/* `TC_E_SELECT`: select-expr: SELECT protocol, arm bodies produce the value */
tc_vreg lower_e_select(cg_ctx *cg, tc_expr *e) {
    tc_ir_func *f = cg->fn;
    tc_sem *want = expr_sem(cg, e);
    tc_ir_type ty = tc_codegen_irtype(want);
    tc_vreg res = tc_ir_new_reg(f);
    int ncase = 0, has_default = 0;
    for (int i = 0; i < e->ncases; i++) {
        tc_expr *pat = e->cases[i].pat;
        if (pat && pat->kind == TC_E_BINARY && (pat->op == TC_TOK_SHL || pat->op == TC_OP_SHR)) ncase++;
        else has_default = 1;
    }
    size_t nsel = (size_t)(ncase > 0 ? ncase : 1);
    tc_expr **pats = (tc_expr **)tc_arena_alloc(cg->arena, sizeof(tc_expr *) * nsel); int *pidx = (int *)tc_arena_alloc(cg->arena, sizeof(int) * nsel), npats = 0;
    for (int i = 0; i < e->ncases; i++) {
        tc_expr *pat = e->cases[i].pat;
        if (pat && pat->kind == TC_E_BINARY && (pat->op == TC_TOK_SHL || pat->op == TC_OP_SHR)) { pats[npats] = pat; pidx[npats++] = i; }
    }
    tc_vreg *rdst = (tc_vreg *)tc_arena_alloc(cg->arena, sizeof(tc_vreg) * nsel); int *armidx = (int *)tc_arena_alloc(cg->arena, sizeof(int) * nsel), k = 0;
    tc_vreg handle = sel_begin(cg, pats, pidx, npats, ncase, rdst, armidx, &k);
    tc_ir_instr *sw = tc_ir_emit(f, TC_IROP_SELECT_WAIT); sw->dest = handle; sw->a = handle; sw->imm = has_default; sw->type = tc_ir_scalar_t(TC_IRS_I64);
    int Lend = tc_ir_new_label(f);
    for (int c = 0; c < k; c++) {
        tc_case *arm = &e->cases[armidx[c]]; tc_expr *pat = arm->pat;
        int Lbody = tc_ir_new_label(f), Lnext = tc_ir_new_label(f);
        tc_vreg cr = tc_ir_new_reg(f);
        tc_ir_instr *ci = tc_ir_emit(f, TC_IROP_CONST_INT); ci->dest = cr; ci->imm = c; ci->type = tc_ir_scalar_t(TC_IRS_I64);
        tc_vreg cond = tc_ir_new_reg(f);
        tc_ir_instr *eq = tc_ir_emit(f, TC_IROP_CMP_EQ); eq->dest = cond; eq->a = handle; eq->b = cr; eq->type = tc_ir_scalar_t(TC_IRS_I64);
        emit_br(cg, cond, Lbody, Lnext);
        emit_label(cg, Lbody);
        int saved = cg->nvars;
        if (pat->op == TC_TOK_SHL && pat->a && pat->a->kind == TC_E_IDENT && rdst[c] != TC_VREG_NONE)
            cg_bind(cg, pat->a->name, pat->a->namelen, rdst[c]);
        tc_vreg bv = arm->body ? lower_expr_as(cg, arm->body, want) : TC_VREG_NONE;
        if (bv != TC_VREG_NONE) emit_mov_into(cg, res, bv, ty, want);
        cg->nvars = saved;
        emit_jmp(cg, Lend);
        emit_label(cg, Lnext);
    }
    if (has_default) for (int i = 0; i < e->ncases; i++) {
        tc_expr *pat = e->cases[i].pat;
        if (pat && pat->kind == TC_E_BINARY && (pat->op == TC_TOK_SHL || pat->op == TC_OP_SHR)) continue;
        tc_vreg bv = e->cases[i].body ? lower_expr_as(cg, e->cases[i].body, want) : TC_VREG_NONE;
        if (bv != TC_VREG_NONE) emit_mov_into(cg, res, bv, ty, want);
        break;
    }
    emit_label(cg, Lend);
    return res;
}

/* `TC_S_MATCH`: arms in order; an unmatched value runs none */
void lower_s_match(cg_ctx *cg, tc_stmt *s) {
    tc_vreg v = stmt_writes_local(s) ? lower_saved(cg, s->cond) : lower_expr(cg, s->cond);
    v = bool_norm2(cg, v, expr_irtype(cg, s->cond));       /* bool scrutinee compares its bits */
    if (v == TC_VREG_NONE) return;
    v = bool_norm2(cg, v, expr_irtype(cg, s->cond));       /* bool scrutinee compares its bits */
    tc_sem *msem = expr_sem(cg, s->cond);
    tc_ir_type mst = match_subject_type(cg, s->cond);
    int Lend = tc_ir_new_label(cg->fn);
    for (int i = 0; i < s->nscases; i++) {
        tc_scase *arm = &s->scases[i];
        int Lnext = tc_ir_new_label(cg->fn);
        int saved = cg->nvars;
        lower_arm_pats(cg, v, msem, mst, arm->pat, arm->alts, arm->nalts, Lnext);
        emit_arm_guard(cg, arm->guard, Lnext);
        if (arm->body_block) lower_stmt(cg, arm->body_block);
        else if (arm->body_expr) lower_expr(cg, arm->body_expr);
        cg->nvars = saved;
        emit_jmp(cg, Lend);
        emit_label(cg, Lnext);
    }
    emit_label(cg, Lend);
}

/* `TC_S_SELECT`: SELECT_BEGIN → ADD_RECV/SEND per arm → WAIT → dispatch on winner */
void lower_s_select(cg_ctx *cg, tc_stmt *s) {
    int ncase = 0, has_default = 0;
    for (int i = 0; i < s->nscases; i++) {
        tc_expr *pat = s->scases[i].pat;
        if (pat && pat->kind == TC_E_BINARY && (pat->op == TC_TOK_SHL || pat->op == TC_OP_SHR)) ncase++;
        else has_default = 1;
    }
    size_t nsel = (size_t)(ncase > 0 ? ncase : 1);
    tc_expr **pats = (tc_expr **)tc_arena_alloc(cg->arena, sizeof(tc_expr *) * nsel); int *pidx = (int *)tc_arena_alloc(cg->arena, sizeof(int) * nsel), npats = 0;
    for (int i = 0; i < s->nscases; i++) {
        tc_expr *pat = s->scases[i].pat;
        if (pat && pat->kind == TC_E_BINARY && (pat->op == TC_TOK_SHL || pat->op == TC_OP_SHR)) { pats[npats] = pat; pidx[npats++] = i; }
    }
    tc_vreg *rdst = (tc_vreg *)tc_arena_alloc(cg->arena, sizeof(tc_vreg) * nsel); int *armidx = (int *)tc_arena_alloc(cg->arena, sizeof(int) * nsel), k = 0;   /* case-order → recv dst + scase index */
    tc_vreg handle = sel_begin(cg, pats, pidx, npats, ncase, rdst, armidx, &k);
    /* SELECT_WAIT writes the winner index back into the *handle* register (VM contract);
     * default fires → winner = -1, so it falls through all the equality checks below. */
    tc_ir_instr *sw = tc_ir_emit(cg->fn, TC_IROP_SELECT_WAIT); sw->dest = handle; sw->a = handle; sw->imm = has_default; sw->type = tc_ir_scalar_t(TC_IRS_I64);
    int Lend = tc_ir_new_label(cg->fn);
    for (int c = 0; c < k; c++) {                          /* winner == c ? → arm body (default falls through) */
        tc_scase *arm = &s->scases[armidx[c]]; tc_expr *pat = arm->pat;
        int Lbody = tc_ir_new_label(cg->fn), Lnext = tc_ir_new_label(cg->fn);
        tc_vreg cr = tc_ir_new_reg(cg->fn);
        tc_ir_instr *ci = tc_ir_emit(cg->fn, TC_IROP_CONST_INT); ci->dest = cr; ci->imm = c; ci->type = tc_ir_scalar_t(TC_IRS_I64);
        tc_vreg cond = tc_ir_new_reg(cg->fn);
        tc_ir_instr *eq = tc_ir_emit(cg->fn, TC_IROP_CMP_EQ); eq->dest = cond; eq->a = handle; eq->b = cr; eq->type = tc_ir_scalar_t(TC_IRS_I64);
        emit_br(cg, cond, Lbody, Lnext);
        emit_label(cg, Lbody);
        int saved = cg->nvars;
        if (pat->op == TC_TOK_SHL && pat->a && pat->a->kind == TC_E_IDENT && rdst[c] != TC_VREG_NONE)
            cg_bind(cg, pat->a->name, pat->a->namelen, rdst[c]);   /* bind the received value */
        if (arm->body_block) lower_stmt(cg, arm->body_block);
        else if (arm->body_expr) lower_expr(cg, arm->body_expr);
        cg->nvars = saved;
        emit_jmp(cg, Lend);
        emit_label(cg, Lnext);
    }
    if (has_default) for (int i = 0; i < s->nscases; i++) {   /* winner matched no case → default body */
        tc_expr *pat = s->scases[i].pat;
        if (pat && pat->kind == TC_E_BINARY && (pat->op == TC_TOK_SHL || pat->op == TC_OP_SHR)) continue;
        if (s->scases[i].body_block) lower_stmt(cg, s->scases[i].body_block);
        else if (s->scases[i].body_expr) lower_expr(cg, s->scases[i].body_expr);
        break;
    }
    emit_label(cg, Lend);
}
