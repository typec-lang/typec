/**
 * tc_chk_member.c - What a name means ON a receiver: member lookup for every receiver shape (nominal, struct, array,
 * string, join, generic parameter, builtin), the method-overload resolver every call site and codegen
 * share, inferred method returns, and `a.b` itself (type_of_member and its shapes).
 */
#include <ctype.h>
#include "tc_chk.h"

typedef struct { tc_method *me; tc_decl *owner; tc_sem *sig; int minar; } ovl_cand;
enum { MEMBER_ANY, MEMBER_INSTANCE, MEMBER_TYPE };

static int member_category(int mode, int is_static) {
    return mode == MEMBER_ANY || !!is_static == (mode == MEMBER_TYPE);
}

/* The namespace declaration a PATH expression names: `Outer` (a namespace symbol) or
 * `Outer.Inner` (a nested namespace, any depth). NULL for anything else. Nested namespaces and
 * namespaced types were only reachable one level deep before (layered nspx_nested_namespace,
 * mflx_nested_namespace_member, nspx_namespace_enum). */
tc_decl *namespace_of_path(tc_check *cc, tc_expr *e) {
    if (!e || !cc->scope) return NULL;
    if (e->kind == TC_E_IDENT) {
        tc_sym *ns = tc_scope_lookup(cc->scope, e->name, e->namelen);
        if (!ns || ns->kind != TC_SYM_NAMESPACE) return NULL;
        if (!(ns->decl && ns->decl->kind == TC_D_NAMESPACE))
            ns = tc_scope_lookup_decl_kind(cc->scope, e->name, e->namelen, TC_D_NAMESPACE);   /* `extern fs` + `namespace fs` may share the name */
        if (ns && !name_visible(cc, ns))
            diag(cc, e, TC_RULE_TCE001, "'%.*s' is defined in another module and not imported here", e->namelen, e->name);
        return ns ? ns->decl : NULL;
    }
    if (e->kind == TC_E_MEMBER && e->op != TC_TOK_QDOT) {
        tc_decl *outer = namespace_of_path(cc, e->a);
        if (!outer) return NULL;
        for (int si = 0; si < outer->nsubdecls; si++) {
            tc_decl *sd = outer->subdecls[si];
            if (sd && sd->kind == TC_D_NAMESPACE && sd->name && name_eq(sd->name, sd->namelen, e->name, e->namelen))
                return tc_ns_member_hidden(outer, sd, NULL) ? NULL : sd;
        }
    }
    return NULL;
}

/* The extern declaration a PATH expression names: `lib` or `Outer.Inner.lib`. The symbol may be a
 * namespace of the same name (`extern fs` + `namespace fs` coexist in the merged module). */
tc_decl *extern_of_path(tc_check *cc, tc_expr *e) {
    if (!e || !cc->scope) return NULL;
    if (e->kind == TC_E_IDENT) {
        tc_sym *ns = tc_scope_lookup(cc->scope, e->name, e->namelen);
        if (!ns || ns->kind != TC_SYM_NAMESPACE) return NULL;
        if (ns->decl && ns->decl->kind == TC_D_EXTERN) return ns->decl;
        ns = tc_scope_lookup_decl_kind(cc->scope, e->name, e->namelen, TC_D_EXTERN);
        return ns ? ns->decl : NULL;
    }
    if (e->kind != TC_E_MEMBER || e->op == TC_TOK_QDOT) return NULL;
    tc_decl *outer = namespace_of_path(cc, e->a);
    tc_decl *sd = tc_namespace_child(outer, e->name, e->namelen, NULL);
    return sd && sd->kind == TC_D_EXTERN && !tc_ns_member_hidden(outer, sd, NULL) ? sd : NULL;
}

tc_decl *member_type_receiver(tc_check *cc, tc_expr *receiver) {
    if (!receiver || !cc->scope) return NULL;
    if (receiver->kind == TC_E_IDENT) {
        tc_sym *sym = tc_scope_lookup(cc->scope, receiver->name, receiver->namelen);
        return sym && sym->kind == TC_SYM_TYPE ? sym->decl : NULL;
    }
    if (receiver->kind == TC_E_MEMBER && receiver->op != TC_TOK_QDOT) {
        tc_decl *ns = namespace_of_path(cc, receiver->a);
        tc_decl *d = tc_namespace_child(ns, receiver->name, receiver->namelen, NULL);
        return d && d->kind == TC_D_TYPE ? d : NULL;
    }
    return NULL;
}

tc_sem *member_receiver_type(tc_check *cc, tc_expr *receiver) {
    tc_sem *base = type_of(cc, receiver);
    tc_decl *d = member_type_receiver(cc, receiver);
    if (!d || d->kind != TC_D_TYPE || !d->aliased) return base;
    tc_type_kind_ast kind = d->aliased->kind;
    int alias = kind == TC_T_NAME || kind == TC_T_ARRAY || kind == TC_T_NULLABLE ||
                kind == TC_T_TUPLE || kind == TC_T_FN || kind == TC_T_CONST;
    tc_sem **args = NULL;
    if (receiver->ntlist && !d->ngenerics && !alias && kind != TC_T_CLASS && kind != TC_T_VARIANT)
        diag(cc, receiver, TC_RULE_TYPE_NOT_GENERIC, "'%.*s' is not generic: it takes no type arguments", d->namelen, d->name);
    if (receiver->ntlist) {
        args = tc_arena_alloc(cc->scratch, sizeof(*args) * (size_t)receiver->ntlist);
        for (int i = 0; i < receiver->ntlist; i++)
            args[i] = tc_lower_type_scoped(cc->sem, cc->scope, receiver->tlist[i]);
    }
    if (alias) {
        base = lower_decl_type(cc, d, d->aliased);
        if (d->ngenerics && receiver->ntlist) {
            int n = d->ngenerics < receiver->ntlist ? d->ngenerics : receiver->ntlist;
            tc_gbind *binds = tc_arena_alloc(cc->scratch, sizeof(*binds) * (size_t)n);
            for (int i = 0; i < n; i++) {
                binds[i].name = d->generics[i].name; binds[i].len = d->generics[i].namelen;
                binds[i].type = args[i];
            }
            base = tc_subst(cc->sem, base, binds, n);
        }
    } else if (receiver->ntlist)
        base = tc_sem_nominal_g(cc->sem, d, d->name, d->namelen, args, receiver->ntlist);
    receiver->sem = base;
    return base;
}

/* A method's return type: its annotation, else inferred from an `= expr` body (with
 * `this`/params bound). Memoized on `m->sem_ret`; the un-substituted type is returned and
 * the caller (member_type) substitutes the receiver's generics. Block bodies defer to `any`
 * (they'd be re-checked elsewhere). */
/* The struct declaration a `prototype P { … }` extends, or NULL: its bodies are judged under that
 * struct's type parameters, with `this` as the struct. */
tc_decl *proto_target_decl(tc_check *cc, tc_decl *d) {
    if (!d || d->kind != TC_D_PROTOTYPE || !d->name) return NULL;
    const char *prev = enter_decl_src(cc, d);
    tc_sym *ts = tc_scope_lookup(decl_home_scope(cc, d), d->name, d->namelen);
    leave_decl_src(cc, prev);
    if (!ts || ts->kind != TC_SYM_TYPE || !ts->decl || ts->decl->kind != TC_D_TYPE) return NULL;
    return ts->decl;
}

tc_sem *infer_method_ret(tc_check *cc, tc_decl *cls, tc_method *m) {
    if (cls && cls->kind == TC_D_PROTOTYPE) { tc_decl *t = proto_target_decl(cc, cls); if (t) cls = t; }
    if (m->ret) return cls ? lower_decl_type(cc, cls, m->ret) : tc_lower_type_scoped(cc->sem, cc->scope, m->ret);
    if (m->sem_ret) return (tc_sem *)m->sem_ret;
    if (cls && cls->kind == TC_D_TYPE && cls->aliased && cls->aliased->kind == TC_T_INTERFACE &&
        !m->body_expr && !m->body_block) return P(cc, TCS_VOID);
    if (m->inferring) { m->ret_recursive = 1; tl_provisional = 1; return P(cc, TCS_ANY); }
    if (!m->body_expr && !m->body_block) return P(cc, TCS_ANY);
    m->inferring = 1;
    const void *sav_unit = tl_body_unit; tl_body_unit = m;
    int prov_mark = tl_nprov;
    /* the body infers in the class's HOME scope (its namespace chain over the module scope), never
     * under whoever first demanded the return type — a function's locals must not leak in */
    tc_scope *outer = cls ? decl_home_scope(cc, cls) : cc->scope;
    tc_scope *ms = tc_scope_new(cc->scratch, outer); ms->fn_boundary = 1;
    if (cls) tc_scope_add(ms, TC_SYM_TYPE, "Self", 4, cls);
    if (cls) bind_generics(cc, ms, cls->generics, cls->ngenerics);
    bind_generics(cc, ms, m->generics, m->ngenerics);
    for (int i = 0; i < m->nparams; i++) {
        if (!m->params[i].name) continue;
        tc_sym *y = tc_scope_add(ms, TC_SYM_PARAM, m->params[i].name, m->params[i].namelen, NULL);
        y->flow_origin = &m->params[i];
        y->type = m->params[i].type ? tc_lower_type_scoped(cc->sem, ms, m->params[i].type) : P(cc, TCS_ANY);
        y->fixed = !m->params[i].is_mut;      /* the infer walk stamps body exprs — its diags must match check_method's */
    }
    void *saveThis = cc->this_type;
    cc->this_type = cls ? self_nominal(cc, ms, cls) : NULL;   /* Class<T,…>, not bare Class */
    int sc_init = cc->in_init;                           /* this walk checks bodies too — keep in_init accurate */
    cc->in_init = (m->namelen == 4 && memcmp(m->name, "init", 4) == 0);
    void *sc_yl = cc->yield_lub, *sc_yl_e = cc->yield_empty; cc->yield_lub = NULL; cc->yield_empty = NULL;   /* isolate this method's yield inference */
    tc_scope *save = cc->scope; cc->scope = ms;
    void *sav_decl = cc->cur_decl; cc->cur_decl = NULL;   /* a method's generics are not a fn decl: no caller's T leaks in (as check_method) */
    void *sav_meth = cc->cur_method; cc->cur_method = m;
    void *sav_asgn = cc->asgn; int sav_nasgn = cc->nasgn, sav_cap = cc->asgn_cap, sav_cv = cc->census_valid;
    cc->asgn = NULL; cc->nasgn = cc->asgn_cap = 0; cc->census_valid = 1;
    if (m->body_block) census_stmt(cc, m->body_block); else census_expr(cc, m->body_expr);
    tc_sem *acc;
    if (m->body_expr) { cc->tail_node = m->body_expr; acc = type_of(cc, m->body_expr); m->ret_empty = untyped_empty(m->body_expr); }
    else {                                               /* block body: return type = LUB of its `return`s */
        int sc_collecting = cc->collecting; void *sc_collected = cc->collected, *sc_clit = cc->collected_lit, *sc_clit_e = cc->collected_empty;
        cc->collecting = 1; cc->collected = NULL; cc->collected_lit = NULL; cc->collected_empty = NULL;
        check_block_in(cc, m->body_block, ms, NULL);
        acc = cc->collected ? cc->collected->type : P(cc, TCS_VOID);
        m->ret_empty = untyped_empty(cc->collected ? cc->collected_empty : NULL);
        cc->collecting = sc_collecting; cc->collected = sc_collected; cc->collected_lit = sc_clit; cc->collected_empty = sc_clit_e;
    }
    cc->scope = save; cc->this_type = saveThis; cc->yield_lub = sc_yl; cc->yield_empty = sc_yl_e; cc->in_init = sc_init; cc->cur_decl = sav_decl; cc->cur_method = sav_meth;
    free(cc->asgn); cc->asgn = sav_asgn; cc->nasgn = sav_nasgn; cc->asgn_cap = sav_cap; cc->census_valid = sav_cv;
    if (m->ret_const) acc = tc_sem_const(cc->sem, acc);
    if (m->ret_empty) acc = P(cc, TCS_ERROR);                /* spec 3.4.4: an untyped empty result has no type */
    m->inferring = 0; m->sem_ret = acc; tl_provisional = 0;
    tl_body_unit = sav_unit;
    prov_unstamp(prov_mark);
    return acc;
}

tc_sem *method_signature(tc_check *cc, tc_decl *owner, tc_method *me) {
    const char *psrc = enter_decl_src(cc, owner);
    tc_scope *home = decl_home_scope(cc, owner);
    int n = me->nparams;
    tc_sem *local_pr[64], **pr = n <= 64 ? local_pr : malloc(sizeof(*pr) * (size_t)n);
    if (!pr) abort();
    for (int i = 0; i < n; i++)
        pr[i] = me->params[i].type ? tc_lower_type_scoped(cc->sem, home, me->params[i].type) : P(cc, TCS_ANY);
    tc_sem *ret = owner && owner->kind == TC_D_EXTERN && !me->ret
        ? P(cc, TCS_VOID) : infer_method_ret(cc, owner, me);
    tc_sem *sig = tc_lower_function_scoped(cc->sem, home, me->params, pr, n, me->ret, ret, 0);
    if (pr != local_pr) free(pr);
    leave_decl_src(cc, psrc);
    return sig;
}

/* Spec 3.1.17: an attribute without an annotation has its initializer's type, const kept. The
 * initializer is typed where the class is declared, with the class's type parameters in scope and no
 * instance. Memoized on `a->sem_type`; a read of the attribute from its own initializer has no type
 * to give, so the attribute needs an annotation. */
