/**
 * tc_chk_flow.c - What is known about a reference AT a program point, all by backward query over the binder's flow
 * graph: the two lattices (narrowed type, narrowed variant constructor), the
 * effectively-const assignment census and statically-known conditions. Purely about program POINTS:
 * a query that walks the AST rather than the graph belongs with the form it walks.
 */
#include "tc_chk.h"

typedef struct {
    tc_check  *cc;
    tc_scope  *scope;
    tc_sem    *declared;
    int32_t    ref;
    tc_expr   *at;          /* the use site; a path's links are read from it */
    int        limit_hit;
    int        inlined;     /* saved conditions being followed */
} nctx;

typedef struct { tc_decl *vd; uint64_t live; } ctor_set;   /* live = bitmask over vd's ctor list; 0 = unreachable */

static tc_scope *key_scope(tc_scope *s) {
    for (tc_scope *b = s; b; b = b->parent) if (b->fn_boundary) return b;
    return s;
}

static tc_sym *origin_sym(tc_scope *scope, const tc_flow_use *use) {
    if (!use || !use->binding_origin) return NULL;
    tc_sym *y = tc_scope_find_binding(scope, use->binding_name);
    if (y) return y->flow_origin == use->binding_origin ? y : NULL;
    tc_scope *key = key_scope(scope);
    if (key && key->fn_boundary) return NULL;
    for (tc_scope *sc = scope; sc; sc = sc->parent)
        for (int i = sc->nsyms - 1; i >= 0; i--)
            if (sc->syms[i].flow_origin == use->binding_origin) return &sc->syms[i];
    return NULL;
}

static void census_add(tc_check *cc, const char *nm, int nl) {
    if (cc->nasgn == cc->asgn_cap) {
        cc->asgn_cap = cc->asgn_cap ? cc->asgn_cap * 2 : 16;
        cc->asgn = realloc(cc->asgn, sizeof *cc->asgn * (size_t)cc->asgn_cap);
    }
    cc->asgn[cc->nasgn].nm = nm; cc->asgn[cc->nasgn].nl = nl; cc->nasgn++;
}

int census_assigned(tc_check *cc, const char *nm, int nl) {
    for (int i = 0; i < cc->nasgn; i++)
        if (cc->asgn[i].nl == nl && memcmp(cc->asgn[i].nm, nm, (size_t)nl) == 0) return 1;
    return 0;
}

void census_expr(tc_check *cc, tc_expr *e) {
    if (!e) return;
    if (e->kind == TC_E_ASSIGN && e->a && e->a->kind == TC_E_IDENT)   /* every assign/compound/rebind op */
        census_add(cc, e->a->name, e->a->namelen);
    if ((e->op == TC_TOK_INC || e->op == TC_TOK_DEC) && e->a && e->a->kind == TC_E_IDENT)
        census_add(cc, e->a->name, e->a->namelen);
    census_expr(cc, e->a); census_expr(cc, e->b); census_expr(cc, e->c);
    for (int i = 0; i < e->nlist; i++) census_expr(cc, e->list[i]);
    for (int i = 0; i < e->ncases; i++) {
        census_expr(cc, e->cases[i].pat); census_expr(cc, e->cases[i].guard); census_expr(cc, e->cases[i].body);
        for (int k = 0; k < e->cases[i].nalts; k++) census_expr(cc, e->cases[i].alts[k]);
    }
    census_stmt(cc, e->block);
}

/* Does this code yield? A lambda or nested function is another body. */
int stmt_has_yield(const tc_stmt *st);
int expr_has_yield(const tc_expr *e) {
    if (!e || e->kind == TC_E_LAMBDA) return 0;
    if (e->kind == TC_E_YIELD) return 1;
    if (expr_has_yield(e->a) || expr_has_yield(e->b) || expr_has_yield(e->c) || stmt_has_yield(e->block)) return 1;
    for (int i = 0; i < e->nlist; i++) if (expr_has_yield(e->list[i])) return 1;
    for (int i = 0; i < e->ncases; i++)
        if (expr_has_yield(e->cases[i].guard) || expr_has_yield(e->cases[i].body)) return 1;
    return 0;
}

int stmt_has_yield(const tc_stmt *st) {
    if (!st) return 0;
    for (int i = 0; i < st->nstmts; i++) if (stmt_has_yield(st->stmts[i])) return 1;
    for (int i = 0; i < st->nvars; i++) if (expr_has_yield(st->vars[i].init)) return 1;
    if (expr_has_yield(st->expr) || expr_has_yield(st->cond) || expr_has_yield(st->update) ||
        expr_has_yield(st->iter) || expr_has_yield(st->iter_end) || expr_has_yield(st->iter_step) ||
        stmt_has_yield(st->then_s) || stmt_has_yield(st->else_s) || stmt_has_yield(st->init)) return 1;
    for (int i = 0; i < st->nscases; i++)
        if (expr_has_yield(st->scases[i].guard) || expr_has_yield(st->scases[i].body_expr) ||
            stmt_has_yield(st->scases[i].body_block)) return 1;
    return 0;
}

void census_stmt(tc_check *cc, tc_stmt *st) {
    if (!st) return;
    for (int i = 0; i < st->nstmts; i++) census_stmt(cc, st->stmts[i]);
    for (int i = 0; i < st->nvars; i++) census_expr(cc, st->vars[i].init);
    census_expr(cc, st->expr); census_expr(cc, st->cond); census_expr(cc, st->update);
    census_expr(cc, st->iter); census_expr(cc, st->iter_end); census_expr(cc, st->iter_step);
    census_stmt(cc, st->then_s); census_stmt(cc, st->else_s); census_stmt(cc, st->init);
    for (int i = 0; i < st->nscases; i++) {
        census_expr(cc, st->scases[i].pat); census_expr(cc, st->scases[i].guard);
        census_expr(cc, st->scases[i].body_expr); census_stmt(cc, st->scases[i].body_block);
        for (int k = 0; k < st->scases[i].nalts; k++) census_expr(cc, st->scases[i].alts[k]);
    }
    /* st->fndecl deliberately skipped: nested fns census themselves (capture-assign is TCE05028) */
}

/* The names a function reads: every identifier except the target of a plain `=`. By name, so a
 * shadowed local that is read keeps the outer one quiet. Nested functions count: they capture. */
typedef struct read_set { const char **nm; int *nl; int n, cap; } read_set;

static void reads_stmt(read_set *r, tc_stmt *st);

static void reads_add(read_set *r, const char *nm, int nl) {
    if (r->n == r->cap) {
        r->cap = r->cap ? r->cap * 2 : 32;
        r->nm = realloc(r->nm, sizeof *r->nm * (size_t)r->cap);
        r->nl = realloc(r->nl, sizeof *r->nl * (size_t)r->cap);
    }
    r->nm[r->n] = nm; r->nl[r->n] = nl; r->n++;
}

static int reads_has(const read_set *r, const char *nm, int nl) {
    for (int i = 0; i < r->n; i++)
        if (r->nl[i] == nl && memcmp(r->nm[i], nm, (size_t)nl) == 0) return 1;
    return 0;
}

static void reads_expr(read_set *r, tc_expr *e) {
    if (!e) return;
    if (e->kind == TC_E_IDENT) reads_add(r, e->name, e->namelen);
    if (!(e->kind == TC_E_ASSIGN && e->op == TC_TOK_ASSIGN && e->a && e->a->kind == TC_E_IDENT))
        reads_expr(r, e->a);
    reads_expr(r, e->b); reads_expr(r, e->c);
    for (int i = 0; i < e->nlist; i++) reads_expr(r, e->list[i]);
    if (e->kind == TC_E_CALL && e->spread_dropped) reads_expr(r, e->spread_dropped);
    for (int i = 0; i < e->nparams; i++) reads_expr(r, e->params[i].def);
    for (int i = 0; i < e->ncases; i++) {
        reads_expr(r, e->cases[i].guard); reads_expr(r, e->cases[i].body); reads_expr(r, e->cases[i].pat);
        for (int k = 0; k < e->cases[i].nalts; k++) reads_expr(r, e->cases[i].alts[k]);
    }
    reads_stmt(r, e->block);
}

static void reads_stmt(read_set *r, tc_stmt *st) {
    if (!st) return;
    for (int i = 0; i < st->nstmts; i++) reads_stmt(r, st->stmts[i]);
    for (int i = 0; i < st->nvars; i++) reads_expr(r, st->vars[i].init);
    reads_expr(r, st->expr); reads_expr(r, st->cond); reads_expr(r, st->update);
    reads_expr(r, st->iter); reads_expr(r, st->iter_end); reads_expr(r, st->iter_step);
    reads_stmt(r, st->then_s); reads_stmt(r, st->else_s); reads_stmt(r, st->init);
    for (int i = 0; i < st->nscases; i++) {
        reads_expr(r, st->scases[i].pat); reads_expr(r, st->scases[i].guard);
        reads_expr(r, st->scases[i].body_expr); reads_stmt(r, st->scases[i].body_block);
        for (int k = 0; k < st->scases[i].nalts; k++) reads_expr(r, st->scases[i].alts[k]);
    }
    if (st->fndecl) {
        for (int i = 0; i < st->fndecl->nparams; i++) reads_expr(r, st->fndecl->params[i].def);
        reads_stmt(r, st->fndecl->body_block); reads_expr(r, st->fndecl->body_expr);
    }
}

static void unused_name(tc_check *cc, const read_set *r, tc_stmt *st, const char *nm, int nl, uint32_t line) {
    if (!nm || nl == 0 || nm[0] == '_' || reads_has(r, nm, nl)) return;
    diag_at(cc, line, st->col, TC_RULE_VARIABLE_UNUSED, "variable '%.*s' is never read", nl, nm);
}

static void unused_stmt(tc_check *cc, const read_set *r, tc_stmt *st);

static void unused_expr(tc_check *cc, const read_set *r, tc_expr *e) {
    if (!e) return;
    unused_expr(cc, r, e->a); unused_expr(cc, r, e->b); unused_expr(cc, r, e->c);
    for (int i = 0; i < e->nlist; i++) unused_expr(cc, r, e->list[i]);
    for (int i = 0; i < e->ncases; i++) { unused_expr(cc, r, e->cases[i].guard); unused_expr(cc, r, e->cases[i].body); }
    unused_stmt(cc, r, e->block);
}

