/**
 * tc_cg_calls.c - Calls: direct, indirect, method (static, virtual, operator), constructor, coroutine resume, spawn — the
 * ONE argument rule (each argument against its parameter at this call: null bits, literal shapes,
 * defaults), the result-shaping rule (per-dest types and null bits) and the checker-stamp-driven
 * overload resolution codegen relies on. Also: the generic-bind builders of a call, operator-method
 * dispatch (op_dispatch / emit_op_call), the iterator-protocol call, and the receiver-typed builtin
 * method tables (string / array / channel / coroutine / process).
 */
#include "tc_cg.h"
#include "tc_chk.h"

/* Re-pick an overloaded callee against the CONCRETE argument types of this instantiation.
 * The checker resolves an overload once, while the enclosing generic's T is still abstract,
 * and stamps e->rdecl — that binding is never revisited after monomorphization, so every
 * instantiation called whichever overload was declared textually first, silently converting
 * the arguments to its parameter types (`addOne<f64>` called the int
 * `addVals`, truncating 3.5+2.25 to 5.0). Types are interned, so an exact match is a pointer
 * compare; two overloads fitting concrete arguments is TCE09028; a type still open keeps the checker's choice. */
tc_decl *reresolve_overload(cg_ctx *cg, tc_expr *e, tc_decl *cur) {
    if (!cur || cg->ngbinds <= 0 || !cg->cc || !cg->cc->scope) return cur;
    if (!e->a) return cur;
    tc_decl **set = NULL; int nset = 0;
    tc_decl *members[64];
    if (e->a->kind == TC_E_IDENT) {
        tc_sym *sy = tc_scope_lookup(cg->cc->scope, e->a->name, e->a->namelen);
        if (sy && sy->kind == TC_SYM_FN) { set = sy->overloads; nset = sy->noverloads; }
    } else if (e->a->kind == TC_E_MEMBER && e->a->op != TC_TOK_QDOT && cur->parent_ns) {
        const tc_decl *ns = cur->parent_ns;
        for (int i = 0; i < ns->nsubdecls && nset < 64; i++) {
            tc_decl *sd = ns->subdecls[i];
            if (sd && sd->kind == TC_D_FN && sd->name && sd->namelen == cur->namelen && memcmp(sd->name, cur->name, (size_t)cur->namelen) == 0) members[nset++] = sd;
        }
        set = members;
    }
    if (nset < 2) return cur;
    /* exact first; then "fits" (assignable, or a class for an interface it implements) */
    for (int tier = 0; tier < 2; tier++) {
        tc_decl *best = NULL; int nbest = 0, open = 0;
        for (int o = 0; o < nset; o++) {
            tc_decl *cand = set[o];
            if (!cand || cand->ngenerics != 0 || cand->nparams != e->nlist) continue;
            if (cand->is_local && cand->src_path != cur->src_path) continue;
            int all = 1;
            for (int i = 0; i < e->nlist && all; i++) {
                if (!cand->params[i].type) { all = 0; break; }
                tc_sem *ps = cg_decl_type(cg, cand, cand->params[i].type);
                tc_sem *as = expr_sem(cg, e->list[i]);      /* already substituted for this instantiation */
                if (as && tc_sem_contains_named(as)) open = 1;
                if (!ps || !as) all = 0;
                else all = tier == 0 ? ps == as : ovl_arg_fits(cg->cc->sem, cg->cc->scope, as, ps);
            }
            if (all) { best = cand; nbest++; }
        }
        if (nbest == 1) return best;
        if (open) return cur;
        if (nbest > 1) {
            tc_diag_print(TC_RULE_CALL_AMBIGUOUS, "ambiguous call: more than one '%.*s' overload accepts the arguments of this instantiation (line %u)\n",
                    e->a->namelen, e->a->name, e->line);
            if (cg->fn) cg->fn->errors++;
            return cur;
        }
    }
    /* No overload accepts this instantiation's arguments: the checker's pick (made while T was
     * abstract) would be called with values it cannot take. Refuse instead of guessing. */
    tc_diag_print(TC_RULE_CALL_NO_OVERLOAD_FOR_MEMBER, "no overload of '%.*s' accepts the arguments of this instantiation (line %u)\n",
            e->a->namelen, e->a->name, e->line);
    if (cg->fn) cg->fn->errors++;
    return cur;
}

/* The declared type of `cd`'s parameter `pi` AT A CALL: the enclosing instantiation's binds
 * (cg->gbinds), then the callee's own type arguments `binds` (checker-stamped; NULL/0 for a
 * non-generic callee). `id<int?>(null)` needs the parameter to read as `int?`, not `T`, for the
 * null literal to lower as a BNT null and the arg to carry its bit (layered gfnx_generic_with_bnt,
 * generics_bnt_instantiation). NULL when the parameter has no declared type. */
static tc_sem *call_param_sem(cg_ctx *cg, tc_decl *cd, int pi, tc_gbind *binds, int nb) {
    if (!cd || pi < 0 || pi >= cd->nparams || !cd->params[pi].type) return NULL;
    tc_sem *p = cg_decl_type(cg, cd, cd->params[pi].type);
    if (p && nb > 0) p = tc_subst(cg->cc->sem, p, binds, nb);
    if (p && cg->ngbinds > 0) p = tc_subst(cg->cc->sem, p, cg->gbinds, cg->ngbinds);
    return p;
}

/* Evaluate an operator-constraint expression's RESULT type from the current binds
 * (`<U, V, W || (U + V) -> W>` — W is determined by the constraint, not witnessed
 * by any argument). Numeric promotion via the sem LUB; unknown parts collapse left. */
static tc_sem *cg_eval_opcon(cg_ctx *cg, tc_expr *x, tc_gbind *b, int nb) {
    if (!x) return NULL;
    if (x->kind == TC_E_IDENT) {
        for (int i = 0; i < nb; i++)
            if (b[i].len == x->namelen && memcmp(b[i].name, x->name, (size_t)x->namelen) == 0) return b[i].type;
        return NULL;
    }
    if (x->kind == TC_E_BINARY) {
        if (x->op == TC_TOK_LT || x->op == TC_TOK_GT || x->op == TC_TOK_LE || x->op == TC_TOK_GE ||
            x->op == TC_TOK_EQ || x->op == TC_TOK_NE) return tc_sem_prim(cg->cc->sem, TCS_BOOL);
        tc_sem *l = cg_eval_opcon(cg, x->a, b, nb), *r = cg_eval_opcon(cg, x->b, b, nb);
        if (!l) return r;
        if (!r) return l;
        if (x->op == TC_TOK_PLUS && (l->kind == TCS_STRING || r->kind == TCS_STRING)) return tc_sem_prim(cg->cc->sem, TCS_STRING);
        tc_sem *c = tc_sem_common(cg->cc->sem, l, r);
        return c && c->kind != TCS_ERROR ? c : l;
    }
    if (x->kind == TC_E_UNARY) {
        if (x->op == TC_TOK_HASH) return tc_sem_prim(cg->cc->sem, TCS_STRING);
        if (x->op == TC_TOK_BANG) return tc_sem_prim(cg->cc->sem, TCS_BOOL);
        return cg_eval_opcon(cg, x->a, b, nb);
    }
    return NULL;
}

/* Build a generic method's own binds for THIS call from the checker's stamp (tc_expr.targs), in
 * the enclosing instantiation's context: a call inside a generic body carries type args that
 * mention the enclosing T, which cg->gbinds resolves to the current concrete type. An unbound
 * parameter becomes `never` — a type, not a hole (nothing generic survives to bytecode). Returns
 * 0 and reports when the checker left no stamp: refusing to guess beats an erased body. */
static int cg_method_binds_from_targs(cg_ctx *cg, tc_expr *call, const tc_method *me, tc_gbind *out, int *nout) {
    int nb = me->ngenerics > TC_MAX_GENERICS ? TC_MAX_GENERICS : me->ngenerics;
    *nout = nb;
    for (int g = 0; g < nb; g++) { out[g].name = me->generics[g].name; out[g].len = me->generics[g].namelen; out[g].type = NULL; }
    if (!call->targs || call->ntargs < nb) {
        tc_diag_print(TC_RULE_TCE900, "internal: generic method '%.*s' called without the checker's type arguments — refusing to "
                        "lower an erased body\n", me->namelen, me->name);
        if (cg->fn) cg->fn->errors++;
        return 0;
    }
    for (int g = 0; g < nb; g++) {                              /* the checker's stamp, in this instantiation's context */
        tc_sem *ts = (tc_sem *)call->targs[g];
        if (ts && cg->ngbinds > 0) ts = tc_subst(cg->cc->sem, ts, cg->gbinds, cg->ngbinds);
        out[g].type = (ts && ts->kind != TCS_NAMED && ts->kind != TCS_ANY && ts->kind != TCS_ERROR) ? ts : NULL;
    }
    for (int g = 0; g < nb; g++)                                /* unwitnessed → never: a type, not a hole */
        if (!out[g].type || out[g].type->kind == TCS_NAMED) out[g].type = tc_sem_prim(cg->cc->sem, TCS_NEVER);
    return 1;
}

/* Complete a mono bind set: operator-constraint results evaluated, remaining
 * unbound params default to `never` (spec: uninferred type params are never). */
static void cg_complete_binds(cg_ctx *cg, tc_decl *cd, tc_gbind *binds, int nb) {
    for (int oc = 0; oc < cd->nopcons; oc++) {
        tc_opcon *o = &cd->opcons[oc];
        if (!o->result || !o->expr) continue;
        for (int i = 0; i < nb; i++)
            if (!binds[i].type && binds[i].len == o->resultlen &&
                memcmp(binds[i].name, o->result, (size_t)o->resultlen) == 0)
                binds[i].type = cg_eval_opcon(cg, o->expr, binds, nb);
    }
    for (int i = 0; i < nb; i++)
        if (!binds[i].type) binds[i].type = tc_sem_prim(cg->cc->sem, TCS_NEVER);
}

/* The type arguments of a call to the generic fn `cd`. Bindings come from the CHECKER's stamp
 * (tc_expr.targs) and nowhere else: it LUBs bare witnesses (`pick(big,
 * small)` → Small) where a first-wins re-unify here would say Big, and it binds SYMBOLICALLY inside
 * generic bodies (`inner(xs)` with `xs: T[]` reads as T, resolved by this instantiation's
 * cg->gbinds). A slot the checker left open is a generic no parameter witnesses (`fn f<T, U>(x:
 * T)`) — that is `never` by rule (cg_complete_binds), not something to guess at. Verified: with the
 * old re-unify made a hard error, 213 e2e programs and the 29k-line self-hosted compiler hit
 * exactly ONE open slot, and it was that unwitnessed shape. Returns 0 (TCE900 reported) when the
 * checker stamped nothing; *nb = 0 for a non-generic callee. */
int call_binds(cg_ctx *cg, tc_decl *cd, tc_expr *e, tc_gbind *binds, int *nb) {
    *nb = 0;
    if (!cd || cd->ngenerics == 0) return 1;
    int n = cd->ngenerics > TC_MAX_GENERICS ? TC_MAX_GENERICS : cd->ngenerics;
    for (int i = 0; i < n; i++) { binds[i].name = cd->generics[i].name; binds[i].len = cd->generics[i].namelen; binds[i].type = NULL; }
    if (!e->targs || e->ntargs < n) {
        tc_diag_print(TC_RULE_TCE900, "internal: generic call to '%.*s' carries no checker type arguments — refusing to "
                        "re-infer at codegen\n", cd->namelen, cd->name);
        cg->fn->errors++;
        return 0;
    }
    for (int i = 0; i < n; i++) {
        tc_sem *ts = (tc_sem *)e->targs[i];
        if (ts && cg->ngbinds > 0) ts = tc_subst(cg->cc->sem, ts, cg->gbinds, cg->ngbinds);   /* inside a mono'd body */
        binds[i].type = (ts && ts->kind != TCS_NAMED && ts->kind != TCS_ANY && ts->kind != TCS_ERROR) ? ts : NULL;
    }
    cg_complete_binds(cg, cd, binds, n);                          /* opcon results + never-defaults */
    *nb = n;
    return 1;
}

/* The IR name a function used as a VALUE refers to: a generic function is the instance the checker
 * stamped on the name (`id<int>`), registered for monomorphization; NULL when the stamp is missing. */
const char *fn_value_name(cg_ctx *cg, tc_expr *e, tc_decl *fd, int *outlen) {
    if (fd->ngenerics > 0 && cg->mono) {
        tc_gbind binds[TC_MAX_GENERICS]; int nb = 0;
        if (!call_binds(cg, fd, e, binds, &nb)) return NULL;
        return mono_get(cg, fd, binds, nb, outlen);
    }
    return fn_ir_name(cg, fd, outlen);
}

/* `n` at this use: a generic nested function is the instance the checker stamped on `e`. */
cg_nested *nested_of_use(cg_ctx *cg, cg_nested *n, tc_expr *e) {
    if (!n || n->decl->ngenerics == 0) return n;
    tc_gbind binds[TC_MAX_GENERICS]; int nb = 0;
    if (!call_binds(cg, n->decl, e, binds, &nb)) return NULL;
    return nested_instance(cg, n, binds, nb);
}

/* Per-arg BNT null-bit handling for a call to `cd`: 0=plain MOV, 1=MOV_RR_N (arg carries a bit),
 * 2=MOV+CLR_NULL (nullable param, non-null value). `off` maps arg i → param i+off (this=0). */
static signed char *call_arg_nb(cg_ctx *cg, tc_decl *cd, tc_gbind *binds, int nb_binds, tc_vreg *args, int nargs, int off) {
    if (!cd) return NULL;
    signed char *nb = NULL;
    for (int i = 0; i < nargs; i++) {
        tc_sem *psem = call_param_sem(cg, cd, i + off, binds, nb_binds);
        if (!sem_scalar_nullable(psem)) continue;
        if (!nb) { nb = (signed char *)tc_arena_alloc(cg->arena, (size_t)nargs); memset(nb, 0, (size_t)nargs); }
        nb[i] = cg_is_snull(cg, args[i]) ? 1 : 2;
        cg->fn->has_bnt = 1;
    }
    return nb;
}

/* The result of a call through a function VALUE carries a null bit iff the value's own return type is a
 * nullable scalar. Never the call node's type: under `f?(args)` or an optional chain the checker widens it
 * to nullable, which would tag a plain return as null-carrying and leak a stale bit through
 * lower_optional's merge. */
static void mark_value_ret_snull(cg_ctx *cg, tc_sem *fsem, tc_expr *e, tc_vreg d) {
    if (fsem && fsem->kind == TCS_NULLABLE) fsem = fsem->elem;
    tc_sem *rs = fsem && fsem->kind == TCS_FUNCTION ? fsem->elem : expr_sem(cg, e);
    if (sem_scalar_nullable(rs)) { cg_mark_snull(cg, d); cg->fn->has_bnt = 1; }
}

/* The same per-arg null-bit handling for a call through a function VALUE of type `fsem`: its
 * parameter types are the function type's members. */
static signed char *indirect_arg_nb(cg_ctx *cg, tc_sem *fsem, tc_vreg *args, int nargs) {
    if (fsem && fsem->kind == TCS_NULLABLE) fsem = fsem->elem;
    if (!fsem || fsem->kind != TCS_FUNCTION) return NULL;
    signed char *nb = NULL;
    for (int i = 0; i < nargs && i < fsem->nmembers; i++) {
        if (!sem_scalar_nullable(fsem->members[i])) continue;
        if (!nb) { nb = (signed char *)tc_arena_alloc(cg->arena, (size_t)nargs); memset(nb, 0, (size_t)nargs); }
        nb[i] = cg_is_snull(cg, args[i]) ? 1 : 2;
        cg->fn->has_bnt = 1;
    }
    return nb;
}

/* `+` and `-` are two operators told apart by arity (spec 2.9.13): a lookup for one never falls back
 * to the other. */
static int arity_names_the_operator(const char *opn, int opl) {
    return opl == 1 && (opn[0] == '+' || opn[0] == '-');
}

/* The checker's operator stamp on `e`; an index `x[i]`, an index store `x[i] = v` and a call `x(a)`
 * re-pick it for this instantiation's argument types (reresolve_method), as a method call does. */
static const tc_method *stamped_operator(cg_ctx *cg, tc_expr *e, tc_sem *rs, const char *opn, int opl) {
    const tc_method *me = (const tc_method *)e->rmethod;
    if (e->kind == TC_E_INDEX && opl == 2 && opn[0] == '[') me = reresolve_method(cg, e->list, e->nlist, e->nlist, rs, opn, opl, me);
    else if (e->kind == TC_E_INDEX && opl == 3 && opn[0] == '[')   /* `x[i] = v`: the indices decide, the value is the last parameter */
        me = reresolve_method(cg, e->list, e->nlist, e->nlist + 1, rs, opn, opl, me);
    else if (e->kind == TC_E_CALL && opl == 2 && opn[0] == '(') me = reresolve_method(cg, e->list, e->nlist, e->nlist, rs, opn, opl, me);
    return me;
}

/* The type arguments of a generic struct receiver (`P<f64>`) into `gb`; 0 for anything else. */
static int struct_receiver_binds(cg_ctx *cg, tc_sem *rs, tc_gbind *gb) {
    if (rs && rs->kind == TCS_NULLABLE) rs = rs->elem;
    if (rs && cg->ngbinds > 0) rs = tc_subst(cg->cc->sem, rs, cg->gbinds, cg->ngbinds);
    tc_decl *d = rs && rs->kind == TCS_NOMINAL ? (tc_decl *)rs->decl : NULL;
    if (!d || d->kind != TC_D_TYPE || !d->aliased || d->aliased->kind != TC_T_STRUCT) return 0;
    return recv_class_binds(rs, gb, TC_MAX_GENERICS);
}

/* Resolve an operator-method on a class / struct-prototype receiver sem → the mangled
 * callable name (`Class.<dispatch key>`), or NULL when there is no overload. */
static const char *op_method_name(cg_ctx *cg, tc_expr *e, tc_sem *rs, const char *opn, int opl, int arity, int *outlen) {
    if (!rs) return NULL;
    if (rs->kind == TCS_NULLABLE) rs = rs->elem;
    if (!rs || (rs->kind != TCS_NOMINAL && rs->kind != TCS_STRUCT)) return NULL;
    tc_gbind gb[TC_MAX_GENERICS]; int ngb = 0;
    int cl = 0; const char *cn = rs->kind == TCS_NOMINAL ? class_mono_name(cg, rs, &cl, gb, &ngb) : NULL;
    tc_decl *cd = rs->kind == TCS_NOMINAL ? (tc_decl *)rs->decl : NULL;
    const tc_method *me = NULL;
    if (cn && cd && cd->kind == TC_D_TYPE && cd->aliased && cd->aliased->kind == TC_T_CLASS) {
        me = (e && e->rmethod) ? stamped_operator(cg, e, rs, opn, opl) : type_method_by_arity(cd->aliased, opn, opl, arity);
        if (!me && !arity_names_the_operator(opn, opl)) me = type_method_by_arity(cd->aliased, opn, opl, -1);
    }
    const tc_decl *ptd = proto_decl_of(rs);
    if (!me && ptd && proto_has_method(cg, ptd, opn, opl)) {
        cn = type_ir_name(ptd, &cl); me = proto_method_by_arity(cg, ptd, opn, opl, arity);
        if (me && arity >= 0 && me->nparams != arity && arity_names_the_operator(opn, opl)) me = NULL;   /* no any-arity fallback for + and - */
    }
    if (!me || !cn) return NULL;
    int sb = struct_receiver_binds(cg, rs, gb);               /* a generic struct: its own instance of the operator */
    if (me->ngenerics > 0 && e) {                             /* an operator with its own type parameters: this use's instantiation */
        tc_gbind mb[TC_MAX_GENERICS]; int nmb = 0;
        tc_decl *od = cd && cd->kind == TC_D_TYPE && cd->aliased && cd->aliased->kind == TC_T_CLASS ? cd : (tc_decl *)ptd;
        if (od && cg_method_binds_from_targs(cg, e, me, mb, &nmb)) {
            if (sb) cn = struct_mono_name(cg, cd, gb, sb, &cl);
            return mono_method_get(cg, od, cn, cl, (tc_method *)me, gb, sb ? sb : od == cd ? ngb : 0, mb, nmb, outlen);
        }
    }
    if (sb) { cn = struct_mono_name(cg, cd, gb, sb, &cl); return mono_method_get(cg, cd, cn, cl, (tc_method *)me, gb, sb, NULL, 0, outlen); }
    return mangle_method(cg, cn, cl, me, outlen);
}

/* Inside a monomorphized body, re-pick a binary operator's overload by this instantiation's operand
 * types: the checker stamped the overload while the operand was the open `T`, so a class that
 * overloads `+` by its parameter type (`fn +(o: int)`, `fn +(o: V)`) was called through whichever
 * overload the checker guessed. Exact match first, then the one overload the operand fits; a
 * `Self` parameter is the receiver's own type. Anything ambiguous keeps the checker's choice. */
static tc_sem *method_sem_at(cg_ctx *cg, const tc_method *me, tc_type *t, const method_ctx *mc);

const tc_method *repick_operator_overload(cg_ctx *cg, const tc_expr *e, tc_sem *ls, tc_sem *rs, const char *opn, int opl) {
    if (cg->ngbinds <= 0 || !e || !ls || !rs) return NULL;
    if (ls->kind == TCS_NULLABLE) ls = ls->elem;
    if (ls->kind != TCS_NOMINAL || !ls->decl) return NULL;
    tc_decl *cd = (tc_decl *)ls->decl;
    if (cd->kind != TC_D_TYPE || !cd->aliased || cd->aliased->kind != TC_T_CLASS) return NULL;
    tc_gbind cb[16]; method_ctx mc = { cb, recv_class_binds(ls, cb, 16), NULL, 0, cd };
    const tc_method *exact = NULL, *fit = NULL; int nexact = 0, nfit = 0;
    for (int k = 0; k < cd->aliased->nmethods; k++) {
        const tc_method *m = &cd->aliased->methods[k];
        if (m->nparams != 1 || !m->params[0].type || !tc_method_answers_to(m, opn, opl)) continue;
        tc_sem *ps = method_sem_at(cg, m, m->params[0].type, &mc);
        if (ps && ps->kind == TCS_NAMED && ps->namelen == 4 && memcmp(ps->name, "Self", 4) == 0) ps = ls;
        if (!ps) continue;
        if (ps == rs) { exact = m; nexact++; }
        else if (ovl_arg_fits(cg->cc->sem, cg->cc->scope, rs, ps)) { fit = m; nfit++; }
    }
    if (nexact == 1) return exact;
    if (nexact == 0 && nfit == 1) return fit;
    return NULL;
}