tc_sem *attr_type(tc_check *cc, tc_decl *d, tc_attr *a) {
    if (a->type) return lower_decl_type(cc, d, a->type);
    if (a->sem_type) return (tc_sem *)a->sem_type;
    if (!a->init) return P(cc, TCS_ANY);
    if (a->inferring) { a->type_cycle = 1; return P(cc, TCS_ERROR); }
    a->inferring = 1;
    const void *sav_unit = tl_body_unit; tl_body_unit = NULL;
    const char *psrc = enter_decl_src(cc, d);
    tc_scope *sc_scope = cc->scope; void *sc_this = cc->this_type; int sc_static = cc->in_static, sc_init = cc->in_init;
    void *sc_decl = cc->cur_decl, *sc_meth = cc->cur_method, *sc_yl = cc->yield_lub, *sc_yl_e = cc->yield_empty;
    int sc_collecting = cc->collecting; void *sc_collected = cc->collected, *sc_clit = cc->collected_lit, *sc_clit_e = cc->collected_empty;
    tc_type *sc_field = cc->field_init_of;
    tc_scope *as = tc_scope_new(cc->scratch, decl_home_scope(cc, d)); as->fn_boundary = 1;
    bind_generics(cc, as, d->generics, d->ngenerics);
    cc->scope = as; cc->this_type = NULL; cc->in_static = 0; cc->in_init = 0; cc->cur_decl = NULL; cc->cur_method = NULL;
    cc->yield_lub = NULL; cc->yield_empty = NULL; cc->collecting = 0; cc->collected = NULL; cc->collected_lit = NULL; cc->collected_empty = NULL;
    cc->field_init_of = a->is_static ? NULL : d->aliased;
    tc_expr *lam = a->init->kind == TC_E_LAMBDA && a->init->type && a->init->nparams <= 64 ? a->init : NULL;
    for (int i = 0; lam && i < lam->nparams; i++) if (!lam->params[i].type) lam = NULL;
    if (lam) {
        tc_sem *pr[64];
        for (int i = 0; i < lam->nparams; i++) pr[i] = tc_lower_type_scoped(cc->sem, as, lam->params[i].type);
        a->sem_type = tc_lower_function_scoped(cc->sem, as, lam->params, pr, lam->nparams, lam->type,
                                               tc_lower_type_scoped(cc->sem, as, lam->type), lam->is_cfn);
    }
    int cycles = cc->global_cycles;
    tc_sem *it = type_of(cc, a->init);
    a->sem_type = NULL;
    for (int i = 0; a->init->kind == TC_E_LAMBDA && i < a->init->nparams; i++)
        if (!a->init->params[i].type)
            diag(cc, a->init, TC_RULE_FUNCTION_UNTYPED_PARAMETER, "parameter '%.*s' has no type and nothing gives it one: write its type",
                 a->init->params[i].namelen, a->init->params[i].name ? a->init->params[i].name : "");
    if (a->type_cycle) {
        diag_at(cc, a->line, a->col, TC_RULE_CLASS_UNTYPED_FIELD, "attribute '%.*s' reads itself in its initializer, which gives it no type: write its type", a->namelen, a->name);
        it = P(cc, TCS_ERROR);
    } else if (cc->global_cycles != cycles) {
        diag_at(cc, a->line, a->col, TC_RULE_CLASS_UNTYPED_FIELD, "the initializer of attribute '%.*s' reads a global whose type depends on this attribute: write its type", a->namelen, a->name);
        it = P(cc, TCS_ERROR);
    } else if (void_not_a_value(cc, a->init, it, "an attribute cannot hold it")) it = P(cc, TCS_ERROR);
    else if (untyped_empty(a->init) && !is_empty_array_literal(a->init)) {   /* spec 3.4.4: joined values that are all `[]` */
        untyped_empty_use(cc, a->init);
        it = P(cc, TCS_ERROR);
    }
    else if (it->kind == TCS_NULL || (it->kind == TCS_ARRAY && it->elem && it->elem->kind == TCS_NEVER)) {
        diag_at(cc, a->line, a->col, TC_RULE_CLASS_UNTYPED_FIELD, "the initializer of attribute '%.*s' does not give it a type: write its type", a->namelen, a->name);
        it = P(cc, TCS_ERROR);
    }
    cc->scope = sc_scope; cc->this_type = sc_this; cc->in_static = sc_static; cc->in_init = sc_init;
    cc->cur_decl = sc_decl; cc->cur_method = sc_meth; cc->yield_lub = sc_yl; cc->yield_empty = sc_yl_e;
    cc->collecting = sc_collecting; cc->collected = sc_collected; cc->collected_lit = sc_clit; cc->collected_empty = sc_clit_e;
    cc->field_init_of = sc_field;
    leave_decl_src(cc, psrc);
    tl_body_unit = sav_unit;
    a->inferring = 0; a->type_cycle = 0;
    if (!tl_provisional) a->sem_type = it;
    return it;
}

/* a member of a nominal type's declaration: struct field, class attr, or method */
static tc_sem *nominal_member(tc_check *cc, tc_decl *d, const char *nm, int nl, int mode, tc_method **method) {
    if (!d || d->kind != TC_D_TYPE || !d->aliased) return NULL;
    tc_type *b = d->aliased;
    if (b->kind == TC_T_STRUCT && mode != MEMBER_TYPE) {
        for (int i = 0; i < b->nfields; i++)
            if (name_eq(b->fields[i].name, b->fields[i].namelen, nm, nl))
                return lower_decl_type(cc, d, b->fields[i].type);
    }
    if (b->kind == TC_T_CLASS || b->kind == TC_T_INTERFACE || b->kind == TC_T_IMPL) {
        for (int i = 0; i < b->nattrs; i++)
            if (member_category(mode, b->attrs[i].is_static) &&
                name_eq(b->attrs[i].name, b->attrs[i].namelen, nm, nl)) {
                tc_sem *at = attr_type(cc, d, &b->attrs[i]);
                return b->attrs[i].is_const ? tc_sem_const(cc->sem, at) : at;
            }
        for (int i = 0; i < b->nmethods; i++)
            if (member_category(mode, b->methods[i].is_static) && tc_method_answers_to(&b->methods[i], nm, nl)) {
                tc_method *me = &b->methods[i];
                if (method) *method = me;
                return method_signature(cc, d, me);
            }
        for (int i = 0; i < b->nsupers; i++) {       /* reused impl bundles / supers provide members too */
            tc_sem *s = lower_decl_type(cc, d, b->supers[i]);
            if (s->kind != TCS_NOMINAL) continue;
            tc_decl *sd = (tc_decl *)s->decl;
            tc_sem *m = nominal_member(cc, sd, nm, nl, mode, method);
            if (m) {                                 /* substitute the super's generic args (`Serializable<string>` → T=string) */
                if (sd && sd->ngenerics > 0 && s->nmembers > 0) {
                    tc_gbind sb[16]; int snb = sd->ngenerics > 16 ? 16 : sd->ngenerics;
                    for (int j = 0; j < snb; j++) {
                        sb[j].name = sd->generics[j].name; sb[j].len = sd->generics[j].namelen;
                        sb[j].type = (j < s->nmembers) ? s->members[j] : NULL;
                    }
                    m = tc_subst(cc->sem, m, sb, snb);
                }
                return m;
            }
        }
    }
    if (b->kind == TC_T_JOIN)                         /* `type E<T> = A & B<T>` — members come from the joined types */
        for (int i = 0; i < b->nlist; i++) {
            tc_sem *s = lower_decl_type(cc, d, b->list[i]);
            if (s->kind != TCS_NOMINAL) continue;
            tc_decl *sd = (tc_decl *)s->decl;
            tc_sem *m = nominal_member(cc, sd, nm, nl, mode, method);
            if (m) {
                if (sd && sd->ngenerics > 0 && s->nmembers > 0) {   /* substitute the member's own generics */
                    tc_gbind sb[16]; int snb = sd->ngenerics > 16 ? 16 : sd->ngenerics;
                    for (int j = 0; j < snb; j++) {
                        sb[j].name = sd->generics[j].name; sb[j].len = sd->generics[j].namelen;
                        sb[j].type = (j < s->nmembers) ? s->members[j] : NULL;
                    }
                    m = tc_subst(cc->sem, m, sb, snb);
                }
                return m;
            }
        }
    return NULL;
}

/* The class / interface / impl body behind a receiver type, or NULL. */
static tc_type *recv_class_body(tc_sem *recv, tc_decl **out_decl) {
    tc_sem *b = recv && recv->kind == TCS_NULLABLE ? recv->elem : recv;
    if (!b || b->kind != TCS_NOMINAL || !b->decl) return NULL;
    tc_decl *d = (tc_decl *)b->decl;
    if (d->kind != TC_D_TYPE || !d->aliased) return NULL;
    tc_type *ct = d->aliased;
    if (ct->kind != TC_T_CLASS && ct->kind != TC_T_INTERFACE && ct->kind != TC_T_IMPL) return NULL;
    if (out_decl) *out_decl = d;
    return ct;
}

/* Steps 2-5 of the spec over already-lowered candidate signatures. `minar[c]` = params without a
 * default; `sigs[c]->nmembers` = all params. Literal-BLIND: `at` are the arguments' own types (a bare
 * `5` scores as int). Returns the winner's index; TC_OVL_NONE when no candidate fits (then
 * `*first_ok` is the first arity-compatible candidate — the spec reports the argument error against
 * it — or -1 when the arity itself fits nobody); TC_OVL_AMBIGUOUS when two or more survive the chosen
 * tier, an operator's candidates (`op`) as any method's (spec 3.4.2); `*first_ok` is then the first of
 * them for an operator. */
static tc_sem *numeric_param(tc_sem *p) {
    if (p && p->kind == TCS_NULLABLE) p = p->elem;
    return p && is_num(p->kind) ? p : NULL;
}

static int literal_arg_fits(tc_expr *arg, tc_sem *p) {
    tc_sem *n = numeric_param(p);
    return n && (is_int_literal(arg) || n->kind == TCS_F32 || n->kind == TCS_F64);
}

/* Do the candidates the other arguments leave offer one unsuffixed literal argument several numeric types? */
int literal_args_ambiguous(tc_check *cc, tc_sem **sigs, const int *minar, int nc, tc_sem **at, int na) {
    tc_expr **args = cc->ovl_args;
    for (int i = 0; i < na; i++) if (tc_sem_contains_named(at[i])) return 0;
    for (int i = 0; i < na; i++) {
        if (!is_int_literal(args[i]) && !is_float_literal(args[i])) continue;
        tc_sem_kind seen = TCS_ERROR;
        for (int c = 0; c < nc; c++) {
            if (na < minar[c] || na > sigs[c]->nmembers) continue;
            int fits = 1;
            for (int j = 0; j < na && fits; j++)
                fits = is_int_literal(args[j]) || is_float_literal(args[j]) ? literal_arg_fits(args[j], sigs[c]->members[j])
                                                                            : ovl_arg_fits(cc->sem, cc->scope, at[j], sigs[c]->members[j]);
            if (!fits) continue;
            tc_sem_kind k = numeric_param(sigs[c]->members[i])->kind;
            if (seen != TCS_ERROR && seen != k) return 1;
            seen = k;
        }
    }
    return 0;
}

int pick_overload(tc_check *cc, tc_sem **sigs, const int *minar, int nc, tc_sem **at, int na, int op, int *first_ok) {
    int ok[64]; int nok = 0, first = -1;
    if (nc > 64) nc = 64;
    for (int c = 0; c < nc; c++) {                        /* arity filter (defaults make trailing params optional) */
        ok[c] = na >= minar[c] && na <= sigs[c]->nmembers;
        if (ok[c]) { nok++; if (first < 0) first = c; }
    }
    if (first_ok) *first_ok = first;
    if (nok == 0) return TC_OVL_NONE;
    if (nok == 1) return first;                           /* one survivor wins unchecked */
    if (cc->ovl_args && literal_args_ambiguous(cc, sigs, minar, nc, at, na)) cc->ovl_literal_ambiguous = 1;
    int open = 0;                                         /* an argument still typed by an unbound generic (a call inside a
                                                           * generic body): the choice is made per instantiation (codegen's
                                                           * reresolve_overload) — no ambiguity can be reported here */
    for (int i = 0; i < na; i++) if (tc_sem_contains_named(at[i]) || (at[i] && at[i]->kind == TCS_ERROR)) open = 1;   /* an argument already reported adds no second message */
    for (int tier = 0; tier < 2; tier++) {                /* exact, then assignable */
        int win = -1, nwin = 0;
        for (int c = 0; c < nc; c++) {
            if (!ok[c]) continue;
            int all = 1;
            for (int i = 0; i < na && all; i++)
                all = tier == 0 ? at[i] == sigs[c]->members[i]
                                : ovl_arg_fits(cc->sem, cc->scope, at[i], sigs[c]->members[i]);
            if (all) { if (win < 0) win = c; nwin++; }
        }
        if (nwin == 1 || (nwin > 1 && open)) return win;
        if (nwin > 1) { if (op && first_ok) *first_ok = win; return TC_OVL_AMBIGUOUS; }
    }
    return TC_OVL_NONE;
}

/* Same parameter types as an already-gathered candidate? Implementations are LAYERED — a class body
 * shadows its impls, an impl shadows the interface it extends, an earlier impl an later one (the
 * missing-`override` diagnostic lives elsewhere) — so only the first provider of a signature is a
 * candidate; the interface's own declaration of it is never a second overload. */
static int ovl_shadowed(tc_check *cc, const ovl_cand *cands, int n, const tc_sem *sig) {
    for (int c = 0; c < n; c++) {
        const tc_sem *o = cands[c].sig;
        if (o->nmembers != sig->nmembers) continue;
        int same = 1;
        for (int i = 0; i < sig->nmembers && same; i++) same = same_type_ctx(cc, o->members[i], sig->members[i]);
        if (same) return 1;
    }
    return 0;
}

static void gather_method_cands(tc_check *cc, tc_decl *d, const char *nm, int nl, ovl_cand *out, int *n, int cap, int depth, int mode) {
    if (!d || d->kind != TC_D_TYPE || !d->aliased || depth > 8) return;
    tc_type *b = d->aliased;
    if (b->kind != TC_T_CLASS && b->kind != TC_T_INTERFACE && b->kind != TC_T_IMPL) return;
    for (int i = 0; i < b->nmethods && *n < cap; i++) {
        tc_method *me = &b->methods[i];
        if (!member_category(mode, me->is_static) || !tc_method_answers_to(me, nm, nl)) continue;
        int minar = 0; for (int j = 0; j < me->nparams; j++) if (!me->params[j].def) minar++;
        tc_sem *sig = method_signature(cc, d, me);
        if (ovl_shadowed(cc, out, *n, sig)) continue;         /* the body / an earlier impl already provides this signature */
        out[*n].me = me; out[*n].owner = d; out[*n].minar = minar; out[*n].sig = sig;
        (*n)++;
    }
    for (int i = 0; i < b->nsupers && *n < cap; i++) {   /* impl bundles / super interfaces */
        tc_sem *s = lower_decl_type(cc, d, b->supers[i]);
        if (s->kind != TCS_NOMINAL || !s->decl) continue;
        tc_decl *sd = (tc_decl *)s->decl;
        if (b->kind == TC_T_CLASS && sd->kind == TC_D_TYPE && sd->aliased && sd->aliased->kind == TC_T_INTERFACE)
            continue;                                      /* a class's interfaces only DECLARE; its implementations are here or in impls */
        int before = *n;
        gather_method_cands(cc, sd, nm, nl, out, n, cap, depth + 1, mode);
        if (sd->ngenerics > 0 && s->nmembers > 0)          /* `Serializable<string>` → the super's T = string */
            for (int k = before; k < *n; k++) {
                tc_gbind sb[16]; int snb = sd->ngenerics > 16 ? 16 : sd->ngenerics;
                for (int j = 0; j < snb; j++) { sb[j].name = sd->generics[j].name; sb[j].len = sd->generics[j].namelen; sb[j].type = j < s->nmembers ? s->members[j] : NULL; }
                out[k].sig = tc_subst(cc->sem, out[k].sig, sb, snb);
            }
        for (int k = before; k < *n; k++)                  /* after substitution: drop what the body / an earlier super shadows */
            if (ovl_shadowed(cc, out, before, out[k].sig) || ovl_shadowed(cc, out + before, k - before, out[k].sig)) {
                for (int q = k; q + 1 < *n; q++) out[q] = out[q + 1];
                (*n)--; k--;
            }
    }
}

