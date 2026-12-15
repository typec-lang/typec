/**
 * tc_chk_effects.c - What a call may do, read off the checked bodies once every body is stamped:
 * whether a `when` body can wait through a call (spec 3.10.4), and whether an inbox's receive end
 * reaches a spawn through a call after this process may have claimed it (spec 3.10.5), and what a
 * message builder reaches: the message it builds holds no reference into another heap (3.10.3).
 */
#include "tc_chk.h"
#include <stdlib.h>
#include <string.h>

typedef struct { const void *key; int result; } efn;
typedef struct {
    tc_check *cc;
    efn *fns; int nfns, cap;
    int report;              /* inside a `when` body: a call that may wait is reported at the call */
    const char *why;         /* message builder: what it reaches outside its message */
    const void **known; int nknown, known_cap;
    const tc_decl *following[16]; int nfollowing;
} ectx;

static int stmt_waits(ectx *x, const tc_stmt *s);
static int expr_waits(ectx *x, const tc_expr *e);

static int body_waits(ectx *x, const void *key, const tc_expr *be, const tc_stmt *bs) {
    for (int i = 0; i < x->nfns; i++) if (x->fns[i].key == key) return x->fns[i].result;
    if (x->nfns == x->cap) {
        x->cap = x->cap ? x->cap * 2 : 32;
        x->fns = realloc(x->fns, sizeof(efn) * (size_t)x->cap);
        if (!x->fns) abort();
    }
    int at = x->nfns++;
    x->fns[at].key = key; x->fns[at].result = 0;
    int report = x->report; x->report = 0;
    int r = expr_waits(x, be) | stmt_waits(x, bs);
    x->report = report;
    x->fns[at].result = r;
    return r;
}

static int is_abstract_receiver(const tc_sem *t) {
    if (t && t->kind == TCS_NULLABLE) t = t->elem;
    if (!t) return 0;
    if (t->kind == TCS_NAMED) return 1;
    const tc_decl *d = t->kind == TCS_NOMINAL ? (const tc_decl *)t->decl : NULL;
    return d && d->kind == TC_D_TYPE && d->aliased && d->aliased->kind == TC_T_INTERFACE;
}

static int is_wait_builtin(const tc_expr *m) {
    const tc_sem *r = m->a ? (const tc_sem *)m->a->sem : NULL;
    if (r && r->kind == TCS_NULLABLE) r = r->elem;
    if (!r || r->kind != TCS_NOMINAL) return 0;
    if (r->decl == &tc_b_process) return name_eq(m->name, m->namelen, "await", 5);
    if (r->decl == &tc_b_channel || r->decl == &tc_b_receiver || r->decl == &tc_b_inbox || r->decl == &tc_b_sender)
        return name_eq(m->name, m->namelen, "recv", 4) || name_eq(m->name, m->namelen, "send", 4);
    return 0;
}

/* a function value, a function field, an interface or type-parameter method: nothing to read */
static int is_indirect(const tc_expr *e) {
    const tc_expr *c = e->a;
    if (!c) return 0;
    if (c->kind == TC_E_IDENT) return !c->rfn && !e->rdecl && c->sem && ((tc_sem *)c->sem)->kind == TCS_FUNCTION;
    if (c->kind == TC_E_LAMBDA) return 0;
    if (c->kind != TC_E_MEMBER) return c->sem && ((tc_sem *)c->sem)->kind == TCS_FUNCTION;
    if (is_abstract_receiver((const tc_sem *)(c->a ? c->a->sem : NULL))) return 1;
    if (c->rfn || c->rmethod || e->rmethod || e->rdecl) return 0;
    const tc_sem *r = c->a ? (const tc_sem *)c->a->sem : NULL;
    if (r && r->kind == TCS_NULLABLE) r = r->elem;
    const tc_decl *d = r && r->kind == TCS_NOMINAL ? (const tc_decl *)r->decl : NULL;
    return d && d->kind == TC_D_TYPE && d->aliased;
}