/* How an operator applied to a receiver of type `rs` dispatches — operators are methods named after
 * their symbol (`fn [](…)`, `fn +(…)`, `fn ()(…)`):
 *   1 = STATIC: a class / prototype'd struct — *mname is the mangled function;
 *   2 = VIRTUAL: an INTERFACE that declares the operator — CALL_METHOD through the colored slot
 *       (an interface-typed `t[k]` used to fall to ARRAY_GET on the object: layered
 *       ifd_operator_index_iface, ifd_operator_call_iface);
 *   0 = the receiver has no such operator. */
int op_dispatch(cg_ctx *cg, tc_expr *e, tc_sem *rs, const char *opn, int opl, int arity, const char **mname, int *mlen) {
    *mname = op_method_name(cg, e, rs, opn, opl, arity, mlen);
    if (*mname) return 1;
    const tc_type *it = iface_type_of(rs);
    tc_sem *js = rs && rs->kind == TCS_NULLABLE ? rs->elem : rs;
    for (int i = 0; !iface_has_method(cg, it, opn, opl) && js && js->kind == TCS_JOIN && i < js->nmembers; i++)
        it = iface_type_of(js->members[i]);           /* a join: the stamped operator may come from any member */
    if (!iface_has_method(cg, it, opn, opl)) return 0;
    const tc_method *me = (e && e->rmethod) ? stamped_operator(cg, e, rs, opn, opl) : type_method_by_arity(it, opn, opl, arity);
    if (!me && !arity_names_the_operator(opn, opl)) me = type_method_by_arity(it, opn, opl, -1);
    *mname = me ? dispatch_key(cg, rs, me, mlen) : opn;       /* virtual: the slot is keyed by the DISPATCH name */
    if (!me) *mlen = opl;
    return 2;
}

static const tc_method *operator_method(cg_ctx *cg, tc_expr *call, tc_sem *rs, const char *opn, int opl, int arity);
static signed char *method_arg_nb(cg_ctx *cg, const tc_method *me, const method_ctx *mc, tc_vreg *vals, int nvals);

/* Emit the operator call op_dispatch decided (`args[0]` = the receiver); returns the instruction so
 * the caller attaches a dest when the operator yields a value. */
tc_ir_instr *emit_op_call(cg_ctx *cg, tc_expr *call, tc_sem *rsem, int kind, const char *mname, int mlen,
                          const char *opn, int opl, tc_vreg *args, int nargs, tc_ir_type rty) {
    tc_ir_instr *in;
    if (kind == 1) { in = tc_ir_emit(cg->fn, TC_IROP_CALL); in->name = mname; in->namelen = mlen; }
    else {                                                  /* mname carries the interface method's dispatch key */
        in = tc_ir_emit(cg->fn, TC_IROP_CALL_METHOD); in->a = args[0]; in->name = mname; in->namelen = mlen;
        in->imm = cg->prog ? tc_ir_method_slot(cg->prog, mname, mlen) : -1;
    }
    in->vals = args; in->nvals = nargs; in->type = rty;
    /* A user-defined operator passes nullable scalars just like a named method. */
    tc_sem *rs = rsem && rsem->kind == TCS_NULLABLE ? rsem->elem : rsem;
    if (rs && nargs > 1) {
        const tc_method *me = operator_method(cg, call, rs, opn, opl, nargs - 1);
        tc_gbind binds[TC_MAX_GENERICS];
        method_ctx mc = { binds, rs->kind == TCS_NOMINAL ? recv_class_binds(rs, binds, TC_MAX_GENERICS) : 0, NULL, 0, class_decl_of(rs) };
        in->arg_nb = method_arg_nb(cg, me, &mc, args, nargs);
    }
    return in;
}

/* One call of the foreach iterator protocol (`getIterator` / `hasNext` / `next`) on receiver `recv`
 * of static type `rsem`: the receiver's method by name (through impls / super interfaces). A class
 * receiver calls it directly; any other goes through the vtable slot of its DISPATCH name — never a
 * literal bare name, whose slot is -1 the moment any class overloads that name by type. NULL (error
 * reported) when no slot exists. */
tc_ir_instr *emit_protocol_call(cg_ctx *cg, tc_vreg recv, tc_sem *rsem, const char *mn, int mnlen, tc_ir_type rty) {
    tc_ir_func *f = cg->fn;
    const tc_method *me = resolved_method(cg, NULL, rsem, mn, mnlen, 0);
    tc_gbind cgb[TC_MAX_GENERICS]; int ncgb = 0, clen = 0;
    const char *cname = me && me->ngenerics == 0 ? class_mono_name(cg, rsem, &clen, cgb, &ncgb) : NULL;
    if (cname) {                                                  /* a class receiver: its own method, called directly */
        int ml; const char *mfn = mangle_method(cg, cname, clen, me, &ml);
        tc_vreg *ca = (tc_vreg *)tc_arena_alloc(cg->arena, sizeof(tc_vreg)); ca[0] = recv;
        tc_ir_instr *in = tc_ir_emit(f, TC_IROP_CALL);
        in->name = mfn; in->namelen = ml; in->vals = ca; in->nvals = 1; in->type = rty;
        return in;
    }
    int kl = mnlen; const char *key = me ? dispatch_key(cg, rsem, me, &kl) : mn;
    int color = cg->prog ? tc_ir_method_slot(cg->prog, key, kl) : -1;
    if (color < 0 && cg->prog && !dispatch_key_noted(cg, key, kl)) {
        tc_diag_print(TC_RULE_TCE900, "internal: iterator protocol method '%.*s' has no dispatch slot (in '%.*s')\n", kl, key, f->namelen, f->name);
        f->errors++;
        return NULL;
    }
    tc_vreg *ma = (tc_vreg *)tc_arena_alloc(cg->arena, sizeof(tc_vreg)); ma[0] = recv;
    tc_ir_instr *in = tc_ir_emit(f, TC_IROP_CALL_METHOD);
    in->a = recv; in->name = key; in->namelen = kl; in->imm = color;
    in->vals = ma; in->nvals = 1; in->type = rty;
    return in;
}

/* Shape the DESTS of a call returning a TUPLE (`rs` = the callee's declared return type):
 *  - per-dest IR types: the GC map roots each dest from its own type. Without them every dest
 *    inherited the call's single scalar `type`, so a string returned inside a tuple was never
 *    marked and the collector freed it under a live binding (layered corpus, 2026-08-16);
 *  - per-dest null bits: results are copied out of the return window with a MOV, and a plain
 *    one drops the null bit — so a nullable scalar in the tuple arrived non-null however it was
 *    returned. Each such slot is marked to CARRY the bit (1), since whether the value is null
 *    is a runtime fact the caller cannot know. */
void call_shape_dests(cg_ctx *cg, tc_ir_instr *in, tc_sem *rs) {
    if (!rs || rs->kind != TCS_TUPLE || in->ndests < 2) return;
    tc_ir_type *dt = dest_types(cg, in, in->ndests);
    signed char *nb = NULL;
    for (int i = 0; i < in->ndests && i < rs->nmembers; i++) {
        dt[i] = tc_codegen_irtype(rs->members[i]);
        if (!sem_scalar_nullable(rs->members[i])) continue;
        if (!nb) { nb = (signed char *)tc_arena_alloc(cg->arena, (size_t)in->ndests);
                   memset(nb, 0, (size_t)in->ndests); }
        nb[i] = 1;
        cg_mark_snull(cg, in->dests[i]);                  /* the dest now carries a bit */
        cg->fn->has_bnt = 1;
    }
    in->dest_nb = nb;
}

/* Attach `nret` freshly-allocated result registers to a call instruction; returns dests[0]. */
static tc_vreg alloc_dests_sem(cg_ctx *cg, tc_ir_instr *in, int nret, tc_sem *rs) {
    if (nret < 1) nret = 1;
    in->dests = (tc_vreg *)tc_arena_alloc(cg->arena, sizeof(tc_vreg) * (size_t)nret);
    for (int i = 0; i < nret; i++) in->dests[i] = tc_ir_new_reg(cg->fn);
    in->ndests = nret;
    cg->last_dests = in->dests; cg->last_ndests = nret;   /* lower_return / `let (a, b) =` bind all of them */
    /* folded in rather than left to each call site — a site that forgot it would silently drop the
     * null bit of every nullable scalar in the returned tuple */
    call_shape_dests(cg, in, rs);
    return in->dests[0];
}

static tc_vreg call_alloc_dests(cg_ctx *cg, tc_ir_instr *in, int nret, tc_expr *e) {
    return alloc_dests_sem(cg, in, nret, e ? expr_sem(cg, e) : NULL);
}

/* the result register of an operator call whose expression is `e`: shaped like any call's — a
 * nullable-scalar result (`fn ()(i: uint) -> int?`) is MARKED as carrying its bit, so the copy into a
 * slot keeps it (before: unmarked, and `let v = sv(0u)` cleared it) */
tc_vreg op_call_result(cg_ctx *cg, tc_ir_instr *in, tc_expr *e) {
    tc_vreg d = alloc_dests_sem(cg, in, 1, NULL);
    if (e && sem_scalar_nullable(expr_sem(cg, e))) cg_mark_snull(cg, d);
    return d;
}

/* the resume signature `fn(params) -> Y` of a coroutine-typed sem (`coro(…) -> Y`), or NULL */
tc_sem *coro_fn_sem(cg_ctx *cg, tc_sem *cs) {
    if (cs && cs->kind == TCS_NULLABLE) cs = cs->elem;
    tc_sem *fs = (cs && cs->kind == TCS_NOMINAL && cs->nmembers > 0 && cs->members[0]->kind == TCS_FUNCTION) ? cs->members[0] : NULL;
    if (fs && cg->ngbinds > 0) fs = tc_subst(cg->cc->sem, fs, cg->gbinds, cg->ngbinds);
    return fs;
}

/* Lower a value into a SLOT of type `slot` through an opcode that takes the slot's null bit from
 * the value's REGISTER as-is (ARRAY_PUSH / ARRAY_INSERT / PROC_SET_ARG_NB — none has a "clear"
 * variant like ARRAY_SET_NB_NN):
 *   - a `null` literal into a nullable-scalar slot is a real BNT null (typed from its own node it
 *     was a pointer-0 with no bit: every pushed cell read back non-null; a graph's unset edges all
 *     looked present);
 *   - a NON-null value into one must arrive with the bit CLEAR — a register reused after an earlier
 *     `push(null)` still carries it, which made `push(1); push(null); push(3)` read element 2 back
 *     as null. Cleared on a COPY, never on `val` itself, which may be a live variable's register.
 * A struct/array literal takes the slot type as its shape, via lower_expr_as. */
static tc_vreg lower_value_with_bit(cg_ctx *cg, tc_expr *ve, tc_sem *slot) {
    tc_vreg val = lower_expr_as(cg, ve, slot);
    if (val == TC_VREG_NONE) return val;
    val = bool_norm2(cg, val, expr_irtype(cg, ve));           /* bool store boundary: 0/1 */
    if (sem_scalar_nullable(slot) && !cg_is_snull(cg, val)) {
        tc_vreg t = tc_ir_new_reg(cg->fn);
        tc_ir_instr *mv = tc_ir_emit(cg->fn, TC_IROP_MOV); mv->dest = t; mv->a = val; mv->type = tc_codegen_irtype(slot);
        tc_ir_emit(cg->fn, TC_IROP_CLEAR_NULL)->dest = t;
        cg->fn->has_bnt = 1;
        val = t;
    }
    return val;
}

/* THE coroutine resume `co(args)`: CORO_SET_ARG per argument, then CORO_CALL, then the result(s) —
 * shaped like a call's: N dests for a tuple yield (each typed / bit-marked from the yield type by
 * alloc_dests_sem, so `return c()` and `let (a, b) = c()` forward every value) or one dest carrying
 * the null bit for a nullable-scalar yield. Each argument is delivered by lower_value_with_bit: a
 * nullable-scalar parameter ALWAYS travels with a definite bit — CORO_SET_ARG_NB copies the register's
 * bit verbatim, so a non-null value must arrive with it cleared (a plain CALL clears on the window
 * slot; the coroutine's slot is another regfile). `nargs` may be 0 (`foreach v in co`). */
static int lower_coro_args(cg_ctx *cg, tc_sem *fnsem, tc_expr **argv, int nargs, tc_vreg **argsp, signed char **nbp, int saved) {
    tc_vreg *args = nargs > 0 ? (tc_vreg *)tc_arena_alloc(cg->arena, sizeof(tc_vreg) * (size_t)nargs) : NULL;
    signed char *nb = NULL;
    int held = cg->hold_reads;
    cg->hold_reads = held || saved;
    for (int i = 0; i < nargs; i++) {
        tc_sem *psem = fnsem && i < fnsem->nmembers ? fnsem->members[i] : NULL;
        args[i] = lower_value_with_bit(cg, argv[i], psem);
        if (args[i] == TC_VREG_NONE) { cg->hold_reads = held; return 0; }
        if (sem_scalar_nullable(psem)) {
            if (!nb) { nb = (signed char *)tc_arena_alloc(cg->arena, (size_t)nargs); memset(nb, 0, (size_t)nargs); }
            nb[i] = 1;                                        /* the register's bit is definite → SET_ARG_NB */
            cg->fn->has_bnt = 1;
        }
    }
    cg->hold_reads = held;
    *argsp = args; *nbp = nb;
    return 1;
}

static tc_vreg emit_coro_resume(cg_ctx *cg, tc_vreg coro, tc_sem *fnsem, tc_vreg *args, signed char *nb, int nargs) {
    tc_ir_func *f = cg->fn;
    tc_ir_instr *in = tc_ir_emit(f, TC_IROP_CORO_RESUME);
    in->a = coro; in->vals = args; in->nvals = nargs; in->arg_nb = nb;
    tc_sem *ysem = fnsem ? fnsem->elem : NULL;
    int nret = (ysem && ysem->kind == TCS_TUPLE && ysem->nmembers > 1) ? ysem->nmembers : 1;
    in->type = nret > 1 ? tc_ir_scalar_t(TC_IRS_I64) : tc_codegen_irtype(ysem);
    if (nret > 1) return alloc_dests_sem(cg, in, nret, ysem);
    tc_vreg d = tc_ir_new_reg(f);
    in->dest = d;
    if (sem_scalar_nullable(ysem)) { mark_nb_read(cg, in, d); }   /* nullable yield → GET_RET_NB */
    return d;
}

tc_vreg lower_coro_resume_n(cg_ctx *cg, tc_vreg coro, tc_sem *fnsem, tc_expr **argv, int nargs) {
    tc_vreg *args = NULL; signed char *nb = NULL;
    if (!lower_coro_args(cg, fnsem, argv, nargs, &args, &nb, 0)) return TC_VREG_NONE;
    return emit_coro_resume(cg, coro, fnsem, args, nb, nargs);
}

/* the arguments of `e` = `co(args)`, the left-out ones taken from the cfn's defaults */
static tc_expr **coro_call_args(cg_ctx *cg, tc_expr *e, int *nargs) {
    tc_decl *src = e->coro_src;
    *nargs = e->nlist;
    if (!src || e->nlist >= src->nparams) return e->list;
    tc_expr **argv = (tc_expr **)tc_arena_alloc(cg->arena, sizeof(tc_expr *) * (size_t)src->nparams);
    for (int i = 0; i < src->nparams; i++) argv[i] = i < e->nlist ? e->list[i] : src->params[i].def;
    *nargs = src->nparams;
    return argv;
}

/* `foreach … in co(args)`: the arguments, evaluated once before the loop */
int lower_coro_saved_args(cg_ctx *cg, tc_expr *e, tc_vreg **args, signed char **nb, int *nargs) {
    tc_expr **argv = coro_call_args(cg, e, nargs);
    return lower_coro_args(cg, coro_fn_sem(cg, expr_sem(cg, e->a)), argv, *nargs, args, nb, 1);
}

/* one resume of the loop over `e` = `co(args)` with the saved arguments */
tc_vreg emit_coro_saved_resume(cg_ctx *cg, tc_vreg coro, tc_sem *inst, tc_vreg *args, signed char *nb, int nargs) {
    return emit_coro_resume(cg, coro, coro_fn_sem(cg, inst), args, nb, nargs);
}

/* `c(args)` as an expression (any resume site: plain call, expression callee, destructuring let) */
tc_vreg lower_coro_resume(cg_ctx *cg, tc_expr *e, tc_vreg coro) {
    int nargs;
    tc_expr **argv = coro_call_args(cg, e, &nargs);
    return lower_coro_resume_n(cg, coro, coro_fn_sem(cg, expr_sem(cg, e->a)), argv, nargs);
}

/* The registers a `yield` hands its resume inputs to, read from the parameter slots right after
 * the coroutine resumes (`in` is the YIELD; `rs` the expression's type: one input or a tuple). */
tc_vreg yield_input_dests(cg_ctx *cg, tc_ir_instr *in, tc_sem *rs) {
    int n = rs && rs->kind == TCS_TUPLE ? rs->nmembers : 1;
    tc_vreg d = alloc_dests_sem(cg, in, n, rs);
    if (n == 1) {
        tc_ir_type *dt = dest_types(cg, in, 1);
        dt[0] = tc_codegen_irtype(rs);
        if (sem_scalar_nullable(rs)) {
            in->dest_nb = (signed char *)tc_arena_alloc(cg->arena, 1); in->dest_nb[0] = 1;
            cg_mark_snull(cg, d); cg->fn->has_bnt = 1;
        }
    }
    return d;
}

static tc_sem *impl_args_subst(cg_ctx *cg, const tc_method *me, tc_sem *r, const method_ctx *mc) {
    const tc_decl *o = me ? me->lexical_owner : NULL;
    if (!r || !o || o->kind != TC_D_TYPE || !o->aliased || o->aliased->kind != TC_T_IMPL || o->ngenerics <= 0) return r;
    const tc_decl *host = mc ? mc->host : NULL;
    tc_gbind ib[TC_MAX_GENERICS];
    int nib = impl_adoption_binds(cg, host, o, mc ? mc->cbinds : NULL, mc ? mc->ncb : 0, ib, TC_MAX_GENERICS);
    return nib > 0 ? tc_subst(cg->cc->sem, r, ib, nib) : r;
}

static tc_sem *method_sem_at(cg_ctx *cg, const tc_method *me, tc_type *t, const method_ctx *mc) {
    if (!t) return NULL;
    tc_sem *r = impl_args_subst(cg, me, cg_decl_type(cg, me->lexical_owner, t), mc);
    if (!r) return NULL;
    if (mc && mc->ncb > 0)    r = tc_subst(cg->cc->sem, r, mc->cbinds, mc->ncb);
    if (mc && mc->nmb > 0)    r = tc_subst(cg->cc->sem, r, mc->mbinds, mc->nmb);
    if (cg->ngbinds > 0)      r = tc_subst(cg->cc->sem, r, cg->gbinds, cg->ngbinds);
    return r;
}

/* THE return type of a method AT a context: its annotation, else the checker's INFERRED return
 * (`m->sem_ret`, memoized before codegen) — substituted like any declared type. A method with an
 * inferred `int?` return has a null-carrying ret slot exactly like an annotated one (its callers
 * mark the result, its body sets FS_RET_N). NULL when nothing is known (gradual `any`). */
tc_sem *method_ret_sem_at(cg_ctx *cg, const tc_method *me, const method_ctx *mc) {
    if (me->is_static && me->sem_ret) {
        tc_sem *r = (tc_sem *)me->sem_ret;
        if (r->kind == TCS_ANY || r->kind == TCS_ERROR) return NULL;
        r = impl_args_subst(cg, me, r, mc);
        if (mc && mc->nmb > 0) r = tc_subst(cg->cc->sem, r, mc->mbinds, mc->nmb);
        return r;
    }
    if (me->ret) return method_sem_at(cg, me, me->ret, mc);
    tc_sem *r = (tc_sem *)me->sem_ret;
    if (!r || r->kind == TCS_ANY || r->kind == TCS_ERROR) return NULL;
    r = impl_args_subst(cg, me, r, mc);
    if (mc && mc->ncb > 0)    r = tc_subst(cg->cc->sem, r, mc->cbinds, mc->ncb);
    if (mc && mc->nmb > 0)    r = tc_subst(cg->cc->sem, r, mc->mbinds, mc->nmb);
    if (cg->ngbinds > 0)      r = tc_subst(cg->cc->sem, r, cg->gbinds, cg->ngbinds);
    return r;
}

/* the same for a free function (its annotation, else `d->sem_ret`), under the active instantiation */
tc_sem *fn_ret_sem(cg_ctx *cg, const tc_decl *d) {
    tc_sem *r = d->ret ? cg_decl_type(cg, d, d->ret) : (tc_sem *)d->sem_ret;
    if (!r || r->kind == TCS_ANY || r->kind == TCS_ERROR) return NULL;
    if (cg->ngbinds > 0) r = tc_subst(cg->cc->sem, r, cg->gbinds, cg->ngbinds);
    return r;
}

/* The receiver's class arguments as binds (`Box<int?>` → T := int?), for a nominal receiver of a
 * generic class or interface. Purely a projection of the receiver's type — registers nothing. */
int recv_class_binds(tc_sem *rsem, tc_gbind *out, int cap) {
    tc_sem *t = rsem && rsem->kind == TCS_NULLABLE ? rsem->elem : rsem;
    if (!t || t->kind != TCS_NOMINAL || !t->decl) return 0;
    tc_decl *d = (tc_decl *)t->decl;
    if (d->kind != TC_D_TYPE || d->ngenerics <= 0 || t->nmembers <= 0) return 0;
    int n = d->ngenerics < cap ? d->ngenerics : cap;
    for (int j = 0; j < n; j++) {
        out[j].name = d->generics[j].name; out[j].len = d->generics[j].namelen;
        out[j].type = j < t->nmembers ? t->members[j] : NULL;
        if (!out[j].type) return 0;                       /* an unbound argument: no usable projection */
    }
    return n;
}

/* Mark a method-call result as null-carrying iff the method's DECLARED return is a nullable scalar.
 * It must come from the declaration, never from the expression's type: under `x?.m()` the checker
 * promotes the whole chain to nullable, and using that would tag a non-nullable return as null-carrying,
 * leaking a stale null bit through the optional-chain merge. */