/* The signature of a `[]=` as a store with `na` arguments sees it: the written indices, then the
 * value parameter; the omitted index parameters between them take their defaults. */
static tc_sem *setter_call_sig(tc_check *cc, tc_sem *sig, int na) {
    if (!sig || sig->kind != TCS_FUNCTION || na < 2 || na > 9 || na >= sig->nmembers) return sig;
    tc_sem *pr[9]; uint8_t pm[9];
    for (int i = 0; i < na - 1; i++) { pr[i] = sig->members[i]; pm[i] = (uint8_t)tc_sem_permissions(sig, i); }
    pr[na - 1] = sig->members[sig->nmembers - 1]; pm[na - 1] = (uint8_t)tc_sem_permissions(sig, sig->nmembers - 1);
    return tc_sem_function_effects(cc->sem, pr, na, sig->elem, sig->flag, pm, -1, NULL, tc_sem_returns_new(sig));
}

/* Resolve `recv.nm(args)` among the receiver's same-name methods. `at`/`na` are the argument types
 * (NULL/0 for a unary operator: first name match). Returns the chosen method — its own signature,
 * with the receiver's type arguments and `Self` substituted, in *sig — or NULL when the receiver
 * has no method of that name. *outcome (may be NULL) receives the pick_overload result: the winner's
 * index, TC_OVL_NONE (the method returned is the fallback the argument validator reports against) or
 * TC_OVL_AMBIGUOUS. The chosen method is what codegen must NAME: with two `fn [](…)` on one class,
 * arity alone cannot tell them apart (layered interfaces_operator_overload_dispatch, clo_matrix_scalar_mul). */
/* The candidates named `nm` a receiver offers, their signatures with the receiver's type arguments and
 * `Self` put in. A join `A & B` offers every member's candidates; a signature two members both require
 * is one requirement (spec 3.1.26) and counts once. Returns the count; 0 for a receiver without a body. */
static int recv_method_cands(tc_check *cc, tc_sem *rb, const char *nm, int nl, int mode,
                             ovl_cand *cands, tc_sem **sigs, int *minar, int cap) {
    tc_sem *one[1] = { rb };
    tc_sem **members = rb->kind == TCS_JOIN ? rb->members : one;
    int nmembers = rb->kind == TCS_JOIN ? rb->nmembers : 1, nc = 0;
    for (int mi = 0; mi < nmembers; mi++) {
        tc_sem *m = members[mi];
        tc_decl *cd = NULL;
        if (!m || m->kind != TCS_NOMINAL || !recv_class_body(m, &cd)) continue;
        ovl_cand part[64]; int np = 0;
        gather_method_cands(cc, cd, nm, nl, part, &np, 64, 0, mode);
        tc_gbind binds[17]; int nb = cd->ngenerics > 16 ? 16 : cd->ngenerics;
        for (int g = 0; g < nb; g++) { binds[g].name = cd->generics[g].name; binds[g].len = cd->generics[g].namelen; binds[g].type = g < m->nmembers ? m->members[g] : NULL; }
        binds[nb].name = "Self"; binds[nb].len = 4; binds[nb].type = rb;   /* `-> Self` seen from outside: the receiver, a join as a whole (spec 3.1.26) */
        for (int c = 0; c < np && nc < cap; c++) {
            tc_sem *sig = tc_subst(cc->sem, part[c].sig, binds, nb + 1);
            if (mi > 0 && ovl_shadowed(cc, cands, nc, sig)) continue;
            cands[nc] = part[c]; cands[nc].sig = sig;
            sigs[nc] = sig; minar[nc] = part[c].minar; nc++;
        }
    }
    return nc;
}

static tc_method *resolve_method_overload_mode(tc_check *cc, tc_sem *recv, const char *nm, int nl,
                                          tc_sem **at, int na, int op, tc_sem **sig, int *outcome, int mode) {
    if (sig) *sig = NULL;
    if (outcome) *outcome = TC_OVL_NONE;
    if (!recv) return NULL;
    tc_sem *rb = recv->kind == TCS_NULLABLE ? recv->elem : recv;
    if (rb->kind != TCS_JOIN && !recv_class_body(rb, NULL)) return NULL;
    ovl_cand cands[64]; tc_sem *sigs[64]; int minar[64];
    int nc = recv_method_cands(cc, rb, nm, nl, mode, cands, sigs, minar, 64);
    if (nc == 0) return NULL;
    int setter = nl == 3 && memcmp(nm, "[]=", 3) == 0;
    if (setter && at) for (int c = 0; c < nc; c++) if (na >= minar[c]) sigs[c] = setter_call_sig(cc, sigs[c], na);
    int pick = 0, first_ok = -1;
    if (nc > 1 && at) {
        pick = pick_overload(cc, sigs, minar, nc, at, na, op, &first_ok);
        if (outcome) *outcome = pick;
        if (pick < 0) pick = first_ok >= 0 ? first_ok : 0;   /* nothing fits: report against the closest candidate */
    } else if (outcome) *outcome = 0;
    if (sig) *sig = sigs[pick];
    return cands[pick].me;
}

tc_method *resolve_method_overload(tc_check *cc, tc_sem *recv, const char *nm, int nl,
                                  tc_sem **at, int na, int op, tc_sem **sig, int *outcome) {
    return resolve_method_overload_mode(cc, recv, nm, nl, at, na, op, sig, outcome, MEMBER_ANY);
}

static int call_member_mode(tc_check *cc, tc_expr *e, int op) {
    if (op || !e || e->kind != TC_E_CALL || !e->a || e->a->kind != TC_E_MEMBER) return MEMBER_ANY;
    const tc_method *method = (const tc_method *)e->a->rmethod;
    if (method) return method->is_static ? MEMBER_TYPE : MEMBER_INSTANCE;
    return member_type_receiver(cc, e->a->a) ? MEMBER_TYPE : MEMBER_INSTANCE;
}

static int method_args_fit(tc_check *cc, tc_expr *call, tc_method *me, tc_sem *sig, tc_sem **at, int na) {
    int minar = 0;
    for (int i = 0; i < me->nparams; i++) if (!me->params[i].def) minar++;
    if (!sig || na < minar || na > sig->nmembers) return 0;
    for (int i = 0; i < na; i++) {
        if (ovl_arg_fits(cc->sem, cc->scope, at[i], sig->members[i])) continue;
        tc_check probe = *cc;
        probe.diags = NULL; probe.ndiags = 0; probe.diag_cap = 0; probe.last_diag = NULL;
        probe.errors = 0; probe.warnings = 0;
        int fits = arg_fits(&probe, call && i < call->nlist ? call->list[i] : NULL, at[i], sig, i);
        free(probe.diags); /* Only diagnostics belong to the probe; checker state remains borrowed. */
        if (!fits) return 0;
    }
    return 1;
}

/* The signatures of the methods named `nm` a call `e` on `recv` chooses among; returns the count. */
int method_overload_sigs(tc_check *cc, tc_expr *e, tc_sem *recv, const char *nm, int nl, tc_sem **sigs, int *minar, int cap) {
    if (!recv) return 0;
    tc_sem *rb = recv->kind == TCS_NULLABLE ? recv->elem : recv;
    if (rb->kind != TCS_JOIN && !recv_class_body(rb, NULL)) return 0;
    ovl_cand cands[64];
    return recv_method_cands(cc, rb, nm, nl, call_member_mode(cc, e, 0), cands, sigs, minar, cap > 64 ? 64 : cap);
}

int method_is_overloaded(tc_check *cc, tc_expr *e, tc_sem *recv, const char *nm, int nl) {
    if (!recv) return 0;
    tc_sem *rb = recv->kind == TCS_NULLABLE ? recv->elem : recv;
    if (rb->kind != TCS_JOIN && !recv_class_body(rb, NULL)) return 0;
    ovl_cand cands[64]; tc_sem *sigs[64]; int minar[64];
    return recv_method_cands(cc, rb, nm, nl, call_member_mode(cc, e, 0), cands, sigs, minar, 64) > 1;
}

/* `recv.nm(args)` where an argument mentions a type parameter of the body being checked: when the
 * receiver has more than one `nm`, the pick is settled per instantiation, and the call is valid
 * when every type the bound admits reaches some overload (overload_covers_params). Returns 0 when
 * the receiver has at most one `nm` (the ordinary argument check applies), 1 otherwise, after
 * reporting TCE09047 at `e` if some admitted type has no overload. */
int method_overloads_cover(tc_check *cc, tc_expr *e, tc_sem *recv, const char *nm, int nl, tc_sem **at, int na) {
    int mode = call_member_mode(cc, e, 0);
    if (!recv) return 0;
    tc_sem *rb = recv->kind == TCS_NULLABLE ? recv->elem : recv;
    if (rb->kind != TCS_JOIN && !recv_class_body(rb, NULL)) return 0;
    ovl_cand cands[64]; tc_sem *sigs[64]; int minar[64], gen[64];
    int nc = recv_method_cands(cc, rb, nm, nl, mode, cands, sigs, minar, 64);
    if (nc <= 1) return 0;
    for (int c = 0; c < nc; c++) gen[c] = cands[c].me->ngenerics > 0;
    tc_sem *miss = NULL, *param = NULL;
    if (!overload_covers_params(cc, sigs, minar, gen, nc, at, na, &miss, &param))
        report_uncovered(cc, e, nm, nl, miss, param);
    return 1;
}

/* An operator (`[]`, `[]=`, `()`) on a class value whose arguments mention a type parameter of the body
 * being checked: when the receiver has more than one such operator, the pick is settled per
 * instantiation and method_overloads_cover judges the call (TCE09047 at `e` for an admitted type no
 * overload accepts). Returns 1 then, and the caller does not judge the arguments again; 0 otherwise. */
int operator_overloads_open(tc_check *cc, tc_expr *e, tc_sem *recv, const char *nm, int nl, tc_sem **at, int na) {
    int open = 0;
    for (int i = 0; i < na && !open; i++) open = scope_param_in(cc, at[i], 0) != NULL;
    return open && method_overloads_cover(cc, e, recv, nm, nl, at, na);
}

/* Does this receiver hide its concrete class: an interface value, or a type parameter whose bound is
 * (or joins) an interface? A class, impl or struct receiver is known concretely. */
static int receiver_hides_class(tc_check *cc, tc_sem *recv, int depth) {
    if (!recv || depth > 8) return 0;
    tc_sem *rb = recv->kind == TCS_NULLABLE ? recv->elem : recv;
    if (rb->kind == TCS_NAMED) return receiver_hides_class(cc, generic_constraint(cc, rb), depth + 1);
    if (rb->kind == TCS_JOIN || rb->kind == TCS_UNION) {
        for (int i = 0; i < rb->nmembers; i++) if (receiver_hides_class(cc, rb->members[i], depth + 1)) return 1;
        return 0;
    }
    if (rb->kind != TCS_NOMINAL || !rb->decl) return 0;
    const tc_decl *d = (const tc_decl *)rb->decl;
    return d->kind == TC_D_TYPE && d->aliased && d->aliased->kind == TC_T_INTERFACE;
}

/* The member of a join `A & B` that declares method `nm` (the first that does), so a call on a
 * join receiver resolves like a call on that interface. The join itself when none does. */
tc_sem *join_member_declaring(tc_check *cc, tc_sem *join, const char *nm, int nl) {
    if (!join || join->kind != TCS_JOIN) return join;
    for (int i = 0; i < join->nmembers; i++) {
        tc_sem *m = join->members[i];
        if (!m || m->kind != TCS_NOMINAL) continue;
        tc_sem *mt = member_type(cc, NULL, m, nm, nl);
        if (mt && mt->kind == TCS_FUNCTION) return m;
    }
    return join;
}

/* The receiver a method call on `recv` resolves against: a type parameter through its bound (a join
 * stays whole: its members' overloads are one set), a nullable through its base (kept nullable). The
 * receiver itself when none of these apply. What hides the class is judged on the ORIGINAL receiver. */
tc_sem *call_receiver(tc_check *cc, tc_sem *recv, const char *nm, int nl) {
    if (!recv) return recv;
    int nul = recv->kind == TCS_NULLABLE;
    tc_sem *rb = nul ? recv->elem : recv;
    if (rb->kind == TCS_NAMED) {
        tc_sem *bound = generic_constraint(cc, rb);
        if (bound && (bound->kind == TCS_NOMINAL || bound->kind == TCS_JOIN)) rb = bound;
        else if (bound && bound->kind == TCS_UNION && nl > 0 && (isalpha((unsigned char)nm[0]) || nm[0] == '_'))   /* `T: A | B`: every alternative declares the method alike; the first resolves it (operators keep their union rules) */
            for (int i = 0; i < bound->nmembers; i++) {
                tc_sem *m = bound->members[i];
                if (m && m->kind == TCS_NOMINAL && resolve_recv_method(m, nm, nl)) { rb = m; break; }
            }
    }
    if (rb == (nul ? recv->elem : recv)) return recv;
    return nul ? tc_sem_nullable(cc->sem, rb) : rb;
}

/* The same for an operator: a join resolves through the member that declares `nm`. */
tc_sem *bound_receiver(tc_check *cc, tc_sem *recv, const char *nm, int nl) {
    tc_sem *r = call_receiver(cc, recv, nm, nl);
    if (!r) return r;
    int nul = r->kind == TCS_NULLABLE;
    tc_sem *rb = nul ? r->elem : r;
    if (rb->kind != TCS_JOIN) return r;
    rb = join_member_declaring(cc, rb, nm, nl);
    return nul ? tc_sem_nullable(cc->sem, rb) : rb;
}

/* An operator (`+`, `()`, `[]`, `-`, `++`, …) on a value of the type parameter `recv` whose bound is a
 * union of classes and interfaces (spec 2.6.4: every member must support it). Each alternative picks
 * its overload for the operands, a right operand of the parameter's type read as that alternative;
 * the parameters must agree across the alternatives (`Self` and the alternative itself read as the
 * parameter), and the results join (`join_types`). Returns NULL when `recv` is not such a parameter,
 * or when `optional` is set and no alternative declares the operator (`==`, `!` and `#` then keep
 * their built-in meaning); else the first alternative's signature with the joined result, its method
 * stamped on `e` for codegen, or the error type after TCE09032 naming the alternative. */