static void unused_stmt(tc_check *cc, const read_set *r, tc_stmt *st) {
    if (!st) return;
    for (int i = 0; i < st->nstmts; i++) unused_stmt(cc, r, st->stmts[i]);
    if (st->kind == TC_S_LET)
        for (int i = 0; i < st->nvars; i++) {
            tc_vardecl *v = &st->vars[i];
            unused_expr(cc, r, v->init);
            if (!v->dkind) { unused_name(cc, r, st, v->name, v->namelen, st->line); continue; }
            for (int k = 0; k < v->ndelems; k++)
                unused_name(cc, r, st, v->delems[k], v->delemlens[k], v->delemlines ? v->delemlines[k] : st->line);
        }
    unused_expr(cc, r, st->expr); unused_expr(cc, r, st->cond); unused_expr(cc, r, st->update);
    unused_expr(cc, r, st->iter); unused_expr(cc, r, st->iter_end); unused_expr(cc, r, st->iter_step);
    unused_stmt(cc, r, st->then_s); unused_stmt(cc, r, st->else_s); unused_stmt(cc, r, st->init);
    for (int i = 0; i < st->nscases; i++) {
        unused_expr(cc, r, st->scases[i].guard); unused_expr(cc, r, st->scases[i].body_expr);
        unused_stmt(cc, r, st->scases[i].body_block);
    }
}

void check_unused_locals(tc_check *cc, tc_stmt *body, tc_expr *body_expr) {
    read_set r; memset(&r, 0, sizeof r);
    reads_stmt(&r, body); reads_expr(&r, body_expr);
    unused_stmt(cc, &r, body); unused_expr(cc, &r, body_expr);
    free(r.nm); free(r.nl);
}

/* A non-nullable pointer kind can never be falsy (truthiness is content-blind);
 * enums stay undecided — they are backing integers. */
int sem_never_falsy(tc_sem *sem) {
    if (sem->kind == TCS_STRING || sem->kind == TCS_ARRAY ||
        sem->kind == TCS_STRUCT || sem->kind == TCS_FUNCTION) return 1;
    if (sem->kind == TCS_NOMINAL) {
        if (sem_is_builtin_decl(sem->decl)) return 1;
        tc_decl *d = (tc_decl *)sem->decl;
        if (d && d->kind == TC_D_TYPE && d->aliased &&
            (d->aliased->kind == TC_T_CLASS || d->aliased->kind == TC_T_INTERFACE ||
             d->aliased->kind == TC_T_VARIANT || d->aliased->kind == TC_T_STRENUM || d->aliased->kind == TC_T_STRUCT ||
             (d->aliased->kind == TC_T_OPAQUE && d->aliased->is_ptr)))
            return 1;
    }
    return 0;
}

/* deep=1 when the verdict needed INITIALIZER analysis (const / effectively-const
 * value tracking) rather than the condition's own literals/types → TCW09801. */
int cond_static_truth(tc_check *cc, tc_expr *e, int *truthy, int *deep) {
    if (!e) return 0;
    switch (e->kind) {
        case TC_E_INT: {
            *truthy = tc_int_literal(e->tok.start) != 0; return 1;
        }
        case TC_E_FLOAT: case TC_E_DOUBLE: { *truthy = tc_float_literal(e->tok.start, e->tok.len) != 0.0; return 1; }
        case TC_E_BOOL:  { *truthy = e->tok.len == 4; return 1; }        /* "true" */
        case TC_E_STR:   { *truthy = 1; return 1; }                       /* content-blind: a literal is non-null */
        case TC_E_NULL:  { *truthy = 0; return 1; }
        case TC_E_UNARY:
            if (e->op == TC_TOK_BANG) { int t; if (!e->rmethod && cond_static_truth(cc, e->a, &t, deep)) { *truthy = !t; return 1; } return 0; }   /* a custom `!` decides at run time */
            if (e->op == TC_TOK_MINUS || e->op == TC_TOK_PLUS) return cond_static_truth(cc, e->a, truthy, deep);
            return 0;
        case TC_E_BINARY: {
            int ta, tb;
            if (e->op == TC_TOK_ANDAND) {
                if (cond_static_truth(cc, e->a, &ta, deep)) {
                    if (!ta) { *truthy = 0; return 1; }           /* short-circuit decides */
                    if (cond_static_truth(cc, e->b, &tb, deep)) { *truthy = tb; return 1; }
                }
                return 0;
            }
            if (e->op == TC_TOK_OROR) {
                if (cond_static_truth(cc, e->a, &ta, deep)) {
                    if (ta) { *truthy = 1; return 1; }
                    if (cond_static_truth(cc, e->b, &tb, deep)) { *truthy = tb; return 1; }
                }
                return 0;
            }
            if (e->op == TC_TOK_EQ || e->op == TC_TOK_NE) {   /* `k != 0` / `0 == k`: for a number, truthiness IS `!= 0` */
                tc_expr *zero = NULL, *other = NULL;
                if (e->b && e->b->kind == TC_E_INT && tc_int_literal(e->b->tok.start) == 0) { zero = e->b; other = e->a; }
                else if (e->a && e->a->kind == TC_E_INT && tc_int_literal(e->a->tok.start) == 0) { zero = e->a; other = e->b; }
                tc_sem *os = other ? (tc_sem *)other->sem : NULL;
                if (zero && os && is_num(os->kind) && cond_static_truth(cc, other, &ta, deep)) {
                    *truthy = e->op == TC_TOK_NE ? ta : !ta;
                    return 1;
                }
            }
            return 0;
        }
        case TC_E_IDENT: {                    /* tier 2: an (effectively-)const with a folded literal init.
                                               * The TYPE tier below is checked FIRST — when the type alone
                                               * proves it (non-null pointer), prefer the shallow TCW09800. */
            tc_sem *isem = (tc_sem *)e->sem;
            if (isem && sem_never_falsy(isem)) break;
            tc_sym *sy = cc->scope ? tc_scope_lookup(cc->scope, e->name, e->namelen) : NULL;
            if (sy && sy->const_truthy) { *truthy = sy->const_truthy == 1; if (deep) *deep = 1; return 1; }
            break;
        }
        case TC_E_IS: {                       /* tier 4: statically decidable `is` */
            tc_sem *ls = (tc_sem *)(e->a ? e->a->sem : NULL);
            if (ls && ls->kind != TCS_NULLABLE && e->type) {   /* nullable lhs: null fails at runtime → undecidable */
                tc_sem *rs = tc_lower_type_scoped(cc->sem, cc->scope, e->type);
                if (rs && rs->kind != TCS_ANY && rs->kind != TCS_NAMED && rs->kind != TCS_ERROR &&
                    ls->kind != TCS_ANY && ls->kind != TCS_NAMED && ls->kind != TCS_ERROR) {
                    tc_decl *ld = ls->kind == TCS_NOMINAL ? (tc_decl *)ls->decl : NULL;
                    tc_decl *rd = rs->kind == TCS_NOMINAL ? (tc_decl *)rs->decl : NULL;
                    int l_var = ld && !sem_is_builtin_decl(ls->decl) && ld->kind == TC_D_TYPE && ld->aliased && ld->aliased->kind == TC_T_VARIANT;
                    if (l_var) {                                  /* VARIANT lhs: a dotted ctor RHS interns to the SAME
                                                                   * sem as the bare variant, so sem equality proves
                                                                   * nothing — the tag test is genuinely runtime. The
                                                                   * only static fact is an as?/as!-narrowed binding. */
                        if (e->a->kind == TC_E_IDENT && e->type->kind == TC_T_NAME && cc->scope) {
                            tc_sym *sy = tc_scope_lookup(cc->scope, e->a->name, e->a->namelen);
                            const char *rn = e->type->name; int rl = e->type->namelen, rdot = -1;
                            for (int k = rl - 1; k >= 0; k--) if (rn[k] == '.') { rdot = k; break; }
                            const ctor_fact *fcf = flow_ctor_at(cc, e->a);   /* flow-proven tag */
                            const char *kc = fcf ? fcf->name : (sy ? sy->const_ctor : NULL);
                            int kcl = fcf ? fcf->len : (sy ? sy->const_ctorlen : 0);
                            if (kc && rdot >= 0 && ld == rd) {
                                if (!fcf && deep) *deep = 1;   /* const_ctor = initializer analysis */
                                *truthy = name_eq(kc, kcl, rn + rdot + 1, rl - rdot - 1); return 1;
                            }
                        }
                        return 0;
                    }
                    if (ls == rs) { *truthy = 1; return 1; }      /* exact type (non-variant) — always matches */
                    int l_cls = ld && !sem_is_builtin_decl(ls->decl) && ld->kind == TC_D_TYPE && ld->aliased && ld->aliased->kind == TC_T_CLASS;
                    int r_cls = rd && !sem_is_builtin_decl(rs->decl) && rd->kind == TC_D_TYPE && rd->aliased && rd->aliased->kind == TC_T_CLASS;
                    if (l_cls && r_cls && ls->nmembers == 0 && rs->nmembers == 0)   /* no inheritance ⇒ constant */
                        { *truthy = ld == rd; return 1; }
                }
            }
            return 0;
        }
        default: break;
    }
    /* tier 3: non-nullable pointer kinds are never falsy (content-blind truthiness) */
    {
        tc_sem *sem = (tc_sem *)e->sem;
        if (sem && sem_never_falsy(sem)) { *truthy = 1; return 1; }
        return 0;
    }
}

/* The constant value of a condition: a literal, its negation, or an (effectively-)const
 * binding with a known initializer. A type alone does not make a condition constant. */
static int cond_constant(tc_check *cc, const tc_expr *e, int *truthy) {
    if (!e) return 0;
    if (e->kind == TC_E_BOOL) { *truthy = e->tok.len == 4; return 1; }
    if (e->kind == TC_E_UNARY && e->op == TC_TOK_BANG && !e->rmethod) {
        int t;
        if (!cond_constant(cc, e->a, &t)) return 0;
        *truthy = !t;
        return 1;
    }
    if (e->kind == TC_E_IDENT && cc->scope) {
        tc_sym *sy = tc_scope_lookup(cc->scope, e->name, e->namelen);
        if (sy && sy->const_truthy) { *truthy = sy->const_truthy == 1; return 1; }
    }
    return 0;
}

/* Stamp the constant parts of a condition, down the same `&&`/`||`/`!` split the binder made. */
void flow_stamp_condition(tc_check *cc, tc_expr *e) {
    if (!e) return;
    if (e->kind == TC_E_BINARY && (e->op == TC_TOK_ANDAND || e->op == TC_TOK_OROR)) {
        flow_stamp_condition(cc, e->a); flow_stamp_condition(cc, e->b);
        return;
    }
    if (e->kind == TC_E_UNARY && e->op == TC_TOK_BANG && e->a && e->a->kind == TC_E_BINARY)
        flow_stamp_condition(cc, e->a);
    int t;
    if (cond_constant(cc, e, &t)) e->const_truth = t ? 1 : 2;
}