static void mark_method_ret_snull(cg_ctx *cg, tc_sem *rsem, const char *mn, int mnlen, tc_vreg d, const method_ctx *mc, const tc_method *picked) {
    const tc_method *found = picked;                                  /* the overload the call resolved, when the caller has it */
    if (!found) {
    if (!rsem || !mn) return;
    tc_sem *t = rsem->kind == TCS_NULLABLE ? rsem->elem : rsem;      /* receiver is nullable under `?.` */
    /* TCS_STRUCT as well as TCS_NOMINAL: a named struct's sem is a STRUCT carrying its decl,
     * and its methods come from `prototype` blocks (handled below). Requiring NOMINAL here
     * returned early for every struct receiver. */
    if (!t || (t->kind != TCS_NOMINAL && t->kind != TCS_STRUCT) || !t->decl) return;
    const tc_decl *dc = (const tc_decl *)t->decl;
    if (dc->kind != TC_D_TYPE || !dc->aliased) return;
    const tc_type *ct = dc->aliased;                                  /* class or interface — both carry methods */
    if (ct->kind == TC_T_CLASS || ct->kind == TC_T_INTERFACE) {
        for (int i = 0; i < ct->nmethods && !found; i++)
            if (ct->methods[i].name && tc_method_answers_to(&ct->methods[i], mn, mnlen)) found = &ct->methods[i];
    } else if (ct->kind == TC_T_STRUCT && dc->name && cg->mod) {
        /* A STRUCT's methods live in module-level `prototype` blocks, not on the type — this
         * used to `return` here, so a prototype method returning a nullable scalar left its
         * result unmarked. `lower_optional` then saw a "not genuinely null" value and emitted
         * CLEAR_NULL, destroying the null: `s?.get()` returned non-null whenever `get()`
         * returned null, while the identical CLASS spelling worked (stress:
         * nul_006_nullable_float_stats, nul_045_maybe_temperature_bands). */
        found = proto_method_by_arity(cg, dc, mn, mnlen, -1);
    }
    }
    if (found && sem_scalar_nullable(method_ret_sem_at(cg, found, mc))) {
        cg_mark_snull(cg, d); cg->fn->has_bnt = 1;
    }
}

/* Every method named `mn` a receiver's declaration offers — its class / interface / impl body, then
 * (recursively) the impl bundles it reuses and the interfaces it extends — into `out`. Returns the
 * count. Mirrors the checker's candidate gathering (gather_method_cands), so a method inherited from
 * a super interface or an impl is found here too (its slot was -1 before: bare-name lookups only saw
 * the receiver's own body). */
static int recv_methods_named(cg_ctx *cg, const tc_decl *dc, const char *mn, int mnlen, const tc_method **out, int cap, int depth) {
    if (!dc || dc->kind != TC_D_TYPE || !dc->aliased || depth > 8) return 0;
    const tc_type *ct = dc->aliased;
    if (ct->kind != TC_T_CLASS && ct->kind != TC_T_INTERFACE && ct->kind != TC_T_IMPL) return 0;
    int n = 0;
    for (int i = 0; i < ct->nmethods && n < cap; i++)
        if (ct->methods[i].name && tc_method_answers_to(&ct->methods[i], mn, mnlen)) out[n++] = &ct->methods[i];
    for (int sp = 0; sp < ct->nsupers && n < cap; sp++) {
        tc_sem *ss = cg_decl_type(cg, dc, ct->supers[sp]);
        const tc_decl *sd = (ss && ss->kind == TCS_NOMINAL) ? (const tc_decl *)ss->decl : NULL;
        if (!sd || sd->kind != TC_D_TYPE || !sd->aliased) continue;
        if (ct->kind == TC_T_CLASS && sd->aliased->kind == TC_T_INTERFACE) continue;   /* a class's interfaces only declare */
        n += recv_methods_named(cg, sd, mn, mnlen, out + n, cap - n, depth + 1);
    }
    return n;
}

/* Re-pick a method overload against the CONCRETE argument types of this instantiation, as
 * reresolve_overload does for a free function: the checker picked `cur` while an argument was still
 * typed by the enclosing generic's T (`c.count(v)` with `v: T`, `T: int | string`). Only such a call
 * is re-picked. `arity` is the call's argument count, of which the first `na` (`args`) are compared:
 * an index store's value is not among them. Exact first, then "fits"; anything ambiguous or still
 * open keeps `cur`; two overloads fitting concrete arguments is TCE09028; none is TCE09047. */
const tc_method *reresolve_method(cg_ctx *cg, tc_expr **args, int na, int arity, tc_sem *rsem, const char *mn, int mnlen, const tc_method *cur) {
    if (!cur || !cg->cc || !cg->cc->scope || cur->ngenerics > 0 || !tc_method_answers_to(cur, mn, mnlen)) return cur;
    tc_sem *t = rsem && rsem->kind == TCS_NULLABLE ? rsem->elem : rsem;
    const tc_decl *dc = (t && t->kind == TCS_NOMINAL) ? (const tc_decl *)t->decl : NULL;
    const tc_decl *co = cur->lexical_owner;
    int promised = class_decl_of(t) && co && co->kind == TC_D_TYPE && co->aliased && co->aliased->kind == TC_T_INTERFACE;   /* an interface's method named on a class: the class's own answers */
    int provisional = 0;
    for (int i = 0; i < na && !provisional && cg->ngbinds > 0; i++) {
        tc_sem *raw = args[i] && args[i]->sem ? (tc_sem *)args[i]->sem : NULL;
        provisional = raw && tc_sem_contains_named(raw);
    }
    if (!provisional && !promised) return cur;
    const tc_method *ms[64]; int n = recv_methods_named(cg, dc, mn, mnlen, ms, 64, 0);
    if (promised) {
        int k = 0;
        for (int i = 0; i < n; i++) {
            const tc_decl *o = ms[i]->lexical_owner;
            if (o && o->kind == TC_D_TYPE && o->aliased && o->aliased->kind == TC_T_INTERFACE) continue;
            ms[k++] = ms[i];
        }
        n = k;
        if (n == 0) return cur;
        if (n == 1) return ms[0];
    }
    if (n < 2) return cur;
    tc_gbind cb[16]; method_ctx mc = { cb, recv_class_binds(t, cb, 16), NULL, 0, class_decl_of(t) };
    for (int tier = 0; tier < 2; tier++) {
        const tc_method *best = NULL; int nbest = 0, open = 0;
        for (int k = 0; k < n; k++) {
            const tc_method *m = ms[k];
            int req = 0; for (int j = 0; j < m->nparams; j++) if (!m->params[j].def) req++;
            if (m->is_static != cur->is_static || m->ngenerics > 0 || arity < req || arity > m->nparams) continue;
            int all = 1;
            for (int i = 0; i < na && all; i++) {
                tc_sem *ps = method_sem_at(cg, m, m->params[i].type, &mc);
                if (ps && ps->kind == TCS_NAMED && ps->namelen == 4 && memcmp(ps->name, "Self", 4) == 0) ps = t;
                tc_sem *as = expr_sem(cg, args[i]);
                if ((as && tc_sem_contains_named(as)) || (ps && tc_sem_contains_named(ps))) open = 1;
                if (!ps || !as) all = 0;
                else all = tier == 0 ? ps == as : ovl_arg_fits(cg->cc->sem, cg->cc->scope, as, ps);
            }
            if (all && best != m) { best = m; nbest++; }
        }
        if (nbest == 1) return best;
        if (open) return cur;
        if (!provisional) { if (nbest > 1) return cur; continue; }
        if (nbest > 1) {
            tc_diag_print(TC_RULE_CALL_AMBIGUOUS, "ambiguous call: more than one '%.*s' overload accepts the arguments of this instantiation (in '%.*s')\n",
                    mnlen, mn, cg->fn ? cg->fn->namelen : 0, cg->fn ? cg->fn->name : "");
            if (cg->fn) cg->fn->errors++;
            return cur;
        }
    }
    if (!provisional) return cur;
    tc_diag_print(TC_RULE_CALL_NO_OVERLOAD_FOR_MEMBER, "no overload of '%.*s' accepts the arguments of this instantiation (in '%.*s')\n",
            mnlen, mn, cg->fn ? cg->fn->namelen : 0, cg->fn ? cg->fn->name : "");
    if (cg->fn) cg->fn->errors++;
    return cur;
}

/* The result type of a method call `r.m(args)`, a call `r(args)` or an index `r[i]` whose overload this instantiation
 * re-picks (reresolve_method): the re-picked method's return at the receiver. NULL when the
 * checker's stamp stands. */
tc_sem *reresolved_method_ret(cg_ctx *cg, tc_expr *e) {
    if (!e->rmethod || cg->ngbinds <= 0) return NULL;
    tc_expr *recv; const char *mn; int mnlen;
    const tc_method *cur = (const tc_method *)e->rmethod;
    if (e->kind == TC_E_CALL && e->a && tc_method_answers_to(cur, "()", 2)) { recv = e->a; mn = "()"; mnlen = 2; }
    else if (e->kind == TC_E_CALL && e->a && e->a->kind == TC_E_MEMBER && e->a->a) { recv = e->a->a; mn = e->a->name; mnlen = e->a->namelen; }
    else if (e->kind == TC_E_INDEX && e->a) { recv = e->a; mn = "[]"; mnlen = 2; }
    else return NULL;
    if (cur->ngenerics > 0 || !tc_method_answers_to(cur, mn, mnlen)) return NULL;
    tc_sem *rsem = expr_sem(cg, recv);
    const tc_method *me = reresolve_method(cg, e->list, e->nlist, e->nlist, rsem, mn, mnlen, cur);
    if (me == cur) return NULL;
    tc_gbind cb[16]; method_ctx mc = { cb, recv_class_binds(rsem, cb, 16), NULL, 0, class_decl_of(rsem) };
    return method_ret_sem_at(cg, me, &mc);
}

/* THE method a call names: the checker's overload choice (`call->rmethod`) when it made one; else the
 * receiver's only same-name method (or the only one whose arity fits `nargs`, defaults honoured — a
 * call shape the checker does not stamp, such as a compound operator). Two or more candidates without
 * a stamp is an internal inconsistency, not a guess: TCE900 (before: the first by arity, silently).
 * Inside an instantiation the stamp is re-picked for the concrete arguments (reresolve_method). */
const tc_method *resolved_method(cg_ctx *cg, tc_expr *call, tc_sem *rsem, const char *mn, int mnlen, int nargs) {
    if (call && call->rmethod) return reresolve_method(cg, call->list, call->nlist, call->nlist, rsem, mn, mnlen, (const tc_method *)call->rmethod);
    tc_sem *t = rsem && rsem->kind == TCS_NULLABLE ? rsem->elem : rsem;
    const tc_decl *dc = (t && t->kind == TCS_NOMINAL) ? (const tc_decl *)t->decl : NULL;
    const tc_method *ms[64]; int n = recv_methods_named(cg, dc, mn, mnlen, ms, 64, 0);
    if (n == 0) return NULL;
    if (n == 1) return ms[0];
    const tc_method *fit = NULL; int nfit = 0;
    for (int i = 0; i < n; i++) {
        int req = 0; for (int j = 0; j < ms[i]->nparams; j++) if (!ms[i]->params[j].def) req++;
        if (nargs < 0 || (nargs >= req && nargs <= ms[i]->nparams)) { if (!fit) fit = ms[i]; nfit++; }
    }
    if (nfit == 1) return fit;
    tc_diag_print(TC_RULE_TCE900, "internal: method '%.*s' has %d candidates for %d argument(s) and the checker resolved none (in '%.*s')\n",
            mnlen, mn, n, nargs, cg->fn ? cg->fn->namelen : 0, cg->fn ? cg->fn->name : "");
    if (cg->fn) cg->fn->errors++;
    return fit ? fit : ms[0];
}

/* the (substituted) declared type of method param `pi`, or NULL */
static tc_sem *method_param_sem(cg_ctx *cg, const tc_method *me, int pi, const method_ctx *mc) {
    if (!me || pi < 0 || pi >= me->nparams) return NULL;
    if (me->is_static && me->params[pi].sem) {
        tc_sem *r = impl_args_subst(cg, me, (tc_sem *)me->params[pi].sem, mc);
        if (mc && mc->nmb > 0) r = tc_subst(cg->cc->sem, r, mc->mbinds, mc->nmb);
        return r;
    }
    return method_sem_at(cg, me, me->params[pi].type, mc);
}

/* Lower one METHOD-call argument. A bare `null` literal carries no type of its own, so
 * for a nullable-SCALAR param it must become CONST_NULL + a null-bit mark rather than the
 * default pointer-0 lowering — the same special case the plain-call path already had
 * (`obj.m(null)` arrived non-null inside the callee). */
/* The operator method a use with `arity` written operands names on `rsem`: the checker's stamp, else
 * the receiver's one method of that name the count reaches, else a struct prototype's. */
static const tc_method *operator_method(cg_ctx *cg, tc_expr *call, tc_sem *rs, const char *opn, int opl, int arity) {
    const tc_method *me = call ? (const tc_method *)call->rmethod : NULL;
    if (me && !tc_method_answers_to(me, opn, opl)) me = NULL;
    if (!me && rs->kind == TCS_NOMINAL) {
        const tc_method *ms[64]; int n = recv_methods_named(cg, (const tc_decl *)rs->decl, opn, opl, ms, 64, 0), fits = 0;
        for (int i = 0; i < n; i++) if (method_takes_count(ms[i], arity)) { me = ms[i]; fits++; }
        if (fits != 1) me = NULL;
    }
    if (!me && proto_decl_of(rs)) me = proto_method_by_arity(cg, proto_decl_of(rs), opn, opl, arity);
    return me;
}

/* The declared type of parameter `pi` of an operator method on `rsem`, its receiver's arguments put
 * in; NULL when no declaration says. */
tc_sem *operator_param_sem(cg_ctx *cg, tc_expr *call, tc_sem *rsem, const char *opn, int opl, int arity, int pi) {
    tc_sem *rs = rsem && rsem->kind == TCS_NULLABLE ? rsem->elem : rsem;
    if (!rs) return NULL;
    const tc_method *me = operator_method(cg, call, rs, opn, opl, arity);
    if (!me) return NULL;
    tc_gbind binds[16];
    method_ctx mc = { binds, rs->kind == TCS_NOMINAL ? recv_class_binds(rs, binds, 16) : 0, NULL, 0, class_decl_of(rs) };
    return method_param_sem(cg, me, pi, &mc);
}

/* The value parameter of a store operator (`[]=`, `[-]=`): its last parameter, whatever indices were written. */
tc_sem *operator_value_param_sem(cg_ctx *cg, tc_expr *call, tc_sem *rsem, const char *opn, int opl, int arity) {
    tc_sem *rs = rsem && rsem->kind == TCS_NULLABLE ? rsem->elem : rsem;
    const tc_method *me = rs ? operator_method(cg, call, rs, opn, opl, arity) : NULL;
    return me ? operator_param_sem(cg, call, rsem, opn, opl, arity, me->nparams - 1) : NULL;
}

/* The parameter count of the operator method a use names; `arity` when no declaration says. */
int operator_param_count(cg_ctx *cg, tc_expr *call, tc_sem *rsem, const char *opn, int opl, int arity) {
    tc_sem *rs = rsem && rsem->kind == TCS_NULLABLE ? rsem->elem : rsem;
    const tc_method *me = rs ? operator_method(cg, call, rs, opn, opl, arity) : NULL;
    return me ? me->nparams : arity;
}

/* An argument of a call through a function value, against that function's parameter. */
static tc_vreg lower_value_arg(cg_ctx *cg, tc_expr *arg, tc_sem *fn, int pi) {
    if (fn && fn->kind == TCS_NULLABLE) fn = fn->elem;
    return lower_expr_as(cg, arg, fn && fn->kind == TCS_FUNCTION && pi < fn->nmembers ? fn->members[pi] : NULL);
}

static tc_vreg lower_method_arg(cg_ctx *cg, tc_expr *arg, const tc_method *me, int pi, const method_ctx *mc) {
    /* NOTE: no coercion of a typed VALUE here. The declared param type of a GENERIC
     * class method is a type VARIABLE whose substitution at this call site isn't reliably
     * known, and coercing against it corrupted values (regression caught by the stress
     * corpus: gen_002_generic_pair_swap, Pair<B,A> swap). A bare numeric LITERAL is the one
     * thing that adapts to the parameter, and only when that parameter is a concrete number. */
    tc_sem *ps = method_param_sem(cg, me, pi, mc);                     /* the param AT THIS CALL: class + method binds applied */
    tc_expr *x = arg;
    if (x && x->kind == TC_E_UNARY && (x->op == TC_TOK_MINUS || x->op == TC_TOK_PLUS)) x = x->a;
    int lit = x && (x->kind == TC_E_INT || x->kind == TC_E_FLOAT || x->kind == TC_E_DOUBLE);
    if (me && me->is_static && lit && ps && ps->kind == TCS_NULLABLE) ps = ps->elem;
    tc_vreg v = lower_expr_as(cg, arg, ps);
    int num = ps && (ps->kind == TCS_INT || ps->kind == TCS_UINT || ps->kind == TCS_BYTE || ps->kind == TCS_F32 || ps->kind == TCS_F64);
    if (lit && num) v = coerce_scalar(cg, v, lowered_irtype(cg, arg, ps), tc_codegen_irtype(ps));
    return v;
}

/* --- default arguments ------------------------------------------------- */
/* A default value is lowered at the call site but resolves its names where its function is
 * declared: that declaration's file and namespace, and no local of the calling frame. */
typedef struct { const char *src; tc_decl *ns; int floor, switched; } default_scope;
static default_scope default_scope_enter(cg_ctx *cg, const tc_decl *owner) {
    default_scope s = { tc_scope_cur_src(), cg->ns, cg->vars_floor, owner && !owner->is_nested };
    if (s.switched) { tc_scope_prefer_src(owner->src_path, cg->mod); cg->ns = owner->parent_ns; }
    cg->vars_floor = cg->nvars;
    return s;
}
static void default_scope_leave(cg_ctx *cg, default_scope s) {
    cg->vars_floor = s.floor; cg->ns = s.ns;
    if (s.switched) tc_scope_prefer_src(s.src, cg->mod);
}

/* Materialize the defaults for trailing params a call omitted — the caller has to, since
 * every param is just a register in the callee's frame. Evaluated at
 * the CALL SITE, per call. `off` = leading non-param slots (1 = method receiver).
 * Returns the new argument count. */
static int fill_default_args(cg_ctx *cg, const tc_decl *owner, const tc_param *params, int nparams,
                             tc_vreg *args, int nargs, int cap, int off) {
    if (!params || !args) return nargs;
    default_scope ds = default_scope_enter(cg, owner);
    for (int i = nargs; i < nparams + off && i < cap; i++) {
        const tc_param *p = &params[i - off];
        if (!p->def) break;                      /* no default → the checker already reported it */
        tc_sem *psem = p->type ? tc_lower_type_scoped(cg->cc->sem, cg_scope(cg), p->type) : NULL;
        if (cg->ngbinds > 0 && psem) psem = tc_subst(cg->cc->sem, psem, cg->gbinds, cg->ngbinds);
        tc_vreg v = lower_expr_as(cg, p->def, psem);   /* against the parameter's type (`= null` into `int?` is a BNT null) */
        if (v == TC_VREG_NONE) break;
        if (psem) v = coerce_scalar(cg, v, lowered_irtype(cg, p->def, psem), tc_codegen_irtype(psem));
        args[nargs++] = v;
    }
    default_scope_leave(cg, ds);
    return nargs;
}

/* A method's defaults use its parameter types under the receiver's and this call's binds; `off` = 1 with a receiver. */
static int fill_method_default_args(cg_ctx *cg, const tc_method *me, const method_ctx *mc,
                                    tc_vreg *args, int nargs, int cap, int off) {
    default_scope ds = default_scope_enter(cg, me->lexical_owner);
    for (int i = nargs; i < me->nparams + off && i < cap; i++) {
        const tc_param *p = &me->params[i - off];
        if (!p->def) break;
        tc_sem *ps = method_param_sem(cg, me, i - off, mc);
        tc_vreg v = lower_expr_as(cg, p->def, ps);
        if (v == TC_VREG_NONE) break;
        if (ps) v = coerce_scalar(cg, v, lowered_irtype(cg, p->def, ps), tc_codegen_irtype(ps));
        args[nargs++] = v;
    }
    default_scope_leave(cg, ds);
    return nargs;
}

/* The defaults of the parameters an operator use left out, after its written operands: `args` holds
 * the receiver and `nargs - 1` written operands; a store (`keep_last`) keeps its last parameter, the
 * value, for the caller to append. Returns the new argument count. */
int fill_operator_defaults(cg_ctx *cg, tc_expr *call, tc_sem *rsem, const char *opn, int opl, int arity,
                           tc_vreg *args, int nargs, int cap, int keep_last) {
    tc_sem *rs = rsem && rsem->kind == TCS_NULLABLE ? rsem->elem : rsem;
    const tc_method *me = rs ? operator_method(cg, call, rs, opn, opl, arity) : NULL;
    if (!me) return nargs;
    tc_gbind binds[16];
    method_ctx mc = { binds, rs->kind == TCS_NOMINAL ? recv_class_binds(rs, binds, 16) : 0, NULL, 0, class_decl_of(rs) };
    int stop = me->nparams - (keep_last ? 1 : 0);
    default_scope ds = default_scope_enter(cg, me->lexical_owner);
    for (int i = nargs - 1; i < stop && nargs < cap; i++) {
        const tc_param *p = &me->params[i];
        if (!p->def) break;
        tc_sem *ps = method_param_sem(cg, me, i, &mc);
        tc_vreg v = lower_expr_as(cg, p->def, ps);
        if (v == TC_VREG_NONE) break;
        if (ps) v = coerce_scalar(cg, v, lowered_irtype(cg, p->def, ps), tc_codegen_irtype(ps));
        args[nargs++] = v;
    }
    default_scope_leave(cg, ds);
    return nargs;
}

/* Argument-vector size: room for the callee's full parameter list (for the defaults). */
static int call_arg_cap(int nargs, int nparams, int off) {
    int need = nparams + off;
    return nargs > need ? nargs : need;
}

static int callable_value(tc_sem *t) {
    if (t && t->kind == TCS_NULLABLE) t = t->elem;
    return t && (t->kind == TCS_FUNCTION || (t->kind == TCS_NOMINAL && t->decl == &tc_b_coroutine));
}

/* Is `obj.f` (the callee of `obj.f(args)`) a FIELD holding a function or a coroutine instance rather than a method — a class
 * attribute, a struct field (named, anonymous, or a generic instantiation such as `Instr<T>`), or
 * a variant constructor's payload (`(c as! Cell.Formula).compute`)? Then the call reads the value
 * and calls through it. A real method of that name on a class / interface always wins. The
 * checker already typed the member access, so its type answers for every receiver shape (layered
 * interp_generic_stack_machine, mix_spreadsheet_engine); a class attribute keeps the declared-type
 * check because a generic class's attr type needs this instantiation's binds. */