tc_sem *union_bound_operator(tc_check *cc, tc_expr *e, tc_sem *recv, const char *nm, int nl,
                             tc_expr **args, tc_sem **at, int na, int optional) {
    tc_sem *rb = recv && recv->kind == TCS_NULLABLE ? recv->elem : recv;
    if (!rb || rb->kind != TCS_NAMED || !scope_param_in(cc, rb, 0)) return NULL;
    tc_sem *bound = generic_constraint(cc, rb);
    if (!bound || bound->kind != TCS_UNION || bound->nmembers == 0 || bound->nmembers > 16 || na > 8) return NULL;
    int declared = 0;
    for (int i = 0; i < bound->nmembers; i++) {
        tc_decl *d = NULL;
        if (!recv_class_body(bound->members[i], &d) || bound->members[i]->kind != TCS_NOMINAL) return NULL;
        if (nominal_has_method(cc, d, nm, nl, 0)) declared = 1;
    }
    if (optional && !declared) return NULL;
    tc_sem *first = NULL, *res = NULL, *res_alt = NULL, *contracts = NULL; tc_method *fme = NULL;
    unsigned char *unused = NULL;
    for (int i = 0; i < bound->nmembers; i++) {
        tc_sem *alt = bound->members[i];
        tc_gbind tb; tb.name = rb->name; tb.len = rb->namelen; tb.type = alt;
        tc_sem *aat[8];
        for (int k = 0; k < na; k++) aat[k] = tc_subst(cc->sem, at[k], &tb, 1);
        tc_sem *sig = NULL; int outcome = TC_OVL_NONE;
        tc_expr **saved_args = cc->ovl_args;
        cc->ovl_args = NULL;
        tc_method *me = resolve_method_overload(cc, alt, nm, nl, aat, na, 1, &sig, &outcome);
        cc->ovl_args = saved_args;
        if (outcome == TC_OVL_AMBIGUOUS && e)
            diag(cc, e, TC_RULE_CALL_AMBIGUOUS, "ambiguous call: more than one '%.*s' of '%.*s' accepts these operands", nl, nm, alt->namelen, alt->name);
        int fits = me && sig && sig->kind == TCS_FUNCTION && sig->nmembers == na, has = fits || (me && na > 0);
        if (fits && self_call_hidden(cc, e, recv, me)) return P(cc, TCS_ERROR);
        for (int k = 0; fits && k < na; k++)
            fits = args && args[k] ? arg_fits(cc, args[k], aat[k], sig, k) : tc_sem_assignable(cc->sem, aat[k], arg_receiver(cc, aat[k], sig, k));
        if (!fits) {
            if (e) diag(cc, e, TC_RULE_CALL_NO_OVERLOAD_FOR_MEMBER, has ? "operator '%.*s' of '%.*s', an alternative of the bound of '%.*s', does not accept these operands"
                                                  : "operator '%.*s' is not defined by '%.*s', an alternative of the bound of '%.*s'",
                        nl, nm, alt->namelen, alt->name, rb->namelen, rb->name);
            return P(cc, TCS_ERROR);
        }
        if (me->ngenerics > 0) {
            if (e) diag(cc, e, TC_RULE_CALL_NO_OVERLOAD_FOR_MEMBER, "operator '%.*s' of '%.*s' has its own type parameters: it is not called through the union bound of '%.*s'",
                        nl, nm, alt->namelen, alt->name, rb->namelen, rb->name);
            return P(cc, TCS_ERROR);
        }
        tc_sem *pr[8];
        for (int k = 0; k < na; k++) pr[k] = sig->members[k] == alt ? rb : sig->members[k];
        tc_sem *r = sig->elem;
        if (r == alt) r = rb;
        else if (r && r->kind == TCS_NULLABLE && r->elem == alt) r = tc_sem_nullable(cc->sem, rb);
        tc_sem *ps = tc_sem_function_rebuild(cc->sem, sig, pr, r, sig->flag);
        tc_sem *claim = tc_sem_guard_type(ps), *normalized_claim = claim;
        if (claim == alt) normalized_claim = rb;
        else if (claim && claim->kind == TCS_NULLABLE && claim->elem == alt)
            normalized_claim = tc_sem_nullable(cc->sem, rb);
        if (normalized_claim != claim) {
            uint8_t permissions[8];
            for (int k = 0; k < na; k++) permissions[k] = (uint8_t)tc_sem_permissions(ps, k);
            ps = tc_sem_function_effects(cc->sem, pr, na, r, ps->flag, permissions,
                                           tc_sem_guard_param(ps), normalized_claim, tc_sem_returns_new(ps));
        }
        /* Merge permissions and guard claims independently of the existing result join. */
        tc_sem *projection = tc_sem_function_rebuild(cc->sem, ps, pr, P(cc, TCS_BOOL), ps->flag);
        if (!first) {
            first = ps; res = r; res_alt = alt; fme = me; contracts = projection;
            continue;
        }
        if (first->flag != ps->flag) {
            if (e) diag(cc, e, TC_RULE_CALL_NO_OVERLOAD_FOR_MEMBER, "operator '%.*s' has incompatible function kinds across the bound of '%.*s'",
                        nl, nm, rb->namelen, rb->name);
            return P(cc, TCS_ERROR);
        }
        for (int k = 0; k < na; k++)
            if (first->members[k] != ps->members[k]) {
                if (e) diag(cc, e, TC_RULE_CALL_NO_OVERLOAD_FOR_MEMBER, "operator '%.*s' takes different operands in '%.*s' and '%.*s', alternatives of the bound of '%.*s'",
                            nl, nm, res_alt->namelen, res_alt->name, alt->namelen, alt->name, rb->namelen, rb->name);
                return P(cc, TCS_ERROR);
            }
        tc_sem *j = join_more_types(cc, res, r, &unused, NULL);
        if (!j || j->kind == TCS_ERROR) {
            if (e) diag(cc, e, TC_RULE_CALL_NO_OVERLOAD_FOR_MEMBER, "operator '%.*s' gives incompatible results in '%.*s' and '%.*s', alternatives of the bound of '%.*s'",
                        nl, nm, res_alt->namelen, res_alt->name, alt->namelen, alt->name, rb->namelen, rb->name);
            return P(cc, TCS_ERROR);
        }
        contracts = tc_sem_common(cc->sem, contracts, projection);
        if (!contracts || contracts->kind != TCS_FUNCTION) {
            if (e) diag(cc, e, TC_RULE_CALL_NO_OVERLOAD_FOR_MEMBER, "operator '%.*s' has incompatible parameter contracts across the bound of '%.*s'",
                        nl, nm, rb->namelen, rb->name);
            return P(cc, TCS_ERROR);
        }
        res = j;
    }
    if (e) e->rmethod = fme;
    return tc_sem_function_rebuild(cc->sem, contracts, first->members, res, first->flag);
}

/* A call to a method whose parameters mention `Self` needs the receiver's concrete class (spec
 * 3.1.19): through an interface value that class is hidden, and no argument can prove it. Reports
 * TCE30012 at `e` and returns 1; 0 when the call is fine. */
int self_call_hidden(tc_check *cc, tc_expr *e, tc_sem *recv, tc_method *me) {
    if (!me || !receiver_hides_class(cc, recv, 0)) return 0;
    int needs = 0;
    for (int j = 0; j < me->nparams && !needs; j++) needs = find_self_type(me->params[j].type, 0) != NULL;
    if (needs) {
        if (e) diag(cc, e, TC_RULE_INTERFACE_SELF_CALL, "'%.*s' takes a Self parameter: the receiver's concrete class is hidden behind the interface - narrow it with 'is' first",
                    me->namelen, me->name);
        if (e) cc->self_hidden_call = e;
        return 1;
    }
    /* a result of `Self` or `Self?` is seen through the interface; Self inside a container (an array,
     * a generic instance, a struct field) would make an array of the hidden class a writable array
     * of the interface — invariance has no view for that */
    tc_type *rt = me->ret;
    if (rt && rt->kind == TC_T_NULLABLE) rt = rt->of;
    int bare_self = rt && rt->kind == TC_T_NAME && rt->namelen == 4 && memcmp(rt->name, "Self", 4) == 0 && rt->ngargs == 0;
    if (!bare_self && find_self_type(me->ret, 0)) {
        if (e) diag(cc, e, TC_RULE_TYPE_MISMATCH, "'%.*s' returns Self inside a container: through the interface no compatible view of the hidden class's value exists - narrow the receiver with 'is' first",
                    me->namelen, me->name);
        return 1;
    }
    return 0;
}

/* Does `t` name one of the method's own type parameters? Such a parameter is judged once the
 * call's type arguments are bound (`generic_recheck_args`), never against the raw name. */
int mentions_method_generic(tc_sem *t, const tc_method *me) {
    for (int g = 0; me && g < me->ngenerics; g++)
        if (sem_mentions_named(t, me->generics[g].name, me->generics[g].namelen, 0)) return 1;
    return 0;
}

tc_sem *resolve_method_call(tc_check *cc, tc_expr *e, tc_sem *recv, const char *nm, int nl,
                                   tc_expr **args, tc_sem **at, int na, int op) {
    tc_sem *sig = NULL; int outcome = TC_OVL_NONE;
    int mode = call_member_mode(cc, e, op);
    tc_expr **saved_args = cc->ovl_args;
    if (args) cc->ovl_args = args;
    cc->ovl_literal_ambiguous = 0;
    tc_method *me = resolve_method_overload_mode(cc, recv, nm, nl, at, na, op, &sig, &outcome, mode);
    cc->ovl_args = saved_args;
    if (!me || !sig) return NULL;
    if (me->is_local && nl == 4 && !memcmp(nm, "init", 4) && e && e->kind == TC_E_NEW &&
        !(cc->this_type && ((tc_sem *)cc->this_type)->decl == recv->decl))
        diag(cc, e, TC_RULE_CLASS_LOCAL_MEMBER, "cannot access local method 'init' from outside the class");
    if (cc->ovl_literal_ambiguous && e)
        diag(cc, e, TC_RULE_LITERAL_AMBIGUOUS, "a literal argument of '%.*s' could take more than one numeric type - give it a suffix", nl, nm);
    if (mode != MEMBER_ANY && at && !method_args_fit(cc, e, me, sig, at, na)) {
        tc_sem *other_sig = NULL;
        int other_mode = mode == MEMBER_TYPE ? MEMBER_INSTANCE : MEMBER_TYPE;
        tc_method *other = resolve_method_overload_mode(cc, recv, nm, nl, at, na, op, &other_sig, NULL, other_mode);
        if (other && method_args_fit(cc, e, other, other_sig, at, na)) {
            diag(cc, e, mode == MEMBER_TYPE ? TC_RULE_MEMBER_INSTANCE_THROUGH_TYPE : TC_RULE_MEMBER_STATIC_THROUGH_VALUE,
                 "'%.*s' overload requires %s receiver", nl, nm, mode == MEMBER_TYPE ? "an instance" : "a type");
            return P(cc, TCS_ERROR);
        }
    }
    if (outcome == TC_OVL_AMBIGUOUS && e)
        diag(cc, e, TC_RULE_CALL_AMBIGUOUS, "ambiguous call: more than one '%.*s' overload accepts these argument types", nl, nm);
    if (e) e->rmethod = me;
    int minar = 0;
    int init_call = nl == 4 && memcmp(nm, "init", 4) == 0;
    for (int j = 0; j < me->nparams; j++) if (!me->params[j].def) minar++;
    if (e && !init_call && e->rest_k >= 0 &&     /* `new C(args)` reports its own count; a rest group that did not fit was reported */
        (na < minar || na > sig->nmembers)) {
        tc_rule count_rule = op && nm[0] == '[' ? TC_RULE_INDEX_TOO_MANY : TC_RULE_CALL_ARGUMENT_COUNT;   /* an index operator takes its declared index count */
        if (outcome == TC_OVL_NONE)
            diag(cc, e, count_rule, "no '%.*s' overload accepts %d argument(s)", nl, nm, na);
        else if (minar != sig->nmembers)
            diag(cc, e, count_rule, "'%.*s' call argument count mismatch: expected %d to %d, got %d", nl, nm, minar, sig->nmembers, na);
        else
            diag(cc, e, count_rule, "'%.*s' call argument count mismatch: expected %d, got %d", nl, nm, sig->nmembers, na);
    }
    if (self_call_hidden(cc, e, recv, me)) return sig;      /* reported; the arguments cannot be judged against a hidden Self */
    if (args)
        for (int i = 0; i < na && i < sig->nmembers; i++) {
            int own = me->ngenerics > 0 && mentions_method_generic(sig->members[i], me);
            if (!(!init_call && own && sem_has_channel(sig->members[i])) &&
                !(own ? tc_sem_assignable(cc->sem, generic_witness(cc, sig->members[i], at[i]), arg_receiver(cc, at[i], sig, i))
                      : arg_fits(cc, args[i], at[i], sig, i)))
                diag(cc, e, arg_code(cc, args ? args[i] : NULL, at[i], sig, i, recv, outcome != TC_OVL_NONE || !method_is_overloaded(cc, e, recv, nm, nl) ? TC_RULE_TYPE_MISMATCH :
                     cc->concrete_instance ? TC_RULE_CALL_NO_OVERLOAD_FOR_MEMBER : TC_RULE_CALL_NO_MATCHING_OVERLOAD),
                     "argument %d not assignable to the parameter type", i + 1);
        }
    return sig;
}

/* A stored narrowed variant: `let r = x as? V.Ctor; r!.f`. The declared type is the whole variant, but flow
 * proves this reference holds ONE constructor, so the member resolves against that constructor's payload.
 * Returns 1 (with the member type in *rp) when the receiver is such a reference and the name is one of that
 * constructor's fields; 0 to fall through to the ordinary lookup. */