static int flow_call_never(void *ctx, const tc_flow *f) {
    (void)ctx;
    tc_sem *t = f->node ? (tc_sem *)f->node->sem : NULL;
    return t && t->kind == TCS_NEVER;
}

static void *nl_start(void *v)  { return ((nctx *)v)->declared; }

/* Can a value of type `t`, assigned to a place of type `elem?`, not be null? */
static int assigned_non_null(tc_check *cc, tc_sem *t, tc_sem *elem) {
    if (tc_sem_unqual(cc->sem, t) == tc_sem_unqual(cc->sem, elem)) return 1;
    switch (t->kind) {
        case TCS_NULLABLE: case TCS_NULL: case TCS_ANY: case TCS_NAMED: case TCS_ERROR:
        case TCS_VOID: case TCS_NEVER: case TCS_UNION: case TCS_JOIN: return 0;
        default: return 1;
    }
}

/* Spec 3.5.4: an assignment replaces the fact with the assigned value's type, within the declared
 * type. Only nullability is kept: `T?` becomes `T`, and everything else the declared type. The right
 * side's type is read from its stamp. Calling type_of() from inside a flow query would MEMOIZE a type
 * on that node before its own inference has settled, and generic join inference collapsed to `any`
 * when this code did exactly that. No stamp yet, on a back edge, gives the declared type; a bare
 * name can still ask what it is narrowed to, so `prev = next` in a loop stays non-null. */
static void *nl_assign(void *v, const tc_flow *f) {
    nctx *n = (nctx *)v;
    tc_expr *rhs = f ? f->node : NULL;
    if (!rhs || (f->flags & TC_FLOW_PART)) return n->declared;   /* foreach, parameter, pattern, destructuring */
    tc_sem *dcl = n->declared;
    while (rhs && rhs->kind == TC_E_ASSIGN) {            /* `k = y = v` stores `v` in both (spec 2.9.24) */
        if (rhs->op == TC_TOK_ASSIGN) rhs = rhs->b;
        else if (rhs->c) rhs = rhs->c;                   /* `x op= e` stores `x op e`: the operator node built on `c` */
        else if (rhs->sem) return dcl && dcl->kind == TCS_NULLABLE ? dcl->elem : dcl;   /* a number's operator gives a number */
        else break;
    }
    if (!rhs || !dcl || dcl->kind != TCS_NULLABLE) return dcl;
    tc_sem *t = (tc_sem *)rhs->sem;
    if (t) return assigned_non_null(n->cc, t, dcl->elem) ? dcl->elem : dcl;
    tc_dataflow_unsettled();
    if (rhs->kind != TC_E_IDENT) return dcl;
    const tc_flow_use *ru = rhs->flow;
    tc_sym *sy = ru && ru->binding_name ? tc_scope_find_binding(n->scope, ru->binding_name) : NULL;
    if (!sy && n->scope && (!ru || !ru->binding_name || !key_scope(n->scope)->fn_boundary))
        sy = tc_scope_lookup(key_scope(n->scope), rhs->name, rhs->namelen);
    if (!sy || !sy->type) return dcl;
    tc_sem *src = flow_type_at(n->cc, rhs, (tc_sem *)sy->type);
    return src == dcl->elem ? src : dcl;
}

/* The fact on a provably-unreachable path. Deliberately the DECLARED type and not
 * `never`: this result reaches CODEGEN through `expr_sem`, and a `never`-typed expression
 * has no representation to lower — it miscompiles into a crash rather than producing a
 * diagnostic. Dead code's type is semantically irrelevant, so the conservative answer
 * costs nothing and turns any residual graph-reachability bug into a harmless
 * imprecision instead of a segfault. (Cost of learning this: 26 corpus programs.) */
/* The lattice BOTTOM — the join identity, not a "safe answer". NULL is what nl_join treats as
 * neutral (`if (!a) return b`), so an unreachable path and a not-yet-resolved loop frame both
 * contribute NOTHING to a merge, which is what bottom means.
 *
 * This used to return `declared`, conflating two different jobs. Returning a real type made
 * bottom NON-neutral: joining it with a narrowed `P` gave `tc_sem_common(P?, P)` = `P?`, so the
 * narrowing was destroyed. merge_frame uses at_never as the recursion BASE CASE, so with NESTED
 * loops — where the inner label's entry-edge walk reaches the still-unresolved enclosing label —
 * every narrowing established before the loops was lost and safe code got a false TCE070
 * (a single loop always has the entry fact in hand first, which
 * is why it took nesting to show).
 *
 * The "never hand codegen an unrepresentable type" rule that motivated `declared` is unaffected:
 * it belongs at the CONSUMER, and both consumers already do it — flow_type_at (`if (!r) r =
 * declared`) and flow_type_ref_at (`return r ? r : declared`). */
static void *nl_never(void *v) { (void)v; return NULL; }

static void *nl_join(void *v, void *a, void *b) {
    nctx *n = (nctx *)v;
    if (!a) return b;
    if (!b) return a;
    if (a == b) return a;
    if (n->declared && (tc_sem_contains_named((tc_sem *)a) || tc_sem_contains_named((tc_sem *)b)))
        return n->declared;                    /* a path that kept `K` says nothing the instance can use */
    tc_sem *c = tc_sem_common(n->cc->sem, (tc_sem *)a, (tc_sem *)b);
    if (c && c->kind != TCS_ERROR) return c;
    /* Both operands are narrowings of the same binding, so the DECLARED type is always
     * a sound upper bound, and the most useful one: `s: Sized` narrowed to A and B is `Sized`
     * again, not their inferred common interface. Without a declared type, that interface. */
    if (n->declared && n->declared->kind != TCS_ANY) return n->declared;
    tc_sem *ci = class_iface_lub(n->cc, (tc_sem *)a, (tc_sem *)b);   /* Dog + Animal */
    return ci ? ci : n->declared;
}

static void nl_limit(void *v) {
    nctx *n = (nctx *)v;
    if (n->limit_hit) return;
    n->limit_hit = 1;
    /* Degrade loudly: the declared type is still returned, but the user is told the
     * analysis gave up rather than silently getting a worse answer. */
    diag(n->cc, n->at, TC_RULE_TCW060,
         "control-flow analysis too deep here; narrowing disabled for this expression");
}

/* Is `cond`'s subject the reference we are asking about? */
static int cond_targets(tc_expr *e, int32_t ref) {
    return e && tc_flow_ref_of(e) == ref;
}

static tc_sem *effect_expr_type(nctx *n, const tc_expr *e);

static tc_sem *effect_base(tc_sem *t) {
    return t && t->kind == TCS_NULLABLE ? t->elem : t;
}

static int effect_scalar(tc_sem *t) {
    t = effect_base(t);
    return t && (is_num(t->kind) || t->kind == TCS_BOOL ||
                 t->kind == TCS_STRING || t->kind == TCS_NULL || sem_is_int_enum(t));
}

static int effect_builtin_not(tc_sem *t) {
    t = effect_base(t);
    if (!t) return 0;
    if (effect_scalar(t) || t->kind == TCS_ARRAY || t->kind == TCS_FUNCTION) return 1;
    if (t->kind == TCS_STRUCT) return !t->decl && !t->name;
    if (t->kind != TCS_NOMINAL || !t->decl) return 0;
    if (sem_is_builtin_decl(t->decl)) return 1;
    tc_decl *d = (tc_decl *)t->decl;
    if (d->kind != TC_D_TYPE || !d->aliased || d->aliased->nsupers) return 0;
    for (int i = 0; i < d->aliased->nmethods; i++)
        if (tc_method_answers_to(&d->aliased->methods[i], "!", 1)) return 0;
    return d->aliased->kind == TC_T_CLASS || d->aliased->kind == TC_T_INTERFACE ||
           d->aliased->kind == TC_T_VARIANT || d->aliased->kind == TC_T_ENUM ||
           d->aliased->kind == TC_T_STRENUM || d->aliased->kind == TC_T_OPAQUE;
}

static int effect_operation_builtin(nctx *n, const tc_expr *e) {
    if (!e || e->rmethod) return 0;
    switch (e->kind) {
        case TC_E_NEW:
            return e->type && e->type->kind == TC_T_ARRAY;
        case TC_E_BINARY: {
            if (e->op == TC_TOK_EQ || e->op == TC_TOK_NE || e->op == TC_TOK_ANDAND ||
                e->op == TC_TOK_OROR || e->op == TC_TOK_COALESCE) return 1;
            return effect_expr_type(n, e) != NULL;
        }
        case TC_E_INDEX: {
            tc_sem *base = effect_base(effect_expr_type(n, e->a));
            return base && (base->kind == TCS_ARRAY || base->kind == TCS_STRING);
        }
        case TC_E_ASSIGN: {
            if (e->op == TC_TOK_ASSIGN) {
                if (e->a && e->a->kind == TC_E_INDEX) {
                    tc_sem *base = effect_base(effect_expr_type(n, e->a->a));
                    return base && base->kind == TCS_ARRAY;
                }
                return 1;
            }
            return effect_expr_type(n, e) != NULL;
        }
        case TC_E_UNARY:
        case TC_E_POSTOP:
            return effect_expr_type(n, e) != NULL;
        default:
            return 0;
    }
}

/* Use checked binding identities and declared fields, never narrowed expression memos
 * or a future occurrence's name resolved in the current query scope. */