static int member_is_fn_field(cg_ctx *cg, tc_expr *callee) {
    tc_sem *rsem = expr_sem(cg, callee->a);
    if (!rsem) return 0;
    tc_sem *rs = rsem->kind == TCS_NULLABLE ? rsem->elem : rsem;
    const tc_type *ct = class_type_of(rs);
    if (ct) {
        if (class_has_method(ct, callee->name, callee->namelen)) return 0;   /* a real method of that name wins */
        for (int i = 0; i < ct->nattrs; i++)
            if (ct->attrs[i].namelen == callee->namelen && memcmp(ct->attrs[i].name, callee->name, (size_t)callee->namelen) == 0) {
                tc_sem *at = ct->attrs[i].type ? cg_decl_type(cg, class_decl_of(rs), ct->attrs[i].type) : (tc_sem *)ct->attrs[i].sem_type;
                if (cg->ngbinds > 0 && at) at = tc_subst(cg->cc->sem, at, cg->gbinds, cg->ngbinds);
                return callable_value(at);
            }
        return 0;
    }
    if (iface_type_of(rs) || rs->kind == TCS_JOIN) return 0;   /* interface (or join) methods dispatch virtually */
    if (variant_type_of(rs))                                /* a narrowed constructor's payload (`(c as! V.F).compute`) */
        return callable_value(expr_sem(cg, callee));
    if (rs->kind != TCS_STRUCT && rs->kind != TCS_NOMINAL) return 0;
    if (proto_decl_of(rs) && proto_has_method(cg, proto_decl_of(rs), callee->name, callee->namelen))
        return 0;                                           /* a named struct's `prototype` method */
    return callable_value(struct_field_sem(cg, rs, callee->name, callee->namelen));   /* named / anonymous / generic-instantiation struct field */
}

/* Result registers a call must declare: FS_CALL lands the callee's FULL arity at the dest,
 * and both the frame sizing (tc_tvbc.c) and the copy-out (tc_emit.c) key off ndests — so a
 * tuple return must declare all N even when discarded. */
static int call_ret_arity(cg_ctx *cg, tc_expr *e) {
    tc_sem *rs = expr_sem(cg, e);
    return (rs && rs->kind == TCS_TUPLE && rs->nmembers > 1) ? rs->nmembers : 1;
}

/* Nullable scalar arguments copy or clear their bit; only instance calls have a receiver slot. */
static signed char *method_arg_nb(cg_ctx *cg, const tc_method *me, const method_ctx *mc,
                                  tc_vreg *vals, int nvals) {
    if (!me) return NULL;
    signed char *nb = NULL;
    int off = me->is_static ? 0 : 1;
    for (int a = off; a < nvals; a++) {
        if (!sem_scalar_nullable(method_param_sem(cg, me, a - off, mc))) continue;
        if (!nb) { nb = (signed char *)tc_arena_alloc(cg->arena, (size_t)nvals); memset(nb, 0, (size_t)nvals); }
        nb[a] = cg_is_snull(cg, vals[a]) ? 1 : 2;
        cg->fn->has_bnt = 1;
    }
    return nb;
}

/* THE direct-call lowering — a resolved free function `cd` (or an unresolved callee name for
 * builtins), used by `f(args)` and `ns.f(args)` alike: type arguments from the checker's stamp, each
 * argument lowered AGAINST its parameter's type at this call (BNT null / literal shape), omitted
 * trailing arguments from their defaults, `return self(args)` → TAILREC, then CALL with per-arg
 * null-bit plumbing and per-dest result shaping. */
static tc_vreg lower_direct_call(cg_ctx *cg, tc_expr *e, tc_decl *cd, const char *callee, int calleelen, int tail_cand) {
    tc_ir_func *f = cg->fn;
    tc_gbind binds[TC_MAX_GENERICS]; int nb = 0;                        /* the callee's type arguments, BEFORE the args: they type the params */
    if (cd && cd->ngenerics > 0 && cg->mono && !call_binds(cg, cd, e, binds, &nb)) return TC_VREG_NONE;
    int acap = call_arg_cap(e->nlist, cd ? cd->nparams : 0, 0), nargs = e->nlist;
    tc_vreg *args = acap > 0 ? (tc_vreg *)tc_arena_alloc(cg->arena, sizeof(tc_vreg) * (size_t)acap) : NULL;
    for (int i = 0; i < e->nlist; i++) {
        /* against the parameter's type AT THIS CALL: a `null` into a nullable-scalar param is a BNT
         * null, and a struct/array LITERAL takes the param as its expected shape — else it lowers
         * against its own inferred shape, where `{f: null}` gives the field type `null` rather than
         * `T?`, so no BNT bit is stored and the field reads back non-null in the callee
         * (nul_033: `resolve(s.chan)` saw an unset threshold as set) */
        tc_sem *psem = call_param_sem(cg, cd, i, binds, nb);
        args[i] = lower_expr_as(cg, e->list[i], psem);
        if (args[i] == TC_VREG_NONE) return TC_VREG_NONE;
        if (psem && cd->ngenerics == 0)                   /* f(1) into a float param */
            args[i] = coerce_scalar(cg, args[i], lowered_irtype(cg, e->list[i], psem), tc_codegen_irtype(psem));
    }
    /* omitted trailing params fall back to their declared defaults.
     * Generic inference above deliberately still runs over the SUPPLIED args only. */
    if (cd) nargs = fill_default_args(cg, cd, cd->params, cd->nparams, args, nargs, acap, 0);
    cg_nested *nested = cd ? nested_find(cg, cd) : NULL;
    if (nested && nb > 0) {
        nested = nested_instance(cg, nested, binds, nb);
        if (!nested) return TC_VREG_NONE;
        callee = nested->name; calleelen = nested->len;
    } else if (nb > 0) callee = mono_get(cg, cd, binds, nb, &calleelen);
    {   /* `return self(args)` → TAILREC (reference v1 gate: self by IR name, no captures, not a
         * coroutine, single non-tuple non-BNT return, no nullable-arg NB plumbing) */
        signed char *tnb = call_arg_nb(cg, cd, binds, nb, args, nargs, 0);
        int nb_ok = 1;
        for (int ti = 0; tnb && ti < nargs; ti++) if (tnb[ti] == 1) nb_ok = 0;
        if (tail_cand && nb_ok && !f->is_coroutine && !f->nupvals &&
            f->nrettypes == 1 && !f->ret_snull &&
            calleelen == f->namelen && memcmp(callee, f->name, (size_t)calleelen) == 0) {
            tc_ir_instr *tin = tc_ir_emit(f, TC_IROP_TAILREC);
            tin->name = callee; tin->namelen = calleelen;
            tin->vals = args; tin->nvals = nargs; tin->arg_nb = tnb;
            tin->type = tc_ir_void_t();
            cg->did_tail = 1;
            return TC_VREG_NONE;
        }
    }
    int by_closure = nested && nested->closure != TC_VREG_NONE;
    tc_ir_instr *in = tc_ir_emit(f, by_closure ? TC_IROP_CALL_INDIRECT : TC_IROP_CALL);
    if (by_closure) in->a = nested->closure;
    else { in->name = callee; in->namelen = calleelen; }
    in->arg_nb = call_arg_nb(cg, cd, binds, nb, args, nargs, 0);   /* per-arg null-bit handling */
    if (nested && nested->ncaps > 0) {                    /* a call to itself: the captures sit after the parameters */
        tc_vreg *all = (tc_vreg *)tc_arena_alloc(cg->arena, sizeof(tc_vreg) * (size_t)(nargs + nested->ncaps));
        for (int i = 0; i < nargs; i++) all[i] = args[i];
        for (int i = 0; i < nested->ncaps; i++) all[nargs + i] = nested->caps[i];
        args = all;
        signed char *bits = (signed char *)tc_arena_alloc(cg->arena, (size_t)(nargs + nested->ncaps));
        memset(bits, 1, (size_t)(nargs + nested->ncaps));   /* a capture keeps its null bit */
        if (in->arg_nb) memcpy(bits, in->arg_nb, (size_t)nargs); else memset(bits, 0, (size_t)nargs);
        in->arg_nb = bits;
        f->has_bnt = 1;
        nargs += nested->ncaps;
    }
    in->vals = args; in->nvals = nargs;
    /* if re-resolution picked a DIFFERENT overload than the checker stamped, the
     * expression's recorded type belongs to the wrong one — take the result type
     * from the callee we are actually calling */
    tc_ir_type rty = expr_irtype(cg, e);   /* expr_sem already accounts for re-resolution */
    in->type = rty;
    /* A tuple sem is IR VOID, so the result path below skips it and the call would
     * declare ZERO dests while the callee lands N. */
    int nret = call_ret_arity(cg, e);
    if (nret > 1) return call_alloc_dests(cg, in, nret, e);
    if (rty.tag != TC_IRT_VOID) {
        tc_vreg d = call_alloc_dests(cg, in, 1, e);
        if (sem_scalar_nullable(expr_sem(cg, e))) cg_mark_snull(cg, d);   /* nullable-return result carries a bit */
        return d;
    }
    return TC_VREG_NONE;
}

/* The type arguments written on `coro gen<int>`. */
static int coro_binds(cg_ctx *cg, tc_decl *d, tc_expr *name, tc_gbind *binds) {
    int nb = d->ngenerics > TC_MAX_GENERICS ? TC_MAX_GENERICS : d->ngenerics;
    for (int j = 0; j < nb; j++) { binds[j].name = d->generics[j].name; binds[j].len = d->generics[j].namelen; binds[j].type = NULL; }
    for (int j = 0; j < name->ntlist && j < nb; j++) {
        tc_sem *ts = tc_lower_type_scoped(cg->cc->sem, cg_scope(cg), name->tlist[j]);
        if (cg->ngbinds > 0 && ts) ts = tc_subst(cg->cc->sem, ts, cg->gbinds, cg->ngbinds);
        binds[j].type = ts;
    }
    cg_complete_binds(cg, d, binds, nb);
    return nb;
}

/* `TC_E_COROUTINE`: `coro f` → CLOSURE_ALLOC + CORO_ALLOC_FROM, or CORO_ALLOC_FROM alone over a cfn value */
tc_vreg lower_e_coroutine(cg_ctx *cg, tc_expr *e) {
    tc_ir_func *f = cg->fn;
    const char *cn = NULL; int cnl = 0;
    tc_vreg caps[64]; int ncaps = 0;
    tc_vreg val = TC_VREG_NONE;
    cg_nested *ncfn = e->a && e->a->kind == TC_E_IDENT && e->a->rdecl ? nested_find(cg, (tc_decl *)e->a->rdecl) : NULL;
    int named = e->a && e->a->kind == TC_E_IDENT && !e->a->rvar && cg_lookup(cg, e->a->name, e->a->namelen) == TC_VREG_NONE;
    if (ncfn && ncfn->decl->ngenerics > 0 && cg->mono) {
        tc_gbind binds[TC_MAX_GENERICS]; int nb = coro_binds(cg, ncfn->decl, e->a, binds);
        if (!(ncfn = nested_instance(cg, ncfn, binds, nb))) return TC_VREG_NONE;
    }
    if (ncfn) {                                           /* a nested cfn: its lifted function and captures */
        cn = ncfn->name; cnl = ncfn->len; ncaps = ncfn->ncaps;
        for (int i = 0; i < ncaps; i++) caps[i] = ncfn->caps[i];
    } else if (e->a && !named && !(e->a->kind == TC_E_LAMBDA && e->a->is_cfn)) {
        val = lower_expr(cg, e->a);
        if (val == TC_VREG_NONE) return TC_VREG_NONE;
    }
    else if (e->a && e->a->kind == TC_E_IDENT) {
        cn = e->a->name; cnl = e->a->namelen;
        tc_decl *sib = cg_ns_lookup(cg, cn, cnl, NULL, NULL);
        tc_decl *ccd = e->a->rdecl && ((tc_decl *)e->a->rdecl)->kind == TC_D_FN ? (tc_decl *)e->a->rdecl
                     : sib ? (sib->kind == TC_D_FN ? sib : NULL) : cg_fn_decl(cg, cn, cnl);
        if (ccd) cn = fn_ir_name(cg, ccd, &cnl);
        if (ccd && ccd->ngenerics > 0 && cg->mono) {
            tc_gbind binds[TC_MAX_GENERICS]; int nb = coro_binds(cg, ccd, e->a, binds);
            cn = mono_get(cg, ccd, binds, nb, &cnl);
        }
    }
    else if (e->a && e->a->kind == TC_E_LAMBDA && e->a->is_cfn) {   /* inline `coro cfn(){…}` */
        cn = lower_lambda(cg, e->a, &cnl, caps, &ncaps);
    }
    if (!cn && val == TC_VREG_NONE) return TC_VREG_NONE;
    tc_vreg d = tc_ir_new_reg(f);
    tc_ir_instr *in = tc_ir_emit(f, TC_IROP_CORO_ALLOC); in->dest = d; in->a = val; in->name = cn; in->namelen = cnl; in->type = tc_ir_ptr_t(TC_IRP_COROUTINE);
    if (ncaps > 0) {                                      /* inline cfn captures → closure env (injected on first CORO_CALL) */
        in->vals = (tc_vreg *)tc_arena_alloc(cg->arena, sizeof(tc_vreg) * (size_t)ncaps);
        for (int i = 0; i < ncaps; i++) in->vals[i] = caps[i];
        in->nvals = ncaps;
    }
    return d;
}

/* `TC_E_SPAWN`: `spawn[.link|.monitor] worker(args)` → PROC_SPAWN
 * + PROC_SET_ARG(_CHAN/_PTR) [+ PROC_LINK_CHILD] + PROC_START.
 * The worker is either a fn by NAME -- an identifier that is not a local binding: a fn decl (generic →
 * mono, alias → target) -- or a function VALUE: a local closure, a parameter, a lambda, a field, any
 * expression that evaluates to a function. The value shape goes through PROC_SPAWN_CL, which builds the
 * child from the closure and copies its captures after the params; the checker accepted these shapes
 * all along and emission refused them ("'spawn' of unresolved function"). A local shadowing a fn decl
 * is the local, as the checker resolves it. */
tc_vreg lower_e_spawn(cg_ctx *cg, tc_expr *e) {
    tc_ir_func *f = cg->fn;
    tc_expr *call = e->a;
    if (!call || call->kind != TC_E_CALL || !call->a) return TC_VREG_NONE;
    tc_expr *callee = call->a;
    cg_nested *nested = call->rdecl ? nested_find(cg, (tc_decl *)call->rdecl) : NULL;
    int generic_nested = nested && nested->decl->ngenerics > 0;
    if (nested && !(nested = nested_of_use(cg, nested, call))) return TC_VREG_NONE;
    int by_value = !nested && (callee->kind != TC_E_IDENT || cg_lookup(cg, callee->name, callee->namelen) != TC_VREG_NONE);
    if (!nested && !by_value && !(call->rdecl && ((tc_decl *)call->rdecl)->kind == TC_D_FN)) {
        tc_decl *sib = cg_ns_lookup(cg, callee->name, callee->namelen, NULL, NULL);
        by_value = !(sib && sib->kind == TC_D_FN) && !cg_fn_decl(cg, callee->name, callee->namelen) &&
                   global_of_ident(cg, callee->name, callee->namelen) >= 0;
    }
    if (nested && (nested->closure != TC_VREG_NONE || nested->ncaps > 0)) by_value = 1;
    const char *spn = NULL; int spnl = 0; tc_decl *sfd = NULL; tc_sem *fsem = NULL; tc_vreg cv = TC_VREG_NONE;
    tc_gbind sbinds[TC_MAX_GENERICS]; int snb = 0;
    if (by_value) {
        cv = nested ? nested_value(cg, nested) : lower_expr(cg, callee);   /* the closure register; live across the spawn's safepoint as a use */
        if (cv == TC_VREG_NONE) return TC_VREG_NONE;
        fsem = expr_sem(cg, callee);                      /* TCS_FUNCTION: members = the params, typing the transfer below */
        if (generic_nested || (fsem && fsem->kind != TCS_FUNCTION)) fsem = NULL;
    } else if (nested) {
        spn = nested->name; spnl = nested->len; sfd = nested->decl;
    } else {
        spn = callee->name; spnl = callee->namelen;
        sfd = call->rdecl && ((tc_decl *)call->rdecl)->kind == TC_D_FN ? (tc_decl *)call->rdecl : cg_fn_decl(cg, spn, spnl);
        if (sfd) spn = fn_ir_name(cg, sfd, &spnl);
        if (sfd && sfd->ngenerics > 0 && cg->mono) {
            if (!call_binds(cg, sfd, call, sbinds, &snb)) return TC_VREG_NONE;
            spn = mono_get(cg, sfd, sbinds, snb, &spnl);  /* `spawn worker<T>(…)` (layered generics_spawn_generic_fn) */
        }
    }
    tc_vreg *args = call->nlist > 0 ? (tc_vreg *)tc_arena_alloc(cg->arena, sizeof(tc_vreg) * (size_t)call->nlist) : NULL;
    signed char *achan = call->nlist > 0 ? (signed char *)tc_arena_alloc(cg->arena, (size_t)call->nlist) : NULL;
    for (int i = 0; i < call->nlist; i++) {
        tc_sem *psem = by_value ? (fsem && i < fsem->nmembers ? fsem->members[i] : NULL) : call_param_sem(cg, sfd, i, sbinds, snb);
        args[i] = lower_value_with_bit(cg, call->list[i], psem);   /* an int? param: PROC_SET_ARG_NB carries the register's bit as-is */
        if (args[i] == TC_VREG_NONE) return TC_VREG_NONE;
        /* the PARAM's representation decides the transfer (a `null` literal's own type is a pointer) */
        tc_ir_type at = psem ? tc_codegen_irtype(psem) : expr_irtype(cg, call->list[i]);
        achan[i] = sem_scalar_nullable(psem) ? 3           /* 3 = nullable scalar: PROC_SET_ARG_NB transfers the null bit cross-regfile */
                 : (at.tag == TC_IRT_PTR && (at.u.ptr == TC_IRP_CHANNEL || at.u.ptr == TC_IRP_SENDER || at.u.ptr == TC_IRP_RECEIVER)) ? 1
                 : (at.tag == TC_IRT_PTR) ? 2 : 0;      /* 2 = GC pointer: PROC_SET_ARG_PTR exports it into the child heap (plain SET_ARG let GC collect it) */
        if (achan[i] == 3) f->has_bnt = 1;
    }
    tc_vreg d = tc_ir_new_reg(f);
    tc_ir_instr *in = tc_ir_emit(f, TC_IROP_SPAWN);
    in->spawn_site = tc_arena_alloc(cg->arena, sizeof *in->spawn_site);
    *in->spawn_site = (tc_spawn_site){ .file = tc_scope_cur_src(), .line = e->line, .col = e->col };
    in->dest = d; in->a = cv; in->name = spn; in->namelen = spnl; in->vals = args; in->nvals = call->nlist; in->arg_chan = achan; in->type = tc_ir_ptr_t(TC_IRP_PROCESS);
    return d;
}

/* `TC_E_CHANNEL`: `channel<T>(cap?)` → CHAN_NEW */
tc_vreg lower_e_channel(cg_ctx *cg, tc_expr *e) {
    tc_ir_func *f = cg->fn;
    tc_sem *cs = expr_sem(cg, e);
    if (e->mode == 2 && cs && cs->kind == TCS_TUPLE && cs->nmembers == 2)
        cs = cs->members[0];
    const tc_sem *payload = cs && cs->kind == TCS_NOMINAL && cs->nmembers == 1 &&
                            (cs->decl == &tc_b_channel || cs->decl == &tc_b_sender) ? cs->members[0] : NULL;
    const char *why = tc_sem_channel_message_error(payload);
    if (why) {
        tc_diag_print(TC_RULE_TYPE_MISMATCH, "a channel message cannot be %s (line %u)\n", why, e->line);
        f->errors++;
        return TC_VREG_NONE;
    }
    tc_vreg cap;
    if (e->a) cap = lower_expr(cg, e->a);
    else { cap = tc_ir_new_reg(f); tc_ir_instr *z = tc_ir_emit(f, TC_IROP_CONST_INT); z->dest = cap; z->imm = 0; z->type = tc_ir_scalar_t(TC_IRS_U64); }
    if (cap == TC_VREG_NONE) return TC_VREG_NONE;
    tc_vreg d = tc_ir_new_reg(f);
    tc_ir_instr *in = tc_ir_emit(f, TC_IROP_CHAN_NEW); in->dest = d; in->a = cap; in->type = tc_ir_ptr_t(TC_IRP_CHANNEL);
    in->imm = e->mode ? 1 : 0;                                    /* 1, 2 (an inbox): with a ring */
    return d;
}

/* Grow `arr` to `len`, with `fill` in the new slots. A nullable scalar array marks its new slots
 * null by itself, and ARRAY_EXTEND_V marks them present. */
static void emit_array_fill(cg_ctx *cg, tc_vreg arr, tc_vreg len, tc_vreg fill, tc_sem *elem, tc_expr *value) {
    tc_ir_func *f = cg->fn;
    tc_ir_type ety = elem ? tc_codegen_irtype(elem) : tc_ir_scalar_t(TC_IRS_I64);
    tc_sem *held = expr_sem(cg, value);
    if (elem && sem_scalar_nullable(elem) && (value->kind == TC_E_NULL || (held && held->kind != TCS_NULL && sem_scalar_nullable(held)) || cg_is_snull(cg, fill))) {
        int Lnull = tc_ir_new_label(f), Lfill = tc_ir_new_label(f), Lend = tc_ir_new_label(f);
        emit_br(cg, emit_null_test(cg, fill, ety), Lnull, Lfill);
        emit_label(cg, Lnull);
        tc_ir_instr *rz = tc_ir_emit(f, TC_IROP_ARRAY_RESIZE); rz->a = arr; rz->b = len;
        emit_jmp(cg, Lend);
        emit_label(cg, Lfill);
        tc_ir_instr *fl = tc_ir_emit(f, TC_IROP_ARRAY_RESIZE_V); fl->a = arr; fl->b = len; fl->c = fill; fl->type = ety;
        emit_label(cg, Lend);
        return;
    }
    tc_ir_instr *fl = tc_ir_emit(f, TC_IROP_ARRAY_RESIZE_V); fl->a = arr; fl->b = len; fl->c = fill; fl->type = ety;
}