static int member_of_narrowed_variant(tc_check *cc, tc_expr *e, tc_sem *base, const char *nm, int nl, tc_sem **rp) {
    if (e && base->kind == TCS_NOMINAL && base->decl && cc->scope) {   /* stored narrowed variant: `let r = x as? V.Ctor; r!.f` */
        tc_expr *rcv = e->a && e->a->kind == TC_E_DENULL ? e->a->a : e->a;
        tc_decl *vd = (tc_decl *)base->decl;
        /* The ctor this receiver is known to hold: either a narrowed IDENT (`let r = x as? V.C; r.f`)
         * or an INLINE narrowing cast (`(x as! V.C).f`). The inline form used to fall through with
         * no ctor, so the field type came back generic — a string field then compared as a raw
         * POINTER instead of by content. */
        const char *kc = NULL; int kcl = 0;
        if (rcv && rcv->kind == TC_E_IDENT) {
            const ctor_fact *cf = flow_ctor_at(cc, rcv);   /* `let r = x as? V.C; r.f` or `if x is V.C { x.f }` */
            if (cf) { kc = cf->name; kcl = cf->len; }
        } else if (rcv && rcv->kind == TC_E_CAST && rcv->type && rcv->type->kind == TC_T_NAME &&
                   rcv->cast_op == TC_CAST_AS_QUESTION) {
            const char *cn = rcv->type->name; int cl = rcv->type->namelen, dot = -1;
            for (int q = cl - 1; q >= 0; q--) if (cn[q] == '.') { dot = q; break; }
            if (dot >= 0) { kc = cn + dot + 1; kcl = cl - dot - 1; }   /* `V.Ctor` → `Ctor` */
        }
        /* ...or the receiver's STATIC type is already the constructor — `fn f() -> Result.Ok<…>`
         * needs no narrowing at the use site, because the tag is in the type. */
        if (!kc && base->ctor) { kc = base->ctor; kcl = base->ctorlen; }
        if (rcv && kc && vd->kind == TC_D_TYPE && vd->aliased && vd->aliased->kind == TC_T_VARIANT) {
            tc_type *vt = vd->aliased;
            for (int c = 0; c < vt->nctors; c++) {
                if (vt->ctors[c].namelen != kcl ||
                    memcmp(vt->ctors[c].name, kc, (size_t)kcl) != 0) continue;
                for (int j2 = 0; j2 < vt->ctors[c].nparams; j2++)
                    if (vt->ctors[c].params[j2].namelen == nl && memcmp(vt->ctors[c].params[j2].name, nm, (size_t)nl) == 0) {
                        e->nctor = kc; e->nctorlen = kcl;   /* stamp for codegen */
                        if (!vt->ctors[c].params[j2].type) { *rp = P(cc, TCS_ANY); return 1; }
                        tc_sem *pt = lower_decl_type(cc, vd, vt->ctors[c].params[j2].type);
                        /* SUBSTITUTE the variant's type arguments. `Box<T>.Ok(value: T)` read
                         * through a `Box<Inner>` receiver must yield `Inner`, not the raw `T`.
                         * Without this the payload typed as an unsubstituted generic, and
                         * codegen then lowered `v is Inner.Some` with NO tag comparison at all
                         * — an unconditional jump past the true branch, so every `is` on the
                         * payload was silently false. */
                        if (base->nmembers > 0 && vd->ngenerics > 0) {
                            tc_gbind gb[16]; int gn = vd->ngenerics > 16 ? 16 : vd->ngenerics;
                            for (int g = 0; g < gn; g++) {
                                gb[g].name = vd->generics[g].name; gb[g].len = vd->generics[g].namelen;
                                gb[g].type = g < base->nmembers ? base->members[g] : NULL;
                            }
                            pt = tc_subst(cc->sem, pt, gb, gn);
                        }
                        { *rp = pt; return 1; }
                    }
                break;
            }
        }
    }
    return 0;
}

/* `inst_recv` = the receiver is an instance VALUE (not the class name). A `static` attr is
 * reached only as `C.x`, so through an instance it must not shadow a same-named instance
 * method gained from an impl bundle. */
static tc_sem *union_alt_member(tc_check *cc, tc_sem *alt, tc_sem *base, const char *nm, int nl, int mode, tc_method **method);
static tc_sem *member_type_at(tc_check *cc, tc_expr *e, tc_sem *base, const char *nm, int nl, int mode, tc_method **method);

static tc_sem *member_type_r(tc_check *cc, tc_expr *e, tc_sem *base, const char *nm, int nl, int mode, tc_method **method) {
    return read_through(cc, base, member_type_at(cc, e, base, nm, nl, mode, method));
}

static tc_sem *member_type_at(tc_check *cc, tc_expr *e, tc_sem *base, const char *nm, int nl, int mode, tc_method **method) {
    if (base->kind == TCS_NULLABLE) base = base->elem;     /* `?.` resolves on the base */
    { tc_sem *hit; if (member_of_narrowed_variant(cc, e, base, nm, nl, &hit)) return hit; }
    if (base->kind == TCS_ARRAY) {                         /* the closed array surface, from builtins/array.tc */
        tc_sem *m = builtin_proto_member(cc, "array", 5, nm, nl, read_through(cc, base, base->elem));
        if (m) return mode == MEMBER_TYPE ? P(cc, TCS_ANY) : m;
        if (e) diag_general(cc, e->line, e->col, TC_RULE_MEMBER_UNKNOWN, "member '%.*s' not found", nl, nm);   /* e==NULL: capability probe (e.g. getIterator) — no diag */   /* unknown builtin: hard error, never a silent any */
        return P(cc, TCS_ERROR);
    }
    if (is_string_sem(base)) {                             /* the closed string surface, from builtins/string.tc */
        tc_sem *m = builtin_proto_member(cc, "string", 6, nm, nl, NULL);
        if (m) return mode == MEMBER_TYPE ? P(cc, TCS_ANY) : m;
        if (e) diag_general(cc, e->line, e->col, TC_RULE_MEMBER_UNKNOWN, "member '%.*s' not found", nl, nm);   /* e==NULL: capability probe (e.g. getIterator) — no diag */
        return P(cc, TCS_ERROR);
    }
    { tc_sem *ct = generic_constraint(cc, base);          /* a generic parameter: its members are its constraint's */
      if (ct && ct->kind != TCS_UNION && ct->kind != TCS_NAMED) return member_type_r(cc, e, ct, nm, nl, mode, method);
      if (ct && ct->kind == TCS_UNION) {                   /* `T: A | B`: the member every alternative declares, with one signature */
          tc_sem *agreed = NULL; tc_method *any_method = NULL; int missing = 0, differ = 0;
          for (int i = 0; i < ct->nmembers; i++) {
              tc_method *alternative_method = NULL;
              tc_sem *m = union_alt_member(cc, ct->members[i], base, nm, nl, mode, &alternative_method);
              if (alternative_method) any_method = alternative_method;
              if (!m || m->kind == TCS_ERROR || m->kind == TCS_ANY) { missing = 1; break; }   /* a quiet probe answers any for an absent member */
              if (!agreed) agreed = m; else if (m != agreed) differ = 1;
          }
          if (missing || differ || !agreed) {
              if (e) diag(cc, e, TC_RULE_CALL_NO_OVERLOAD_FOR_MEMBER, missing ? "member '%.*s' is not declared by every alternative of the bound of '%.*s'"
                                                      : "member '%.*s' has different signatures across the alternatives of the bound of '%.*s'",
                          nl, nm, base->namelen, base->name);
              return P(cc, TCS_ERROR);
          }
          if (method) *method = any_method;
          return agreed;
      } }
    if (base->kind == TCS_JOIN) {                          /* `A & B`: the member from whichever side has it */
        for (int i = 0; i < base->nmembers; i++) {
            tc_sem *m = member_type_r(cc, NULL, base->members[i], nm, nl, mode, NULL);   /* probe each side quietly */
            if (m->kind != TCS_ANY && m->kind != TCS_ERROR) return e ? member_type_r(cc, e, base->members[i], nm, nl, mode, method) : m;
        }
        if (!e) return P(cc, TCS_ANY);
        diag_general(cc, e->line, e->col, TC_RULE_MEMBER_UNKNOWN, "member '%.*s' not found", nl, nm);
        return P(cc, TCS_ERROR);
    }
    if (base->kind == TCS_NOMINAL && base->decl == &tc_b_coroutine) {   /* the closed coroutine surface, from builtins/coroutine.tc */
        tc_sem *m = builtin_proto_member(cc, "coro", 4, nm, nl, NULL);
        if (m) return mode == MEMBER_TYPE ? P(cc, TCS_ANY) : m;
        if (e) diag_general(cc, e->line, e->col, TC_RULE_MEMBER_UNKNOWN, "member '%.*s' not found", nl, nm);   /* e==NULL: capability probe (e.g. getIterator) — no diag */
        return P(cc, TCS_ERROR);
    }
    if (base->kind == TCS_NOMINAL && (base->decl == &tc_b_channel || base->decl == &tc_b_sender || base->decl == &tc_b_receiver ||
                                      base->decl == &tc_b_process || base->decl == &tc_b_inbox)) {   /* the closed concurrency surfaces, from builtins/concurrency.tc */
        const char *pn = base->decl == &tc_b_channel ? "channel"
                       : base->decl == &tc_b_sender  ? "sender"
                       : base->decl == &tc_b_receiver ? "receiver"
                       : base->decl == &tc_b_inbox   ? "inbox" : "process";
        tc_sem *el = base->nmembers > 0 ? base->members[0] : P(cc, TCS_ANY);
        tc_sem *m = builtin_proto_member(cc, pn, (int)strlen(pn), nm, nl, el);
        if (m) return mode == MEMBER_TYPE ? P(cc, TCS_ANY) : m;
        if (e) diag_general(cc, e->line, e->col, TC_RULE_MEMBER_UNKNOWN, "member '%.*s' not found", nl, nm);   /* e==NULL: capability probe (e.g. getIterator) — no diag */
        return P(cc, TCS_ERROR);
    }
    if (base->kind == TCS_STRUCT) {
        if (mode == MEMBER_TYPE) return P(cc, TCS_ANY);
        for (int i = 0; i < base->nmembers; i++)
            if (name_eq(base->fnames[i], base->fnamelens[i], nm, nl)) return base->members[i];
        if (base->name && base->namelen) {           /* a named struct: try `prototype <name> { … }` methods */
            tc_sem *m = proto_method(cc, base, nm, nl);
            if (m) {
                if (method) *method = proto_method_decl(cc, base, nm, nl, -1);
                return m;
            }
        }
        if (e) diag_general(cc, e->line, e->col, TC_RULE_MEMBER_UNKNOWN, "member '%.*s' not found", nl, nm);   /* e==NULL: capability probe — no diag */
        return P(cc, TCS_ERROR);
    }
    if (base->kind == TCS_NOMINAL) {
        tc_decl *bd = (tc_decl *)base->decl;
        if (sem_opaque_kind(base)) {
            if (e) diag(cc, e, TC_RULE_MEMBER_UNKNOWN, "opaque type '%.*s' has no member '%.*s': a handle exposes nothing", bd->namelen, bd->name, nl, nm);
            return P(cc, TCS_ERROR);
        }
        if (bd && bd->kind == TC_D_TYPE && bd->aliased && bd->aliased->kind == TC_T_ENUM) {
            for (int i = 0; i < bd->aliased->necases; i++)   /* `Status.Ok` IS a Status value (was `any` → struct-slot segv) */
                if (name_eq(bd->aliased->ecases[i].name, bd->aliased->ecases[i].namelen, nm, nl)) return base;
        }
        tc_sem *m = nominal_member(cc, bd, nm, nl, mode, method);
        if (!m && bd && bd->kind == TC_D_TYPE && mode != MEMBER_TYPE) {
            m = proto_method(cc, base, nm, nl);
            if (m && method) *method = proto_method_decl(cc, base, nm, nl, -1);
        }
        if (m) {
            if (bd->ngenerics > 0 && base->nmembers > 0) { /* substitute the type's generics from receiver args */
                tc_gbind binds[16]; int nb = bd->ngenerics > 16 ? 16 : bd->ngenerics;
                for (int i = 0; i < nb; i++) {
                    binds[i].name = bd->generics[i].name; binds[i].len = bd->generics[i].namelen;
                    binds[i].type = (i < base->nmembers) ? base->members[i] : NULL;
                }
                m = tc_subst(cc->sem, m, binds, nb);
            }
            {   /* `-> Self` in a member resolved OUTSIDE the class scope lowers to a NAMED
                 * placeholder — late-bind it to the RECEIVER here (a Self-typed value
                 * use read field offset 255 / segfaulted). */
                tc_gbind sb; sb.name = "Self"; sb.len = 4; sb.type = base;
                m = tc_subst(cc->sem, m, &sb, 1);
            }
            return m;
        }
        if (bd && bd->kind == TC_D_TYPE && bd->aliased && bd->aliased->kind == TC_T_ENUM) {
            if (e) diag(cc, e, TC_RULE_MEMBER_UNKNOWN, "enum '%.*s' has no member '%.*s'", bd->namelen, bd->name, nl, nm);
            return P(cc, TCS_ERROR);
        }
        if (sem_is_value_struct(base) && mode != MEMBER_TYPE) {                  /* a generic struct: its fields are known */
            if (e) diag_general(cc, e->line, e->col, TC_RULE_MEMBER_UNKNOWN, "member '%.*s' not found", nl, nm);
            return P(cc, TCS_ERROR);
        }
    }
    if (is_num(base->kind) || base->kind == TCS_BOOL) {   /* a number or a bool has no members */
        if (e) diag(cc, e, TC_RULE_MEMBER_UNKNOWN, "member '%.*s' not found: a value of a primitive type has no members", nl, nm);
        return P(cc, TCS_ERROR);
    }
    return P(cc, TCS_ANY);       /* unknown base (operator overloads, builtins) → any */
}

/* Do two class decls share at least one structurally-compatible method (same name, same
 * arity, equal param + return types)? Used to decide whether an array of distinct classes
 * has a non-empty structural LUB; an empty intersection is a hard error. */
tc_sem *member_type(tc_check *cc, tc_expr *e, tc_sem *base, const char *nm, int nl) {
    return member_type_r(cc, e, base, nm, nl, MEMBER_ANY, NULL);
}

tc_sem *member_method(tc_check *cc, tc_sem *base, const char *nm, int nl, tc_method **method) {
    return member_type_r(cc, NULL, base, nm, nl, MEMBER_ANY, method);
}

/* The class/interface method a `recv.name(...)` call resolves to, or NULL. Own methods only —
 * generic methods cannot be overloaded (TCE05005/065/067), so the first name match IS the method.
 * Methods reused from an impl bundle are not returned: a bundle's GENERIC method is not
 * supported (the reference does not instantiate them either), and codegen refuses it loudly. */
tc_method *resolve_recv_method(tc_sem *recv, const char *nm, int nl) {
    if (!recv || !nm) return NULL;
    tc_sem *b = recv->kind == TCS_NULLABLE ? recv->elem : recv;
    if (b->kind != TCS_NOMINAL || !b->decl) return NULL;
    tc_decl *d = (tc_decl *)b->decl;
    if (d->kind != TC_D_TYPE || !d->aliased) return NULL;
    tc_type *ct = d->aliased;
    if (ct->kind != TC_T_CLASS && ct->kind != TC_T_INTERFACE) return NULL;
    for (int i = 0; i < ct->nmethods; i++)
        if (tc_method_answers_to(&ct->methods[i], nm, nl)) return &ct->methods[i];
    return NULL;
}

/* Does the class/interface decl (or a super/impl bundle) declare a method named `nm`? */
int nominal_has_method(tc_check *cc, tc_decl *d, const char *nm, int nl, int depth) {
    if (!d || depth > 8 || d->kind != TC_D_TYPE || !d->aliased) return 0;
    tc_type *b = d->aliased;
    for (int i = 0; i < b->nmethods; i++)
        if (tc_method_answers_to(&b->methods[i], nm, nl)) return 1;
    for (int i = 0; i < b->nsupers; i++) {
        tc_sem *s = lower_decl_type(cc, d, b->supers[i]);
        if (s->kind == TCS_NOMINAL && nominal_has_method(cc, (tc_decl *)s->decl, nm, nl, depth + 1)) return 1;
    }
    return 0;
}