static tc_sem *effect_expr_type(nctx *n, const tc_expr *e) {
    if (!e || e->rmethod) return NULL;
    if (n->declared && n->ref != TC_REF_NONE && tc_flow_ref_of(e) == n->ref) return n->declared;
    switch (e->kind) {
        case TC_E_IDENT: {
            tc_sym *y = origin_sym(n->scope, e->flow);
            return y ? (y->decl_type ? y->decl_type : y->type) : NULL;
        }
        case TC_E_THIS:
            return n->cc->this_type;
        case TC_E_MEMBER: {
            tc_sem *base = effect_base(effect_expr_type(n, e->a));
            if (!base || !e->name) return NULL;
            if (base->kind == TCS_STRUCT) {
                for (int i = 0; i < base->nmembers; i++)
                    if (name_eq(base->fnames[i], base->fnamelens[i], e->name, e->namelen)) return base->members[i];
                return NULL;
            }
            if (base->kind != TCS_NOMINAL || !base->decl || sem_is_builtin_decl(base->decl)) return NULL;
            tc_decl *d = base->decl;
            if (d->kind != TC_D_TYPE || !d->aliased) return NULL;
            for (int i = 0; i < d->aliased->nattrs; i++) {
                tc_attr *a = &d->aliased->attrs[i];
                if (a->is_static || (!a->type && !a->init) || !name_eq(a->name, a->namelen, e->name, e->namelen)) continue;
                tc_sem *t = attr_type(n->cc, d, a);
                if (d->ngenerics) {
                    if (d->ngenerics > TC_MAX_GENERICS || base->nmembers != d->ngenerics) return NULL;
                    tc_gbind binds[TC_MAX_GENERICS];
                    for (int k = 0; k < d->ngenerics; k++)
                        binds[k] = (tc_gbind){ d->generics[k].name, d->generics[k].namelen, base->members[k] };
                    t = tc_subst(n->cc->sem, t, binds, d->ngenerics);
                }
                return t;
            }
            return NULL;
        }
        case TC_E_INT: return P(n->cc, TCS_INT);
        case TC_E_FLOAT: return P(n->cc, TCS_F32);
        case TC_E_DOUBLE: return P(n->cc, TCS_F64);
        case TC_E_BOOL: return P(n->cc, TCS_BOOL);
        case TC_E_STR: return P(n->cc, TCS_STRING);
        case TC_E_NULL: return P(n->cc, TCS_NULL);
        case TC_E_ARRAY:
            return tc_sem_array(n->cc->sem, P(n->cc, TCS_ANY));
        case TC_E_NEW:
            return e->type && e->type->kind == TC_T_ARRAY ? tc_sem_array(n->cc->sem, P(n->cc, TCS_ANY)) : NULL;
        case TC_E_DENULL:
            return effect_base(effect_expr_type(n, e->a));
        case TC_E_IS:
            return P(n->cc, TCS_BOOL);
        case TC_E_INDEX: {
            tc_sem *base = effect_base(effect_expr_type(n, e->a));
            return base && base->kind == TCS_ARRAY ? base->elem :
                   base && base->kind == TCS_STRING ? base : NULL;
        }
        case TC_E_UNARY:
        case TC_E_POSTOP: {
            tc_sem *a;
            if ((e->op == TC_TOK_INC || e->op == TC_TOK_DEC) && e->a && e->a->kind == TC_E_INDEX) {
                tc_sem *base = effect_base(effect_expr_type(n, e->a->a));
                if (!base || base->kind != TCS_ARRAY) return NULL;
                a = base->elem;
            } else a = effect_expr_type(n, e->a);
            if (e->op == TC_TOK_BANG) return effect_builtin_not(a) ? P(n->cc, TCS_BOOL) : NULL;
            if (!effect_scalar(a)) return NULL;
            return e->op == TC_TOK_HASH ? P(n->cc, TCS_STRING) : effect_base(a);
        }
        case TC_E_ASSIGN: {
            tc_sem *a;
            if (e->a && e->a->kind == TC_E_INDEX) {
                tc_sem *base = effect_base(effect_expr_type(n, e->a->a));
                if (!base || base->kind != TCS_ARRAY) return NULL;
                a = base->elem;
            } else a = effect_expr_type(n, e->a);
            if (e->op == TC_TOK_ASSIGN) return a;
            tc_sem *b = effect_expr_type(n, e->b);
            return effect_scalar(a) && effect_scalar(b) ? a : NULL;
        }
        case TC_E_BINARY: {
            if (e->op == TC_TOK_EQ || e->op == TC_TOK_NE || e->op == TC_TOK_ANDAND || e->op == TC_TOK_OROR)
                return P(n->cc, TCS_BOOL);
            tc_sem *a = effect_base(effect_expr_type(n, e->a)), *b = effect_base(effect_expr_type(n, e->b));
            if (e->op == TC_TOK_COALESCE) return a == b ? a : NULL;
            if (!effect_scalar(a) || !effect_scalar(b)) return NULL;
            if (e->op == TC_TOK_LT || e->op == TC_TOK_LE || e->op == TC_TOK_GT || e->op == TC_TOK_GE)
                return P(n->cc, TCS_BOOL);
            if (e->op == TC_TOK_PLUS && (a->kind == TCS_STRING || b->kind == TCS_STRING)) return P(n->cc, TCS_STRING);
            return a;
        }
        default:
            return NULL;
    }
}

/* ---- what can end a path fact -------------------------------------------------------------------
 *
 * A path is a chain of links: `o.a.b` is field b of o.a, then field a of o. A local root cannot be
 * reached from outside this frame, so it is no link; a bare name that is no local is one. Every
 * link counts: a callee that writes `a` ends a fact about `o.a.b`. */

typedef int (*link_test)(nctx *n, const char *name, int len, tc_sem *holder, const void *arg);

static int any_link(nctx *n, link_test test, const void *arg) {
    for (const tc_expr *e = n->at; e; e = e->a) {
        if (e->kind == TC_E_MEMBER) {
            if (test(n, e->name, e->namelen, effect_expr_type(n, e->a), arg)) return 1;
            continue;
        }
        return e->kind == TC_E_IDENT && tc_flow_ref_is_path(tc_flow_ref_of(e)) && test(n, e->name, e->namelen, NULL, arg);
    }
    return 0;
}

static int link_in_summary(nctx *n, const char *name, int len, tc_sem *holder, const void *arg) {
    return tc_writes_field(n->cc, arg, name, len, holder);
}

typedef struct { const char *name; int len; tc_sem *holder; } field_write;

static int link_is_write(nctx *n, const char *name, int len, tc_sem *holder, const void *arg) {
    const field_write *w = arg;
    return name_eq(name, len, w->name, w->len) && tc_writes_alias(n->cc, holder, w->holder);
}

/* The field or outer name a write stores to, NULL for anything else. */
static const tc_expr *write_target(const tc_expr *e) {
    int writes = e->kind == TC_E_ASSIGN ||
                 ((e->kind == TC_E_UNARY || e->kind == TC_E_POSTOP) && (e->op == TC_TOK_INC || e->op == TC_TOK_DEC));
    const tc_expr *t = writes ? e->a : NULL;
    if (!t) return NULL;
    if (t->kind == TC_E_MEMBER) return t;
    const tc_flow_use *use = t->flow;
    return t->kind == TC_E_IDENT && (!use || (use->flags & TC_FLOW_USE_PATH)) ? t : NULL;
}

/* Alias class: the field name, and two holders that can be one object. */
static int write_reaches_path(nctx *n, const tc_expr *t) {
    field_write w = { t->name, t->namelen, t->kind == TC_E_MEMBER ? effect_expr_type(n, t->a) : NULL };
    return any_link(n, link_is_write, &w);
}

static int builtin_call_is_quiet(tc_check *cc, const tc_expr *e) {
    const tc_expr *c = e->a;
    tc_sem *r = c && c->kind == TC_E_MEMBER && c->a ? effect_base((tc_sem *)c->a->sem) : NULL;
    if (r) r = tc_sem_unqual(cc->sem, r);
    if (!r || (r->kind != TCS_STRING && r->kind != TCS_ARRAY)) return 0;
    for (int i = 0; i < e->nlist; i++) {
        tc_sem *a = (tc_sem *)e->list[i]->sem;
        if (!a || a->kind == TCS_FUNCTION) return 0;
    }
    return 1;
}

static const void *call_summary(tc_check *cc, const tc_expr *e) {
    const tc_expr *c = e->a;
    tc_method *m = e->rmethod ? e->rmethod : c && c->kind == TC_E_MEMBER ? c->rmethod : NULL;
    if (m) return tc_writes_of(cc, m);
    tc_decl *d = e->rdecl;
    if (!d && c && (c->kind == TC_E_IDENT || c->kind == TC_E_MEMBER)) d = c->rfn;
    return d ? tc_writes_of(cc, d) : NULL;
}

/* Only a body checked with summaries gets to keep a fact past user code. The first check has none
 * and resets; a body that then fails is checked again (tc_check.c). */
static int user_code_resets(nctx *n, const void *s) {
    tc_check *cc = n->cc;
    if (cc->writes) return !s || any_link(n, link_in_summary, s);
    cc->flow_stale = 1;
    if (tl_body_unit && (!cc->nreset_units || cc->reset_units[cc->nreset_units - 1] != tl_body_unit)) {
        if (cc->nreset_units == cc->reset_units_cap) {
            cc->reset_units_cap = cc->reset_units_cap ? cc->reset_units_cap * 2 : 16;
            cc->reset_units = realloc(cc->reset_units, sizeof *cc->reset_units * (size_t)cc->reset_units_cap);
            if (!cc->reset_units) abort();
        }
        cc->reset_units[cc->nreset_units++] = tl_body_unit;
    }
    return 1;
}

static int path_can_change(const tc_expr *use) {
    if (use->kind != TC_E_IDENT) return 1;
    const tc_vardecl *v = use->rvar;
    return !use->rfn && !(v && v->is_const);
}

static int path_call_resets(void *ctx, const tc_flow *f) {
    nctx *n = ctx;
    const tc_expr *e = f->node;
    if (!path_can_change(n->at)) return 0;
    if (e && e->kind == TC_E_BINARY && e->op == TC_TOK_SHL) return 0;   /* a select offer runs no user code */
    if (!e || !e->sem) return user_code_resets(n, NULL);
    if (tc_writes_variant_ctor(n->cc, e)) return 0;
    if (n->cc->writes && builtin_call_is_quiet(n->cc, e)) return 0;
    return user_code_resets(n, n->cc->writes ? call_summary(n->cc, e) : NULL);
}

static int path_assign_resets(void *ctx, const tc_flow *f) {
    nctx *n = ctx;
    for (const tc_expr *e = n->at->a; e; e = e->a) if (tc_flow_ref_of(e) == f->ref) return 1;
    return 0;
}

static int path_effect_resets(void *ctx, const tc_flow *f) {
    nctx *n = ctx;
    const tc_expr *e = f->node;
    if (f->flags & TC_FLOW_ITERATE) {
        tc_sem *over = e ? effect_base((tc_sem *)e->sem) : NULL;
        if (over) over = tc_sem_unqual(n->cc->sem, over);
        return !over || (over->kind != TCS_ARRAY && over->kind != TCS_STRING);
    }
    const tc_expr *t = e ? write_target(e) : NULL;
    if (t && write_reaches_path(n, t)) return 1;
    if (effect_operation_builtin(n, e)) return 0;
    if (e && e->sem && e->rmethod && e->kind != TC_E_NEW && e->kind != TC_E_ASSIGN)
        return user_code_resets(n, n->cc->writes ? tc_writes_of(n->cc, e->rmethod) : NULL);
    return 1;                                    /* `new`, an index setter, suspension, or not typed yet */
}