/* `TC_E_NEW`: `new C(args)` → class_alloc + init(this, args) */
tc_vreg lower_e_new(cg_ctx *cg, tc_expr *e) {
    tc_ir_func *f = cg->fn;
    tc_sem *nt = expr_sem(cg, e);
    if (nt && nt->kind == TCS_ARRAY) {                    /* `new T[](length, fill)` */
        tc_vreg sz = e->nlist > 1 ? lower_expr(cg, e->list[0]) : TC_VREG_NONE;
        if (sz == TC_VREG_NONE) return TC_VREG_NONE;
        tc_ir_type ety = tc_codegen_irtype(nt->elem);
        tc_vreg fill = coerce_scalar(cg, lower_expr_as(cg, e->list[1], nt->elem), tc_codegen_irtype(expr_sem(cg, e->list[1])), ety);
        if (fill == TC_VREG_NONE && ety.tag != TC_IRT_VOID) return TC_VREG_NONE;
        tc_vreg zero = tc_ir_new_reg(f);
        tc_ir_instr *cz = tc_ir_emit(f, TC_IROP_CONST_INT); cz->dest = zero; cz->imm = 0; cz->type = tc_ir_scalar_t(TC_IRS_U64);
        tc_vreg arr = tc_ir_new_reg(f);
        tc_ir_instr *aa = tc_ir_emit(f, TC_IROP_ARRAY_ALLOC); aa->dest = arr; aa->a = zero; aa->type = ety;
        if (sem_scalar_nullable(nt->elem)) { aa->nb = 1; f->has_bnt = 1; }
        if (fill != TC_VREG_NONE) emit_array_fill(cg, arr, sz, fill, nt->elem, e->list[1]);
        return arr;
    }
    const tc_type *ct = class_type_of(nt);
    tc_gbind cgb[TC_MAX_GENERICS]; int ncgb = 0;
    int clen = 0; const char *cname = class_mono_name(cg, nt, &clen, cgb, &ncgb);   /* generic class → mono name */
    tc_ir_type cty = expr_irtype(cg, e);
    tc_vreg obj = tc_ir_new_reg(f);
    tc_ir_instr *ca = tc_ir_emit(f, TC_IROP_CLASS_ALLOC); ca->dest = obj; ca->type = cty;
    ca->imm = ct ? ct->nattrs : 0;                        /* field count → class shape */
    ca->name = cname; ca->namelen = clen;                 /* class name → method table (writer) */
    tc_sem **fsems = NULL;                                /* per-attr declared types AT THIS INSTANTIATION */
    if (ct && ct->nattrs > 0) {
        ca->field_types = alloc_field_array(cg, ct->nattrs);
        ca->field_null = (signed char *)tc_arena_alloc(cg->arena, (size_t)ct->nattrs);
        fsems = (tc_sem **)tc_arena_alloc(cg->arena, sizeof(tc_sem *) * (size_t)ct->nattrs);
        for (int fi = 0; fi < ct->nattrs; fi++) {
            tc_sem *fsem = ct->attrs[fi].type ? cg_decl_type(cg, class_decl_of(nt), ct->attrs[fi].type) : (tc_sem *)ct->attrs[fi].sem_type;
            if (ncgb > 0 && fsem) fsem = tc_subst(cg->cc->sem, fsem, cgb, ncgb);   /* the instantiation's T */
            if (cg->ngbinds > 0 && fsem) fsem = tc_subst(cg->cc->sem, fsem, cg->gbinds, cg->ngbinds);
            fsems[fi] = fsem;
            ca->field_types[fi] = tc_codegen_irtype(fsem);
            ca->field_null[fi] = sem_scalar_nullable(fsem);
        }
    }
    for (int fi = 0; ct && fi < ct->nattrs; fi++) {       /* class-body attr defaults (`let z = 42`) run before init */
        const tc_attr *at2 = &ct->attrs[fi];
        if (!at2->init || at2->is_static) continue;
        /* against the attr's declared type: `let v: int? = null` needs a BNT null (a plain
         * pointer-0 stored with a CLEARED bit read back as present 0 — layered cld_nullable_*) */
        tc_vreg v = lower_expr_as(cg, at2->init, fsems ? fsems[fi] : NULL);
        if (v == TC_VREG_NONE) continue;
        tc_ir_type fty = ca->field_types ? ca->field_types[fi] : expr_irtype(cg, at2->init);
        v = coerce_scalar(cg, v, lowered_irtype(cg, at2->init, fsems ? fsems[fi] : NULL), fty);
        v = bool_norm2(cg, v, fty);           /* bool store boundary: 0/1 */
        tc_ir_instr *st = tc_ir_emit(f, TC_IROP_CLASS_SET);
        st->a = obj; st->b = v; st->imm = fi; st->type = fty; st->name = at2->name; st->namelen = at2->namelen;
        if (ca->field_null && ca->field_null[fi]) set_nb_bits(cg, st, v);
    }
    if (cname && class_has_method(ct, "init", 4)) {       /* static-dispatch the constructor: CALL C.init(this, args) */
        /* the constructor is a method: its params live on tc_method, so it needs the
         * same null-literal-aware arg lowering + BNT arg discipline as any other
         * method call — `new C(null)` used to arrive non-null */
        const tc_method *ime = resolved_method(cg, e, nt, "init", 4, e->nlist);   /* the checker's `init` overload (its stamp) */
        method_ctx imc = { cgb, ncgb, NULL, 0, class_decl_of(nt) };           /* `new C<..>(…)`: the instantiation's class binds */
        int acap = call_arg_cap(e->nlist + 1, ime ? ime->nparams : 0, 1), nargs = e->nlist + 1;
        tc_vreg *args = (tc_vreg *)tc_arena_alloc(cg->arena, sizeof(tc_vreg) * (size_t)acap);
        int ok = 1; args[0] = obj;
        for (int i = 0; i < e->nlist; i++) { args[i + 1] = lower_method_arg(cg, e->list[i], ime, i, &imc); if (args[i + 1] == TC_VREG_NONE) ok = 0; }
        if (ok) {
            if (ime) nargs = fill_method_default_args(cg, ime, &imc, args, nargs, acap, 1);
            int mlen; const char *mn = mangle_method(cg, cname, clen, ime, &mlen);
            tc_ir_instr *in = tc_ir_emit(f, TC_IROP_CALL);
            in->name = mn; in->namelen = mlen; in->vals = args; in->nvals = nargs; in->type = tc_ir_void_t();
            in->arg_nb = method_arg_nb(cg, ime, &imc, args, nargs);
        }
    }
    return obj;
}

/* string builtin method → STR_OP sub-op (matches the reference's STR_*_SUB_OPS maps). */
static int str_unary_sub(const char *n, int len) {
    #define M(s, v) if (len == (int)sizeof(s) - 1 && memcmp(n, s, (size_t)len) == 0) return v
    M("length", 0x00); M("bytesLength", 0x01); M("toLowerCase", 0x02); M("toUpperCase", 0x03);
    M("capitalize", 0x04); M("trim", 0x05); M("trimStart", 0x06); M("trimEnd", 0x07);
    M("isEmpty", 0x08); M("isBlank", 0x09); M("reverse", 0x0A); M("clone", 0x0B);
    M("bytes", 0x0C); M("toInt", 0x0D); M("toUInt", 0x0E); M("toFloat", 0x0F);
    M("toBool", 0x10); M("hashCode", 0x11); M("isValidUtf8", 0x12); M("swapCase", 0x13);
    M("toTitleCase", 0x14); M("isAlpha", 0x15); M("isDigit", 0x16); M("isAlphaNumeric", 0x17);
    M("isLowerCase", 0x18); M("isUpperCase", 0x19); M("isSpace", 0x1A); M("isAscii", 0x1B);
    M("isPrintable", 0x1C); M("splitByWords", 0x1D); M("cstr", 0x1E); M("isNumeric", 0x16);
    #undef M
    return -1;
}

static int str_binary_sub(const char *n, int len) {
    #define M(s, v) if (len == (int)sizeof(s) - 1 && memcmp(n, s, (size_t)len) == 0) return v
    M("charAt", 0x00); M("charCodeAt", 0x01); M("at", 0x02); M("byteAt", 0x03);
    M("indexOf", 0x04); M("lastIndexOf", 0x05); M("contains", 0x06);
    M("startsWith", 0x07); M("endsWith", 0x08); M("split", 0x09); M("repeat", 0x0A);
    M("compareTo", 0x0B); M("count", 0x0C); M("remove", 0x0D); M("substr", 0x0E);
    M("truncate", 0x0F); M("padStart", 0x10); M("padEnd", 0x11); M("join", 0x12);
    #undef M
    return -1;
}

/* A channel payload that is a GC-allocated OBJECT must be sent under CHAN_CH_PREFIX, or the
 * receiver ends up holding a raw pointer into the SENDER's per-process arena — which is reused,
 * so a previously-received object silently changes contents when the next message arrives
 * (conc_008: a fan-in accumulator kept turning into the newest chunk).
 * Returns the emitter encoding: 0 = plain send (scalars), 1 = mode 0 (the payload IS a channel —
 * refcount it), 6 = mode 5 (a lightweight value — a string, a flat struct or variant — copied into
 * a packet the receiver rebuilds in its own heap), 4 = mode 3 (a closure: a `when` body, copied
 * when its upvalues are all scalars, exported otherwise), 2 = mode 1 (exported: the sender's GC pins
 * the object in flight and the receiver registers a tracked foreign reference). The checker admits
 * only lightweight messages; a generic body is judged here, per instantiation, with `payload`
 * (the endpoint's element type) substituted. */
int chan_send_prefix(cg_ctx *cg, tc_expr *val, tc_sem *payload) {
    tc_ir_type t = expr_irtype(cg, val);
    if (t.tag != TC_IRT_PTR) return 0;
    if (t.u.ptr == TC_IRP_FFI) return 0;                 /* an opaque host pointer is not ours to export */
    if (t.u.ptr == TC_IRP_CLOSURE && val->kind == TC_E_LAMBDA && (val->mode == 7 || val->mode == 8)) return 4;   /* a `when` body */
    tc_sem *ps = payload ? payload : expr_sem(cg, val);
    if (ps && cg->ngbinds > 0) ps = tc_subst(cg->cc->sem, ps, cg->gbinds, cg->ngbinds);
    int light = tc_lightweight(cg->cc, ps) == 1;
    if (!light) {                                        /* only a generic body reaches this: the checker admits nothing else */
        char tb[96]; tc_sem_to_string(ps, tb, sizeof tb);
        tc_diag_print(TC_RULE_CHANNEL_NOT_LIGHTWEIGHT, "a channel message must be a lightweight value; this instantiation sends a '%s' (in '%.*s')\n",
                tb, cg->fn->namelen, cg->fn->name);
        cg->fn->errors++;
    }
    switch (t.u.ptr) {
        case TC_IRP_CHANNEL: case TC_IRP_SENDER: case TC_IRP_RECEIVER: return 1;
        case TC_IRP_CLOSURE: return 4;
        default: return light ? 6 : 2;                   /* struct/class/array/string/variant/... */
    }
}

/* the element type of an array-typed expression (through a nullable), or NULL */
static tc_sem *array_elem_sem(cg_ctx *cg, tc_expr *arr) {
    tc_sem *as = expr_sem(cg, arr);
    if (as && as->kind == TCS_NULLABLE) as = as->elem;
    return (as && as->kind == TCS_ARRAY) ? as->elem : NULL;
}

static tc_vreg lower_await_all(cg_ctx *cg, tc_expr *e);

/* one shape of `f(args)`: `process.<intrinsic>(...)` (checker-gated) */
static tc_vreg lower_call_process_intrinsic(cg_ctx *cg, tc_expr *e) {
    tc_ir_func *f = cg->fn;
    if (!(e->a && e->a->kind == TC_E_MEMBER && e->a->a && e->a->a->kind == TC_E_IDENT &&
          e->a->a->namelen == 7 && memcmp(e->a->a->name, "process", 7) == 0 &&
          cg_lookup(cg, "process", 7) == TC_VREG_NONE)) return CG_UNHANDLED;
    const char *inm = e->a->name; int inl = e->a->namelen;
    if (inl == 3 && memcmp(inm, "pid", 3) == 0) {
        tc_vreg d = tc_ir_new_reg(f);
        tc_ir_instr *in = tc_ir_emit(f, TC_IROP_PROC_SELF); in->dest = d; in->type = tc_ir_scalar_t(TC_IRS_U64);
        return d;
    }
    if (inl == 8 && memcmp(inm, "awaitAll", 8) == 0 && e->nlist == 1) return lower_await_all(cg, e);
    if (inl == 5 && memcmp(inm, "yield", 5) == 0) {   /* `process.yield()`: cooperative yield, void */
        tc_ir_emit(f, TC_IROP_PROC_YIELD)->type = tc_ir_void_t();
        return TC_VREG_NONE;
    }
    if (inl == 11 && memcmp(inm, "sharedSpawn", 11) == 0 && e->nlist == 2) {   /* `process.sharedSpawn(rx, th)`: SHARED_SPAWN */
        tc_vreg a = lower_expr(cg, e->list[0]);
        tc_vreg b = lower_expr(cg, e->list[1]);
        if (a == TC_VREG_NONE || b == TC_VREG_NONE) return TC_VREG_NONE;
        tc_sem *th = expr_sem(cg, e->list[1]);
        if (th && cg->ngbinds > 0) th = tc_subst(cg->cc->sem, th, cg->gbinds, cg->ngbinds);   /* this instantiation's T */
        tc_vreg d = tc_ir_new_reg(f);
        tc_ir_instr *in = tc_ir_emit(f, TC_IROP_SHARED_SPAWN); in->dest = d; in->a = a; in->b = b;
        in->type = tc_ir_ptr_t(TC_IRP_PROCESS);
        in->imm = (th && th->kind == TCS_FUNCTION && th->elem && tc_codegen_irtype(th->elem).tag == TC_IRT_PTR) ? 1 : 0;
        return d;
    }
    if (inl == 11 && memcmp(inm, "closeOnDrop", 11) == 0 && e->nlist == 2) {   /* `process.closeOnDrop(obj, ch)` */
        tc_vreg a = lower_expr(cg, e->list[0]);
        tc_vreg b = lower_expr(cg, e->list[1]);
        if (a == TC_VREG_NONE || b == TC_VREG_NONE) return TC_VREG_NONE;
        tc_ir_instr *in = tc_ir_emit(f, TC_IROP_CLOSE_ON_DROP); in->a = a; in->b = b; in->type = tc_ir_void_t();
        return TC_VREG_NONE;
    }
    if (inl == 4 && memcmp(inm, "exit", 4) == 0) {    /* `process.exit(code)`: the VM's EXIT; `-> never` */
        tc_vreg a = e->nlist > 0 ? lower_expr(cg, e->list[0]) : TC_VREG_NONE;
        if (a == TC_VREG_NONE) return TC_VREG_NONE;
        tc_ir_instr *in = tc_ir_emit(f, TC_IROP_EXIT); in->a = a; in->type = tc_ir_void_t();
        return TC_VREG_NONE;
    }
    return CG_UNHANDLED;
}

/* A binding builds a struct by its field count and reference fields, so a call names the shape
 * of every struct its result or a `mut` parameter can hold, even one the program never allocates. */
typedef struct shape_visit { tc_sem *t; const struct shape_visit *up; } shape_visit;

static void native_shapes(cg_ctx *cg, tc_ir_instr *in, tc_sem *t, const shape_visit *up) {
    if (!t) return;
    if (t->kind == TCS_NULLABLE || t->kind == TCS_ARRAY) { native_shapes(cg, in, t->elem, up); return; }
    if (t->kind == TCS_TUPLE) {
        for (int i = 0; i < t->nmembers; i++) native_shapes(cg, in, t->members[i], up);
        return;
    }
    const tc_decl *d = t->kind == TCS_NOMINAL ? (const tc_decl *)t->decl : NULL;
    int nominal = d && d->kind == TC_D_TYPE && d->aliased && d->aliased->kind == TC_T_STRUCT;
    if (t->kind != TCS_STRUCT && !nominal) return;
    for (const shape_visit *v = up; v; v = v->up) if (v->t == t) return;
    int n = nominal ? d->aliased->nfields : t->nmembers;
    tc_ir_instr *shape = (tc_ir_instr *)tc_arena_alloc(cg->arena, sizeof(tc_ir_instr));
    memset(shape, 0, sizeof *shape);
    shape->op = TC_IROP_STRUCT_ALLOC; shape->imm = n;
    shape->field_types = alloc_field_array(cg, n);
    shape->field_null = (signed char *)tc_arena_alloc(cg->arena, (size_t)(n > 0 ? n : 1));
    memset(shape->field_null, 0, (size_t)(n > 0 ? n : 1));
    shape_visit here = { t, up };
    for (int i = 0; i < n; i++) {
        tc_sem *field = struct_field_sem_at(cg, t, i);
        if (shape->field_types && field) shape->field_types[i] = tc_codegen_irtype(field);
        native_shapes(cg, in, field, &here);
    }
    const tc_ir_instr **grown = (const tc_ir_instr **)tc_arena_alloc(cg->arena, sizeof(tc_ir_instr *) * (size_t)(in->nshapes + 1));
    if (in->nshapes) memcpy(grown, in->shapes, sizeof(tc_ir_instr *) * (size_t)in->nshapes);
    grown[in->nshapes++] = shape;
    in->shapes = grown;
}

/* one shape of `f(args)`: `extern.method(args)` → FFI */
static tc_vreg lower_call_extern(cg_ctx *cg, tc_expr *e) {
    tc_ir_func *f = cg->fn;
    if (!(e->a && e->a->kind == TC_E_MEMBER && e->a->a)) return CG_UNHANDLED;
    tc_decl *ext = cg_extern_of_path(cg, e->a->a);
    if (ext && ext->import_path) {
        tc_scope *home = ext->parent_ns ? tc_scope_decl_home(cg->arena, cg->cc->global_scope ? cg->cc->global_scope : cg->cc->scope, cg->cc->scope, ext) : cg->cc->scope;
        for (int mi = 0; mi < ext->nmethods; mi++) {
            tc_method *me = &ext->methods[mi];
            if (!me->name || me->namelen != e->a->namelen || memcmp(me->name, e->a->name, (size_t)e->a->namelen) != 0) continue;
            int nrets = 0;                            /* void return → 0 results */
            tc_sem *ffrs = me->ret ? tc_lower_type_scoped(cg->cc->sem, home, me->ret) : NULL;   /* the extern's declared result(s) */
            if (ffrs && ffrs->kind != TCS_VOID) nrets = (ffrs->kind == TCS_TUPLE && ffrs->nmembers > 1) ? ffrs->nmembers : 1;
            tc_vreg *args = e->nlist > 0 ? (tc_vreg *)tc_arena_alloc(cg->arena, sizeof(tc_vreg) * (size_t)e->nlist) : NULL;
            for (int i = 0; i < e->nlist; i++) {
                tc_sem *ps = i < me->nparams && me->params[i].type ? tc_lower_type_scoped(cg->cc->sem, home, me->params[i].type) : NULL;
                args[i] = lower_expr_as(cg, e->list[i], ps);   /* `absd(-3)`: the literal adapts */
                if (args[i] == TC_VREG_NONE) return TC_VREG_NONE;
                args[i] = bool_norm2(cg, args[i], expr_irtype(cg, e->list[i]));
                tc_ir_type pt = ps ? tc_codegen_irtype(ps) : tc_ir_void_t();
                if (pt.tag == TC_IRT_PTR && pt.u.ptr != TC_IRP_STRING && tc_sem_unqual(cg->cc->sem, ps)->kind != TCS_NULLABLE)
                    emit_trap_if(cg, emit_null_test(cg, args[i], pt), "Null dereference", TV_TRAP_NULL);
            }
            tc_ir_instr *in = tc_ir_emit(f, TC_IROP_FFI_CALL);   /* store lib (name) + ordinal (imm); resolve index at emit (tc_tvbc) */
            in->name = ext->import_path; in->namelen = ext->import_pathlen; in->imm = mi;
            in->ffi_method = me->name; in->ffi_methodlen = me->namelen;
            in->vals = args; in->nvals = e->nlist; in->type = nrets > 1 ? tc_ir_scalar_t(TC_IRS_I64) : expr_irtype(cg, e);
            native_shapes(cg, in, ffrs, NULL);
            for (int i = 0; i < me->nparams; i++)
                if (me->params[i].type && me->params[i].is_mut) {
                    in->may_write = 1;                     /* the foreign function may change what it is given */
                    native_shapes(cg, in, tc_lower_type_scoped(cg->cc->sem, home, me->params[i].type), NULL);
                }
            if (nrets > 0) return alloc_dests_sem(cg, in, nrets, ffrs);   /* one dest, or N shaped dests for a tuple result */
            return TC_VREG_NONE;
        }
    }
    return CG_UNHANDLED;
}

/* one shape of `f(args)`: `C.m(args)` — a class static method */
static tc_vreg lower_call_static_method(cg_ctx *cg, tc_expr *e) {
    tc_ir_func *f = cg->fn;
    tc_decl *scd = NULL;
    const tc_method *sme = (const tc_method *)e->rmethod;
    if (sme) {
        if (!sme->is_static || !e->a || (e->a->kind != TC_E_IDENT && e->a->kind != TC_E_MEMBER))
            return CG_UNHANDLED;
        if (e->a->kind == TC_E_MEMBER && e->a->a) {
            tc_sem *host = expr_sem(cg, e->a->a);
            if (host && host->kind == TCS_NOMINAL && host->decl) {
                tc_decl *d = (tc_decl *)host->decl;
                if (impl_host_of(cg, d)) d = impl_host_of(cg, d);
                if (d->kind == TC_D_TYPE && d->aliased && d->aliased->kind == TC_T_CLASS) scd = d;
            }
        } else scd = class_of_method(cg->mod, sme);
    } else if (e->a && e->a->kind == TC_E_MEMBER && e->a->a && e->a->a->kind == TC_E_IDENT &&
               cg_lookup(cg, e->a->a->name, e->a->a->namelen) == TC_VREG_NONE)
        { scd = cg_type_decl(cg, e->a->a->name, e->a->a->namelen); if (scd && !(scd->aliased && scd->aliased->kind == TC_T_CLASS)) scd = NULL; }
    else return CG_UNHANDLED;
    if (!scd) return CG_UNHANDLED;
    if (sme && e->a->kind == TC_E_MEMBER && e->a->a)
        sme = reresolve_method(cg, e->list, e->nlist, e->nlist, expr_sem(cg, e->a->a),
                              e->a->name, e->a->namelen, sme);
    for (int k = 0; !sme && scd && k < scd->aliased->nmethods; k++)
        if (scd->aliased->methods[k].is_static && tc_method_answers_to(&scd->aliased->methods[k], e->a->name, e->a->namelen)) { sme = &scd->aliased->methods[k]; break; }
    if (sme) {
        tc_gbind mb[TC_MAX_GENERICS]; int nmb = 0;                  /* static METHOD-level generic: binds before the args */
        if (sme->ngenerics > 0 && !cg_method_binds_from_targs(cg, e, sme, mb, &nmb)) return TC_VREG_NONE;
        int acap = call_arg_cap(e->nlist, sme->nparams, 0), nargs = e->nlist;
        tc_vreg *args = acap > 0 ? (tc_vreg *)tc_arena_alloc(cg->arena, sizeof(tc_vreg) * (size_t)acap) : NULL;
        method_ctx smc = { NULL, 0, mb, nmb, scd };
        for (int i = 0; i < e->nlist; i++) {
            args[i] = lower_method_arg(cg, e->list[i], sme, i, &smc);
            if (args[i] == TC_VREG_NONE) return TC_VREG_NONE;
        }
        /* fill the omitted defaults at the call site */
        nargs = fill_method_default_args(cg, sme, &smc, args, nargs, acap, 0);
        int mlen, scl; const char *mn, *scn = type_ir_name(scd, &scl);
        if (sme->ngenerics > 0)                       /* static METHOD-level generic → this call's instantiation */
            mn = mono_method_get(cg, scd, scn, scl, sme, NULL, 0, mb, nmb, &mlen);
        else
            mn = mangle_method(cg, scn, scl, sme, &mlen);
        tc_ir_instr *in = tc_ir_emit(f, TC_IROP_CALL);
        in->name = mn; in->namelen = mlen; in->vals = args; in->nvals = nargs;
        in->arg_nb = method_arg_nb(cg, sme, &smc, args, nargs);
        tc_ir_type rty2 = expr_irtype(cg, e); in->type = rty2;
        int nret2 = call_ret_arity(cg, e);                 /* tuple: IR-VOID but N dests  */
        if (rty2.tag != TC_IRT_VOID || nret2 > 1) {
            tc_vreg d = call_alloc_dests(cg, in, nret2, e);
            if (sem_scalar_nullable(expr_sem(cg, e))) { mark_nb_read(cg, in, d); }
            return d;
        }
        return TC_VREG_NONE;
    }
    return CG_UNHANDLED;
}