/* `Opt.Some(2)`: builds a value, runs no code */
static int is_variant_ctor(const tc_expr *e) {
    const tc_expr *c = e->a;
    const tc_sem *s = (const tc_sem *)e->sem;
    if (!c || c->kind != TC_E_MEMBER || !s || s->kind != TCS_NOMINAL || !s->ctor) return 0;
    const tc_decl *d = (const tc_decl *)s->decl;
    return d && d->kind == TC_D_TYPE && d->aliased && d->aliased->kind == TC_T_VARIANT &&
           name_eq(s->ctor, s->ctorlen, c->name, c->namelen);
}

static int call_waits(ectx *x, const tc_expr *e) {
    if (is_variant_ctor(e)) return 0;
    if (is_indirect(e)) return 1;
    const tc_decl *d = e->rdecl ? (const tc_decl *)e->rdecl : e->a ? e->a->rfn : NULL;
    if (d && d->kind == TC_D_FN) return body_waits(x, d, d->body_expr, d->body_block);
    const tc_method *me = e->rmethod ? (const tc_method *)e->rmethod : e->a ? (const tc_method *)e->a->rmethod : NULL;
    return me ? body_waits(x, me, me->body_expr, me->body_block) : 0;
}

static int select_waits(const tc_expr *e) {
    for (int i = 0; i < e->ncases; i++)
        if (e->cases[i].pat && e->cases[i].pat->kind == TC_E_WILDCARD) return 0;
    return 1;
}

static int expr_waits(ectx *x, const tc_expr *e) {
    if (!e) return 0;
    int r = 0;
    switch (e->kind) {
    case TC_E_SPAWN:
        if (e->a && e->a->kind == TC_E_CALL)
            for (int i = 0; i < e->a->nlist; i++) r |= expr_waits(x, e->a->list[i]);
        return r;
    case TC_E_WHEN: return expr_waits(x, e->a) | (e->mode != 0);
    case TC_E_WITH:
        if (x->report) diag(x->cc, e, TC_RULE_SHARED_BODY_MAY_WAIT, "a 'when' body may not wait: 'with ch.send' can wait while the channel is full");
        return 1;
    case TC_E_LAMBDA:
        return x->report ? expr_waits(x, e->a) | stmt_waits(x, e->block) : 0;
    case TC_E_SELECT: r = select_waits(e); break;
    case TC_E_CALL:
        if (e->a && e->a->kind == TC_E_MEMBER && (is_wait_builtin(e->a) || await_all_call(e))) r = 1;
        else if (call_waits(x, e)) {
            r = 1;
            if (x->report) diag(x->cc, e, TC_RULE_SHARED_BODY_MAY_WAIT, "a 'when' body may not wait: this call can wait, or what it does is not known");
        }
        break;
    default: break;
    }
    r |= expr_waits(x, e->a) | expr_waits(x, e->b);
    if (e->kind != TC_E_ASSIGN) r |= expr_waits(x, e->c);
    for (int i = 0; i < e->nlist; i++) r |= expr_waits(x, e->list[i]);
    r |= stmt_waits(x, e->block);
    for (int i = 0; i < e->ncases; i++) r |= expr_waits(x, e->cases[i].guard) | expr_waits(x, e->cases[i].body);
    return r;
}

static int stmt_waits(ectx *x, const tc_stmt *s) {
    if (!s) return 0;
    int r = 0;
    if (s->kind == TC_S_SELECT) {
        r = 1;
        for (int i = 0; i < s->nscases; i++)
            if (s->scases[i].pat && s->scases[i].pat->kind == TC_E_WILDCARD) r = 0;
    }
    for (int i = 0; i < s->nstmts; i++) r |= stmt_waits(x, s->stmts[i]);
    for (int i = 0; i < s->nvars; i++) r |= expr_waits(x, s->vars[i].init);
    r |= expr_waits(x, s->expr) | expr_waits(x, s->cond) | expr_waits(x, s->update);
    r |= expr_waits(x, s->iter) | expr_waits(x, s->iter_end) | expr_waits(x, s->iter_step);
    r |= stmt_waits(x, s->then_s) | stmt_waits(x, s->else_s) | stmt_waits(x, s->init);
    for (int i = 0; i < s->nscases; i++)
        r |= expr_waits(x, s->scases[i].guard) | expr_waits(x, s->scases[i].body_expr) | stmt_waits(x, s->scases[i].body_block);
    return r;
}

static const tc_expr *stmt_foreign(ectx *x, const tc_stmt *s);
static const tc_expr *expr_foreign(ectx *x, const tc_expr *e);