/* A field or path reference answers to all of the above; a local to none of them. */
static void opt_in_path(tc_lattice *lat, const tc_expr *use) {
    if (!(((const tc_flow_use *)use->flow)->flags & TC_FLOW_USE_PATH)) return;
    lat->reset_on_closure = 1;
    lat->reset_at_effect = path_effect_resets;
    lat->reset_at_call = path_call_resets;
    lat->reset_at_assign = path_assign_resets;
}

/* ---- saved conditions ----------------------------------------------------------------------------
 *
 * `let ok = x != null` never reassigned: where `ok` is tested, its initializer is tested again, for
 * each reference it names that is still what it was. That is a walk from the test back to just
 * before the initializer ran, in which any ASSIGN or effect that would end the fact on a direct
 * check ends this one. The Boolean's value proves nothing by itself. Limits below are this
 * compiler's, not the language's: past them the program needs a fresh check. */
enum { TC_SAVED_MAX_DEPTH = 4, TC_SAVED_BUDGET = 10000 };

static char saved_ok, saved_stale;
static void *sv_stale(void *v) { (void)v; return &saved_stale; }
static void *sv_assign(void *v, const tc_flow *f) { (void)v; (void)f; return &saved_stale; }
static void *sv_never(void *v) { (void)v; return NULL; }
static void *sv_join(void *v, void *a, void *b) {
    (void)v;
    if (!a) return b;
    if (!b) return a;
    return a == b ? a : &saved_stale;
}

static tc_vardecl *saved_var(const tc_expr *e) {
    const tc_flow_use *use = e && e->kind == TC_E_IDENT ? e->flow : NULL;
    tc_vardecl *v = use ? use->saved : NULL;
    return v && !v->reassigned && !v->dkind && v->init && v->init_flow ? v : NULL;
}

/* The place in a condition that tests `ref`. */
static tc_expr *saved_dependency(tc_expr *e, int32_t ref, int depth) {
    if (!e || depth > TC_SAVED_MAX_DEPTH) return NULL;
    if (tc_flow_ref_of(e) == ref) return e;
    tc_vardecl *v = saved_var(e);
    if (v) return saved_dependency(v->init, ref, depth + 1);
    tc_expr *r = NULL;
    switch (e->kind) {
        case TC_E_BINARY:
            r = saved_dependency(e->a, ref, depth);
            return r ? r : saved_dependency(e->b, ref, depth);
        case TC_E_UNARY: case TC_E_IS:
            return saved_dependency(e->a, ref, depth);
        case TC_E_CALL:
            for (int i = 0; i < e->nlist && !r; i++) r = saved_dependency(e->list[i], ref, depth);
            return r;
        default: return NULL;
    }
}

static int nl_can_follow_null(void *ctx, const tc_expr *value, int is_null);

/* Is `dep` still what it was when `v` was initialized, on every path to the test `cond`? */
static int saved_valid(nctx *n, const tc_expr *cond, tc_vardecl *v, tc_expr *dep) {
    nctx at = *n;
    at.at = dep; at.ref = tc_flow_ref_of(dep);
    tc_lattice lat = {
        .ctx = &at, .tag = TC_DF_SAVED,
        .ckey = (uint64_t)(uintptr_t)v->init_flow ^ ((uint64_t)(uintptr_t)key_scope(n->scope) * 31u),
        .at_start = sv_stale, .at_assign = sv_assign, .join = sv_join, .at_never = sv_never,
        .can_follow_null = nl_can_follow_null, .at_call = flow_call_never, .on_limit = nl_limit,
        .anchor = v->init_flow, .anchor_fact = &saved_ok, .budget = TC_SAVED_BUDGET,
    };
    opt_in_path(&lat, dep);
    return tc_dataflow_query(&lat, tc_flow_at(cond), at.ref) == &saved_ok;
}

typedef void *(*narrow_fn)(void *ctx, void *in, tc_expr *cond, int sense);
typedef void *(*join_fn)(void *ctx, void *a, void *b);

/* What a saved condition proves about the queried reference, once its dependency holds. */
static void *narrow_saved(nctx *n, void *in, tc_expr *cond, int sense, narrow_fn narrow) {
    tc_vardecl *v = saved_var(cond);
    if (!v || n->inlined >= TC_SAVED_MAX_DEPTH) return in;
    tc_expr *dep = saved_dependency(v->init, n->ref, 0);
    if (!dep || !saved_valid(n, cond, v, dep)) return in;
    n->inlined++;
    void *out = narrow(n, in, v->init, sense);
    n->inlined--;
    return out;
}

/* `&&` and `||` reach a lattice only from an initializer: the graph split the direct ones. */
static void *narrow_logic(nctx *n, void *in, tc_expr *c, int sense, narrow_fn narrow, join_fn join) {
    if ((c->op == TC_TOK_ANDAND) == (sense != 0)) return narrow(n, narrow(n, in, c->a, sense), c->b, sense);
    return join(n, narrow(n, in, c->a, sense), narrow(n, narrow(n, in, c->a, !sense), c->b, sense));
}

/* Spec 3.5.1: the values of `t` that fit `in`. An incoming type that already fits `t` stays; a
 * constructor named without arguments takes the arguments of the value's variant. */
static tc_sem *narrow_to(tc_check *cc, tc_sem *in, tc_sem *t) {
    if (!t || t->kind == TCS_ERROR) return in;
    if (in->kind == TCS_NULLABLE) {
        tc_sem *out = narrow_to(cc, in->elem, t->kind == TCS_NULLABLE ? t->elem : t);
        return t->kind == TCS_NULLABLE ? tc_sem_nullable(cc->sem, out) : out;
    }
    if (t->kind == TCS_NULLABLE) t = t->elem;
    if (t->kind == TCS_NOMINAL && t->ctor && t->nmembers == 0 &&
        in->kind == TCS_NOMINAL && in->decl == t->decl && in->nmembers > 0)
        return read_through(cc, in, tc_sem_vctor(cc->sem, t->decl, t->name, t->namelen,
                                                 in->members, in->nmembers, t->ctor, t->ctorlen));
    if (!tc_sem_contains_named(in) && !tc_sem_contains_named(t) &&
        prove_checked_type_readonly(cc, tc_sem_unqual(cc->sem, in), tc_sem_unqual(cc->sem, t), TC_REL_CONVERSION_FREE) > 0)
        return in;
    return read_through(cc, in, t);
}

static int never_null(const tc_sem *t) {
    switch (t->kind) {
        case TCS_INT: case TCS_UINT: case TCS_BYTE: case TCS_F32: case TCS_F64:
        case TCS_BOOL: case TCS_STRING: case TCS_ARRAY: case TCS_TUPLE:
        case TCS_FUNCTION: case TCS_STRUCT: case TCS_NOMINAL: case TCS_JOIN: return 1;
        default: return 0;
    }
}

static void *nl_narrow(void *v, void *vin, tc_expr *cond, int sense) {
    nctx *n = (nctx *)v;
    tc_check *cc = n->cc;
    tc_sem *in = (tc_sem *)vin;
    if (!in || !cond) return vin;

    switch (cond->kind) {
        case TC_E_UNARY:
            if (cond->op == TC_TOK_BANG && effect_operation_builtin(n, cond))
                return nl_narrow(v, vin, cond->a, !sense);
            return vin;
        case TC_E_BINARY: {
            if (cond->op == TC_TOK_ANDAND || cond->op == TC_TOK_OROR) return narrow_logic(n, vin, cond, sense, nl_narrow, nl_join);
            if (cond->op != TC_TOK_EQ && cond->op != TC_TOK_NE) return vin;
            if (cond->rmethod) return vin;
            tc_expr *id = NULL;
            if (cond->b && cond->b->kind == TC_E_NULL && cond_targets(cond->a, n->ref)) id = cond->a;
            else if (cond->a && cond->a->kind == TC_E_NULL && cond_targets(cond->b, n->ref)) id = cond->b;
            if (!id) return vin;
            int ne = (cond->op == TC_TOK_NE);
            int nonnull = sense ? ne : !ne;
            if (nonnull) return in->kind == TCS_NULLABLE ? in->elem : in;
            return never_null(in) ? NULL : tc_sem_prim(cc->sem, TCS_NULL);
        }
        case TC_E_IDENT:
        case TC_E_MEMBER:                      /* bare `if x` / `if this.f` — truthiness, NOT `!= null` */
            if (!cond_targets(cond, n->ref)) return narrow_saved(n, vin, cond, sense, nl_narrow);
            if (in->kind != TCS_NULLABLE) return vin;
            if (sense) return in->elem;        /* truthy ⇒ definitely non-null, whatever the payload */
            /* FALSY is only equivalent to "is null" when truthiness is CONTENT-BLIND, i.e. when the
             * payload can never be falsy on its own (a non-null string/array/class is truthy even
             * when empty). Otherwise truthiness is the null test AND a zero/false test, so a falsy
             * value may still be non-null — 0 and false are falsy.
             * Narrowing it to `null` here claimed the opposite, which made a following `x == null`
             * fold to TRUE for a plain `false` (a silent wrong answer, not just a bad diagnostic)
             * and made `!x` fail TCE09019 because bare `null` is not an operand `!` accepts.
             *
             * The test must be "provably content-blind", NOT "provably a basic": narrowing runs on
             * the generic body BEFORE monomorphization, so a `T?` payload is an unsubstituted type
             * parameter that could turn out to be either. `is_bnt` answered no for it and the edge
             * wrongly took the pointer branch; it also
             * answered no for an ENUM payload, which is a backing integer and so falsy at 0.
             * `sem_never_falsy` is true only for the kinds that really are content-blind, leaving
             * every unknown — generics included — on the conservative side. */
            return sem_never_falsy(in->elem) ? tc_sem_prim(cc->sem, TCS_NULL) : vin;

        case TC_E_IS: {
            if (!cond->type || !cond_targets(cond->a, n->ref)) return vin;
            tc_sem *t = tc_lower_type_scoped(cc->sem, key_scope(n->scope), cond->type);
            if (sense && t && t->kind == TCS_NULL && never_null(in)) return NULL;
            if (sense) return narrow_to(cc, in, t);
            /* The null test negates, and so does a test that covers the whole incoming element. */
            if (t && t->kind == TCS_NULL && in->kind == TCS_NULLABLE) return in->elem;
            if (t && in->kind == TCS_NULLABLE && is_answer_of(cc, in, t) == IS_UNLESS_NULL)
                return tc_sem_prim(cc->sem, TCS_NULL);
            return vin;
        }
        case TC_E_CALL: {                      /* only a resolved guard narrows, on success */
            int gi = cond->guard_index - 1;
            if (!sense || gi < 0 || gi >= cond->nlist || !cond_targets(cond->list[gi], n->ref)) return vin;
            return narrow_to(cc, in, (tc_sem *)cond->guard_claim);
        }
        default: return vin;
    }
}