/* One shape of `a.b`: a static builtin on `process` — `process.pid/yield/exit`
 * (unless a local named `process` shadows it). Answers with the builtin's function type. */
static int member_process_builtin(tc_check *cc, tc_expr *e, tc_sem **rp) {
    if (e->a->kind == TC_E_IDENT && e->a->namelen == 7 && memcmp(e->a->name, "process", 7) == 0 &&
        !(cc->scope && tc_scope_lookup(cc->scope, e->a->name, e->a->namelen))) {   /* `process.<static>` module intrinsics */
        tc_sem *v = P(cc, TCS_VOID), *anyt = P(cc, TCS_ANY);
        tc_sem *a1[1] = { anyt };
        if (name_eq(e->name, e->namelen, "yield", 5)) { (*rp) = tc_sem_function(cc->sem, a1, 1, v, 0); return 1; }
        if (in_std_shared(cc) && name_eq(e->name, e->namelen, "sharedSpawn", 11)) {   /* `process.sharedSpawn(rx, th)`: typed in tc_chk_call.c */
            tc_sem *a2[2] = { anyt, anyt };
            (*rp) = tc_sem_function(cc->sem, a2, 2, anyt, 0); return 1; }
        if (in_std_shared(cc) && name_eq(e->name, e->namelen, "closeOnDrop", 11)) {   /* `process.closeOnDrop(obj, ch)`: ch closes when obj is collected */
            tc_sem *a2[2] = { anyt, anyt };
            (*rp) = tc_sem_function(cc->sem, a2, 2, v, 0); return 1; }
        if (name_eq(e->name, e->namelen, "exit", 4)) {   /* `process.exit(code)`: the calling process ends with this code; never returns */
            tc_sem *ai[1] = { P(cc, TCS_UINT) };
            (*rp) = tc_sem_function(cc->sem, ai, 1, P(cc, TCS_NEVER), 0); return 1; }
        if (name_eq(e->name, e->namelen, "pid", 3)) { (*rp) = tc_sem_function(cc->sem, NULL, 0, P(cc, TCS_UINT), 0); return 1; }
        if (name_eq(e->name, e->namelen, "awaitAll", 8)) { (*rp) = tc_sem_function(cc->sem, a1, 1, anyt, 0); return 1; }
        diag_general(cc, e->line, e->col, TC_RULE_MEMBER_UNKNOWN, "member '%.*s' not found", e->namelen, e->name);
        (*rp) = P(cc, TCS_ERROR); return 1;
    }
    return 0;
}

/* One shape of `a.b`: the static builtin on `string` — `string.validate(bytes) -> string?`
 * (unless a local named `string` shadows it). */
static int member_string_builtin(tc_check *cc, tc_expr *e, tc_sem **rp) {
    if (e->a->kind == TC_E_IDENT && e->a->namelen == 6 && memcmp(e->a->name, "string", 6) == 0 &&
        !(cc->scope && tc_scope_lookup(cc->scope, e->a->name, e->a->namelen))) {
        if (name_eq(e->name, e->namelen, "validate", 8)) {
            tc_sem *a1[1] = { tc_sem_array(cc->sem, P(cc, TCS_BYTE)) };
            (*rp) = tc_sem_function(cc->sem, a1, 1, tc_sem_nullable(cc->sem, P(cc, TCS_STRING)), 0); return 1; }
        diag_general(cc, e->line, e->col, TC_RULE_MEMBER_UNKNOWN, "member '%.*s' not found", e->namelen, e->name);
        (*rp) = P(cc, TCS_ERROR); return 1;
    }
    return 0;
}

static int member_namespace(tc_check *cc, tc_expr *e, tc_sem **rp);

/* One shape of `a.b`: `extern.method` — the FFI function's declared signature. */
static int member_extern_ffi(tc_check *cc, tc_expr *e, tc_sem **rp) {
    tc_decl *xd = extern_of_path(cc, e->a);
    if (!xd) return 0;
    for (int mi = 0; mi < xd->nmethods; mi++) {
        tc_method *me = &xd->methods[mi];
        if (!name_eq(me->name, me->namelen, e->name, e->namelen)) continue;
        e->rextern = me;
        (*rp) = method_signature(cc, xd, me);
        return 1;
    }
    if (member_namespace(cc, e, rp)) return 1;
    diag_general(cc, e->line, e->col, TC_RULE_MEMBER_UNKNOWN, "member '%.*s' not found", e->namelen, e->name);
    (*rp) = P(cc, TCS_ERROR);
    return 1;
}

/* Spec 2.5.4: an overloaded namespace function used as a value is the one overload whose parameter
 * types the expected function type has. Stamps it on `e`; 0 after reporting when there is not one. */
static int namespace_fn_value(tc_check *cc, tc_expr *e, tc_decl *nsd) {
    int nov = 0, hits = 0;
    tc_sem *want = fn_value_want(cc, e);
    for (int si = 0; si < nsd->nsubdecls; si++) {
        tc_decl *sd = nsd->subdecls[si];
        if (!sd || sd->kind != TC_D_FN || !sd->name || !name_eq(sd->name, sd->namelen, e->name, e->namelen) ||
            tc_ns_member_hidden(nsd, sd, NULL)) continue;
        nov++;
        tc_sem *sig = want && want->kind == TCS_FUNCTION ? fn_sig(cc, sd) : NULL;
        if (!sig || sig->kind != TCS_FUNCTION || sig->nmembers != want->nmembers) continue;
        int same = 1;
        for (int k = 0; k < sig->nmembers && same; k++) same = same_type_ctx(cc, sig->members[k], want->members[k]);
        if (same) { e->rfn = sd; hits++; }
    }
    if (nov < 2 || hits == 1) return 1;
    if (!want || want->kind != TCS_FUNCTION)
        diag(cc, e, TC_RULE_CALL_AMBIGUOUS, "'%.*s' is overloaded: a function value is one overload - write the function type it is used as", e->namelen, e->name);
    else if (hits == 0)
        diag(cc, e, TC_RULE_CALL_AMBIGUOUS, "no '%.*s' overload has the parameter types of the expected function type", e->namelen, e->name);
    else
        diag(cc, e, TC_RULE_CALL_AMBIGUOUS, "more than one '%.*s' overload has the parameter types of the expected function type", e->namelen, e->name);
    return 0;
}

/* One shape of `a.b`: a NAMESPACE member — `ns.fn` / `ns.CONST` / `ns.Type` / `Outer.Inner.member`,
 * resolved through the namespace chain rather than by typing the base as a value. */
static int member_namespace(tc_check *cc, tc_expr *e, tc_sem **rp) {
    {   /* `ns.member` / `Outer.Inner.member` → namespace fn / const / type / nested namespace */
        tc_decl *nsd = namespace_of_path(cc, e->a);
        if (nsd) {
            int hidden = 0;
            for (int si = 0; si < nsd->nsubdecls; si++) {
                tc_decl *sd = nsd->subdecls[si];
                if (!sd) continue;
                if (sd->kind != TC_D_LET && sd->name && tc_ns_member_hidden(nsd, sd, NULL)) {
                    int bl = sd->namelen; const char *bn = sd->kind == TC_D_TYPE ? tc_decl_basename(sd, &bl) : sd->name;
                    hidden |= name_eq(bn, bl, e->name, e->namelen);
                    continue;
                }
                if (sd->kind == TC_D_FN && sd->name && name_eq(sd->name, sd->namelen, e->name, e->namelen)) {
                    tc_decl *picked = e->rfn;
                    if (!(picked && picked->kind == TC_D_FN && picked->parent_ns == nsd && name_eq(picked->name, picked->namelen, e->name, e->namelen))) {
                        e->rfn = sd;
                        if (!e->is_callee && !namespace_fn_value(cc, e, nsd)) { (*rp) = P(cc, TCS_ERROR); return 1; }
                    }
                    (*rp) = fn_sig(cc, e->rfn);
                    if (!e->is_callee && e->rfn->ngenerics > 0 && (*rp) && (*rp)->kind == TCS_FUNCTION) (*rp) = generic_fn_value(cc, e, e->rfn, *rp);
                    else if (!e->is_callee && e->rfn->ngenerics == 0 && e->ntlist > 0)
                        diag(cc, e, TC_RULE_TYPE_NOT_GENERIC, "'%.*s' is not generic: it takes no type arguments", e->namelen, e->name);
                    return 1;
                }
                if (sd->kind == TC_D_TYPE && sd->name) {                        /* `NS.Kind` used as a value (enum/variant ctor namespace) */
                    int bl; const char *bn = tc_decl_basename(sd, &bl);
                    if (name_eq(bn, bl, e->name, e->namelen)) { (*rp) = tc_sem_nominal(cc->sem, sd, sd->name, sd->namelen); return 1; }
                }
                if ((sd->kind == TC_D_NAMESPACE || sd->kind == TC_D_EXTERN) && sd->name && name_eq(sd->name, sd->namelen, e->name, e->namelen))
                    { (*rp) = P(cc, TCS_ANY); return 1; }   /* `Outer.Inner`: a path segment, typed by its own member access */
                if (sd->kind == TC_D_LET)
                    for (int vj = 0; vj < sd->nvars; vj++) {
                        tc_vardecl *v = &sd->vars[vj];
                        if (v->name && !v->dkind && name_eq(v->name, v->namelen, e->name, e->namelen)) {
                            if (tc_ns_member_hidden(nsd, sd, v)) { hidden = 1; continue; }
                            e->rvar = v;
                            tc_scope *home = tc_scope_decl_home(cc->scratch,
                                cc->global_scope ? cc->global_scope : cc->scope, cc->scope, sd);
                            (*rp) = global_type(cc, v, v->type ? tc_lower_type_scoped(cc->sem, home, v->type)
                                        : (v->init ? type_of(cc, (tc_expr *)v->init) : P(cc, TCS_ANY)));
                            return 1;
                        }
                    }
            }
            diag(cc, e, TC_RULE_MEMBER_UNKNOWN, hidden ? "member '%.*s' of namespace '%.*s' is local to its module"
                                            : "member '%.*s' not found in namespace '%.*s'",
                 e->namelen, e->name, nsd->namelen, nsd->name);
            (*rp) = P(cc, TCS_ERROR); return 1;
        }
    }
    return 0;
}

/* A generic struct instance as a parameter (`w: W<T>`) against an anonymous struct literal argument
 * (`{v: new C()}`): each field of the literal is unified with the declaration's field type, the
 * struct's own type parameters replaced by the instance's arguments, so the callee's `T` is bound
 * from the literal's field types. */
void unify_struct_literal(tc_check *cc, tc_sem *param, tc_sem *arg, tc_gbind *binds, int nb) {
    if (!param || !arg || param->kind != TCS_NOMINAL || arg->kind != TCS_STRUCT || !param->decl) return;
    tc_decl *d = (tc_decl *)param->decl;
    if (d->kind != TC_D_TYPE || !d->aliased || d->aliased->kind != TC_T_STRUCT || d->ngenerics == 0) return;
    tc_gbind wb[16]; int nwb = d->ngenerics > 16 ? 16 : d->ngenerics;
    for (int g = 0; g < nwb; g++) { wb[g].name = d->generics[g].name; wb[g].len = d->generics[g].namelen; wb[g].type = g < param->nmembers ? param->members[g] : NULL; }
    for (int i = 0; i < arg->nmembers; i++) {
        if (!arg->fnames || !arg->fnames[i]) continue;
        tc_sem *ft = nominal_member(cc, d, arg->fnames[i], arg->fnamelens[i], MEMBER_ANY, NULL);
        if (!ft || ft->kind == TCS_ERROR) continue;
        tc_unify(tc_subst(cc->sem, ft, wb, nwb), arg->members[i], binds, nb);
    }
}

/* The function declaration a namespace-qualified callee `ns.f` names (`Outer.Inner.f` too), or NULL. */
tc_decl *namespace_fn_decl(tc_check *cc, tc_expr *mem) {
    if (!mem || mem->kind != TC_E_MEMBER || !mem->a) return NULL;
    tc_decl *nsd = namespace_of_path(cc, mem->a);
    for (int si = 0; nsd && si < nsd->nsubdecls; si++) {
        tc_decl *sd = nsd->subdecls[si];
        if (sd && sd->kind == TC_D_FN && sd->name && name_eq(sd->name, sd->namelen, mem->name, mem->namelen) &&
            !tc_ns_member_hidden(nsd, sd, NULL)) return sd;
    }
    return NULL;
}

/* The member `nm` of one alternative `alt` of a union bound, seen from the bounded parameter `base`: a
 * method's signature with the alternative's type arguments bound and `Self` read as the parameter
 * itself, so two alternatives declaring `fn same(o: Self)` agree; a field or anything else as
 * `member_type_r` gives it (quietly). */
static tc_sem *union_alt_member(tc_check *cc, tc_sem *alt, tc_sem *base, const char *nm, int nl, int mode, tc_method **method) {
    tc_method *selected = NULL;
    tc_sem *result = member_type_r(cc, NULL, alt, nm, nl, mode, &selected);
    if (method) *method = selected;
    if (alt && alt->kind == TCS_NOMINAL && alt->decl) {
        tc_decl *d = (tc_decl *)alt->decl;
        tc_method *me = selected;
        if (me && !me->is_property && member_category(mode, me->is_static)) {
            if (method) *method = me;
            tc_sem *sig = method_signature(cc, d, me);
            if (d->ngenerics > 0 && alt->nmembers > 0) {
                tc_gbind b[16]; int nb = d->ngenerics > 16 ? 16 : d->ngenerics;
                for (int g = 0; g < nb; g++) { b[g].name = d->generics[g].name; b[g].len = d->generics[g].namelen; b[g].type = g < alt->nmembers ? alt->members[g] : NULL; }
                sig = tc_subst(cc->sem, sig, b, nb);
            }
            tc_gbind sb; sb.name = "Self"; sb.len = 4; sb.type = base;
            return tc_subst(cc->sem, sig, &sb, 1);
        }
    }
    return result;
}

/* The fewest arguments the member callee `mem` accepts: its declaration's parameters without a
 * default (a namespace function, a struct prototype method), every parameter of an extern function,
 * and every parameter of a function-typed field (`nparams`, the function type's count). */