/* 1 the first time `key` is met in this builder's scan */
static int first_visit(ectx *x, const void *key) {
    for (int i = 0; i < x->nfns; i++) if (x->fns[i].key == key) return 0;
    if (x->nfns == x->cap) {
        x->cap = x->cap ? x->cap * 2 : 32;
        x->fns = realloc(x->fns, sizeof(efn) * (size_t)x->cap);
        if (!x->fns) abort();
    }
    x->fns[x->nfns].key = key; x->fns[x->nfns++].result = 0;
    return 1;
}

/* a body called with `na` arguments: the defaults of the omitted parameters run at the call */
static const tc_expr *body_foreign(ectx *x, const void *key, const tc_param *ps, int np, int na, const tc_expr *be, const tc_stmt *bs) {
    const tc_expr *r = NULL;
    for (int i = na < 0 ? 0 : na; i < np; i++)
        if (ps[i].def && first_visit(x, &ps[i]) && (r = expr_foreign(x, ps[i].def))) return r;
    if (!first_visit(x, key)) return NULL;
    r = expr_foreign(x, be);
    return r ? r : stmt_foreign(x, bs);
}

static const tc_expr *fn_foreign(ectx *x, const tc_decl *d, int na) {
    return body_foreign(x, d, d->params, d->nparams, na, d->body_expr, d->body_block);
}

static const tc_expr *method_foreign(ectx *x, const tc_method *me, int na) {
    return body_foreign(x, me, me->params, me->nparams, na, me->body_expr, me->body_block);
}

/* the arguments an operator or call passes: a binary operator its right operand */
static int nargs(const tc_expr *e) { return e->kind == TC_E_BINARY ? 1 : e->nlist; }

static void add_known(ectx *x, const void *origin) {
    if (x->nknown == x->known_cap) {
        x->known_cap = x->known_cap ? x->known_cap * 2 : 16;
        x->known = realloc(x->known, sizeof(void *) * (size_t)x->known_cap);
        if (!x->known) abort();
    }
    x->known[x->nknown++] = origin;
}

static int known_callee(const ectx *x, const tc_expr *c) {
    if (c && c->kind == TC_E_LAMBDA) return 1;
    const tc_flow_use *u = c && c->kind == TC_E_IDENT ? (const tc_flow_use *)c->flow : NULL;
    for (int i = 0; u && u->binding_origin && i < x->nknown; i++) if (x->known[i] == u->binding_origin) return 1;
    return 0;
}

static int value_call(const tc_expr *e) {
    const tc_expr *c = e->a;
    const tc_sem *t = c ? (const tc_sem *)c->sem : NULL;
    if (t && t->kind == TCS_NULLABLE) t = t->elem;
    if (!t || t->kind != TCS_FUNCTION || c->rfn || c->kind == TC_E_LAMBDA) return 0;
    if (c->kind != TC_E_MEMBER) return 1;
    if (c->rmethod || c->rextern) return 0;
    const tc_sem *r = c->a ? (const tc_sem *)c->a->sem : NULL;
    if (r && r->kind == TCS_NULLABLE) r = r->elem;
    const tc_decl *rd = r && r->kind == TCS_NOMINAL ? (const tc_decl *)r->decl : NULL;
    return (r && r->kind == TCS_STRUCT) || (rd && rd->kind == TC_D_TYPE && rd->aliased);
}

static void known_local(ectx *x, const tc_vardecl *v) {
    if (!v->dkind && v->init && v->init->kind == TC_E_LAMBDA && !v->reassigned) add_known(x, v);
}

static const tc_expr *called_fn_foreign(ectx *x, const tc_expr *e, const tc_decl *d) {
    int base = x->nknown, n = nargs(e);
    for (int i = 0; i < n && i < d->nparams; i++) if (known_callee(x, e->list[i])) add_known(x, &d->params[i]);
    if (x->nknown == base || x->nfollowing == 16) { x->nknown = base; return fn_foreign(x, d, n); }
    for (int i = 0; i < x->nfollowing; i++) if (x->following[i] == d) { x->nknown = base; return NULL; }
    const tc_expr *r = NULL;
    for (int i = n; i < d->nparams && !r; i++) r = expr_foreign(x, d->params[i].def);
    x->following[x->nfollowing++] = d;
    if (!r) r = expr_foreign(x, d->body_expr);
    if (!r) r = stmt_foreign(x, d->body_block);
    x->nfollowing--; x->nknown = base;
    return r;
}