/* A pattern tested on the reference. The true edge holds what the pattern covers; the false edge
 * only loses null, since a type or constructor leaves the declared type open. */
static void *nl_pattern(void *v, void *vin, tc_expr *pat, int sense) {
    nctx *n = (nctx *)v;
    tc_check *cc = n->cc;
    tc_sem *in = (tc_sem *)vin;
    if (!in) return vin;
    tc_sem *base = in->kind == TCS_NULLABLE ? in->elem : in;
    if (pat->kind == TC_E_NULL) return sense ? tc_sem_prim(cc->sem, TCS_NULL) : (void *)base;
    if (!sense || pat->kind == TC_E_WILDCARD) return vin;
    if (pat->pat_ctor) {
        if (base->kind != TCS_NOMINAL || base->decl != pat->pat_variant) return base;
        return tc_sem_vctor(cc->sem, pat->pat_variant, base->name, base->namelen, base->members, base->nmembers,
                            pat->pat_ctor->name, pat->pat_ctor->namelen);
    }
    if (pat->kind == TC_E_IDENT && !pat->rdecl) return vin;
    if (pat->pat_type) {
        tc_sem *pt = (tc_sem *)pat->pat_type;
        return pt->kind == TCS_ERROR ? vin : narrow_to(cc, in, pt);
    }
    return base;
}

static int scope_can_follow_null(tc_scope *scope, const tc_expr *value, int is_null) {
    if (!value) return 1;
    switch (value->kind) {
        case TC_E_NULL: return is_null;
        case TC_E_INT: case TC_E_FLOAT: case TC_E_DOUBLE:
        case TC_E_STR: case TC_E_BINSTR: case TC_E_BOOL: return !is_null;
        case TC_E_IDENT: break;
        default: return 1;
    }
    tc_sym *sym = origin_sym(scope, value->flow);
    tc_sem *type = sym ? (sym->decl_type ? sym->decl_type : sym->type) : NULL;
    if (!type) return 1;
    switch (type->kind) {
        case TCS_NULL: return is_null;
        case TCS_INT: case TCS_UINT: case TCS_BYTE: case TCS_F32: case TCS_F64:
        case TCS_BOOL: case TCS_STRING: case TCS_ARRAY: case TCS_TUPLE:
        case TCS_FUNCTION: case TCS_STRUCT: case TCS_NOMINAL: return !is_null;
        default: return 1;
    }
}

static int nl_can_follow_null(void *ctx, const tc_expr *value, int is_null) {
    return scope_can_follow_null(((nctx *)ctx)->scope, value, is_null);
}

static tc_sem *narrowed_at(tc_check *cc, tc_expr *use, tc_sem *declared);

/* Definite assignment: has `ref` been written on every path reaching `at`? A call writes
 * nothing. An unreachable point has no path at all, and the depth limit answers "assigned"
 * rather than report a program it could not follow. */
enum { IA_UNSET = 1, IA_SET = 2 };
static void *ia_start(void *v) { (void)v; return (void *)(uintptr_t)IA_UNSET; }
static void *ia_assign(void *v, const tc_flow *f) { (void)v; (void)f; return (void *)(uintptr_t)IA_SET; }
static void *ia_join(void *v, void *a, void *b) {
    (void)v;
    if (!a) return b;
    if (!b) return a;
    return a == b ? a : (void *)(uintptr_t)IA_UNSET;
}
static void *ia_never(void *v) { (void)v; return NULL; }
static void ia_limit(void *v) { *(int *)v = 1; }

flow_assigned flow_assigned_at(tc_check *cc, tc_flow *at, int32_t ref) {
    (void)cc;
    int limit = 0;
    tc_lattice lat = {
        .ctx = &limit, .tag = TC_DF_INIT, .ckey = 0,
        .at_start = ia_start, .at_assign = ia_assign, .join = ia_join, .at_never = ia_never,
        .at_call = flow_call_never, .on_limit = ia_limit,
    };
    void *r = tc_dataflow_query(&lat, at, ref);
    if (limit) return FLOW_ASSIGNED;
    if (!r) return FLOW_NO_PATH;
    return (uintptr_t)r == IA_SET ? FLOW_ASSIGNED : FLOW_UNASSIGNED;
}

/* The type of `use` after flow narrowing. `declared` is the symbol's bound type. */
tc_sem *flow_type_at(tc_check *cc, tc_expr *use, tc_sem *declared) {
    return read_through(cc, declared, narrowed_at(cc, use, declared));
}

static tc_sem *narrowed_at(tc_check *cc, tc_expr *use, tc_sem *declared) {
    if (!use || !use->flow || !declared) return declared;
    nctx n;
    n.cc = cc; n.scope = cc->scope; n.declared = declared;
    n.ref = tc_flow_ref_of(use); n.at = use; n.limit_hit = 0; n.inlined = 0;
    tc_lattice lat = {
        .ctx = &n, .tag = TC_DF_TYPE,
        .ckey = (uint64_t)(uintptr_t)key_scope(cc->scope) ^ ((uint64_t)(uintptr_t)declared * 31u),
        .at_start = nl_start, .at_assign = nl_assign,
        .narrow = nl_narrow, .narrow_pattern = nl_pattern, .join = nl_join, .at_never = nl_never,
        .can_follow_null = nl_can_follow_null, .at_call = flow_call_never,
        .equal = NULL, .on_limit = nl_limit,
    };
    opt_in_path(&lat, use);
    tc_sem *r = (tc_sem *)tc_dataflow_at_use(&lat, use);
    if (!r) {                                  /* dead code is still checked: give it the facts of its own path */
        lat.through_dead = 1;
        r = (tc_sem *)tc_dataflow_at_use(&lat, use);
    }
    if (!r) r = declared;
    /* `if r is Result.Ok { … }` narrows the TYPE to the constructor, not only the tag, so
     * `let x: Result.Ok<int, string> = r` inside the guard type-checks. The tag lattice still
     * owns the fact (it also survives `r = x as! V.Ctor` assignments); this projects it onto
     * the type. Guarded on "bare variant nominal" so ordinary uses never pay for the second
     * dataflow query. */
    if (r->kind == TCS_NOMINAL && !r->ctor && !sem_is_builtin_decl(r->decl)) {
        tc_decl *vd = (tc_decl *)r->decl;
        if (vd && vd->kind == TC_D_TYPE && vd->aliased && vd->aliased->kind == TC_T_VARIANT) {
            const ctor_fact *cf = flow_ctor_at(cc, use);
            if (cf) r = tc_sem_vctor(cc->sem, vd, r->name, r->namelen, r->members, r->nmembers,
                                     cf->name, cf->len);
        }
    }
    return r;
}

static void *cl_start(void *v)  { (void)v; return NULL; }

static void *cl_never(void *v)  {
    static ctor_set dead = { NULL, 0 };
    (void)v;
    return &dead;
}

/* The variant decl a dotted `V.Ctor` type reference names (or NULL), and the ctor's index in it. */
static tc_decl *ctor_decl_of_typeref(tc_check *cc, tc_scope *sc, tc_type *t, int *ctor_idx) {
    *ctor_idx = -1;
    if (!t || t->kind != TC_T_NAME || !t->name) return NULL;
    int dot = -1;
    for (int k = t->namelen - 1; k >= 0; k--) if (t->name[k] == '.') { dot = k; break; }
    if (dot < 0) return NULL;
    tc_sem *ts = tc_lower_type_scoped(cc->sem, sc, t);
    if (ts && ts->kind == TCS_NULLABLE) ts = ts->elem;
    tc_decl *td = ts && ts->kind == TCS_NOMINAL && !sem_is_builtin_decl(ts->decl) ? (tc_decl *)ts->decl : NULL;
    if (!td || td->kind != TC_D_TYPE || !td->aliased || td->aliased->kind != TC_T_VARIANT) return NULL;
    if (td->aliased->nctors > 64) return NULL;                   /* the bitmask cannot represent it — no fact */
    const char *cn = t->name + dot + 1; int cl = t->namelen - dot - 1;
    for (int i = 0; i < td->aliased->nctors; i++)
        if (name_eq(td->aliased->ctors[i].name, td->aliased->ctors[i].namelen, cn, cl)) { *ctor_idx = i; break; }
    return *ctor_idx >= 0 ? td : NULL;
}

static ctor_set *cset_new(tc_check *cc, tc_decl *vd, uint64_t live) {
    ctor_set *cs = tc_arena_alloc(cc->scratch, sizeof *cs);
    cs->vd = vd; cs->live = live;
    return cs;
}

static uint64_t cset_all(tc_decl *vd) {
    int n = vd->aliased->nctors;
    return n >= 64 ? ~(uint64_t)0 : (((uint64_t)1 << n) - 1);
}

/* A write sets the tag when the value is a narrowing cast (`let r = x as? V.Ctor`,
 * `r = x as! V.Ctor`) and clears it otherwise. This subsumes what used to be a
 * declaration-time stamp on the symbol. */
static void *cl_assign(void *v, const tc_flow *f) {
    nctx *n = (nctx *)v;
    tc_expr *rhs = f ? f->node : NULL;
    if (rhs && rhs->kind == TC_E_ASSIGN) rhs = rhs->b;
    if (rhs && rhs->kind == TC_E_DENULL) rhs = rhs->a;
    if (!rhs || rhs->kind != TC_E_CAST || rhs->cast_op != TC_CAST_AS_QUESTION) return NULL;
    int ci; tc_decl *vd = ctor_decl_of_typeref(n->cc, key_scope(n->scope), rhs->type, &ci);
    return vd ? cset_new(n->cc, vd, (uint64_t)1 << ci) : NULL;
}

static int cl_equal(void *v, void *a, void *b) {
    (void)v;
    if (a == b) return 1;
    if (!a || !b) return 0;
    ctor_set *x = (ctor_set *)a, *y = (ctor_set *)b;
    return x->vd == y->vd && x->live == y->live;
}

/* Two paths: the UNION of what each allows. Unknown absorbs; an unreachable (empty) side is
 * the identity; sets over different decls cannot be combined. */
static void *cl_join(void *v, void *a, void *b) {
    nctx *n = (nctx *)v;
    ctor_set *x = (ctor_set *)a, *y = (ctor_set *)b;
    if (x && x->live == 0) return b;
    if (y && y->live == 0) return a;
    if (!x || !y) return NULL;
    if (x->vd != y->vd) return NULL;
    if (x->live == y->live) return a;
    return cset_new(n->cc, x->vd, x->live | y->live);
}