int member_min_params(tc_check *cc, tc_expr *mem, int nparams) {
    if (!mem || mem->kind != TC_E_MEMBER || !mem->a) return nparams;
    if (extern_of_path(cc, mem->a)) return nparams;
    tc_decl *nsd = namespace_of_path(cc, mem->a);
    if (nsd) {
        for (int si = 0; si < nsd->nsubdecls; si++) {
            tc_decl *sd = nsd->subdecls[si];
            if (!sd || sd->kind != TC_D_FN || !sd->name || !name_eq(sd->name, sd->namelen, mem->name, mem->namelen)) continue;
            int minar = 0;
            for (int j = 0; j < sd->nparams; j++) if (!sd->params[j].def) minar++;
            return minar;
        }
        return nparams;
    }
    tc_sem *bt = type_of(cc, mem->a);
    if (bt && bt->kind == TCS_NULLABLE) bt = bt->elem;
    if (bt && bt->kind == TCS_STRUCT && bt->name && cc->module)
        for (int i = 0; i < cc->module->ndecls; i++) {
            tc_decl *d = cc->module->decls[i];
            if (!d || d->kind != TC_D_PROTOTYPE || !name_eq(d->name, d->namelen, bt->name, bt->namelen) || proto_target_decl(cc, d) != bt->decl) continue;
            for (int k = 0; k < d->nmethods; k++) {
                tc_method *me = &d->methods[k];
                if (!name_eq(me->name, me->namelen, mem->name, mem->namelen) || me->nparams != nparams) continue;
                int minar = 0;
                for (int j = 0; j < me->nparams; j++) if (!me->params[j].def) minar++;
                return minar;
            }
        }
    return nparams;
}

/* The type the member must be looked up in. Normally the receiver's own type — but for `x?.f` where flow has
 * narrowed `x` to NULL, the DECLARED type: `?.` handles the null at runtime, and `null` has no fields. */
static tc_sem *member_effective_base(tc_check *cc, tc_expr *e, tc_sem *b) {
    /* `x?.f` where flow has narrowed `x` to NULL — after `if x != null { return }`,
     * say. `?.` handles the null at RUNTIME, so the member must still resolve against
     * the DECLARED type; against `null` there are no fields, and the failure was
     * silent-then-wrong: codegen emitted `STRUCT_GET_I #255` (the not-found sentinel)
     * on the dead branch and, worse, typed the whole expression as a POINTER, so the
     * live null branch produced a plain 0 with no null bit instead of a real null
     * (stress: nul_022_env_defaults_sim). Only for `?.` — a plain `.` on a
     * known-null value is TCE070 and must stay one. */
    if (b->kind == TCS_NULL && e->op == TC_TOK_QDOT && e->a->kind == TC_E_IDENT && cc->scope) {
        tc_sym *bs = tc_scope_lookup(cc->scope, e->a->name, e->a->namelen);
        if (bs && bs->type) b = (tc_sem *)bs->type;      /* the un-narrowed declaration */
    }
    return b;
}

static int enum_has_case(const tc_type *t, const char *nm, int nl) {
    for (int i = 0; i < t->necases; i++)
        if (name_eq(t->ecases[i].name, t->ecases[i].namelen, nm, nl)) return 1;
    return 0;
}

/* Does `e` name a constructor without fields, through the variant type itself? */
static int member_fieldless_ctor(tc_check *cc, tc_expr *e, tc_sem *base) {
    tc_decl *vd = base->kind == TCS_NOMINAL ? (tc_decl *)base->decl : NULL;
    if (!vd || vd->kind != TC_D_TYPE || !vd->aliased || vd->aliased->kind != TC_T_VARIANT || !member_type_receiver(cc, e->a)) return 0;
    for (int ci = 0; ci < vd->aliased->nctors; ci++)
        if (name_eq(vd->aliased->ctors[ci].name, vd->aliased->ctors[ci].namelen, e->name, e->namelen))
            return vd->aliased->ctors[ci].nparams == 0;
    return 0;
}

/* Receiver-validity diagnostics for `a.b`: a bare (unapplied) `Variant.Ctor`
 * (TCE09034), a nullable or always-null receiver reached without `?.` (TCE070), a pointless `?.` (TCW09804), and a
 * channel endpoint used in the wrong direction (TCE09011/278). */
static void member_check_receiver(tc_check *cc, tc_expr *e, tc_sem *base) {
    { tc_sem *vb = base->kind == TCS_NULLABLE ? base->elem : base;   /* a bare `Variant.Ctor` (not applied) → TCE09034;
                                                                        * through a value, a constructor is no member */
      tc_decl *vd = vb->kind == TCS_NOMINAL ? (tc_decl *)vb->decl : NULL;
      if (vd && vd->kind == TC_D_TYPE && vd->aliased && vd->aliased->kind == TC_T_VARIANT && member_type_receiver(cc, e->a))
          for (int ci = 0; ci < vd->aliased->nctors; ci++)
              if (name_eq(vd->aliased->ctors[ci].name, vd->aliased->ctors[ci].namelen, e->name, e->namelen)) {
                  diag(cc, e, TC_RULE_CALL_UNCALLED_CONSTRUCTOR, "variant constructor '%.*s' must be called", e->namelen, e->name);
                  break;
              }
    }
    if (base->kind == TCS_NULLABLE && e->op != TC_TOK_QDOT && !in_optional_chain(e->a))
        diag(cc, e, TC_RULE_MEMBER_NULLABLE_RECEIVER, "member access on a nullable value requires '?.' or a null check");
    /* The fully-narrowed case: flow proves the value IS null here (the `else` of a
     * null check, or a `let n = null`). `?.` on it is already TCW071 just below, but
     * a plain `.` fell through with no diagnostic at all — accepts-invalid, and the
     * reference rejects it. There is no null check that can rescue this one, so the
     * message does not offer one. */
    if (base->kind == TCS_NULL && e->op != TC_TOK_QDOT && !in_optional_chain(e->a))
        diag(cc, e, TC_RULE_MEMBER_NULLABLE_RECEIVER, "member access on a value that is always null here");
    if (e->op == TC_TOK_QDOT && base->kind == TCS_NULL && !in_optional_chain(e->a))
        diag(cc, e, TC_RULE_TCW071, "'?.' on a value that is always null here — the result is always null");
    else if (e->op == TC_TOK_QDOT && base->kind != TCS_NULLABLE && base->kind != TCS_ANY &&
        base->kind != TCS_NAMED && base->kind != TCS_ERROR && !in_optional_chain(e->a))
        diag(cc, e, TC_RULE_MEMBER_UNNECESSARY_OPTIONAL, "unnecessary '?.' — the value is never null here");
    { tc_sem *bb0 = base->kind == TCS_NULLABLE ? base->elem : base;   /* an endpoint's direction is its members: the lookup reports a wrong one */
      if (bb0 && bb0->kind == TCS_NOMINAL) {
          /* an owner never waits: what its body waits for could be waiting for the owner */
          if ((bb0->decl == &tc_b_channel || bb0->decl == &tc_b_receiver) &&
              name_eq(e->name, e->namelen, "recv", 4) && tc_in_when_body(cc))
              diag(cc, e, TC_RULE_SHARED_BODY_MAY_WAIT, "a 'when' body may not wait: 'recv' can wait for a message - use 'tryRecv'");
          /* a send waits while the channel is full; the `when` statement's own post (`h.mb.send`,
           * built by type_of_when) does not: a full mailbox queues a body instead */
          if ((bb0->decl == &tc_b_channel || bb0->decl == &tc_b_sender) &&
              name_eq(e->name, e->namelen, "send", 4) && tc_in_when_body(cc) && e->mode != 1)
              diag(cc, e, TC_RULE_SHARED_BODY_MAY_WAIT, "a 'when' body may not wait: 'send' can wait while the channel is full - use 'trySend'");
          if (bb0->decl == &tc_b_process && name_eq(e->name, e->namelen, "await", 5) && tc_in_when_body(cc))
              diag(cc, e, TC_RULE_SHARED_BODY_MAY_WAIT, "a 'when' body may not wait: 'await' can wait for the process - use 'tryAwait'");
      } }
}

/* THE member lookup for `a.b` once the base is typed: instance receiver vs class name, the lookup itself
 * (member_type_r), a generic receiver resolved through its constraint, and the not-found / not-visible
 * diagnostics (TCE33010/201 for `local` members, TCE09011 for an unknown member). */
static int type_name_lacks_member(tc_check *cc, tc_decl *qualifier, tc_sem *base, const char *nm, int nl) {
    if (base->kind == TCS_STRUCT) return 1;
    tc_decl *d = base->kind == TCS_NOMINAL ? (tc_decl *)base->decl : qualifier;
    if (!d || d->kind != TC_D_TYPE || !d->aliased) return 0;
    if (d->aliased->kind == TC_T_STRUCT) return 1;
    if (d->aliased->kind != TC_T_VARIANT) return 0;
    for (int i = 0; i < d->aliased->nctors; i++)
        if (name_eq(d->aliased->ctors[i].name, d->aliased->ctors[i].namelen, nm, nl)) return 0;
    return !nominal_member(cc, d, nm, nl, MEMBER_ANY, NULL);
}

static void member_lookup(tc_check *cc, tc_expr *e, tc_sem *base, int was_callee, tc_sem **rp) {
    tc_decl *qualifier = member_type_receiver(cc, e->a);
    int mode = qualifier ? MEMBER_TYPE : MEMBER_INSTANCE;
    if (qualifier && qualifier->kind == TC_D_TYPE && qualifier->aliased && qualifier->aliased->kind == TC_T_IMPL) {
        tc_sem *tt = cc->this_type;                   /* the impl name qualifies its own bodies only (spec 3.1.18.3) */
        if (!(tt && tt->kind == TCS_NOMINAL && (tc_decl *)tt->decl == qualifier)) {
            diag(cc, e, TC_RULE_IMPL_NOT_A_TYPE, "'%.*s' is an implementation: outside its bodies its members are reached through the adopting class",
                 qualifier->namelen, qualifier->name);
            *rp = P(cc, TCS_ERROR);
            return;
        }
    }
    tc_method *method = NULL;
    (*rp) = member_type_r(cc, e, base, e->name, e->namelen, mode, &method);
    e->rmethod = method;
    if ((*rp)->kind == TCS_ANY || (*rp)->kind == TCS_ERROR) {
        int other_mode = mode == MEMBER_TYPE ? MEMBER_INSTANCE : MEMBER_TYPE;
        tc_sem *other = member_type_r(cc, NULL, base, e->name, e->namelen, other_mode, NULL);
        if (other->kind != TCS_ANY && other->kind != TCS_ERROR) {
            diag(cc, e, mode == MEMBER_TYPE ? TC_RULE_MEMBER_INSTANCE_THROUGH_TYPE : TC_RULE_MEMBER_STATIC_THROUGH_VALUE,
                 "'%.*s' requires %s receiver", e->namelen, e->name, mode == MEMBER_TYPE ? "an instance" : "a type");
            *rp = P(cc, TCS_ERROR);
            return;
        }
    }
    if (mode == MEMBER_TYPE && (*rp)->kind == TCS_ANY && type_name_lacks_member(cc, qualifier, base, e->name, e->namelen)) {
        diag_general(cc, e->line, e->col, TC_RULE_MEMBER_UNKNOWN, "member '%.*s' not found", e->namelen, e->name);
        *rp = P(cc, TCS_ERROR);
        return;
    }
    if (method && !method->is_property && !e->is_callee)
        diag(cc, e, TC_RULE_MEMBER_METHOD_VALUE, "'%.*s' is a method: a call target, not a value - write a lambda that calls it", e->namelen, e->name);
    if (mode == MEMBER_TYPE && e->a && e->a->ntlist > 0) {   /* spec 3.1.17: a generic class has one static side, named by the bare class name */
        tc_decl *td = member_type_receiver(cc, e->a);
        if (td && td->kind == TC_D_TYPE && td->aliased && td->aliased->kind == TC_T_CLASS)
            diag(cc, e, TC_RULE_CLASS_INSTANTIATED_STATIC, "'%.*s' is reached through the class name without type arguments: write '%.*s.%.*s'",
                 e->namelen, e->name, td->namelen, td->name, e->namelen, e->name);
    }
    { tc_sem *eff = generic_constraint(cc, base);   /* a generic receiver: its members — and the member-not-found /
                                                      * local-member rules below — are its CONSTRAINT's (one rule with
                                                      * member_type_r's hook; `x.foo()` with `T: Named` is TCE09011 too) */
      if (eff && eff->kind != TCS_UNION && eff->kind != TCS_NAMED) base = eff; }
    { tc_sem *bb = base->kind == TCS_NULLABLE ? base->elem : base;   /* TCE33010/201: `local` member accessed from outside the class */
      tc_decl *cd = bb->kind == TCS_NOMINAL ? (tc_decl *)bb->decl : NULL;
      tc_sem *tt = cc->this_type;
      int same_class = tt && tt->kind == TCS_NOMINAL && (tc_decl *)tt->decl == cd;
      if (cd && !same_class && cd->kind == TC_D_TYPE && cd->aliased && cd->aliased->kind == TC_T_CLASS &&
          e->mode != 1) {                                 /* mode 1: a `when`'s own `h.mb` (type_of_when) */
          tc_type *cb = cd->aliased;
          for (int a = 0; a < cb->nattrs; a++)
              if (cb->attrs[a].is_local && name_eq(cb->attrs[a].name, cb->attrs[a].namelen, e->name, e->namelen)) {
                  diag(cc, e, TC_RULE_CLASS_LOCAL_MEMBER, "cannot access local attribute '%.*s' from outside the class", e->namelen, e->name);
                  *rp = P(cc, TCS_ERROR);
                  return;
              }
          for (int m = 0; m < cb->nmethods; m++)
              if (cb->methods[m].is_local && tc_method_answers_to(&cb->methods[m], e->name, e->namelen))
                  { diag(cc, e, TC_RULE_CLASS_LOCAL_MEMBER, "cannot access local method '%.*s' from outside the class", e->namelen, e->name); break; }
          for (int s = 0; s < cb->nsupers; s++) {     /* a local method of an adopted impl is private to the class too (spec 3.1.18.4) */
              const char *prev = enter_decl_src(cc, cd);
              tc_sem *sm = tc_lower_type_scoped(cc->sem, cc->scope, cb->supers[s]);
              leave_decl_src(cc, prev);
              tc_decl *id = sm->kind == TCS_NOMINAL ? (tc_decl *)sm->decl : NULL;
              if (!id || id->kind != TC_D_TYPE || !id->aliased || id->aliased->kind != TC_T_IMPL) continue;
              for (int m = 0; m < id->aliased->nmethods; m++)
                  if (id->aliased->methods[m].is_local && tc_method_answers_to(&id->aliased->methods[m], e->name, e->namelen))
                      { diag(cc, e, TC_RULE_CLASS_LOCAL_MEMBER, "cannot access local method '%.*s' from outside the class", e->namelen, e->name); s = cb->nsupers; break; }
          }
      } }
    { tc_sem *bb = base->kind == TCS_NULLABLE ? base->elem : base;   /* TCE09011: member not found on a class/interface */
      tc_decl *cd = bb->kind == TCS_NOMINAL ? (tc_decl *)bb->decl : NULL;
      if (cd && base == bb && cd->kind == TC_D_TYPE && cd->aliased && cd->aliased->kind == TC_T_ENUM &&
          enum_has_case(cd->aliased, e->name, e->namelen)) {
          if (member_type_receiver(cc, e->a)) e->enum_case = cd;
          else
              diag(cc, e, TC_RULE_MEMBER_UNKNOWN, "member '%.*s' not found: an enum case is reached through its type, '%.*s.%.*s'",
                   e->namelen, e->name, cd->namelen, cd->name, e->namelen, e->name);
      }
      if (cd && cd->kind == TC_D_TYPE && cd->aliased &&
          (cd->aliased->kind == TC_T_CLASS || cd->aliased->kind == TC_T_INTERFACE) &&
          !nominal_member(cc, cd, e->name, e->namelen, MEMBER_ANY, NULL) &&
          !proto_method(cc, bb, e->name, e->namelen))
          diag_general(cc, e->line, e->col, TC_RULE_MEMBER_UNKNOWN, "member '%.*s' not found", e->namelen, e->name);
      else if (cd && cd->kind == TC_D_TYPE && cd->aliased && cd->aliased->kind == TC_T_IMPL &&   /* spec 3.1.18: only what the impl declares or requires */
               !nominal_member(cc, cd, e->name, e->namelen, MEMBER_ANY, NULL))
          diag(cc, e, TC_RULE_IMPL_UNKNOWN_MEMBER, "'%.*s' is not a requirement or a method of implementation '%.*s': declare it as an attribute or interface requirement",
               e->namelen, e->name, cd->namelen, cd->name);
      else if (cd && cd->kind == TC_D_TYPE && cd->aliased && cd->aliased->kind == TC_T_ENUM &&
               !enum_has_case(cd->aliased, e->name, e->namelen) &&
               !nominal_member(cc, cd, e->name, e->namelen, MEMBER_ANY, NULL) &&
               !proto_method(cc, bb, e->name, e->namelen))
          diag_general(cc, e->line, e->col, TC_RULE_MEMBER_UNKNOWN, "member '%.*s' not found", e->namelen, e->name);
      else if (cd && cd->kind == TC_D_TYPE && cd->aliased && cd->aliased->kind == TC_T_VARIANT && !e->nctor) {
          /* payload access on an UN-narrowed variant VALUE reads through an unchecked tag
           * (silent wrong code before this guard). Legit shapes stay quiet: `Type.Ctor(…)`
           * construction (receiver is the TYPE name), a dotted already-narrowed sem
           * ("Tree.Leaf"), an inline `as!`/`as?` cast receiver, and sym-narrowed reads
           * (e->nctor stamped by the block above). */
          int dotted = 0;
          for (int di = 0; di < bb->namelen; di++) if (bb->name[di] == '.') { dotted = 1; break; }
          tc_expr *rcv2 = e->a && e->a->kind == TC_E_DENULL ? e->a->a : e->a;
          int is_type_name = member_type_receiver(cc, rcv2) != NULL;
          int cast_narrowed = rcv2 && rcv2->kind == TC_E_CAST && rcv2->cast_op != TC_CAST_AS;
          if (!dotted && !is_type_name && !cast_narrowed)
              diag(cc, e, TC_RULE_MEMBER_UNKNOWN, "cannot access '%.*s' on an un-narrowed variant - narrow with 'as!'/'as?' or 'match' first", e->namelen, e->name);
      }
    }
    { tc_sem *bb = base->kind == TCS_NULLABLE ? base->elem : base;   /* a builtin proto METHOD is not a
         value: bare `s.length` has no runtime representation (property members lower to their type) */
      if (!e->is_callee && (*rp) && (*rp)->kind == TCS_FUNCTION && (is_string_sem(bb) || bb->kind == TCS_ARRAY))
          diag(cc, e, TC_RULE_MEMBER_METHOD_VALUE, "'%.*s' is a builtin method, not a value - call it: '%.*s()'",
               e->namelen, e->name, e->namelen, e->name);
    }
}