/* an argument typed by a type parameter of the enclosing body: codegen picks the overload per instance */
static int args_open(const tc_expr *e) {
    for (int i = 0; i < e->nlist; i++)
        if (e->list[i] && e->list[i]->sem && tc_sem_contains_named((tc_sem *)e->list[i]->sem)) return 1;
    return e->kind == TC_E_BINARY && e->b && e->b->sem && tc_sem_contains_named((tc_sem *)e->b->sem);
}

/* `f(x)` with `x: T`: every overload of the set the checker picked from, as any instance may call it */
static const tc_expr *overloads_foreign(ectx *x, const tc_expr *e, const tc_decl *d) {
    tc_sym *s = e->a && e->a->kind == TC_E_IDENT && x->cc->scope ? tc_scope_lookup(x->cc->scope, e->a->name, e->a->namelen) : NULL;
    int in_set = 0;
    for (int o = 0; s && s->kind == TC_SYM_FN && o < s->noverloads; o++) in_set |= s->overloads[o] == d;
    if (!in_set) return called_fn_foreign(x, e, d);
    const tc_expr *r = NULL;
    for (int o = 0; o < s->noverloads; o++) {
        const tc_decl *c = s->overloads[o];
        if (!c || c->kind != TC_D_FN || (c != d && (c->ngenerics || (c->is_local && c->src_path != d->src_path)))) continue;
        if ((r = called_fn_foreign(x, e, c))) return r;
    }
    return NULL;
}

/* every method of class (or impl) `cd` sharing a name with `me`, through its impls */
static const tc_expr *class_overloads_foreign(ectx *x, const tc_decl *cd, const tc_method *me, int na, int depth) {
    const tc_type *ct = cd && cd->kind == TC_D_TYPE ? cd->aliased : NULL;
    if (!ct || (ct->kind != TC_T_CLASS && ct->kind != TC_T_IMPL) || depth > 8) return method_foreign(x, me, na);
    const tc_expr *r = NULL;
    for (int i = 0; i < ct->nmethods; i++)
        if (ct->methods[i].name && tc_method_names_overlap(&ct->methods[i], me) && (r = method_foreign(x, &ct->methods[i], na))) return r;
    for (int i = 0; i < ct->nsupers; i++) {
        tc_sem *ss = lower_decl_type(x->cc, (tc_decl *)cd, ct->supers[i]);
        const tc_decl *sd = ss && ss->kind == TCS_NOMINAL ? (const tc_decl *)ss->decl : NULL;
        if (sd && sd->kind == TC_D_TYPE && sd->aliased && sd->aliased->kind == TC_T_IMPL &&
            (r = class_overloads_foreign(x, sd, me, na, depth + 1))) return r;
    }
    return method_foreign(x, me, na);
}

/* a method called on `recv`: the checker's pick, or with an argument typed by a type parameter every overload */
static const tc_expr *called_method_foreign(ectx *x, const tc_expr *e, const tc_expr *recv, const tc_method *me) {
    const tc_sem *t = recv ? (const tc_sem *)recv->sem : NULL;
    if (t && t->kind == TCS_NULLABLE) t = t->elem;
    if (me->ngenerics || !args_open(e) || !t || t->kind != TCS_NOMINAL) return method_foreign(x, me, nargs(e));
    return class_overloads_foreign(x, (const tc_decl *)t->decl, me, nargs(e), 0);
}

static int user_class(const tc_sem *t) {
    const tc_decl *d = t && t->kind == TCS_NOMINAL ? (const tc_decl *)t->decl : NULL;
    return d && d->kind == TC_D_TYPE && d->aliased && d->aliased->kind == TC_T_CLASS;
}