static void *cl_narrow(void *v, void *vin, tc_expr *cond, int sense) {
    nctx *n = (nctx *)v;
    if (cond && cond->kind == TC_E_IDENT) return narrow_saved(n, vin, cond, sense, cl_narrow);
    if (cond && cond->kind == TC_E_BINARY && (cond->op == TC_TOK_ANDAND || cond->op == TC_TOK_OROR))
        return narrow_logic(n, vin, cond, sense, cl_narrow, cl_join);
    if (cond && cond->kind == TC_E_UNARY && cond->op == TC_TOK_BANG && effect_operation_builtin(n, cond))
        return cl_narrow(v, vin, cond->a, !sense);
    if (!cond || cond->kind != TC_E_IS) return vin;
    if (!cond->type || cond->type->kind != TC_T_NAME) return vin;
    if (!cond_targets(cond->a, n->ref)) return vin;
    int ci; tc_decl *td = ctor_decl_of_typeref(n->cc, key_scope(n->scope), cond->type, &ci);
    if (!td) return vin;                                         /* `x is V` (no ctor) says nothing about the tag */
    uint64_t bit = (uint64_t)1 << ci;
    ctor_set *in = (ctor_set *)vin;
    if (sense) return cset_new(n->cc, td, bit);                  /* true edge: exactly C */
    /* false edge: whatever was live, minus C. Start from ALL of the decl's ctors when nothing
     * was known; a fact over a different decl cannot be refined and is left as it was. */
    uint64_t live = in ? (in->vd == td ? in->live : 0) : cset_all(td);
    if (in && in->vd != td) return vin;
    return cset_new(n->cc, td, live & ~bit);
}

static void *cl_pattern(void *v, void *vin, tc_expr *pat, int sense) {
    nctx *n = (nctx *)v;
    tc_decl *td = pat->pat_variant;
    if (!td || td->aliased->nctors > 64) return vin;
    uint64_t bit = (uint64_t)1 << (pat->pat_ctor - td->aliased->ctors);
    ctor_set *in = (ctor_set *)vin;
    if (sense) return cset_new(n->cc, td, bit);
    if (!pat->pat_whole || (in && in->vd != td)) return vin;
    return cset_new(n->cc, td, (in ? in->live : cset_all(td)) & ~bit);
}

/* The variant constructor `use` is flow-narrowed to, or NULL: the set has exactly ONE
 * survivor (proved directly, or by elimination of every other constructor). */
const ctor_fact *flow_ctor_at(tc_check *cc, tc_expr *use) {
    if (!use || !use->flow) return NULL;
    nctx n;
    n.cc = cc; n.scope = cc->scope; n.declared = NULL;
    n.ref = tc_flow_ref_of(use); n.at = use; n.limit_hit = 0; n.inlined = 0;
    tc_lattice lat = {
        .ctx = &n, .tag = TC_DF_CTOR, .ckey = (uint64_t)(uintptr_t)key_scope(cc->scope),
        .at_start = cl_start, .at_assign = cl_assign,
        .narrow = cl_narrow, .narrow_pattern = cl_pattern, .join = cl_join, .at_never = cl_never,
        .can_follow_null = nl_can_follow_null, .at_call = flow_call_never,
        .equal = cl_equal, .on_limit = NULL,
    };
    opt_in_path(&lat, use);
    const ctor_set *cs = (const ctor_set *)tc_dataflow_at_use(&lat, use);
    if (!cs || cs->live == 0 || (cs->live & (cs->live - 1)) != 0) return NULL;   /* unknown / dead / several */
    int idx = 0; while (!((cs->live >> idx) & 1)) idx++;
    if (idx >= cs->vd->aliased->nctors) return NULL;
    ctor_fact *cf = tc_arena_alloc(cc->scratch, sizeof *cf);
    cf->name = cs->vd->aliased->ctors[idx].name; cf->len = cs->vd->aliased->ctors[idx].namelen;
    return cf;
}

/* `await`, `tryAwait`, `recv` or `tryRecv` on a process, channel, receiver or inbox: the calls
 * whose result slot is usable only under their own Ok status (spec 3.10.3). */
int result_op_call(const tc_expr *e) {
    if (!e || e->kind != TC_E_CALL || !e->a || e->a->kind != TC_E_MEMBER || !e->a->a || e->nlist) return 0;
    const tc_sem *r = (const tc_sem *)e->a->a->sem;
    if (r && r->kind == TCS_NULLABLE) r = r->elem;
    if (!r || r->kind != TCS_NOMINAL) return 0;
    if (r->decl == &tc_b_process)
        return name_eq(e->a->name, e->a->namelen, "await", 5) || name_eq(e->a->name, e->a->namelen, "tryAwait", 8);
    if (r->decl == &tc_b_channel || r->decl == &tc_b_receiver || r->decl == &tc_b_inbox)
        return name_eq(e->a->name, e->a->namelen, "recv", 4) || name_eq(e->a->name, e->a->namelen, "tryRecv", 7);
    return 0;
}

int await_all_call(const tc_expr *e) {
    const tc_expr *m = e && e->kind == TC_E_CALL ? e->a : NULL;
    return m && m->kind == TC_E_MEMBER && m->a && m->a->kind == TC_E_IDENT && name_eq(m->a->name, m->a->namelen, "process", 7) &&
           name_eq(m->name, m->namelen, "awaitAll", 8);
}

/* Is a status at a program point the status of the latest run of `op`? A value assigned before
 * `op` ran again belongs to an earlier run, as a copy kept across a loop's back edge does. */
static char origin_never, origin_stale;
typedef struct { tc_check *cc; const void *op; } octx;
static const void *status_origin(tc_check *cc, tc_flow *at, int32_t ref, const void *op);

static void *ol_start(void *v) { (void)v; return NULL; }
static void *ol_never(void *v) { (void)v; return &origin_never; }
static void *ol_join(void *v, void *a, void *b) {
    (void)v;
    if (a == &origin_never) return b;
    if (b == &origin_never) return a;
    return a == b ? a : NULL;
}
static void *ol_assign(void *v, const tc_flow *f) {
    octx *x = v;
    tc_expr *e = f->node;
    if (e && e->kind == TC_E_ASSIGN && e->op == TC_TOK_ASSIGN) e = e->b;
    if (!e) return NULL;
    if (result_op_call(e)) return e;
    if (e->kind == TC_E_IDENT && e->flow) return (void *)status_origin(x->cc, tc_flow_at(e), tc_flow_ref_of(e), x->op);
    return NULL;
}
static void *ol_node(void *v, const tc_flow *f, int32_t ref) {
    return f->node == ((octx *)v)->op && f->ref != ref ? &origin_stale : NULL;
}

static int ol_call_resets(void *v, const tc_flow *f) { (void)v; (void)f; return 1; }

static const void *status_origin(tc_check *cc, tc_flow *at, int32_t ref, const void *op) {
    if (!at || ref == TC_REF_NONE) return NULL;
    octx x = { cc, op };
    tc_lattice lat = {
        .ctx = &x, .tag = TC_DF_ORIGIN, .ckey = (uint64_t)(uintptr_t)op,
        .at_start = ol_start, .at_assign = ol_assign, .at_node = ol_node,
        .join = ol_join, .at_never = ol_never,
        .at_call = flow_call_never, .reset_at_call = tc_flow_ref_is_path(ref) ? ol_call_resets : NULL,
    };
    return tc_dataflow_query(&lat, at, ref);
}

/* `ChannelStatus.Ok` / `ProcessStatus.Ok`: the case `Ok` of a status enum, never a member of that name. */
static int is_status_ok(const tc_expr *e) {
    return e && e->kind == TC_E_MEMBER && e->enum_case && name_eq(e->name, e->namelen, "Ok", 2) &&
           (e->enum_case->std_mark == TC_STD_CHAN_STATUS || e->enum_case->std_mark == TC_STD_PROC_STATUS);
}

static char result_usable, result_unproven;
typedef struct { tc_check *cc; const void *op; } rctx;

static void *rl_start(void *v) { (void)v; return &result_usable; }
static void *rl_never(void *v) { (void)v; return NULL; }
static void *rl_assign(void *v, const tc_flow *f) {
    return f->node == ((rctx *)v)->op ? &result_unproven : &result_usable;
}
static void *rl_join(void *v, void *a, void *b) {
    (void)v;
    if (!a) return b;
    if (!b) return a;
    return a == b ? a : &result_unproven;
}
static void *rl_narrow(void *v, void *in, tc_expr *cond, int sense) {
    rctx *r = v;
    if (in != &result_unproven || !cond || cond->kind != TC_E_BINARY ||
        (cond->op != TC_TOK_EQ && cond->op != TC_TOK_NE) || (cond->op == TC_TOK_EQ) != (sense != 0)) return in;
    tc_expr *st = is_status_ok(cond->b) ? cond->a : is_status_ok(cond->a) ? cond->b : NULL;
    if (!st || st->kind != TC_E_IDENT || !st->flow) return in;
    return status_origin(r->cc, tc_flow_at(st), tc_flow_ref_of(st), r->op) == r->op ? &result_usable : in;
}
static void *rl_arm(void *v, void *in, const tc_flow *f, int sense) {
    rctx *r = v;
    if (in != &result_unproven || !sense || !is_status_ok(f->node)) return in;
    return status_origin(r->cc, f->antecedent, f->ref, r->op) == r->op ? &result_usable : in;
}

/* May `use`, a read of `s`, touch the result slot `s` holds: is this path under its Ok status? */
int flow_result_usable(tc_check *cc, tc_expr *use, const tc_sym *s) {
    if (!use->flow) return 1;
    rctx r = { cc, s->result_op };
    tc_lattice lat = {
        .ctx = &r, .tag = TC_DF_RESULT, .ckey = (uint64_t)(uintptr_t)s,
        .at_start = rl_start, .at_assign = rl_assign, .narrow = rl_narrow, .narrow_arm = rl_arm,
        .join = rl_join, .at_never = rl_never,
        .at_call = flow_call_never,
    };
    return tc_dataflow_at_use(&lat, use) != &result_unproven;
}

typedef struct { tc_check *cc; const tc_vardecl *all; const tc_expr *ix; } ectx;

static const tc_vardecl untested;

static int is_results(const tc_sym *s) {
    return s->await_all == &untested || s->name == ((const tc_vardecl *)s->await_all)->delems[0];
}

static void warn_unchecked(tc_check *cc, const tc_expr *at, const tc_expr *results) {
    diag(cc, at, TC_RULE_CONCURRENCY_UNCHECKED_ELEMENT,
         "an element of '%.*s' is read where its status is not known to be Ok: a process that did not end with Ok left no result",
         results->namelen, results->name);
}