static tc_vreg lower_call_indirect_expr(cg_ctx *cg, tc_expr *e);

/* one shape of `f(args)`: `ns.fn(args)` / `Outer.Inner.fn(args)`: a direct call, same path as `f(args)` */
static tc_vreg lower_call_namespace_fn(cg_ctx *cg, tc_expr *e, int tail_cand) {
    if (!(e->a && e->a->kind == TC_E_MEMBER && e->a->a)) return CG_UNHANDLED;
    tc_vardecl *held = NULL;
    tc_decl *nfd = tc_namespace_child(cg_namespace_of_path(cg, e->a->a), e->a->name, e->a->namelen, &held);
    if (nfd && held) return lower_call_indirect_expr(cg, e);   /* a namespace variable holding a function or coroutine value */
    tc_decl *picked = (tc_decl *)e->rdecl;
    if (nfd && nfd->kind == TC_D_FN && picked && picked->kind == TC_D_FN && picked->parent_ns == nfd->parent_ns)
        nfd = reresolve_overload(cg, e, picked);
    if (nfd && nfd->kind == TC_D_FN) {
        int dl; const char *dn = fn_ir_name(cg, nfd, &dl);
        return lower_direct_call(cg, e, nfd, dn, dl, tail_cand);
    }
    return CG_UNHANDLED;
}

/* one shape of `obj.m(args)` (the callee is a MEMBER with a receiver): string builtin methods → STR_OP */
static tc_vreg lower_call_string_builtin(cg_ctx *cg, tc_expr *e) {
    tc_ir_func *f = cg->fn;
    tc_ir_type rcv = expr_irtype(cg, e->a->a);
    if (!(rcv.tag == TC_IRT_PTR && rcv.u.ptr == TC_IRP_STRING)) return CG_UNHANDLED;
    if (e->nlist == 1 && e->a->namelen == 3 && memcmp(e->a->name, "cat", 3) == 0) {
        tc_vreg lhs = lower_expr(cg, e->a->a), rhs = lower_expr(cg, e->list[0]);   /* `s.cat(x)` ≡ `s + x` */
        if (lhs == TC_VREG_NONE || rhs == TC_VREG_NONE) return TC_VREG_NONE;
        tc_ir_type rt2 = expr_irtype(cg, e->list[0]);
        if (rt2.tag == TC_IRT_SCALAR && rt2.u.scalar == TC_IRS_BOOL) { rhs = bool_to_string(cg, rhs); rt2 = tc_ir_ptr_t(TC_IRP_STRING); }
        int variant = (rt2.tag == TC_IRT_PTR && rt2.u.ptr == TC_IRP_STRING) ? 0
                    : (rt2.tag == TC_IRT_SCALAR && (rt2.u.scalar == TC_IRS_I64 || rt2.u.scalar == TC_IRS_I8)) ? 1
                    : (rt2.tag == TC_IRT_SCALAR && (rt2.u.scalar == TC_IRS_U64 || rt2.u.scalar == TC_IRS_U8)) ? 2
                    : (rt2.tag == TC_IRT_SCALAR && rt2.u.scalar == TC_IRS_F32) ? 3
                    : (rt2.tag == TC_IRT_SCALAR && rt2.u.scalar == TC_IRS_F64) ? 4 : 5;
        tc_vreg d = tc_ir_new_reg(f);
        tc_ir_instr *in = tc_ir_emit(f, TC_IROP_STR_CAT); in->dest = d; in->a = lhs; in->b = rhs; in->imm = variant; in->type = tc_ir_ptr_t(TC_IRP_STRING);
        return d;
    }
    int usub = e->nlist == 0 ? str_unary_sub(e->a->name, e->a->namelen) : -1;
    int bsub = e->nlist == 1 ? str_binary_sub(e->a->name, e->a->namelen) : -1;
    if (usub >= 0) {                              /* unary op: R[dst] = op(R[str]) */
        tc_vreg src = lower_expr(cg, e->a->a);
        if (src == TC_VREG_NONE) return TC_VREG_NONE;
        tc_vreg d = tc_ir_new_reg(f);
        tc_ir_instr *so = tc_ir_emit(f, TC_IROP_STR_OP); so->dest = d; so->a = src; so->imm = usub; so->type = expr_irtype(cg, e);
        return d;
    }
    if (bsub >= 0) {                              /* binary op (mode 1, reg arg): R[dst] = op(R[str], R[arg]) */
        tc_vreg src = lower_expr(cg, e->a->a), arg = lower_expr(cg, e->list[0]);
        if (src == TC_VREG_NONE || arg == TC_VREG_NONE) return TC_VREG_NONE;
        tc_vreg d = tc_ir_new_reg(f);
        tc_ir_instr *so = tc_ir_emit(f, TC_IROP_STR_OP);
        so->dest = d; so->a = src; so->b = arg; so->imm = (1 << 6) | bsub; so->type = expr_irtype(cg, e);
        return d;
    }
    {   /* bodied builtin (the FFI family): resolve from builtins/string.tc —
         * the body's `return __str.f(this, args…)` names the lib fn; its
         * position in the extern block is the FFI ordinal (ABI order) */
        tc_sem *asem[16]; int nas = e->nlist > 16 ? 16 : e->nlist;
        for (int i = 0; i < nas; i++) asem[i] = expr_sem(cg, e->list[i]);
        tc_method *me = tc_builtin_method_pick(cg->cc, "string", 6, e->a->name, e->a->namelen, asem, nas);
        tc_expr *call = me ? tc_builtin_body_call(me) : NULL;
        if (call) {
            tc_decl *ext = tc_builtin_extern(cg->cc, call->a->a->name, call->a->a->namelen);
            int ord = -1;
            for (int mi = 0; ext && mi < ext->nmethods; mi++)
                if (ext->methods[mi].namelen == call->a->namelen &&
                    memcmp(ext->methods[mi].name, call->a->name, (size_t)call->a->namelen) == 0) { ord = mi; break; }
            if (ext && ext->import_path && ord >= 0) {
                tc_vreg rcvreg = lower_expr(cg, e->a->a);
                if (rcvreg == TC_VREG_NONE) return TC_VREG_NONE;
                tc_vreg *args = call->nlist > 0 ? (tc_vreg *)tc_arena_alloc(cg->arena, sizeof(tc_vreg) * (size_t)call->nlist) : NULL;
                for (int i = 0; i < call->nlist; i++) {
                    tc_expr *ba = call->list[i];
                    if (ba && ba->kind == TC_E_THIS) { args[i] = rcvreg; continue; }
                    int pj = -1;
                    if (ba && ba->kind == TC_E_IDENT)
                        for (int j = 0; j < me->nparams; j++)
                            if (me->params[j].namelen == ba->namelen &&
                                memcmp(me->params[j].name, ba->name, (size_t)ba->namelen) == 0) { pj = j; break; }
                    if (pj < 0 || pj >= e->nlist) return TC_VREG_NONE;
                    tc_sem *ps = me->params[pj].type ? cg_decl_type(cg, me->lexical_owner, me->params[pj].type) : NULL;
                    args[i] = lower_expr_as(cg, e->list[pj], ps);   /* `absd(-3)`: the literal adapts to the extern's f64 */
                    if (args[i] == TC_VREG_NONE) return TC_VREG_NONE;
                }
                tc_ir_instr *in = tc_ir_emit(f, TC_IROP_FFI_CALL);
                in->name = ext->import_path; in->namelen = ext->import_pathlen; in->imm = ord;
                for (int j = 0; j < me->nparams; j++) if (me->params[j].is_mut) in->may_write = 1;
                in->ffi_method = ext->methods[ord].name; in->ffi_methodlen = ext->methods[ord].namelen;
                in->vals = args; in->nvals = call->nlist; in->type = expr_irtype(cg, e);
                tc_vreg d = tc_ir_new_reg(f);
                in->dests = (tc_vreg *)tc_arena_alloc(cg->arena, sizeof(tc_vreg)); in->dests[0] = d; in->ndests = 1;
                return d;
            }
        }
    }
    return CG_UNHANDLED;
}

static void emit_array_search(cg_ctx *cg, tc_vreg dst, tc_vreg arr, tc_vreg needle, int contains) {
    tc_ir_instr *in = tc_ir_emit(cg->fn, contains ? TC_IROP_ARRAY_CONTAINS : TC_IROP_ARRAY_INDEX_OF);
    in->dest = dst; in->a = arr; in->b = needle;
    in->type = tc_ir_scalar_t(contains ? TC_IRS_BOOL : TC_IRS_U64);
}

/* The VM scans equal-width floats and integers by bits. Only NaN and
 * signed zero differ from that comparison, and only lowering knows the type. */
static tc_vreg lower_array_search(cg_ctx *cg, tc_expr *e, int contains) {
    tc_ir_func *f = cg->fn;
    tc_sem *elem = array_elem_sem(cg, e->a->a);
    tc_ir_type ty = tc_codegen_irtype(elem);
    tc_vreg arr = lower_expr(cg, e->a->a);
    if (arr == TC_VREG_NONE) return TC_VREG_NONE;
    tc_vreg val = tc_ir_is_float(ty) ? lower_value_with_bit(cg, e->list[0], elem) : lower_expr(cg, e->list[0]);
    if (val == TC_VREG_NONE) return TC_VREG_NONE;
    tc_vreg d = tc_ir_new_reg(f);
    if (!tc_ir_is_float(ty)) {
        emit_array_search(cg, d, arr, val, contains);
        return d;
    }

    int Lsearch = tc_ir_new_label(f), Lmiss = tc_ir_new_label(f), Ldone = tc_ir_new_label(f);
    tc_vreg isnull = TC_VREG_NONE;
    if (sem_scalar_nullable(elem)) {
        int Lnumber = tc_ir_new_label(f);
        isnull = emit_null_test(cg, val, ty);
        emit_br(cg, isnull, Lsearch, Lnumber);
        emit_label(cg, Lnumber);
    }
    tc_vreg ordered = tc_ir_new_reg(f);
    tc_ir_instr *eq = tc_ir_emit(f, TC_IROP_CMP_EQ);
    eq->dest = ordered; eq->a = val; eq->b = val; eq->type = ty;
    emit_br(cg, ordered, Lsearch, Lmiss);
    emit_label(cg, Lmiss);
    tc_ir_instr *miss = tc_ir_emit(f, contains ? TC_IROP_CONST_BOOL : TC_IROP_CONST_INT);
    miss->dest = d; miss->imm = contains ? 0 : -1;
    miss->type = tc_ir_scalar_t(contains ? TC_IRS_BOOL : TC_IRS_U64);
    emit_jmp(cg, Ldone);

    emit_label(cg, Lsearch);
    emit_array_search(cg, d, arr, val, contains);
    if (isnull != TC_VREG_NONE) {
        int Lcheck = tc_ir_new_label(f);
        emit_br(cg, isnull, Ldone, Lcheck);
        emit_label(cg, Lcheck);
    }
    int Lzero = tc_ir_new_label(f), Lother = tc_ir_new_label(f);
    truthy_reg_br(cg, val, NULL, ty, Ldone, Lzero);
    emit_label(cg, Lzero);
    /* A hit for contains or an index of zero is already definitive.
     * Otherwise take the earlier of the two zero signs. A miss is UINT64_MAX. */
    emit_br(cg, d, contains ? Ldone : Lother, contains ? Lother : Ldone);
    emit_label(cg, Lother);
    tc_vreg opposite = tc_ir_new_reg(f);
    tc_ir_instr *neg = tc_ir_emit(f, TC_IROP_NEG);
    neg->dest = opposite; neg->a = val; neg->type = ty;
    if (isnull != TC_VREG_NONE) tc_ir_emit(f, TC_IROP_CLEAR_NULL)->dest = opposite;
    if (contains) {
        emit_array_search(cg, d, arr, opposite, 1);
    } else {
        tc_vreg other = tc_ir_new_reg(f), earlier = tc_ir_new_reg(f);
        int Ltake = tc_ir_new_label(f);
        emit_array_search(cg, other, arr, opposite, 0);
        tc_ir_instr *lt = tc_ir_emit(f, TC_IROP_CMP_LT);
        lt->dest = earlier; lt->a = other; lt->b = d; lt->type = tc_ir_scalar_t(TC_IRS_U64);
        emit_br(cg, earlier, Ltake, Ldone);
        emit_label(cg, Ltake);
        emit_mov(cg, d, other, tc_ir_scalar_t(TC_IRS_U64));
    }
    emit_label(cg, Ldone);
    return d;
}

/* one shape of `obj.m(args)` (the callee is a MEMBER with a receiver): array builtin methods (closed surface; checker rejects unknowns) */
static tc_vreg lower_call_array_builtin(cg_ctx *cg, tc_expr *e) {
    tc_ir_func *f = cg->fn;
    tc_ir_type rcv = expr_irtype(cg, e->a->a);
    if (!(rcv.tag == TC_IRT_PTR && rcv.u.ptr == TC_IRP_ARRAY)) return CG_UNHANDLED;
    const char *an = e->a->name; int al = e->a->namelen;
    if (al == 4 && memcmp(an, "push", 4) == 0 && e->nlist == 1) {
        tc_vreg arr = lower_expr(cg, e->a->a);
        if (arr == TC_VREG_NONE) return TC_VREG_NONE;
        tc_sem *aelem = array_elem_sem(cg, e->a->a);
        tc_vreg val = lower_value_with_bit(cg, e->list[0], aelem);
        if (val == TC_VREG_NONE) return TC_VREG_NONE;
        tc_ir_instr *in = tc_ir_emit(f, TC_IROP_ARRAY_PUSH); in->a = arr; in->b = val;
        in->type = aelem ? tc_codegen_irtype(aelem) : expr_irtype(cg, e->list[0]);
        return TC_VREG_NONE;                  /* push returns void */
    }
    if (al == 3 && memcmp(an, "pop", 3) == 0 && e->nlist == 0) {
        tc_vreg arr = lower_expr(cg, e->a->a);
        if (arr == TC_VREG_NONE) return TC_VREG_NONE;
        tc_vreg d = tc_ir_new_reg(f);
        tc_ir_instr *in = tc_ir_emit(f, TC_IROP_ARRAY_POP); in->dest = d; in->a = arr; in->type = expr_irtype(cg, e);
        if (sem_scalar_nullable(expr_sem(cg, e))) { cg_mark_snull(cg, d); f->has_bnt = 1; }   /* BNT-B2: the VM's POP delivers the NB — propagate */
        return d;
    }
    if (al == 6 && memcmp(an, "resize", 6) == 0 && e->nlist == 1) {
        tc_vreg arr = lower_expr(cg, e->a->a), len = lower_expr(cg, e->list[0]);
        if (arr == TC_VREG_NONE || len == TC_VREG_NONE) return TC_VREG_NONE;
        tc_ir_type ut = tc_ir_scalar_t(TC_IRS_U64);
        tc_vreg have = tc_ir_new_reg(f), grows = tc_ir_new_reg(f);
        tc_ir_instr *ln = tc_ir_emit(f, TC_IROP_ARRAY_LENGTH); ln->dest = have; ln->a = arr; ln->type = ut;
        tc_ir_instr *gt = tc_ir_emit(f, TC_IROP_CMP_GT); gt->dest = grows; gt->a = len; gt->b = have; gt->type = ut;
        emit_trap_if(cg, grows, "array resize grows without a fill value", TV_TRAP_BOUNDS);
        tc_ir_instr *in = tc_ir_emit(f, TC_IROP_ARRAY_RESIZE); in->a = arr; in->b = len;
        return TC_VREG_NONE;                  /* resize returns void */
    }
    if (al == 6 && memcmp(an, "resize", 6) == 0 && e->nlist == 2) {
        /* resize(newLen, initValue) — new slots filled from the prototype (v20 ARRAY_EXTEND_V) */
        tc_vreg arr = lower_expr(cg, e->a->a), len = lower_expr(cg, e->list[0]);
        tc_sem *es2 = expr_sem(cg, e->a->a);
        tc_ir_type ety2 = es2 && es2->kind == TCS_ARRAY ? tc_codegen_irtype(es2->elem) : expr_irtype(cg, e->list[1]);
        tc_vreg pv = es2 && es2->kind == TCS_ARRAY && sem_scalar_nullable(es2->elem)
            ? lower_expr_as(cg, e->list[1], es2->elem)
            : coerce_scalar(cg, lower_arg(cg, e->list[1]), expr_irtype(cg, e->list[1]), ety2);
        if (arr == TC_VREG_NONE || len == TC_VREG_NONE || pv == TC_VREG_NONE) return TC_VREG_NONE;
        emit_array_fill(cg, arr, len, pv, es2 && es2->kind == TCS_ARRAY ? es2->elem : NULL, e->list[1]);
        return TC_VREG_NONE;
    }
    if (al == 5 && memcmp(an, "slice", 5) == 0 && e->nlist == 2) {
        tc_vreg arr = lower_expr(cg, e->a->a), s0 = lower_expr(cg, e->list[0]), s1 = lower_expr(cg, e->list[1]);
        if (arr == TC_VREG_NONE || s0 == TC_VREG_NONE || s1 == TC_VREG_NONE) return TC_VREG_NONE;
        tc_vreg d = tc_ir_new_reg(f);
        tc_ir_instr *in = tc_ir_emit(f, TC_IROP_ARRAY_SLICE); in->dest = d; in->a = arr; in->b = s0; in->c = s1; in->type = rcv;
        return d;
    }
    if (al == 6 && memcmp(an, "insert", 6) == 0 && e->nlist == 2) {   /* ARRAY_INSERT takes the value's bit like push */
        tc_vreg arr = lower_expr(cg, e->a->a), idx = lower_expr(cg, e->list[0]);
        tc_sem *aelem = array_elem_sem(cg, e->a->a);
        tc_vreg val = lower_value_with_bit(cg, e->list[1], aelem);
        if (arr == TC_VREG_NONE || idx == TC_VREG_NONE || val == TC_VREG_NONE) return TC_VREG_NONE;
        tc_ir_instr *in = tc_ir_emit(f, TC_IROP_ARRAY_INSERT); in->a = arr; in->b = idx; in->c = val;
        in->type = aelem ? tc_codegen_irtype(aelem) : expr_irtype(cg, e->list[1]);
        return TC_VREG_NONE;                  /* insert returns void */
    }
    if (al == 6 && memcmp(an, "remove", 6) == 0 && e->nlist == 1) {
        tc_vreg arr = lower_expr(cg, e->a->a), idx = lower_expr(cg, e->list[0]);
        if (arr == TC_VREG_NONE || idx == TC_VREG_NONE) return TC_VREG_NONE;
        tc_vreg d = tc_ir_new_reg(f);
        tc_ir_instr *in = tc_ir_emit(f, TC_IROP_ARRAY_REMOVE); in->dest = d; in->a = arr; in->b = idx; in->type = expr_irtype(cg, e);
        if (sem_scalar_nullable(expr_sem(cg, e))) { cg_mark_snull(cg, d); f->has_bnt = 1; }   /* BNT-B2: as pop */
        return d;
    }
    if (al == 6 && memcmp(an, "concat", 6) == 0 && e->nlist == 1) {
        tc_vreg arr = lower_expr(cg, e->a->a), oth = lower_expr(cg, e->list[0]);
        if (arr == TC_VREG_NONE || oth == TC_VREG_NONE) return TC_VREG_NONE;
        tc_vreg d = tc_ir_new_reg(f);
        tc_ir_instr *in = tc_ir_emit(f, TC_IROP_ARRAY_CONCAT); in->dest = d; in->a = arr; in->b = oth; in->type = rcv;
        return d;
    }
    if (al == 8 && memcmp(an, "copyFrom", 8) == 0 && e->nlist == 2) {
        /* copyFrom(start, src) → EXTEND_FROM A=dst arr, B=src arr, C=start (arg swap, per the reference) */
        tc_vreg arr = lower_expr(cg, e->a->a), start = lower_expr(cg, e->list[0]), src = lower_expr(cg, e->list[1]);
        if (arr == TC_VREG_NONE || start == TC_VREG_NONE || src == TC_VREG_NONE) return TC_VREG_NONE;
        tc_ir_instr *in = tc_ir_emit(f, TC_IROP_ARRAY_COPYFROM); in->a = arr; in->b = src; in->c = start;
        return TC_VREG_NONE;                  /* copyFrom returns void */
    }
    if (al == 7 && memcmp(an, "indexOf", 7) == 0 && e->nlist == 1)
        return lower_array_search(cg, e, 0);
    if (al == 8 && memcmp(an, "contains", 8) == 0 && e->nlist == 1)
        return lower_array_search(cg, e, 1);
    return CG_UNHANDLED;
}

/* the two results of a tuple runtime builtin: slot 0 typed as the instruction, slot 1 as `t1`; published as the call's dests */
static tc_vreg runtime_pair_dests(cg_ctx *cg, tc_ir_instr *in, tc_ir_type t1) {
    in->dests = (tc_vreg *)tc_arena_alloc(cg->arena, sizeof(tc_vreg) * 2);
    in->dests[0] = tc_ir_new_reg(cg->fn); in->dests[1] = tc_ir_new_reg(cg->fn);
    in->ndests = 2;
    dest_types(cg, in, 2)[1] = t1;
    cg->last_dests = in->dests; cg->last_ndests = 2;
    return in->dests[0];
}

static tc_vreg emit_proc_await(cg_ctx *cg, tc_vreg pr, tc_sem *res, int try) {
    tc_ir_func *f = cg->fn;
    tc_ir_instr *in = tc_ir_emit(f, TC_IROP_PROC_AWAIT); in->a = pr; in->imm = try;
    if (res) {
        in->type = tc_codegen_irtype(res);
        if (sem_scalar_nullable(res)) { in->nb = 1; f->has_bnt = 1; }
    }
    tc_vreg d = runtime_pair_dests(cg, in, tc_ir_scalar_t(TC_IRS_U64));
    if (in->nb) cg_mark_snull(cg, d);
    return d;
}