/* `new C(…)`: the attribute defaults, then the `init` the checker picked, else every `init` taking that many arguments */
static const tc_expr *new_foreign(ectx *x, const tc_expr *e) {
    const tc_sem *t = (const tc_sem *)e->sem;
    if (!user_class(t)) return NULL;
    const tc_type *ct = ((const tc_decl *)t->decl)->aliased;
    const tc_expr *r = NULL;
    if (ct->nattrs && first_visit(x, ct->attrs))
        for (int i = 0; i < ct->nattrs; i++)
            if (!ct->attrs[i].is_static && (r = expr_foreign(x, ct->attrs[i].init))) return r;
    const tc_method *me = (const tc_method *)e->rmethod;
    if (me && !args_open(e)) return method_foreign(x, me, e->nlist);
    for (int i = 0; i < ct->nmethods; i++) {
        const tc_method *im = &ct->methods[i];
        if (!name_eq(im->name, im->namelen, "init", 4)) continue;
        int required = 0;
        for (int k = 0; k < im->nparams; k++) if (!im->params[k].def) required++;
        if (e->nlist >= required && e->nlist <= im->nparams && (r = method_foreign(x, im, e->nlist))) return r;
    }
    return NULL;
}

static int is_runtime_member(const tc_expr *m) {
    const tc_sem *r = m->a ? (const tc_sem *)m->a->sem : NULL;
    if (r && r->kind == TCS_NULLABLE) r = r->elem;
    if (r && r->kind == TCS_NOMINAL)
        return r->decl == &tc_b_process || r->decl == &tc_b_channel || r->decl == &tc_b_sender ||
               r->decl == &tc_b_receiver || r->decl == &tc_b_inbox;
    return m->a && m->a->kind == TC_E_IDENT && !m->a->rvar && name_eq(m->a->name, m->a->namelen, "process", 7);
}

#define RUNTIME_OP  "a process, channel or coroutine operation"
#define DISPATCHED  "a method picked at run time (through an interface, a type parameter or a join)"
#define FN_VALUE    "a function value whose code is not known"

static const tc_expr *found(ectx *x, const tc_expr *e, const char *why) { x->why = why; return e; }

/* a receiver whose method is picked at run time: an interface, a type parameter or a join */
static int dispatches(const tc_expr *recv) {
    const tc_sem *t = recv ? (const tc_sem *)recv->sem : NULL;
    if (t && t->kind == TCS_NULLABLE) t = t->elem;
    return is_abstract_receiver(t) || (t && t->kind == TCS_JOIN);
}

static const tc_expr *expr_foreign(ectx *x, const tc_expr *e) {
    if (!e) return NULL;
    const tc_expr *r = NULL;
    switch (e->kind) {
    case TC_E_SPAWN: case TC_E_COROUTINE: case TC_E_CHANNEL: case TC_E_WHEN: case TC_E_SELECT: case TC_E_WITH:
        return found(x, e, RUNTIME_OP);
    case TC_E_MEMBER:
        if (is_runtime_member(e)) return found(x, e, RUNTIME_OP);
        break;
    case TC_E_CALL: {
        if (e->a && e->a->kind == TC_E_MEMBER && dispatches(e->a->a)) return found(x, e, DISPATCHED);
        if (e->a && e->a->kind != TC_E_MEMBER && e->rmethod && dispatches(e->a)) return found(x, e, DISPATCHED);   /* `g(k)`: a call operator */
        const tc_decl *d = e->rdecl ? (const tc_decl *)e->rdecl : e->a ? e->a->rfn : NULL;
        const tc_method *me = e->rmethod ? (const tc_method *)e->rmethod : e->a ? (const tc_method *)e->a->rmethod : NULL;
        if (!d && !me && !is_variant_ctor(e) && value_call(e) && !known_callee(x, e->a)) return found(x, e, FN_VALUE);
        if (d && d->kind == TC_D_FN) r = args_open(e) ? overloads_foreign(x, e, d) : called_fn_foreign(x, e, d);
        else if (me) r = called_method_foreign(x, e, e->a && e->a->kind == TC_E_MEMBER ? e->a->a : e->a, me);
        if (r) return r;
        break;
    }
    case TC_E_NEW:
        if ((r = new_foreign(x, e))) return r;
        break;
    case TC_E_INDEX: case TC_E_UNARY: case TC_E_POSTOP: case TC_E_BINARY: {   /* an operator method */
        const tc_method *me = (const tc_method *)e->rmethod;
        if (!me) break;
        if (dispatches(e->a)) return found(x, e, DISPATCHED);
        if ((r = called_method_foreign(x, e, e->a, me))) return r;
        break;
    }
    default: break;
    }
    if (e->rvar && e->sem && !tc_arena_scalar((tc_sem *)e->sem)) return found(x, e, "a module-level value that is not a number, bool or enum");
    if ((r = expr_foreign(x, e->a)) || (r = expr_foreign(x, e->b))) return r;
    if ((r = expr_foreign(x, e->c))) return r;   /* `a op= b` on a class: c is the operator call */
    for (int i = 0; i < e->nlist; i++) if ((r = expr_foreign(x, e->list[i]))) return r;
    if ((r = stmt_foreign(x, e->block))) return r;
    for (int i = 0; i < e->ncases; i++)
        if ((r = expr_foreign(x, e->cases[i].guard)) || (r = expr_foreign(x, e->cases[i].body))) return r;
    return NULL;
}