static int in_await_all_tuple(const tc_check *cc, const tc_expr *e) {
    const tc_expr *t = cc->await_all_tuple;
    for (int i = 0; t && i < t->nlist; i++) if (t->list[i] == e) return 1;
    return 0;
}

/* A tuple that gives both arrays of one awaitAll together (`return (values, statuses)`): the
 * caller gets each result with its status. */
void await_all_tuple(tc_check *cc, const tc_expr *t) {
    const void *results = NULL, *statuses = NULL;
    for (int i = 0; i < t->nlist; i++) {
        const tc_expr *x = t->list[i];
        const tc_sym *s = x && x->kind == TC_E_IDENT ? tc_scope_lookup(cc->scope, x->name, x->namelen) : NULL;
        if (!s || !s->await_all || s->await_all == &untested) continue;
        const tc_vardecl *all = s->await_all;
        if (s->name == all->delems[0]) results = all; else if (s->name == all->delems[1]) statuses = all;
    }
    if (results && results == statuses) cc->await_all_tuple = t;
}

/* `foreach i, st in statuses`: while its body is checked, `st == ProcessStatus.Ok` tests the status at `i`. */
int status_loop_begin(tc_check *cc, const tc_stmt *s) {
    if (!cc->await_all_seen || s->is_range || !s->var1 || !s->var2 || !s->iter || s->iter->kind != TC_E_IDENT ||
        cc->nstatus_loops >= (int)(sizeof cc->status_loops / sizeof cc->status_loops[0])) return 0;
    const tc_sym *y = tc_scope_lookup(cc->scope, s->iter->name, s->iter->namelen);
    if (!y || !y->await_all || y->await_all == &untested || y->name != ((const tc_vardecl *)y->await_all)->delems[1]) return 0;
    int k = cc->nstatus_loops++;
    cc->status_loops[k].elem = s->var1;
    cc->status_loops[k].index = s->var2;
    cc->status_loops[k].all = y->await_all;
    return 1;
}

void await_all_use(tc_check *cc, tc_expr *e, tc_sym *s) {
    int part = (const void *)e == cc->element_base;
    if (is_results(s)) {
        if ((const void *)e == cc->assign_target) s->await_all = NULL;
        else if (!part && !in_await_all_tuple(cc, e)) warn_unchecked(cc, e, e);
        return;
    }
    if (part) return;
    const tc_vardecl *all = s->await_all;
    tc_sym *results = tc_scope_find_binding(cc->scope, all->delems[0]);
    s->await_all = NULL;
    if (results && results->await_all == all) results->await_all = &untested;
}

static int same_index(const tc_expr *a, const tc_expr *b) {
    if (!a || a->kind != b->kind) return 0;
    if (a->kind == TC_E_IDENT) return a->flow && tc_flow_ref_of(a) == tc_flow_ref_of(b);
    return tc_int_literal(a->tok.start) == tc_int_literal(b->tok.start);
}
static void *el_unproven(void *v) { (void)v; return &result_unproven; }
static void *el_assign(void *v, const tc_flow *f) { (void)v; (void)f; return &result_unproven; }
static const char *binding_of(const tc_expr *e) {
    return e && e->kind == TC_E_IDENT && e->flow ? ((const tc_flow_use *)e->flow)->binding_name : NULL;
}

/* `st` is the element at `ix` of the statuses a `foreach i, st` body walks. */
static int loop_status(const ectx *x, const tc_expr *st) {
    const char *elem = binding_of(st), *index = binding_of(x->ix);
    if (!elem || !index) return 0;
    for (int k = 0; k < x->cc->nstatus_loops; k++)
        if (x->cc->status_loops[k].all == x->all && x->cc->status_loops[k].elem == elem && x->cc->status_loops[k].index == index) return 1;
    return 0;
}

static void *el_narrow(void *v, void *in, tc_expr *cond, int sense) {
    const ectx *x = v;
    if (!cond || cond->kind != TC_E_BINARY || (cond->op != TC_TOK_EQ && cond->op != TC_TOK_NE) || (cond->op == TC_TOK_EQ) != (sense != 0)) return in;
    const tc_expr *st = is_status_ok(cond->b) ? cond->a : is_status_ok(cond->a) ? cond->b : NULL;
    if (loop_status(x, st)) return &result_usable;
    if (!st || st->kind != TC_E_INDEX || st->nlist != 1 || !st->a || st->a->kind != TC_E_IDENT || !st->a->flow ||
        ((const tc_flow_use *)st->a->flow)->binding_name != x->all->delems[1] || !same_index(st->list[0], x->ix)) return in;
    return &result_usable;
}

void unchecked_element(tc_check *cc, tc_expr *results, tc_expr *read) {
    if (!cc->await_all_seen || !results || results->kind != TC_E_IDENT || !cc->scope) return;
    const tc_sym *s = tc_scope_lookup(cc->scope, results->name, results->namelen);
    if (!s || !s->await_all || !is_results(s)) return;
    const tc_expr *ix = read && read->nlist == 1 ? read->list[0] : NULL;
    int usable = 0;
    if (s->await_all != &untested && ix && (ix->kind == TC_E_INT || (ix->kind == TC_E_IDENT && ix->flow)) && results->flow) {
        ectx x = { cc, s->await_all, ix };
        tc_lattice lat = {
            .ctx = &x, .tag = TC_DF_ELEMENT, .ckey = (uint64_t)(uintptr_t)read,
            .at_start = el_unproven, .at_assign = el_assign, .narrow = el_narrow,
            .join = rl_join, .at_never = rl_never, .at_call = flow_call_never,
        };
        usable = tc_dataflow_at_use(&lat, ix->kind == TC_E_IDENT ? ix : results) == &result_usable;
    }
    if (!usable) warn_unchecked(cc, read ? read : results, results);
}

/* An inbox's receive end along the paths to a point: passed on, or received from. */
static char inbox_clear, inbox_hit;
typedef struct { tc_check *cc; int claims; } ictx;

static void *il_start(void *v) { (void)v; return &inbox_clear; }
static void *il_never(void *v) { (void)v; return NULL; }
static void *il_join(void *v, void *a, void *b) {
    (void)v;
    if (!a) return b;
    if (!b) return a;
    return a == b ? a : &inbox_hit;
}
static int is_ref_ident(const tc_expr *e, int32_t ref) {
    return e && e->kind == TC_E_IDENT && e->flow && tc_flow_ref_of(e) == ref;
}
static void *il_node(void *v, const tc_flow *f, int32_t ref) {
    const ictx *x = v;
    const tc_expr *n = f->node;
    if (!n) return NULL;
    if (f->flags & TC_FLOW_CALL) {
        const tc_expr *m = n->kind == TC_E_CALL && n->a && n->a->kind == TC_E_MEMBER ? n->a : NULL;
        if (n->kind == TC_E_BINARY) return x->claims && is_ref_ident(n->b, ref) ? &inbox_hit : NULL;   /* a select receive arm */
        if (x->claims)
            return m && is_ref_ident(m->a, ref) && (name_eq(m->name, m->namelen, "recv", 4) ||
                   name_eq(m->name, m->namelen, "tryRecv", 7)) ? &inbox_hit : NULL;
        if (n->kind != TC_E_CALL || (m && m->a && sem_send_end((const tc_sem *)m->a->sem) &&
                                     (name_eq(m->name, m->namelen, "send", 4) ||
                                      name_eq(m->name, m->namelen, "trySend", 7)))) return NULL;
        for (int i = 0; i < n->nlist; i++) if (is_ref_ident(n->list[i], ref)) return &inbox_hit;
        return NULL;
    }
    return !x->claims && f->ref != ref && is_ref_ident(n, ref) ? &inbox_hit : NULL;
}
static int inbox_query(tc_check *cc, tc_flow *at, int32_t ref, int claims);
static int inbox_source_claimed(tc_check *cc, const tc_expr *n, int argument) {
    if (!n) return 0;
    if (n->kind == TC_E_IDENT)
        return n->flow && (!argument || sem_is_builtin((tc_sem *)n->sem, &tc_b_inbox)) &&
               inbox_query(cc, tc_flow_at(n), tc_flow_ref_of(n), 1);
    if (n->kind != TC_E_CALL) return 0;
    for (int i = 0; i < n->nlist; i++) if (inbox_source_claimed(cc, n->list[i], 1)) return 1;
    return 0;
}
static void *il_assign(void *v, const tc_flow *f) {
    const ictx *x = v;
    if (x->claims && inbox_source_claimed(x->cc, f->node, 0)) return &inbox_hit;
    return &inbox_clear;
}
static int inbox_query(tc_check *cc, tc_flow *at, int32_t ref, int claims) {
    if (!at || ref == TC_REF_NONE) return 0;
    ictx x = { cc, claims };
    tc_lattice lat = {
        .ctx = &x, .tag = TC_DF_INBOX, .ckey = (uint64_t)claims,
        .at_start = il_start, .at_assign = il_assign, .at_node = il_node,
        .join = il_join, .at_never = il_never, .at_call = flow_call_never,
    };
    return tc_dataflow_query(&lat, at, ref) == &inbox_hit;
}
/* Was the receive end `use` reads passed on, on some path to this use? */
int flow_inbox_passed(tc_check *cc, const tc_expr *use) {
    return use->flow && inbox_query(cc, tc_flow_at(use), tc_flow_ref_of(use), 0);
}
/* Was it received from, on some path to this use? */
int flow_inbox_claimed(tc_check *cc, const tc_expr *use) {
    return use->flow && inbox_query(cc, tc_flow_at(use), tc_flow_ref_of(use), 1);
}

/* A do block or lambda body that control cannot reach is checked like reachable code: until
 * flow_leave_body, reachability inside it is judged from `entry`. Returns what to restore. */
void *flow_enter_body(tc_check *cc, void *entry) {
    void *prev = cc->dead_entry;
    if (entry && !flow_reachable(cc, entry)) cc->dead_entry = entry;
    return prev;
}

void flow_leave_body(tc_check *cc, void *prev) { cc->dead_entry = prev; }

/* Can control reach `flow` (from cc->dead_entry, when set)? NULL means the body has no graph,
 * which counts as reachable. */
int flow_reachable(tc_check *cc, void *flow) {
    nctx n; memset(&n, 0, sizeof n);
    n.cc = cc; n.scope = cc->scope;
    tc_lattice lat = { .ctx = &n, .can_follow_null = nl_can_follow_null, .at_call = flow_call_never,
                       .anchor = (const tc_flow *)cc->dead_entry };
    return tc_dataflow_reachable(&lat, flow);
}