/* After the member's type is known: `?.` makes a FIELD read nullable (a method's result is wrapped by the
 * CALL instead), and any tracked access path is flow-narrowed. */
static void member_postprocess(tc_check *cc, tc_expr *e, tc_sem *base, tc_sem **rp) {
    /* `e?.field` is nullable, a function-typed field read as a value too; for `e?.method()` and
     * `e?.f()` the CALL wraps the result. A plain `.` CONTINUING an optional chain (`c?.a.b`) is
     * nullable too. */
    int callable = (*rp)->kind == TCS_FUNCTION || ((*rp)->kind == TCS_NOMINAL && (*rp)->decl == &tc_b_coroutine);
    int wrap = !callable || !e->is_callee;
    if (e->op == TC_TOK_QDOT && wrap) (*rp) = tc_sem_nullable(cc->sem, (*rp));
    else if (e->op != TC_TOK_QDOT && base->kind == TCS_NULLABLE && in_optional_chain(e->a) && wrap)
        (*rp) = tc_sem_nullable(cc->sem, (*rp));
    /* Flow-narrow any tracked access path — `this.<field>` and now
     * nested paths like `o.inner.s` and `this.a.b`. The binder interns each path by
     * (parent ref, field name) and takes care of the invalidation this comment used
     * to defer: writing `o.inner` forgets everything under it, writing any `….s`
     * forgets every path ending in `s` (no alias analysis, so that is deliberately
     * conservative), and a CALL forgets every path — structs and classes are
     * reference-assigned, so the callee holds the same object even when the root is
     * a local. `e->flow` is non-NULL only for paths the binder chose to track. */
    /* Gated on the declared type: narrowing can only ever turn a nullable
     * non-null, or a runtime-tagged nominal into one of its cases. For an `int`
     * or a `string` field the query can only return what it was given, and paying
     * for one per member access cost 2.3x on the self-host check. */
    if ((*rp) && e->flow && ((*rp)->kind == TCS_NULLABLE || (*rp)->kind == TCS_NOMINAL || (*rp)->kind == TCS_JOIN))
        (*rp) = flow_type_at(cc, e, (*rp));
}

/* `TC_E_MEMBER` */
tc_sem *type_of_member(tc_check *cc, tc_expr *e) {
    tc_sem *r = P(cc, TCS_ERROR);
    int was_callee = cc->in_callee; cc->in_callee = 0;   /* nested bases are not callees */
    (void)was_callee;
    if (member_process_builtin(cc, e, &r)) return r;
    if (member_string_builtin(cc, e, &r)) return r;
    if (member_extern_ffi(cc, e, &r)) return r;
    if (member_namespace(cc, e, &r)) return r;
    tc_mark_inbox_use(e->a, 1);                        /* a method's receiver: the end stays where it is */
    tc_sem *base = member_receiver_type(cc, e->a);
    untyped_empty_use(cc, e->a);
    if (base->kind == TCS_VOID) {
        diag(cc, e, TC_RULE_EXPR_VOID_VALUE, "a void expression cannot be a member receiver");
        return P(cc, TCS_ERROR);
    }
    if (tuple_not_destructured(cc, e->a, base)) return P(cc, TCS_ERROR);
    base = member_effective_base(cc, e, base);
    if (!was_callee && e->op != TC_TOK_QDOT && member_fieldless_ctor(cc, e, base)) {   /* `Shape.Empty` is `Shape.Empty()` */
        tc_expr *callee = (tc_expr *)tc_arena_alloc(cc->scratch, sizeof(tc_expr));
        *callee = *e;
        memset(e, 0, sizeof(*e));
        e->kind = TC_E_CALL; e->line = callee->line; e->col = callee->col; e->a = callee;
        e->tlist = callee->tlist; e->ntlist = callee->ntlist;
        callee->tlist = NULL; callee->ntlist = 0;
        callee->a->sem = NULL;                             /* the call reads the type as it is spelled, an alias included */
        return type_of_call(cc, e);
    }
    member_check_receiver(cc, e, base);
    member_lookup(cc, e, base, was_callee, &r);
    member_postprocess(cc, e, base, &r);
    return r;
}

/* Two methods are duplicates if they share a name and identical parameter types
 * (mutability-blind — interned types ignore `mut`). Overloads (differing params) are fine. */
int methods_same_sig(tc_check *cc, tc_scope *g, tc_method *a, tc_method *b) {
    if (!tc_method_names_overlap(a, b) || a->nparams != b->nparams) return 0;
    for (int i = 0; i < a->nparams; i++) {
        tc_sem *pa = a->params[i].type ? tc_lower_type_scoped(cc->sem, g, a->params[i].type) : NULL;
        tc_sem *pb = b->params[i].type ? tc_lower_type_scoped(cc->sem, g, b->params[i].type) : NULL;
        if (pa != pb && !same_type_ctx(cc, pa, pb)) return 0;   /* one type under two names is one type (spec 2.3.2) */
    }
    return 1;
}

int nominal_arg_binds(const tc_sem *inst, tc_gbind *out) {
    const tc_decl *d = inst && inst->kind == TCS_NOMINAL ? (const tc_decl *)inst->decl : NULL;
    if (!d || d->ngenerics <= 0 || d->ngenerics != inst->nmembers || d->ngenerics > TC_MAX_GENERICS) return 0;
    for (int g = 0; g < d->ngenerics; g++) { out[g].name = d->generics[g].name; out[g].len = d->generics[g].namelen; out[g].type = inst->members[g]; }
    return d->ngenerics;
}

static tc_sem *sig_type(tc_check *cc, tc_decl *owner, tc_gbind *binds, int nb, tc_type *t) {
    if (!t) return NULL;
    tc_sem *s = owner ? lower_decl_type(cc, owner, t) : tc_lower_type_scoped(cc->sem, cc->scope, t);
    return s && nb > 0 ? tc_subst(cc->sem, s, binds, nb) : s;
}

int methods_same_sig_at(tc_check *cc, tc_method *a, tc_decl *ad, tc_gbind *ab, int nab, tc_method *b, tc_decl *bd, tc_gbind *bb, int nbb) {
    if (!tc_method_names_overlap(a, b) || a->nparams != b->nparams) return 0;
    for (int i = 0; i < a->nparams; i++) {
        tc_sem *pa = sig_type(cc, ad, ab, nab, a->params[i].type), *pb = sig_type(cc, bd, bb, nbb, b->params[i].type);
        if (pa != pb && !same_type_ctx(cc, pa, pb)) return 0;
    }
    return 1;
}

/* Spec 2.5.4: two methods no call can tell apart: the same parameter types once a top-level `const` is
 * dropped, with a `const` or a `mut` that differs. */
int methods_ambiguous_at(tc_check *cc, tc_method *a, tc_decl *ad, tc_gbind *ab, int nab, tc_method *b, tc_decl *bd, tc_gbind *bb, int nbb) {
    if (!tc_method_names_overlap(a, b) || a->nparams != b->nparams) return 0;
    int differs = 0;
    for (int i = 0; i < a->nparams; i++) {
        tc_sem *pa = sig_type(cc, ad, ab, nab, a->params[i].type), *pb = sig_type(cc, bd, bb, nbb, b->params[i].type);
        if (pa != pb && !same_type_ctx(cc, pa, pb)) {
            if (!pa || !pb || !same_type_ctx(cc, tc_sem_unqual(cc->sem, pa), tc_sem_unqual(cc->sem, pb))) return 0;
            differs = 1;
        }
        if ((a->params[i].is_mut != 0) != (b->params[i].is_mut != 0)) differs = 1;
    }
    return differs;
}

/* Status of an `override` method against the class's reused impls / their interface requirements:
 * 0 = no method of that signature (→ TCE33027); 2 = found but every explicit-return match is incompatible
 * (→ TCE33026); 1 = found and compatible. */
static int override_one(tc_check *cc, tc_method *om, tc_decl *owner, tc_gbind *binds, int nb, int *found, int *compat, int *incompat) {
    tc_type *body = owner->aliased;
    for (int m = 0; m < body->nmethods; m++) {
        tc_method *im = &body->methods[m];
        if (!methods_same_sig_at(cc, im, owner, binds, nb, om, NULL, NULL, 0)) continue;   /* per signature: a same-name overload replaces nothing */
        *found = 1;
        int fits = tc_method_permissions_fit(om, im);
        for (int i = 0; fits && i < om->nparams; i++)
            if (om->params[i].flows && !im->params[i].flows)
                fits = tc_sem_flow_scalar(sig_type(cc, owner, binds, nb, im->params[i].type));
        if (!fits) { *incompat = 1; continue; }
        if (im->ret && om->ret) {                           /* compare declared return types */
            tc_sem *ir = sig_type(cc, owner, binds, nb, im->ret);
            tc_sem *orr = tc_lower_type_scoped(cc->sem, cc->scope, om->ret);
            if (tc_sem_assignable(cc->sem, orr, ir) || tc_sem_assignable(cc->sem, ir, orr)) *compat = 1;
            else *incompat = 1;
        }
    }
    return 0;
}

int class_override_status(tc_check *cc, tc_type *cb, tc_method *om) {
    int found = 0, compat = 0, incompat = 0;
    for (int sj = 0; sj < cb->nsupers; sj++) {
        tc_sem *sm = tc_lower_type_scoped(cc->sem, cc->scope, cb->supers[sj]);
        tc_decl *id = sm->kind == TCS_NOMINAL ? (tc_decl *)sm->decl : NULL;
        if (!id || id->kind != TC_D_TYPE || !id->aliased) continue;
        if (id->aliased->kind != TC_T_IMPL && id->aliased->kind != TC_T_INTERFACE) continue;
        tc_gbind ab[TC_MAX_GENERICS]; int nab = nominal_arg_binds(sm, ab);
        override_one(cc, om, id, ab, nab, &found, &compat, &incompat);
        for (int sk = 0; sk < id->aliased->nsupers; sk++) {   /* the impl's interface requirement(s) */
            tc_sem *sm2 = sig_type(cc, id, ab, nab, id->aliased->supers[sk]);
            tc_decl *id2 = sm2 && sm2->kind == TCS_NOMINAL ? (tc_decl *)sm2->decl : NULL;
            if (id2 && id2->kind == TC_D_TYPE && id2->aliased && id2->aliased->kind == TC_T_INTERFACE) {
                tc_gbind rb[TC_MAX_GENERICS]; int nrb = nominal_arg_binds(sm2, rb);
                override_one(cc, om, id2, rb, nrb, &found, &compat, &incompat);
            }
        }
    }
    if (!found) return 0;
    return (incompat && !compat) ? 2 : 1;
}

/* Does interface `cur`'s super-chain reach `start` again? (interface inheritance cycle → TCE30014) */
int iface_cycle(tc_check *cc, tc_decl *start, tc_decl *cur, int depth) {
    if (depth > 32 || !cur || !cur->aliased) return 0;
    for (int si = 0; si < cur->aliased->nsupers; si++) {
        tc_sem *sm = tc_lower_type_scoped(cc->sem, cc->scope, cur->aliased->supers[si]);
        tc_decl *sd = sm->kind == TCS_NOMINAL ? (tc_decl *)sm->decl : NULL;
        if (!sd || sd->kind != TC_D_TYPE || !sd->aliased || sd->aliased->kind != TC_T_INTERFACE) continue;
        if (sd == start) return 1;
        if (iface_cycle(cc, start, sd, depth + 1)) return 1;
    }
    return 0;
}