/* `foreach` over an object: getIterator, hasNext and next, each called directly only on a class */
static const tc_expr *foreach_foreign(ectx *x, const tc_stmt *s) {
    tc_sem *t = s->iter ? (tc_sem *)s->iter->sem : NULL;
    if (t && t->kind == TCS_NULLABLE) t = t->elem;
    if (!t || s->is_range || (t->kind != TCS_NOMINAL && t->kind != TCS_NAMED && t->kind != TCS_JOIN)) return NULL;
    if (!user_class(t)) return found(x, s->iter, t->kind == TCS_NOMINAL && !is_abstract_receiver(t) ? RUNTIME_OP : DISPATCHED);
    tc_method *me = NULL;
    tc_sem *gi = member_method(x->cc, t, "getIterator", 11, &me);
    const tc_expr *r = NULL;
    if (gi && gi->kind == TCS_FUNCTION && me) {
        if ((r = method_foreign(x, me, 0))) return r;
        t = gi->elem;
        if (t && t->kind == TCS_NULLABLE) t = t->elem;
        if (!user_class(t)) return found(x, s->iter, DISPATCHED);
    }
    static const char *const steps[2] = { "hasNext", "next" };
    for (int i = 0; i < 2; i++) {
        me = NULL;
        member_method(x->cc, t, steps[i], (int)strlen(steps[i]), &me);
        if (me && (r = method_foreign(x, me, 0))) return r;
    }
    return NULL;
}

static const tc_expr *stmt_foreign(ectx *x, const tc_stmt *s) {
    if (!s) return NULL;
    const tc_expr *r = NULL;
    if (s->kind == TC_S_SELECT) return found(x, s->cond ? s->cond : (s->nscases ? s->scases[0].pat : NULL), RUNTIME_OP);
    if (s->kind == TC_S_FOREACH && (r = foreach_foreign(x, s))) return r;
    for (int i = 0; i < s->nstmts; i++) if ((r = stmt_foreign(x, s->stmts[i]))) return r;
    for (int i = 0; i < s->nvars; i++) {
        if ((r = expr_foreign(x, s->vars[i].init))) return r;
        known_local(x, &s->vars[i]);
    }
    if ((r = expr_foreign(x, s->expr)) || (r = expr_foreign(x, s->cond)) || (r = expr_foreign(x, s->update))) return r;
    if ((r = expr_foreign(x, s->iter)) || (r = expr_foreign(x, s->iter_end)) || (r = expr_foreign(x, s->iter_step))) return r;
    if ((r = stmt_foreign(x, s->then_s)) || (r = stmt_foreign(x, s->else_s)) || (r = stmt_foreign(x, s->init))) return r;
    for (int i = 0; i < s->nscases; i++)
        if ((r = expr_foreign(x, s->scases[i].guard)) || (r = expr_foreign(x, s->scases[i].body_expr)) ||
            (r = stmt_foreign(x, s->scases[i].body_block))) return r;
    return NULL;
}

/* Does the parameter `name` of a body reach a spawn, directly or through calls? */
typedef struct { const char *name; int len; int depth; } pscan;
static int stmt_spawns(const pscan *p, const tc_stmt *s);

static int names(const tc_expr *e, const pscan *p) {
    return e && e->kind == TC_E_IDENT && name_eq(e->name, e->namelen, p->name, p->len);
}