static tc_vreg lower_await_all(cg_ctx *cg, tc_expr *e) {
    tc_ir_func *f = cg->fn;
    tc_sem *rs = expr_sem(cg, e);
    tc_vreg hs = lower_expr(cg, e->list[0]);
    if (hs == TC_VREG_NONE || !rs || rs->kind != TCS_TUPLE || rs->nmembers != 2) return TC_VREG_NONE;
    tc_sem *res = rs->members[0]->elem;
    tc_ir_type u64 = tc_ir_scalar_t(TC_IRS_U64), ety = tc_codegen_irtype(res), sty = tc_codegen_irtype(rs->members[1]->elem);
    int stored = ety.tag != TC_IRT_VOID, snull = sem_scalar_nullable(res);
    int text = ety.tag == TC_IRT_PTR && ety.u.ptr == TC_IRP_STRING && res->kind != TCS_NULLABLE;
    tc_vreg n = tc_ir_new_reg(f), i = tc_ir_new_reg(f), one = tc_ir_new_reg(f), zero = tc_ir_new_reg(f);
    tc_vreg *out = (tc_vreg *)tc_arena_alloc(cg->arena, sizeof(tc_vreg) * 2);
    out[0] = tc_ir_new_reg(f); out[1] = tc_ir_new_reg(f);
    tc_ir_instr *in = tc_ir_emit(f, TC_IROP_ARRAY_LENGTH); in->dest = n; in->a = hs; in->type = u64;
    in->name = "awaitAll"; in->namelen = 8;                  /* read by the emitter's proof of a quiet stretch */
    in = tc_ir_emit(f, TC_IROP_CONST_INT); in->dest = i; in->imm = 0; in->type = u64;
    in = tc_ir_emit(f, TC_IROP_CONST_INT); in->dest = one; in->imm = 1; in->type = u64;
    in = tc_ir_emit(f, TC_IROP_CONST_INT); in->dest = zero; in->imm = 0; in->type = u64;
    in = tc_ir_emit(f, TC_IROP_ARRAY_ALLOC); in->dest = out[0]; in->a = stored ? n : zero; in->type = ety;
    if (snull) { in->nb = 1; f->has_bnt = 1; }
    in = tc_ir_emit(f, TC_IROP_ARRAY_ALLOC); in->dest = out[1]; in->a = n; in->type = sty;
    int Lc = tc_ir_new_label(f), Lb = tc_ir_new_label(f), Lno = tc_ir_new_label(f), Lok = tc_ir_new_label(f), Le = tc_ir_new_label(f);
    emit_label(cg, Lc);
    tc_vreg more = tc_ir_new_reg(f), h = tc_ir_new_reg(f);
    in = tc_ir_emit(f, TC_IROP_CMP_LT); in->dest = more; in->a = i; in->b = n; in->type = u64;
    emit_br(cg, more, Lb, Le);
    emit_label(cg, Lb);
    in = tc_ir_emit(f, TC_IROP_ARRAY_GET); in->dest = h; in->a = hs; in->b = i; in->type = tc_ir_ptr_t(TC_IRP_PROCESS);
    tc_vreg r = emit_proc_await(cg, h, res, 0), st = cg->last_dests[1];
    if (stored) {
        tc_vreg ok = tc_ir_new_reg(f);
        in = tc_ir_emit(f, TC_IROP_CMP_EQ); in->dest = ok; in->a = st; in->b = zero; in->type = u64;
        emit_br(cg, ok, Lok, Lno);
        emit_label(cg, Lno);
        const tc_decl *rd = res->kind == TCS_NOMINAL ? (const tc_decl *)res->decl : NULL;
        const tc_type *cases = rd && rd->kind == TC_D_TYPE ? rd->aliased : NULL;
        in = tc_ir_emit(f, text ? TC_IROP_STR_CONST : snull ? TC_IROP_CONST_NULL : TC_IROP_CONST_INT);
        in->dest = r; in->type = ety; in->name = "";
        if (cases && cases->kind == TC_T_ENUM && cases->necases > 0)
            in->imm = enum_case_value(cases, cases->ecases[0].name, cases->ecases[0].namelen);
        if (cases && cases->kind == TC_T_STRENUM && cases->nsenum > 0) {
            int quoted = cases->senumlens[0] >= 2 && cases->senum[0][0] == '"';
            in->name = cases->senum[0] + quoted; in->namelen = cases->senumlens[0] - 2 * quoted;
        }
        emit_label(cg, Lok);
        in = tc_ir_emit(f, TC_IROP_ARRAY_SET); in->a = out[0]; in->b = i; in->c = r; in->type = ety;
        if (snull) in->nb = 1 | 2;
    }
    in = tc_ir_emit(f, TC_IROP_ARRAY_SET); in->a = out[1]; in->b = i; in->c = st; in->type = sty;
    in = tc_ir_emit(f, TC_IROP_ADD); in->dest = i; in->a = i; in->b = one; in->type = u64;
    emit_jmp(cg, Lc);
    emit_label(cg, Le);
    cg->last_dests = out; cg->last_ndests = 2;
    return out[0];
}

/* one shape of `obj.m(args)` (the callee is a MEMBER with a receiver): the runtime builtins on process / channel receivers —
 * `p.await()/tryAwait()`, `p.getError()`, `p.pid()`, `p.kill(sig)`, `p.notify(tx)`, `ch.getSender()/getReceiver()`,
 * `ch.send/move/trySend(v)`, `ch/rx.recv()/tryRecv()`, `ch.close()` */
static tc_vreg lower_call_runtime_builtin(cg_ctx *cg, tc_expr *e) {
    tc_ir_func *f = cg->fn;
    tc_ir_type rcv = expr_irtype(cg, e->a->a);
    if (rcv.tag == TC_IRT_PTR && rcv.u.ptr == TC_IRP_PROCESS && e->nlist == 0 &&   /* p.await()/tryAwait() → PROC_AWAIT/PROC_TRY_AWAIT, (result, status) */
        ((e->a->namelen == 5 && memcmp(e->a->name, "await", 5) == 0) ||
         (e->a->namelen == 8 && memcmp(e->a->name, "tryAwait", 8) == 0))) {
        tc_vreg pr = lower_expr(cg, e->a->a);
        if (pr == TC_VREG_NONE) return TC_VREG_NONE;
        tc_sem *ps = expr_sem(cg, e->a->a);                  /* result type = the process<T>'s T: a pointer adopts, a nullable basic restores its bit */
        if (ps && ps->kind == TCS_NULLABLE) ps = ps->elem;
        return emit_proc_await(cg, pr, ps && ps->kind == TCS_NOMINAL && ps->nmembers > 0 ? ps->members[0] : NULL, e->a->namelen == 8);
    }
    if (rcv.tag == TC_IRT_PTR && rcv.u.ptr == TC_IRP_PROCESS && e->nlist == 0 &&   /* p.getError() → PROC_GET_ERR, (code, message) */
        e->a->namelen == 8 && memcmp(e->a->name, "getError", 8) == 0) {
        tc_vreg pr = lower_expr(cg, e->a->a);
        if (pr == TC_VREG_NONE) return TC_VREG_NONE;
        tc_ir_instr *in = tc_ir_emit(f, TC_IROP_PROC_GET_ERR); in->a = pr; in->type = tc_ir_scalar_t(TC_IRS_U64);
        return runtime_pair_dests(cg, in, tc_ir_ptr_t(TC_IRP_STRING));
    }
    if (rcv.tag == TC_IRT_PTR && rcv.u.ptr == TC_IRP_PROCESS && e->nlist == 0 &&   /* p.pid() → PROC_PID (v20) */
        e->a->namelen == 3 && memcmp(e->a->name, "pid", 3) == 0) {
        tc_vreg pr = lower_expr(cg, e->a->a);
        if (pr == TC_VREG_NONE) return TC_VREG_NONE;
        tc_vreg d = tc_ir_new_reg(f);
        tc_ir_instr *in = tc_ir_emit(f, TC_IROP_PROC_PID); in->dest = d; in->a = pr; in->type = tc_ir_scalar_t(TC_IRS_U64);
        return d;
    }
    if (rcv.tag == TC_IRT_PTR && rcv.u.ptr == TC_IRP_PROCESS && e->nlist == 1 &&   /* p.kill(sig) → PROC_KILL */
        e->a->namelen == 4 && memcmp(e->a->name, "kill", 4) == 0) {
        tc_vreg pr = lower_expr(cg, e->a->a), sig = lower_expr(cg, e->list[0]);
        if (pr == TC_VREG_NONE || sig == TC_VREG_NONE) return TC_VREG_NONE;
        tc_ir_instr *in = tc_ir_emit(f, TC_IROP_PROC_KILL); in->a = pr; in->b = sig;
        return TC_VREG_NONE;
    }
    if (rcv.tag == TC_IRT_PTR && rcv.u.ptr == TC_IRP_PROCESS && e->nlist == 1 &&   /* p.notify(tx) → PROC_NOTIFY, dest = status */
        e->a->namelen == 6 && memcmp(e->a->name, "notify", 6) == 0) {
        tc_vreg pr = lower_expr(cg, e->a->a), tx = lower_expr(cg, e->list[0]);
        if (pr == TC_VREG_NONE || tx == TC_VREG_NONE) return TC_VREG_NONE;
        tc_vreg d = tc_ir_new_reg(f);
        tc_ir_instr *in = tc_ir_emit(f, TC_IROP_PROC_NOTIFY); in->dest = d; in->a = pr; in->b = tx; in->type = tc_ir_scalar_t(TC_IRS_U64);
        return d;
    }
    if (rcv.tag == TC_IRT_PTR && rcv.u.ptr == TC_IRP_CHANNEL && e->nlist == 0 &&   /* ch.getSender()/getReceiver() → the channel itself (endpoints are retyped views) */
        ((e->a->namelen == 9 && memcmp(e->a->name, "getSender", 9) == 0) ||
         (e->a->namelen == 11 && memcmp(e->a->name, "getReceiver", 11) == 0)))
        return lower_expr(cg, e->a->a);
    if (rcv.tag == TC_IRT_PTR && (rcv.u.ptr == TC_IRP_CHANNEL || rcv.u.ptr == TC_IRP_SENDER) && e->nlist == 1 &&   /* ch/tx.send/trySend(v) → CHAN_SEND, dest = status */
        ((e->a->namelen == 4 && memcmp(e->a->name, "send", 4) == 0) ||
         (e->a->namelen == 7 && memcmp(e->a->name, "trySend", 7) == 0))) {
        tc_sem *chs = expr_sem(cg, e->a->a);              /* the payload lowers against the channel's T: a positional
                                                           * `{0u, 3u, 4u}` takes its SHAPE from it (layered pipe_request_with_struct_arg) */
        if (chs && chs->kind == TCS_NULLABLE) chs = chs->elem;
        tc_sem *payload = (chs && chs->kind == TCS_NOMINAL && chs->nmembers > 0) ? chs->members[0] : NULL;
        tc_vreg ch = lower_expr(cg, e->a->a), val = lower_expr_as(cg, e->list[0], payload);
        if (ch == TC_VREG_NONE || val == TC_VREG_NONE) return TC_VREG_NONE;
        val = bool_norm2(cg, val, expr_irtype(cg, e->list[0]));
        int nb_payload = payload && sem_scalar_nullable(payload);
        if (nb_payload && !cg_is_snull(cg, val)) { tc_ir_emit(f, TC_IROP_CLEAR_NULL)->dest = val; f->has_bnt = 1; }
        tc_vreg d = tc_ir_new_reg(f);
        tc_ir_instr *in = tc_ir_emit(f, TC_IROP_CHAN_SEND); in->dest = d; in->a = ch; in->b = val; in->type = tc_ir_scalar_t(TC_IRS_U64);
        in->imm = ((e->a->namelen == 7) ? 1 : 0)              /* trySend → non-blocking CHAN_TRY_SEND */
                | ((nb_payload ? 3 : chan_send_prefix(cg, e->list[0], payload)) << 1);
        return d;
    }
    if (rcv.tag == TC_IRT_PTR && (rcv.u.ptr == TC_IRP_CHANNEL || rcv.u.ptr == TC_IRP_RECEIVER) && e->nlist == 0 &&   /* ch/rx.recv()/tryRecv() → CHAN_RECV, (value, status) */
        ((e->a->namelen == 4 && memcmp(e->a->name, "recv", 4) == 0) ||
         (e->a->namelen == 7 && memcmp(e->a->name, "tryRecv", 7) == 0))) {
        tc_vreg ch = lower_expr(cg, e->a->a);
        if (ch == TC_VREG_NONE) return TC_VREG_NONE;
        tc_ir_instr *in = tc_ir_emit(f, TC_IROP_CHAN_RECV); in->a = ch;
        in->imm = e->a->namelen == 7 ? 1 : 0;                 /* tryRecv → non-blocking CHAN_TRY_RECV */
        tc_sem *cs = expr_sem(cg, e->a->a);
        if (cs && cs->kind == TCS_NULLABLE) cs = cs->elem;
        tc_sem *elem = (cs && cs->kind == TCS_NOMINAL && cs->nmembers > 0) ? cs->members[0] : NULL;
        if (elem) in->type = tc_codegen_irtype(elem);
        tc_vreg d = runtime_pair_dests(cg, in, tc_ir_scalar_t(TC_IRS_U64));
        if (sem_scalar_nullable(elem)) { cg_mark_snull(cg, d); f->has_bnt = 1; }
        return d;
    }
    if (rcv.tag == TC_IRT_PTR && e->nlist == 0 &&   /* ch/tx/rx.close() → CHAN_CLOSE (endpoints ARE the channel) */
        (rcv.u.ptr == TC_IRP_CHANNEL || rcv.u.ptr == TC_IRP_SENDER || rcv.u.ptr == TC_IRP_RECEIVER) &&
        e->a->namelen == 5 && memcmp(e->a->name, "close", 5) == 0) {
        tc_vreg ch = lower_expr(cg, e->a->a);
        if (ch == TC_VREG_NONE) return TC_VREG_NONE;
        tc_ir_emit(f, TC_IROP_CHAN_CLOSE)->a = ch;
        return TC_VREG_NONE;
    }
    return CG_UNHANDLED;
}

/* one shape of `obj.m(args)` (the callee is a MEMBER with a receiver): `Variant.Ctor(args)` — variant construction → tag-prefixed struct */
static tc_vreg lower_call_variant_ctor(cg_ctx *cg, tc_expr *e) {
    tc_ir_func *f = cg->fn;
    const tc_type *vt = variant_type_of(expr_sem(cg, e));   /* variant construction → tag-prefixed struct */
    int vci = vt ? variant_ctor_index(vt, e->a->name, e->a->namelen, NULL) : -1;
    if (vci >= 0) {
        tc_vreg s = tc_ir_new_reg(f);
        tc_ir_instr *sa = tc_ir_emit(f, TC_IROP_STRUCT_ALLOC); sa->dest = s; sa->imm = 1 + e->nlist; sa->type = tc_ir_ptr_t(TC_IRP_VARIANT);
        sa->field_types = alloc_field_array(cg, 1 + e->nlist);   /* slot 0 = tag, 1.. = payload */
        tc_sem *psem[64];                             /* each payload's declared type, the variant's type arguments substituted */
        {
            tc_sem *vs = expr_sem(cg, e);
            tc_decl *vd = vs && vs->kind == TCS_NOMINAL ? (tc_decl *)vs->decl : NULL;
            tc_gbind vb[TC_MAX_GENERICS]; int nvb = 0;
            if (vd && vd->ngenerics > 0)
                for (int g2 = 0; g2 < vd->ngenerics && g2 < vs->nmembers && nvb < TC_MAX_GENERICS; g2++) {
                    vb[nvb].name = vd->generics[g2].name; vb[nvb].len = vd->generics[g2].namelen; vb[nvb].type = vs->members[g2]; nvb++;
                }
            for (int i = 0; i < e->nlist && i < 64; i++) {
                tc_sem *ps = i < vt->ctors[vci].nparams && vt->ctors[vci].params[i].type
                           ? cg_decl_type(cg, vd, vt->ctors[vci].params[i].type) : NULL;
                if (ps && nvb > 0) ps = tc_subst(cg->cc->sem, ps, vb, nvb);
                if (ps && cg->ngbinds > 0) ps = tc_subst(cg->cc->sem, ps, cg->gbinds, cg->ngbinds);
                psem[i] = ps;
            }
        }
        sa->field_null = (signed char *)tc_arena_alloc(cg->arena, (size_t)(1 + e->nlist));
        sa->field_null[0] = 0;
        if (sa->field_types) sa->field_types[0] = tc_ir_scalar_t(TC_IRS_I64);
        for (int i = 0; i < e->nlist; i++) {
            tc_sem *ps = i < 64 ? psem[i] : NULL;
            sa->field_null[1 + i] = sem_scalar_nullable(ps);
            if (sa->field_types) sa->field_types[1 + i] = ps ? tc_codegen_irtype(ps) : expr_irtype(cg, e->list[i]);
        }
        tc_vreg tagr = tc_ir_new_reg(f);
        tc_ir_instr *tg = tc_ir_emit(f, TC_IROP_CONST_INT); tg->dest = tagr; tg->imm = cg_ctor_tag(cg, vt, vci); tg->type = tc_ir_scalar_t(TC_IRS_I64);
        tc_ir_instr *st0 = tc_ir_emit(f, TC_IROP_STRUCT_SET); st0->a = s; st0->b = tagr; st0->imm = 0; st0->type = tc_ir_scalar_t(TC_IRS_I64);
        for (int i = 0; i < e->nlist; i++) {          /* payload fields 1.., each stored as its declared type with its null bit */
            tc_sem *ps = i < 64 ? psem[i] : NULL;
            int fnull = sem_scalar_nullable(ps);
            tc_vreg v;
            if (fnull && e->list[i]->kind == TC_E_NULL) {
                v = tc_ir_new_reg(f); tc_ir_emit(f, TC_IROP_CONST_NULL)->dest = v; cg_mark_snull(cg, v);
            } else {
                if (ps && (e->list[i]->kind == TC_E_STRUCT || e->list[i]->kind == TC_E_ARRAY)) cg->struct_hint = ps;
                v = lower_expr_as(cg, e->list[i], ps);
            }
            if (v == TC_VREG_NONE) continue;
            tc_ir_type sty = lowered_irtype(cg, e->list[i], ps);
            v = bool_norm2(cg, v, sty);                   /* bool store boundary: 0/1 */
            tc_ir_instr *ss = tc_ir_emit(f, TC_IROP_STRUCT_SET); ss->a = s; ss->b = v; ss->imm = 1 + i; ss->type = sty;
            if (fnull) set_nb_bits(cg, ss, v);
        }
        return s;
    }
    return CG_UNHANDLED;
}

/* one shape of `obj.m(args)` (the callee is a MEMBER with a receiver): `obj.f(args)` where `f` is a function-typed FIELD — read it, call through it */
static tc_vreg lower_call_fn_field(cg_ctx *cg, tc_expr *e) {
    tc_ir_func *f = cg->fn;
    /* `obj.f(args)` where f is a function-typed FIELD: read it and call through
     * the value, else this became a call to `Class.f`. */
    if (!member_is_fn_field(cg, e->a)) return CG_UNHANDLED;
    tc_vreg cv = lower_expr(cg, e->a);
    if (cv == TC_VREG_NONE) return TC_VREG_NONE;
    tc_ir_type fcty = expr_irtype(cg, e->a);
    if (fcty.tag == TC_IRT_PTR && fcty.u.ptr == TC_IRP_COROUTINE)   /* a coroutine held in a field: resume it */
        return lower_coro_resume(cg, e, cv);
    tc_vreg *fargs = e->nlist > 0 ? (tc_vreg *)tc_arena_alloc(cg->arena, sizeof(tc_vreg) * (size_t)e->nlist) : NULL;
    for (int i = 0; i < e->nlist; i++) { fargs[i] = lower_value_arg(cg, e->list[i], expr_sem(cg, e->a), i); if (fargs[i] == TC_VREG_NONE) return TC_VREG_NONE; }
    tc_ir_instr *fin = tc_ir_emit(f, TC_IROP_CALL_INDIRECT);
    fin->a = cv; fin->vals = fargs; fin->nvals = e->nlist;
    fin->arg_nb = indirect_arg_nb(cg, expr_sem(cg, e->a), fargs, e->nlist);
    tc_ir_type frty = expr_irtype(cg, e); fin->type = frty;
    int fnret = call_ret_arity(cg, e);
    if (frty.tag != TC_IRT_VOID || fnret > 1) {
        tc_vreg d = call_alloc_dests(cg, fin, fnret, e);
        mark_value_ret_snull(cg, expr_sem(cg, e->a), e, d);
        return d;
    }
    return TC_VREG_NONE;
}

/* one shape of `obj.m(args)` (the callee is a MEMBER with a receiver): a METHOD — static dispatch (`CALL Class.<key>(this, args)`) for a class /
 * prototype receiver, virtual dispatch (`CALL_METHOD` through the colored slot of the dispatch key) for an interface receiver. Always answers. */