static int expr_spawns(const pscan *p, const tc_expr *e) {
    if (!e) return 0;
    if (e->kind == TC_E_SPAWN && e->a && e->a->kind == TC_E_CALL)
        for (int i = 0; i < e->a->nlist; i++) if (names(e->a->list[i], p)) return 1;
    if (e->kind == TC_E_CALL && p->depth < 16) {
        const tc_decl *d = e->rdecl ? (const tc_decl *)e->rdecl : e->a ? e->a->rfn : NULL;
        if (d && d->kind == TC_D_FN)
            for (int i = 0; i < e->nlist && i < d->nparams; i++)
                if (names(e->list[i], p)) {
                    pscan q = { d->params[i].name, d->params[i].namelen, p->depth + 1 };
                    if (expr_spawns(&q, d->body_expr) || stmt_spawns(&q, d->body_block)) return 1;
                }
    }
    if (expr_spawns(p, e->a) || expr_spawns(p, e->b)) return 1;
    if (e->kind != TC_E_ASSIGN && expr_spawns(p, e->c)) return 1;
    for (int i = 0; i < e->nlist; i++) if (expr_spawns(p, e->list[i])) return 1;
    if (stmt_spawns(p, e->block)) return 1;
    for (int i = 0; i < e->ncases; i++) if (expr_spawns(p, e->cases[i].body)) return 1;
    return 0;
}

static int stmt_spawns(const pscan *p, const tc_stmt *s) {
    if (!s) return 0;
    for (int i = 0; i < s->nstmts; i++) if (stmt_spawns(p, s->stmts[i])) return 1;
    for (int i = 0; i < s->nvars; i++) if (expr_spawns(p, s->vars[i].init)) return 1;
    if (expr_spawns(p, s->expr) || expr_spawns(p, s->cond) || expr_spawns(p, s->update)) return 1;
    if (stmt_spawns(p, s->then_s) || stmt_spawns(p, s->else_s) || stmt_spawns(p, s->init)) return 1;
    for (int i = 0; i < s->nscases; i++)
        if (expr_spawns(p, s->scases[i].body_expr) || stmt_spawns(p, s->scases[i].body_block)) return 1;
    return 0;
}

static int names_generic(const tc_type *t, const tc_generic *g, int n) {
    if (!t || t->kind != TC_T_NAME) return 0;
    for (int i = 0; i < n; i++) if (name_eq(t->name, t->namelen, g[i].name, g[i].namelen)) return 1;
    return 0;
}

static void check_inbox_call(ectx *x, const tc_expr *e) {
    const tc_decl *d = e->rdecl ? (const tc_decl *)e->rdecl : e->a ? e->a->rfn : NULL;
    if (!d || d->kind != TC_D_FN) return;
    for (int i = 0; i < e->nlist && i < d->nparams; i++) {
        const tc_expr *a = e->list[i];
        const tc_sem *at = (const tc_sem *)a->sem;
        if (!at || at->kind != TCS_NOMINAL || at->decl != &tc_b_inbox) continue;   /* an argument with an error is no inbox */
        if (names_generic(d->params[i].type, d->generics, d->ngenerics)) {
            diag(x->cc, a, TC_RULE_INBOX_INVALID_USE, "an inbox's receive end cannot pass through a type parameter");
            continue;
        }
        pscan p = { d->params[i].name, d->params[i].namelen, 0 };
        if (a->kind == TC_E_IDENT && (expr_spawns(&p, d->body_expr) || stmt_spawns(&p, d->body_block)) &&
            flow_inbox_claimed(x->cc, a))
            diag(x->cc, a, TC_RULE_INBOX_LIVE_RECEIVER, "'%.*s' may be claimed by this process, and this call gives it to another process",
                 a->namelen, a->name);
    }
}

/* the module-level value a message is: the value itself, or a field or element of it that is a reference */
static const tc_expr *message_global(const tc_expr *m) {
    if (!m || !m->sem || tc_arena_scalar((tc_sem *)m->sem)) return NULL;
    while (!m->rvar && (m->kind == TC_E_MEMBER || m->kind == TC_E_INDEX) && m->a) m = m->a;
    return m->rvar && m->sem && !tc_arena_scalar((tc_sem *)m->sem) ? m : NULL;
}