static tc_vreg lower_call_method(cg_ctx *cg, tc_expr *e) {
    tc_ir_func *f = cg->fn;
    tc_sem *rsem = expr_sem(cg, e->a->a);
    tc_gbind mgb[TC_MAX_GENERICS]; int nmgb = 0;
    int clen = 0; const char *cname = class_mono_name(cg, rsem, &clen, mgb, &nmgb);   /* generic receiver → mono name */
    const tc_decl *ptd = NULL;
    if (!cname && rsem) {                             /* named-struct receiver: `prototype <name>` static dispatch
                                                       * (the OUTERMOST alias in the static type) */
        tc_sem *rs2 = rsem->kind == TCS_NULLABLE ? rsem->elem : rsem;
        ptd = proto_decl_of(rs2);
        if (ptd && proto_has_method(cg, ptd, e->a->name, e->a->namelen))
            { cname = type_ir_name(ptd, &clen); nmgb = struct_receiver_binds(cg, rs2, mgb); }
        else ptd = NULL;
    }
    tc_vreg obj = lower_expr(cg, e->a->a);
    if (obj == TC_VREG_NONE) return TC_VREG_NONE;
    tc_ir_type rty = expr_irtype(cg, e);
    if (cname) {                                      /* static dispatch → CALL Class.method(this, args) */
        const tc_method *cme = resolved_method(cg, e, rsem, e->a->name, e->a->namelen, e->nlist);
        tc_decl *pcd = NULL;                          /* a named struct's generic prototype method: instantiated like a class's */
        if (!cme) {
            const tc_method *pme = ptd ? proto_method_by_arity(cg, ptd, e->a->name, e->a->namelen, e->nlist) : NULL;
            if (pme && pme->ngenerics > 0 && (pcd = (tc_decl *)ptd)) cme = pme;
        }
        tc_gbind mb[TC_MAX_GENERICS]; int nmb = 0;                  /* METHOD-level generic binds for THIS call, before the args */
        if (cme && cme->ngenerics > 0 && !cg_method_binds_from_targs(cg, e, cme, mb, &nmb)) return TC_VREG_NONE;
        const tc_method *ame = cme ? cme : ptd ? proto_method_by_arity(cg, ptd, e->a->name, e->a->namelen, e->nlist) : NULL;
        int acap = call_arg_cap(e->nlist + 1, ame ? ame->nparams : 0, 1), nargs = e->nlist + 1;
        tc_vreg *args = (tc_vreg *)tc_arena_alloc(cg->arena, sizeof(tc_vreg) * (size_t)acap);
        args[0] = obj;
        method_ctx cmc = { mgb, nmgb, mb, nmb, class_decl_of(rsem) };      /* receiver's class binds + this call's method binds */
        for (int i = 0; i < e->nlist; i++) { args[i + 1] = lower_method_arg(cg, e->list[i], ame, i, &cmc);
                                            if (args[i + 1] == TC_VREG_NONE) return TC_VREG_NONE; }
        if (ame) nargs = fill_method_default_args(cg, ame, &cmc, args, nargs, acap, 1);
        tc_sem *rs3 = rsem && rsem->kind == TCS_NULLABLE ? rsem->elem : rsem;
        tc_decl *rcd = pcd ? pcd : (rs3 && rs3->kind == TCS_NOMINAL) ? (tc_decl *)rs3->decl : NULL;
        const tc_method *nme = cme ? cme : ptd ? proto_method_by_arity(cg, ptd, e->a->name, e->a->namelen, nargs - 1) : NULL;   /* class method, or a struct prototype's */
        if (!nme) { tc_diag_print(TC_RULE_TCE900, "internal: method '%.*s' has no declaration to name\n", e->a->namelen, e->a->name); cg->fn->errors++; return TC_VREG_NONE; }
        int mlen; const char *mn;
        int sb = rcd && rcd->aliased && rcd->aliased->kind == TC_T_STRUCT ? nmgb : 0;   /* a generic struct: one instance per receiver */
        if (sb) { cname = struct_mono_name(cg, rcd, mgb, sb, &clen); nme = cme ? cme : nme; }
        if ((cme && cme->ngenerics > 0 && rcd) || sb)  /* METHOD-level generic → this call's own instantiation */
            mn = mono_method_get(cg, rcd, cname, clen, (tc_method *)nme, mgb, nmgb, mb, nmb, &mlen);
        else
            mn = mangle_method(cg, cname, clen, nme, &mlen);
        tc_ir_instr *in = tc_ir_emit(f, TC_IROP_CALL);
        in->name = mn; in->namelen = mlen; in->vals = args; in->nvals = nargs; in->type = rty;
        /* statically-dispatched methods go out as a plain CALL, but their params
         * live on tc_method — call_arg_nb (tc_decl-based) can't see them, so the
         * BNT arg discipline has to come from method_arg_nb */
        in->arg_nb = method_arg_nb(cg, nme, &cmc, args, nargs);
        int smret = call_ret_arity(cg, e);                 /* tuple: IR-VOID but N dests  */
        if (rty.tag != TC_IRT_VOID || smret > 1) {
            tc_vreg d = call_alloc_dests(cg, in, smret, e);
            mark_method_ret_snull(cg, rsem, e->a->name, e->a->namelen, d, &cmc, nme);
            return d;
        }
        return TC_VREG_NONE;
    }
    /* virtual dispatch (interface receiver) → CLASS_GET_METHOD_I(color) + FS_CALL_R */
    const tc_method *vme = resolved_method(cg, e, rsem, e->a->name, e->a->namelen, e->nlist);
    int vkl = e->a->namelen; const char *vkey = vme ? dispatch_key(cg, rsem, vme, &vkl) : e->a->name;   /* the slot is keyed by the DISPATCH name */
    int color = cg->prog ? tc_ir_method_slot(cg->prog, vkey, vkl) : -1;
    if (color < 0 && cg->prog && !dispatch_key_noted(cg, vkey, vkl)) {   /* no class shape carries this dispatch name: never a -1 slot */
        tc_diag_print(TC_RULE_TCE900, "internal: method '%.*s' has no dispatch slot (in '%.*s')\n", vkl, vkey, f->namelen, f->name);
        f->errors++;
        return TC_VREG_NONE;
    }
    if (vme && vme->ngenerics > 0) {
        /* A generic method has no single body to sit in a vtable slot — each call is
         * its own instantiation — so it cannot be dispatched through an INTERFACE. The
         * reference excludes generic methods from vtables outright; we say so instead
         * of emitting a call to a slot nothing will ever fill. */
        tc_diag_print(TC_RULE_TCE900, "generic method '%.*s' cannot be called through an interface receiver "
                        "(no vtable slot for a method-level generic; call it on the class)\n",
                vme->namelen, vme->name);
        if (cg->fn) cg->fn->errors++;
        return TC_VREG_NONE;
    }
    int vcap = call_arg_cap(e->nlist + 1, vme ? vme->nparams : 0, 1), vnargs = e->nlist + 1;
    tc_vreg *margs = (tc_vreg *)tc_arena_alloc(cg->arena, sizeof(tc_vreg) * (size_t)vcap);
    margs[0] = obj;                                   /* this = arg 0 in the call window */
    tc_gbind vgb[TC_MAX_GENERICS]; method_ctx vmc = { vgb, recv_class_binds(rsem, vgb, TC_MAX_GENERICS), NULL, 0 };   /* `I<int?>` binds I's T */
    for (int i = 0; i < e->nlist; i++) { margs[i + 1] = lower_method_arg(cg, e->list[i], vme, i, &vmc);
                                         if (margs[i + 1] == TC_VREG_NONE) return TC_VREG_NONE; }
    if (vme) vnargs = fill_method_default_args(cg, vme, &vmc, margs, vnargs, vcap, 1);
    tc_ir_instr *in = tc_ir_emit(f, TC_IROP_CALL_METHOD);
    in->a = obj; in->name = vkey; in->namelen = vkl; in->imm = color;
    in->vals = margs; in->nvals = vnargs; in->type = rty;
    in->arg_nb = method_arg_nb(cg, vme, &vmc, margs, vnargs);
    int vmret = call_ret_arity(cg, e);                     /* tuple: IR-VOID but N dests  */
    if (rty.tag != TC_IRT_VOID || vmret > 1) {
        tc_vreg d = call_alloc_dests(cg, in, vmret, e);
        mark_method_ret_snull(cg, rsem, e->a->name, e->a->namelen, d, &vmc, vme);
        return d;
    }
    return TC_VREG_NONE;
}

/* one shape of `f(args)`: `v(args)` where `v` is a class / struct-proto / interface value with `fn ()(…)` → "()"(v, args) */
static tc_vreg lower_call_op_paren(cg_ctx *cg, tc_expr *e) {
    int onl = 0; const char *onm = NULL;
    int okind = e->a ? op_dispatch(cg, e, expr_sem(cg, e->a), "()", 2, e->nlist, &onm, &onl) : 0;
    if (okind) {
        tc_vreg rv = lower_expr(cg, e->a);
        if (rv == TC_VREG_NONE) return TC_VREG_NONE;
        int ocap = operator_param_count(cg, e, expr_sem(cg, e->a), "()", 2, e->nlist) + 1;
        if (ocap < e->nlist + 1) ocap = e->nlist + 1;
        tc_vreg *oargs = (tc_vreg *)tc_arena_alloc(cg->arena, sizeof(tc_vreg) * (size_t)ocap);
        oargs[0] = rv; int ook = 1;
        for (int i = 0; i < e->nlist; i++) {
            oargs[i + 1] = lower_expr_as(cg, e->list[i], operator_param_sem(cg, e, expr_sem(cg, e->a), "()", 2, e->nlist, i));
            if (oargs[i + 1] == TC_VREG_NONE) ook = 0;
        }
        if (!ook) return TC_VREG_NONE;
        int onargs = fill_operator_defaults(cg, e, expr_sem(cg, e->a), "()", 2, e->nlist, oargs, e->nlist + 1, ocap, 0);
        tc_ir_type orty = expr_irtype(cg, e);
        tc_ir_instr *oin = emit_op_call(cg, e, expr_sem(cg, e->a), okind, onm, onl, "()", 2, oargs, onargs, orty);
        tc_vreg od = alloc_dests_sem(cg, oin, 1, NULL);
        tc_sem *ors = expr_sem(cg, e->a);
        tc_sem *ors0 = ors && ors->kind == TCS_NULLABLE ? ors->elem : ors;
        tc_gbind ocb[16]; method_ctx omc = { ocb, ors0 && ors0->kind == TCS_NOMINAL ? recv_class_binds(ors0, ocb, 16) : 0, NULL, 0, class_decl_of(ors0) };
        mark_method_ret_snull(cg, ors, "()", 2, od, &omc, NULL);   /* the declared return decides the bit, not the call's type */
        return orty.tag == TC_IRT_VOID ? TC_VREG_NONE : od;
    }
    return CG_UNHANDLED;
}

/* one shape of `f(args)`: expr callee: `curry(a)(b)`, `(fn…)(x)` → indirect on the value */
static tc_vreg lower_call_indirect_expr(cg_ctx *cg, tc_expr *e) {
    tc_ir_func *f = cg->fn;
    if (e->a->kind == TC_E_IDENT) return CG_UNHANDLED;
    tc_sem *csem = expr_sem(cg, e->a);
    if (csem && csem->kind == TCS_NULLABLE) csem = csem->elem;
    tc_ir_type cty = expr_irtype(cg, e->a);
    if (!(csem && csem->kind == TCS_FUNCTION) &&
        !(cty.tag == TC_IRT_PTR && (cty.u.ptr == TC_IRP_CLOSURE || cty.u.ptr == TC_IRP_COROUTINE)))
        return TC_VREG_NONE;
    tc_vreg cv = lower_expr(cg, e->a);
    if (cv == TC_VREG_NONE) return TC_VREG_NONE;
    if (cty.tag == TC_IRT_PTR && cty.u.ptr == TC_IRP_COROUTINE)     /* resume of a coroutine-valued expr */
        return lower_coro_resume(cg, e, cv);
    tc_vreg *xargs = e->nlist > 0 ? (tc_vreg *)tc_arena_alloc(cg->arena, sizeof(tc_vreg) * (size_t)e->nlist) : NULL;
    for (int i = 0; i < e->nlist; i++) { xargs[i] = lower_value_arg(cg, e->list[i], csem, i); if (xargs[i] == TC_VREG_NONE) return TC_VREG_NONE; }
    tc_ir_instr *in = tc_ir_emit(f, TC_IROP_CALL_INDIRECT);
    in->a = cv; in->vals = xargs; in->nvals = e->nlist;
    in->arg_nb = indirect_arg_nb(cg, csem, xargs, e->nlist);
    tc_ir_type rty = expr_irtype(cg, e); in->type = rty;
    int xret = call_ret_arity(cg, e);
    if (rty.tag != TC_IRT_VOID || xret > 1) {
        tc_vreg d = call_alloc_dests(cg, in, xret, e);
        mark_value_ret_snull(cg, csem, e, d);   /* FS_RET_N result carries its bit */
        return d;
    }
    return TC_VREG_NONE;
}

/* one shape of `f(args)`: `f` names a LOCAL holding a function value (or a module-level const holding one) → CALL_INDIRECT on the value; a coroutine value → resume */
static tc_vreg lower_call_local_value(cg_ctx *cg, tc_expr *e) {
    tc_ir_func *f = cg->fn;
    tc_vreg callee_reg = e->a == cg->prelowered_expr ? lower_expr(cg, e->a)   /* `f?(args)`: the value lower_optional tested */
                       : cg_held_read(cg, cg_lookup(cg, e->a->name, e->a->namelen), expr_irtype(cg, e->a));   /* a local holding a function value → indirect */
    if (callee_reg == TC_VREG_NONE && !cg_fn_decl(cg, e->a->name, e->a->namelen)) {   /* …or a module-level const holding one:
                                                                                            * `let const maxFn = fn(…)` (layered interp_full_mix) */
        int gi = global_of_ident(cg, e->a->name, e->a->namelen);
        if (gi >= 0) {
            callee_reg = tc_ir_new_reg(f);
            tc_ir_instr *gg = tc_ir_emit(f, TC_IROP_GLOBAL_GET); gg->dest = callee_reg; gg->imm = gi; gg->type = cg->prog->globals[gi].type;
        }
    }
    if (callee_reg != TC_VREG_NONE) {
        tc_ir_type ct = expr_irtype(cg, e->a);
        if (ct.tag == TC_IRT_PTR && ct.u.ptr == TC_IRP_COROUTINE)      /* `c(args)` resume → SET_ARGs + CORO_CALL + GET_RET */
            return lower_coro_resume(cg, e, callee_reg);
        tc_vreg *iargs = e->nlist > 0 ? (tc_vreg *)tc_arena_alloc(cg->arena, sizeof(tc_vreg) * (size_t)e->nlist) : NULL;
        tc_sem *fsem = expr_sem(cg, e->a);
        if (fsem && fsem->kind == TCS_NULLABLE) fsem = fsem->elem;
        for (int i = 0; i < e->nlist; i++) {
            tc_sem *ps = fsem && fsem->kind == TCS_FUNCTION && i < fsem->nmembers ? fsem->members[i] : NULL;   /* a literal adapts to the value's param */
            iargs[i] = lower_expr_as(cg, e->list[i], ps);
            if (iargs[i] == TC_VREG_NONE) return TC_VREG_NONE;
        }
        tc_ir_instr *in = tc_ir_emit(f, TC_IROP_CALL_INDIRECT);
        in->a = callee_reg; in->vals = iargs; in->nvals = e->nlist;
        in->arg_nb = indirect_arg_nb(cg, fsem, iargs, e->nlist);
        tc_ir_type rty = expr_irtype(cg, e); in->type = rty;
        int iret = call_ret_arity(cg, e);
        if (rty.tag != TC_IRT_VOID || iret > 1) {
            tc_vreg d = call_alloc_dests(cg, in, iret, e);
            /* the callee returned via FS_RET_N, so the result register carries a null
             * bit — mark it, else `return f(x)` in tail position drops it */
            mark_value_ret_snull(cg, fsem, e, d);
            return d;
        }
        return TC_VREG_NONE;
    }
    return CG_UNHANDLED;
}

/* one shape of `f(args)`: `string.validate(bytes)` — the validate-or-null decode */
static tc_vreg lower_call_string_static(cg_ctx *cg, tc_expr *e) {
    if (!(e->a && e->a->kind == TC_E_MEMBER && e->a->a && e->a->a->kind == TC_E_IDENT &&
          e->a->a->namelen == 6 && memcmp(e->a->a->name, "string", 6) == 0 &&
          cg_lookup(cg, "string", 6) == TC_VREG_NONE &&
          e->a->namelen == 8 && memcmp(e->a->name, "validate", 8) == 0 && e->nlist == 1))
        return CG_UNHANDLED;
    tc_vreg a = lower_expr(cg, e->list[0]);
    if (a == TC_VREG_NONE) return TC_VREG_NONE;
    tc_vreg d = tc_ir_new_reg(cg->fn);
    tc_ir_instr *in = tc_ir_emit(cg->fn, TC_IROP_STR_FROM_BYTES);
    in->dest = d; in->a = a; in->imm = 1; in->type = tc_ir_ptr_t(TC_IRP_STRING);
    return d;
}

/* one shape of `f(args)`: a primitive conversion ctor `string(x)` / `int(x)` / `uint(x)` / `byte(x)` / `f32(x)` / `f64(x)` / `bool(x)`
 * (checker-validated) — only reached when `f` resolved to no declaration and no local */
static tc_vreg lower_call_prim_ctor(cg_ctx *cg, tc_expr *e, const char *callee, int calleelen) {
    tc_ir_func *f = cg->fn;
    if (!(e->nlist == 1 && cg_lookup(cg, callee, calleelen) == TC_VREG_NONE)) return CG_UNHANDLED;
    tc_sem *rs = expr_sem(cg, e);
    static const struct { const char *n; int l; } prims[] =
        { {"string",6}, {"int",3}, {"uint",4}, {"byte",4}, {"f32",3}, {"f64",3}, {"bool",4} };
    int isprim = 0;
    for (size_t pi = 0; pi < sizeof(prims)/sizeof(prims[0]); pi++)
        if (calleelen == prims[pi].l && memcmp(callee, prims[pi].n, (size_t)calleelen) == 0) { isprim = 1; break; }
    if (!(isprim && rs)) return CG_UNHANDLED;
    tc_vreg a = lower_expr(cg, e->list[0]);
    if (a == TC_VREG_NONE) return TC_VREG_NONE;
    tc_ir_type at2 = expr_irtype(cg, e->list[0]);
    if (rs->kind == TCS_STRING) {
        if (at2.tag == TC_IRT_PTR && at2.u.ptr == TC_IRP_ARRAY) {   /* byte[] → UTF-8 decode */
            tc_vreg d = tc_ir_new_reg(f);
            tc_ir_instr *in = tc_ir_emit(f, TC_IROP_STR_FROM_BYTES);
            in->dest = d; in->a = a; in->imm = 0; in->type = tc_ir_ptr_t(TC_IRP_STRING);
            return d;
        }
        return stringify_scalar(cg, a, at2);
    }
    if (rs->kind == TCS_BOOL) {                   /* bool(x): x != 0 */
        if (at2.tag == TC_IRT_SCALAR && at2.u.scalar == TC_IRS_BOOL) return a;
        tc_vreg z = tc_ir_new_reg(f);
        tc_ir_instr *ci = tc_ir_emit(f, TC_IROP_CONST_INT); ci->dest = z; ci->imm = 0; ci->type = at2;
        tc_vreg d = tc_ir_new_reg(f);
        tc_ir_instr *ne = tc_ir_emit(f, TC_IROP_CMP_NE); ne->dest = d; ne->a = a; ne->b = z; ne->type = at2;
        return d;
    }
    return coerce_scalar(cg, a, at2, expr_irtype(cg, e));   /* numeric ctor = numeric cast */
}

/* `TC_E_CALL`: direct call or method call */
tc_vreg lower_e_call(cg_ctx *cg, tc_expr *e) {
    if (e->mode == 11) { /* Explicit string/byte-buffer ownership copy. */
        tc_ir_func *f = cg->fn;
        tc_vreg src = lower_expr(cg, e->a->a), d = tc_ir_new_reg(f);
        tc_ir_type ty = expr_irtype(cg, e);
        if (ty.u.ptr == TC_IRP_STRING) {
            tc_ir_instr *in = tc_ir_emit(f, TC_IROP_STR_OP);
            in->dest = d; in->a = src; in->imm = 0x0B; in->type = ty;
        } else {
            tc_vreg len = tc_ir_new_reg(f), zero = tc_ir_new_reg(f);
            tc_ir_instr *in = tc_ir_emit(f, TC_IROP_ARRAY_LENGTH);
            in->dest = len; in->a = src; in->type = tc_ir_scalar_t(TC_IRS_U64);
            in = tc_ir_emit(f, TC_IROP_CONST_INT);
            in->dest = zero; in->imm = 0; in->type = tc_ir_scalar_t(TC_IRS_U64);
            in = tc_ir_emit(f, TC_IROP_ARRAY_SLICE);
            in->dest = d; in->a = src; in->b = zero; in->c = len; in->type = ty;
        }
        return d;
    }
    int tail_cand = cg->want_tail; cg->want_tail = 0;    /* only the OUTERMOST return-expr call */
    { tc_expr *q = chain_qdot(cg, e);                     /* `x?.m(args)` or a longer chain */
      if (q && q->a) return lower_optional(cg, e, q, q->a); }
    { tc_vreg r = lower_call_process_intrinsic(cg, e); if (r != CG_UNHANDLED) return r; }
    { tc_vreg r = lower_call_extern(cg, e); if (r != CG_UNHANDLED) return r; }
    { tc_vreg r = lower_call_string_static(cg, e); if (r != CG_UNHANDLED) return r; }
    { tc_vreg r = lower_call_static_method(cg, e); if (r != CG_UNHANDLED) return r; }
    { tc_vreg r = lower_call_namespace_fn(cg, e, tail_cand); if (r != CG_UNHANDLED) return r; }
    if (e->a && e->a->kind == TC_E_MEMBER && e->a->a) {   /* `obj.method(args)` / `Variant.Ctor(args)`: one shape after another */
        tc_vreg r;
        if ((r = lower_call_string_builtin(cg, e)) != CG_UNHANDLED) return r;
        if ((r = lower_call_array_builtin(cg, e)) != CG_UNHANDLED) return r;
        if ((r = lower_call_runtime_builtin(cg, e)) != CG_UNHANDLED) return r;
        if ((r = lower_call_variant_ctor(cg, e)) != CG_UNHANDLED) return r;
        if (e->rmethod && tc_method_answers_to((const tc_method *)e->rmethod, "()", 2) &&   /* `s.f(x)`: the field's value's `()` */
            (r = lower_call_op_paren(cg, e)) != CG_UNHANDLED) return r;
        if ((r = lower_call_fn_field(cg, e)) != CG_UNHANDLED) return r;
        if ((r = lower_call_method(cg, e)) != CG_UNHANDLED) return r;
    }
    { tc_vreg r = lower_call_op_paren(cg, e); if (r != CG_UNHANDLED) return r; }
    if (!e->a) return TC_VREG_NONE;
    { tc_vreg r = lower_call_indirect_expr(cg, e); if (r != CG_UNHANDLED) return r; }
    { tc_vreg r = lower_call_local_value(cg, e); if (r != CG_UNHANDLED) return r; }
    const char *callee = e->a->name; int calleelen = e->a->namelen;
    tc_decl *nsfd = NULL;                                            /* a sibling fn of the namespace being lowered (or an outer one) shadows the module */
    if (!e->rdecl) { tc_decl *m0 = cg_ns_lookup(cg, callee, calleelen, NULL, NULL); if (m0 && m0->kind == TC_D_FN) nsfd = m0; }
    if (nsfd) callee = fn_ir_name(cg, nsfd, &calleelen);
    tc_decl *rdecl0 = (tc_decl *)e->rdecl;
    tc_decl *cd = e->rdecl ? reresolve_overload(cg, e, rdecl0)   /* checker-picked overload, re-checked per instantiation */
                : nsfd ? nsfd
                       : cg_fn_decl(cg, callee, calleelen);   /* builtins / harness paths without a stamp */
    if (!cd) { tc_vreg r = lower_call_prim_ctor(cg, e, callee, calleelen); if (r != CG_UNHANDLED) return r; }
    cg_nested *nested = cd ? nested_find(cg, cd) : NULL;
    if (nested) { callee = nested->name; calleelen = nested->len; }
    else if (e->rdecl || (cd && cd->kind == TC_D_FN && !nsfd)) callee = fn_ir_name(cg, cd, &calleelen);      /* `add$o2`, `Outer.f` etc. */
    return lower_direct_call(cg, e, cd, callee, calleelen, tail_cand);
}