static const tc_expr *returned_global(const tc_stmt *s) {
    const tc_expr *g = NULL;
    if (!s) return NULL;
    if (s->kind == TC_S_RETURN && (g = message_global(s->expr))) return g;
    for (int i = 0; i < s->nstmts; i++) if ((g = returned_global(s->stmts[i]))) return g;
    for (int i = 0; i < s->nscases; i++) if ((g = returned_global(s->scases[i].body_block))) return g;
    return (g = returned_global(s->then_s)) ? g : returned_global(s->else_s);
}

static void walk_stmt(ectx *x, const tc_stmt *s);

static void walk_expr(ectx *x, const tc_expr *e) {
    if (!e) return;
    if (e->kind == TC_E_WHEN && e->b) {
        x->nfns = 0; x->report = 1;
        expr_waits(x, e->b->a); stmt_waits(x, e->b->block);
        x->report = 0;
    }
    if (e->kind == TC_E_CALL) check_inbox_call(x, e);
    if (e->kind == TC_E_WITH && e->b) {
        x->nfns = 0;
        const tc_expr *bad = expr_foreign(x, e->b->a);
        if (!bad) bad = stmt_foreign(x, e->b->block);
        const tc_expr *kept = message_global(e->b->a);
        if (!kept) kept = returned_global(e->b->block);
        if (kept) diag(x->cc, e, TC_RULE_BUILDER_OUTSIDE_REFERENCE, "the message keeps a reference to a module-level value (line %u)", kept->line);
        else if (bad) diag(x->cc, e, TC_RULE_BUILDER_UNPROVED_SAFETY, "a message builder reaches %s (line %u)", x->why, bad->line);
    }
    walk_expr(x, e->a); walk_expr(x, e->b);
    if (e->kind != TC_E_ASSIGN && e->kind != TC_E_WHEN) walk_expr(x, e->c);
    for (int i = 0; i < e->nlist; i++) walk_expr(x, e->list[i]);
    walk_stmt(x, e->block);
    for (int i = 0; i < e->ncases; i++) { walk_expr(x, e->cases[i].guard); walk_expr(x, e->cases[i].body); }
}

static void walk_stmt(ectx *x, const tc_stmt *s) {
    if (!s) return;
    for (int i = 0; i < s->nstmts; i++) walk_stmt(x, s->stmts[i]);
    for (int i = 0; i < s->nvars; i++) { walk_expr(x, s->vars[i].init); known_local(x, &s->vars[i]); }
    walk_expr(x, s->expr); walk_expr(x, s->cond); walk_expr(x, s->update);
    walk_expr(x, s->iter); walk_expr(x, s->iter_end); walk_expr(x, s->iter_step);
    walk_stmt(x, s->then_s); walk_stmt(x, s->else_s); walk_stmt(x, s->init);
    if (s->fndecl) { walk_expr(x, s->fndecl->body_expr); walk_stmt(x, s->fndecl->body_block); }
    for (int i = 0; i < s->nscases; i++) {
        walk_expr(x, s->scases[i].guard); walk_expr(x, s->scases[i].body_expr); walk_stmt(x, s->scases[i].body_block);
    }
}

static void walk_decl(ectx *x, const tc_decl *d) {
    if (!d) return;
    if (d->kind == TC_D_NAMESPACE) for (int i = 0; i < d->nsubdecls; i++) walk_decl(x, d->subdecls[i]);
    if (d->kind == TC_D_FN) { walk_expr(x, d->body_expr); walk_stmt(x, d->body_block); }
    const tc_type *t = d->kind == TC_D_TYPE ? d->aliased : NULL;
    if (t && (t->kind == TC_T_CLASS || t->kind == TC_T_IMPL))
        for (int i = 0; i < t->nmethods; i++) { walk_expr(x, t->methods[i].body_expr); walk_stmt(x, t->methods[i].body_block); }
    if (d->kind == TC_D_PROTOTYPE)
        for (int i = 0; i < d->nmethods; i++) { walk_expr(x, d->methods[i].body_expr); walk_stmt(x, d->methods[i].body_block); }
}

void check_owner_effects(tc_check *cc, tc_module *m) {
    ectx x = { .cc = cc };
    for (int i = 0; i < m->ndecls; i++) walk_decl(&x, m->decls[i]);
    free(x.fns); free(x.known);
}
