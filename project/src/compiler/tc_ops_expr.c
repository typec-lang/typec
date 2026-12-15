#include "tc_ops_in.h"

static int chain(ops_lower *L, tc_expr *e, int *open);

static int is_chain(const tc_expr *e) {
    return e->kind == TC_E_MEMBER || e->kind == TC_E_CALL || e->kind == TC_E_INDEX || e->kind == TC_E_DENULL;
}

static int with_const(ops_lower *L, int v, const tc_expr *e) {
    ops_typed(L, v, e->sem);
    if (v < 0 || !sem_readonly((tc_sem *)e->sem)) return v;
    tc_op *last = L->nops > L->cur->op0 ? &L->ops[L->nops - 1] : NULL;
    if (last && last->res == v) { last->flags |= TC_OPF_CONST; return v; }
    tc_op *o = ops_emit(L, TC_OP_COPY, e->line, e->col);
    o->a = v; o->flags = TC_OPF_CONST;
    o->res = ops_value(L);
    ops_typed(L, o->res, e->sem);
    return o->res;
}

int ops_is_value(ops_lower *L, const tc_expr *e) {
    if (!e) return 0;
    if (e->kind == TC_E_IDENT) return e->rvar || e->rfn || e->rdecl || ops_find(L, e->name, e->namelen, NULL) >= 0;
    if (e->kind == TC_E_MEMBER)
        return e->rvar || e->rfn || e->rextern || e->enum_case || ops_is_value(L, e->a) || (e->a && ops_attr(L, e->a->sem, e->name, e->namelen, 1));
    return 1;
}

const tc_decl *ops_type_decl(const tc_sem *t, int kind) {
    const tc_decl *d = t && t->kind == TCS_NOMINAL ? (const tc_decl *)t->decl : NULL;
    if (!d || sem_is_builtin_decl(d) || d == &tc_b_inbox || d->kind != TC_D_TYPE || !d->aliased) return NULL;
    return kind < 0 || (int)d->aliased->kind == kind ? d : NULL;
}

const tc_attr *ops_attr(ops_lower *L, const tc_sem *holder, const char *name, int len, int is_static) {
    const tc_decl *d = ops_type_decl(holder, TC_T_CLASS);
    if (!d) d = ops_type_decl(holder, TC_T_IMPL);
    const ops_ctx *c = L->cur;
    while (c && !c->impl) c = c->up;
    if (c && d == c->impl) {
        const tc_type *bundle = c->impl->aliased;
        for (int i = 0; i < bundle->nattrs && i < c->binding->nimplb; i++)
            if (name_eq(bundle->attrs[i].name, bundle->attrs[i].namelen, name, len)) { name = c->binding->implb[i]; len = c->binding->implblens[i]; break; }
        d = c->owner;
    }
    for (int i = 0; d && i < d->aliased->nattrs; i++) {
        const tc_attr *a = &d->aliased->attrs[i];
        if (!a->is_static == !is_static && name_eq(a->name, a->namelen, name, len)) return a;
    }
    return NULL;
}

int ops_field_part(ops_lower *L, const tc_sem *holder, const char *ctor, int ctorlen, const char *name, int len, int *ref) {
    const tc_decl *v = ops_type_decl(holder, TC_T_VARIANT);
    if (v && !ctor) { ctor = holder->ctor; ctorlen = holder->ctorlen; }
    for (int i = 0; v && ctor && i < v->aliased->nctors; i++) {
        const tc_vctor *c = &v->aliased->ctors[i];
        if (!name_eq(c->name, c->namelen, ctor, ctorlen)) continue;
        for (int k = 0; k < c->nparams; k++)
            if (name_eq(c->params[k].name, c->params[k].namelen, name, len)) { *ref = k; return TC_PART_PAYLOAD; }
    }
    const tc_attr *a = ops_attr(L, holder, name, len, 0);
    *ref = a ? ops_name(L, a->name, a->namelen) : ops_name(L, name, len);
    return TC_PART_FIELD;
}

int ops_read(ops_lower *L, int v, int part, int ref, const tc_sem *t, const tc_expr *at) {
    if (v < 0 || ops_plain(t)) return TC_OPS_NONE;
    tc_op *o = ops_emit(L, TC_OP_READ, at->line, at->col);
    o->a = v; o->part = (uint8_t)part; o->ref = (uint32_t)ref;
    o->res = ops_value(L);
    ops_typed(L, o->res, t);
    return o->res;
}

static int has_field(ops_lower *L, const tc_sem *holder, const char *name, int len) {
    int n = ops_field_count(L, holder);
    for (int i = 0; i < n; i++) {
        int flen;
        const tc_sem *ft;
        const char *fname = ops_field_at(L, holder, i, &flen, &ft);
        if (name_eq(fname, flen, name, len)) return 1;
    }
    return n < 0;
}

int ops_field(ops_lower *L, int v, const tc_sem *holder, const char *name, int len, const tc_sem *t, const tc_expr *at) {
    if (v < 0 || ops_plain(t)) return TC_OPS_NONE;
    int ref, part = ops_field_part(L, holder, at->kind == TC_E_MEMBER ? at->nctor : NULL, at->nctorlen, name, len, &ref);
    const tc_attr *a = ops_attr(L, holder, name, len, 0);
    if (!a && part == TC_PART_FIELD && (ops_type_decl(holder, TC_T_CLASS) || ops_type_decl(holder, TC_T_VARIANT) || ops_type_decl(holder, TC_T_INTERFACE) ||
                                        !has_field(L, holder, name, len)))
        ops_unhandled(L, "MEMBER", "a name that is no field of its holder", at->line);
    int r = ops_read(L, v, part, ref, t, at);
    if (r >= 0 && a && a->is_const) L->ops[L->nops - 1].flags |= sem_readonly(t) ? TC_OPF_CONST : TC_OPF_CONST | TC_OPF_ATTR;
    return r;
}

void ops_write(ops_lower *L, const tc_expr *at, int target) {
    if (target < 0) { ops_unhandled(L, "WRITE", "a holder that is no object", at->line); return; }
    ops_emit(L, TC_OP_WRITE, at->line, at->col)->a = target;
}

void ops_store(ops_lower *L, int target, int part, int ref, int v, const tc_expr *at, const tc_sem *slot) {
    if (target < 0) { ops_unhandled(L, "STORE", "a holder that is no object", at->line); return; }
    tc_op *o = ops_emit(L, TC_OP_STORE, at->line, at->col);
    o->a = target; o->b = ops_is_pack(v) ? TC_OPS_NONE : v; o->part = (uint8_t)part; o->ref = (uint32_t)ref;
    const tc_sem *bare = slot ? ops_bare(L, slot) : NULL;
    if (slot && (sem_readonly(slot) || (bare && bare->kind == TCS_FUNCTION) || ops_type_decl(bare, TC_T_OPAQUE))) o->flags |= TC_OPF_CONST;
    if (!bare || !((bare->kind >= TCS_INT && bare->kind <= TCS_BOOL) || ops_type_decl(bare, TC_T_ENUM))) o->flags |= TC_OPF_OBJECT;
}

int ops_field_count(ops_lower *L, const tc_sem *t) {
    (void)L;
    if (t && t->kind == TCS_STRUCT) return t->nmembers;
    const tc_decl *d = ops_type_decl(t, TC_T_STRUCT);
    return d ? d->aliased->nfields : -1;
}

const char *ops_field_at(ops_lower *L, const tc_sem *t, int i, int *len, const tc_sem **type) {
    (void)L;
    *type = NULL;
    if (t->kind == TCS_STRUCT) { *len = t->fnamelens[i]; *type = t->members[i]; return t->fnames[i]; }
    const tc_field *f = &((const tc_decl *)t->decl)->aliased->fields[i];
    *len = f->namelen;
    return f->name;
}

int ops_builtin_holder(const tc_sem *t) {
    if (!t) return 0;
    if (t->kind == TCS_ARRAY || t->kind == TCS_STRING) return 1;
    return t->kind == TCS_NOMINAL && (sem_is_builtin_decl(t->decl) || t->decl == &tc_b_inbox);
}

static int global(ops_lower *L, const void *key, const tc_expr *e) {
    int g = ops_map_get(L, key);
    if (g < 0) { ops_unhandled(L, "IDENT", "a global that no declaration of the program holds", e->line); return TC_OPS_NONE; }
    tc_op *o = ops_emit(L, TC_OP_GLOBAL, e->line, e->col);
    o->ref = (uint32_t)g;
    return o->res = ops_value(L);
}

static int fn_value(ops_lower *L, const tc_decl *d, const tc_expr *e) {
    ops_target t = ops_fn_target(L, d, e);
    tc_op *o = ops_emit(L, TC_OP_MAKEFN, e->line, e->col);
    o->part = (uint8_t)t.part; o->ref = t.ref;
    ops_target_used(L, o);
    return o->res = ops_value(L);
}

static int ident(ops_lower *L, tc_expr *e) {
    if (ops_plain(e->sem)) return TC_OPS_NONE;
    const tc_decl *d = e->rdecl ? (const tc_decl *)e->rdecl : e->rfn;
    if (d && d->kind != TC_D_FN) d = NULL;
    if (e->rvar) return global(L, e->rvar, e);
    if (d && !d->is_nested) return fn_value(L, d, e);
    int s = ops_find(L, e->name, e->namelen, d);
    if (s >= 0) return ops_get(L, s, e->line, e->col);
    ops_unhandled(L, "IDENT", "a name with no binding in this body", e->line);
    return TC_OPS_NONE;
}

static int this_value(ops_lower *L, tc_expr *e) {
    int s = ops_find(L, ops_this, 4, NULL);
    if (s < 0) { ops_unhandled(L, "THIS", "no receiver in this body", e->line); return TC_OPS_NONE; }
    return ops_get(L, s, e->line, e->col);
}

void ops_open_branch(ops_lower *L, const tc_expr *e, int *open) {
    ops_push(L, ops_open(L, TC_OP_BRANCH, e->line, e->col));
    (*open)++;
}

static int member(ops_lower *L, tc_expr *e, int *open) {
    if (e->rvar) return ops_plain(e->sem) ? TC_OPS_NONE : global(L, e->rvar, e);
    if (e->rfn && e->rfn->kind == TC_D_FN) return fn_value(L, e->rdecl ? (const tc_decl *)e->rdecl : e->rfn, e);
    if (e->rextern) {
        tc_op *o = ops_emit(L, TC_OP_MAKEFN, e->line, e->col);
        o->part = TC_TARGET_DECLARED; o->ref = (uint32_t)ops_contract(L, TC_CONTRACT_EXTERN, NULL, e->rextern, NULL, NULL);
        return o->res = ops_value(L);
    }
    if (e->enum_case || !e->a) return TC_OPS_NONE;
    if (!ops_is_value(L, e->a)) {
        const tc_attr *a = ops_attr(L, e->a->sem, e->name, e->namelen, 1);
        return a && !ops_plain(e->sem) ? global(L, a, e) : TC_OPS_NONE;
    }
    int b = ops_base(L, e->a, open);
    const tc_sem *holder = ops_bare(L, e->a->sem);
    if (e->op == TC_TOK_QDOT) ops_open_branch(L, e, open);
    if (ops_builtin_holder(holder)) return TC_OPS_NONE;
    if (sem_std_shared(holder) && name_eq(e->name, e->namelen, "p", 1)) {
        int r = ops_read(L, b, TC_PART_FIELD, ops_name(L, e->name, e->namelen), e->sem, e);
        if (r >= 0) L->ops[L->nops - 1].flags |= TC_OPF_OWNER;
        return r;
    }
    if (holder && holder->kind != TCS_STRUCT && holder->kind != TCS_NOMINAL && holder->kind != TCS_NAMED && holder->kind != TCS_JOIN)
        ops_unhandled(L, "MEMBER", "a holder that has no field", e->line);
    return ops_field(L, b, holder, e->name, e->namelen, e->sem, e);
}

static int index_values(ops_lower *L, tc_expr *e) {
    int reverse = e->nlist == 1 && e->list[0] && e->list[0]->kind == TC_E_UNARY && e->list[0]->op == TC_TOK_MINUS && e->rmethod &&
                  (tc_method_answers_to(e->rmethod, "[-]", 3) || tc_method_answers_to(e->rmethod, "[-]=", 4));
    for (int i = 0; i < e->nlist; i++) ops_push(L, ops_expr(L, reverse ? e->list[i]->a : e->list[i]));
    return e->nlist;
}

static int unknown_call(ops_lower *L, const tc_expr *e, const char *name, int len, int recv, int mark, const tc_sem *result) {
    int list = ops_list(L, mark);
    tc_op *o = ops_emit(L, TC_OP_CALL, e->line, e->col);
    o->part = TC_TARGET_UNKNOWN; o->ref = (uint32_t)ops_name(L, name, len); o->a = recv; o->args = (uint32_t)list;
    return ops_result(L, o, result);
}

static int index_value(ops_lower *L, tc_expr *e, int *open) {
    int b = ops_base(L, e->a, open);
    const tc_sem *holder = ops_bare(L, e->a ? e->a->sem : NULL);
    int mark = ops_mark(L);
    index_values(L, e);
    if (e->rmethod && !ops_union_bound(L, holder)) return ops_method_call(L, e, e->rmethod, e->a->sem, b, mark, e->sem);
    if (holder && (holder->kind == TCS_ARRAY || holder->kind == TCS_STRING)) {
        L->ntmp = mark;
        return holder->kind == TCS_ARRAY ? ops_read(L, b, TC_PART_ELEMENT, 0, e->sem, e) : TC_OPS_NONE;
    }
    return unknown_call(L, e, "[]", 2, b, mark, e->sem);
}

static int chain(ops_lower *L, tc_expr *e, int *open) {
    if (e->kind == TC_E_MEMBER) return member(L, e, open);
    if (e->kind == TC_E_CALL) return ops_call(L, e, open);
    if (e->kind == TC_E_INDEX) return index_value(L, e, open);
    return ops_read(L, ops_base(L, e->a, open), TC_PART_UNWRAPPED, 0, e->sem, e);
}

int ops_base(ops_lower *L, tc_expr *e, int *open) {
    if (!e || e->paren || !is_chain(e)) return ops_expr(L, e);
    return with_const(L, chain(L, e, open), e);
}

static int chain_value(ops_lower *L, tc_expr *e) {
    int open = 0, v = chain(L, e, &open);
    if (!open) return v;
    ops_join j = ops_join_new(L, e->sem);
    ops_join_set(L, &j, v, e->line, e->col);
    while (open--) {
        int at = L->tmp[--L->ntmp];
        ops_next(L, at, TC_OP_ELSE);
        ops_close(L, at);
    }
    return ops_join_get(L, &j, e->line, e->col);
}

static int opcons_name(const tc_opcon *oc, int n, const tc_expr *e, const tc_sem *named) {
    for (int i = 0; i < n; i++) {
        const tc_expr *x = oc[i].expr;
        if (!x || x->op != e->op || (x->kind == TC_E_BINARY) != (e->kind == TC_E_BINARY)) continue;
        if (x->a && x->a->kind == TC_E_IDENT && name_eq(x->a->name, x->a->namelen, named->name, named->namelen)) return 1;
        if (x->b && x->b->kind == TC_E_IDENT && name_eq(x->b->name, x->b->namelen, named->name, named->namelen)) return 1;
    }
    return 0;
}

int ops_union_bound(ops_lower *L, const tc_sem *named) {
    const tc_sem *bound = generic_constraint(L->cc, named);
    if (!bound || bound->kind != TCS_UNION) return 0;
    for (int k = 0; k < bound->nmembers; k++) if (!ops_plain(bound->members[k])) return 1;
    return 0;
}

tc_sem *ops_bound(ops_lower *L, const tc_sem *named) {
    tc_sem *bound = generic_constraint(L->cc, named);
    return bound && (bound->kind == TCS_NOMINAL || bound->kind == TCS_JOIN) ? bound : NULL;
}

static tc_method *bound_method(ops_lower *L, const tc_sem *holder, const char *name, int len) {
    tc_sem *t = ops_bare(L, holder);
    if (t && t->kind == TCS_NAMED) t = ops_bound(L, t);
    return t ? method_of(L->cc, t, name, len) : NULL;
}

int ops_operator(ops_lower *L, const tc_expr *e) {
    if (!e || !e->a) return 0;
    const tc_sem *a = ops_bare(L, e->a->sem), *b = e->kind == TC_E_BINARY && e->b ? ops_bare(L, e->b->sem) : NULL;
    const tc_sem *named = a && a->kind == TCS_NAMED ? a : b && b->kind == TCS_NAMED ? b : NULL;
    if (ops_union_bound(L, a)) return TC_TARGET_UNKNOWN;
    if (!named || e->rmethod) return 0;
    for (const ops_ctx *c = L->cur; c; c = c->up) {
        if (c->decl && opcons_name(c->decl->opcons, c->decl->nopcons, e, named)) return TC_TARGET_OPERATOR;
        if (c->method && opcons_name(c->method->opcons, c->method->nopcons, e, named)) return TC_TARGET_OPERATOR;
        if (c->owner && opcons_name(c->owner->opcons, c->owner->nopcons, e, named)) return TC_TARGET_OPERATOR;
        if (c->impl && opcons_name(c->impl->opcons, c->impl->nopcons, e, named)) return TC_TARGET_OPERATOR;
    }
    return 0;
}

int ops_operator_call(ops_lower *L, const tc_expr *e, int recv, int arg, int has_arg) {
    int mark = ops_mark(L), target = ops_operator(L, e);
    if (has_arg) ops_push(L, arg);
    int list = ops_list(L, mark);
    const char *name = tc_token_kind_name(e->op);
    tc_op *o = ops_emit(L, TC_OP_CALL, e->line, e->col);
    o->part = (uint8_t)target; o->ref = (uint32_t)ops_name(L, name, (int)strlen(name)); o->a = recv; o->args = (uint32_t)list;
    return ops_result(L, o, e->sem);
}

static int apply(ops_lower *L, tc_expr *e, tc_expr *left, int recv, tc_expr *right) {
    tc_method *m = ops_operator(L, e) ? NULL : (tc_method *)e->rmethod;
    if (!m && !ops_operator(L, e)) { if (right) ops_expr(L, right); return TC_OPS_NONE; }
    int mark = ops_mark(L);
    if (right) ops_push(L, ops_expr(L, right));
    if (m) return ops_method_call(L, e, m, left->sem, recv, mark, e->sem);
    int arg = right ? L->tmp[mark] : TC_OPS_NONE;
    L->ntmp = mark;
    return ops_operator_call(L, e, recv, arg, right != NULL);
}

static int applies(ops_lower *L, const tc_expr *e) { return e && (e->rmethod || ops_operator(L, e)); }

static int repush(ops_lower *L, int from, int n) {
    int mark = ops_mark(L);
    for (int k = 0; k < n; k++) ops_push(L, L->tmp[from + k]);
    return mark;
}

static int index_store(ops_lower *L, const tc_expr *at, tc_method *set, tc_expr *target, int recv, int from, int n, int v) {
    int mark = repush(L, from, n);
    for (int i = n; i < set->nparams - 1; i++) ops_push(L, ops_default(L, &set->params[i], at));
    ops_push(L, v);
    return ops_method_call(L, at, set, target->a->sem, recv, mark, &ops_void);
}

static int index_get(ops_lower *L, tc_expr *t, int recv, int from, int n) {
    if (ops_union_bound(L, ops_bare(L, t->a->sem))) return unknown_call(L, t, "[]", 2, recv, repush(L, from, n), t->sem);
    tc_method *get = t->rmethod ? (tc_method *)t->rmethod : bound_method(L, t->a->sem, "[]", 2);
    if (get) return ops_method_call(L, t, get, t->a->sem, recv, repush(L, from, n), t->sem);
    ops_unhandled(L, "INDEX", "a read with no '[]' method", t->line);
    return TC_OPS_NONE;
}

static void index_set(ops_lower *L, const tc_expr *at, tc_method *set, tc_expr *t, int recv, int from, int n, int v) {
    if (ops_union_bound(L, ops_bare(L, t->a->sem))) {
        int mark = repush(L, from, n);
        ops_push(L, v);
        unknown_call(L, at, "[]=", 3, recv, mark, &ops_void);
        return;
    }
    if (!set) set = bound_method(L, t->a->sem, "[]=", 3);
    if (set) index_store(L, at, set, t, recv, from, n, v);
    else ops_unhandled(L, "ASSIGN", "an index store with no '[]=' method", at->line);
}

static int step(ops_lower *L, tc_expr *e) {
    tc_expr *t = e->a;
    int post = e->kind == TC_E_POSTOP, calls = applies(L, e);
    if (!t) return TC_OPS_NONE;
    if (t->kind == TC_E_IDENT) {
        if (!calls) return TC_OPS_NONE;
        int s = ops_find(L, t->name, t->namelen, NULL), old = ops_expr(L, t), r = apply(L, e, t, old, NULL);
        if (s >= 0 && L->slots[L->cur->depth].at[s].kind != TC_SLOT_CAPTURE) ops_set(L, s, r, e->line, e->col);
        return post ? old : r;
    }
    if (t->kind == TC_E_MEMBER) {
        int b = ops_expr(L, t->a), ref;
        const tc_sem *holder = ops_bare(L, t->a ? t->a->sem : NULL);
        if (!calls) { ops_write(L, e, b); return TC_OPS_NONE; }
        int part = ops_field_part(L, holder, t->nctor, t->nctorlen, t->name, t->namelen, &ref);
        int old = ops_field(L, b, holder, t->name, t->namelen, t->sem, t), r = apply(L, e, t, old, NULL);
        ops_store(L, b, part, ref, r, e, t->sem);
        return post ? old : r;
    }
    if (t->kind == TC_E_INDEX) {
        int b = ops_expr(L, t->a), from = ops_mark(L), n = index_values(L, t), old, r;
        if (t->rmethod || ops_union_bound(L, ops_bare(L, t->a ? t->a->sem : NULL))) {
            old = index_get(L, t, b, from, n);
            r = calls ? apply(L, e, t, old, NULL) : TC_OPS_NONE;
            index_set(L, e->rstore ? e->rstore : e, e->rstore ? e->rstore->rmethod : NULL, t, b, from, n, r);
            L->ntmp = from;
            return post ? old : r;
        }
        L->ntmp = from;
        if (!calls) { ops_write(L, e, b); return TC_OPS_NONE; }
        old = ops_read(L, b, TC_PART_ELEMENT, 0, t->sem, t);
        r = apply(L, e, t, old, NULL);
        ops_store(L, b, TC_PART_ELEMENT, 0, r, e, t->sem);
        return post ? old : r;
    }
    ops_expr(L, t);
    ops_unhandled(L, "POSTOP", "a target that is no name, field or element", e->line);
    return TC_OPS_NONE;
}

static int unary(ops_lower *L, tc_expr *e) {
    if (e->op == TC_TOK_INC || e->op == TC_TOK_DEC) return step(L, e);
    if (!e->a) return TC_OPS_NONE;
    if (!applies(L, e)) { ops_expr(L, e->a); return TC_OPS_NONE; }
    return apply(L, e, e->a, ops_expr(L, e->a), NULL);
}

static int binary(ops_lower *L, tc_expr *e) {
    if (e->op == TC_TOK_ANDAND || e->op == TC_TOK_OROR || e->op == TC_TOK_COALESCE) {
        ops_join j = ops_join_new(L, e->op == TC_TOK_COALESCE ? (const tc_sem *)e->sem : (const tc_sem *)tc_sem_prim(L->cc->sem, TCS_BOOL));
        ops_join_set(L, &j, ops_expr(L, e->a), e->line, e->col);
        int at = ops_open(L, TC_OP_BRANCH, e->line, e->col);
        ops_join_set(L, &j, ops_expr(L, e->b), e->line, e->col);
        ops_next(L, at, TC_OP_ELSE);
        ops_close(L, at);
        return ops_join_get(L, &j, e->line, e->col);
    }
    if (!e->a) return TC_OPS_NONE;
    if (!applies(L, e)) { ops_expr(L, e->a); ops_expr(L, e->b); return TC_OPS_NONE; }
    return apply(L, e, e->a, ops_expr(L, e->a), e->b);
}

static void set_name(ops_lower *L, tc_expr *e, tc_expr *t, int v) {
    int s = ops_find(L, t->name, t->namelen, NULL);
    if (s < 0) { ops_unhandled(L, "ASSIGN", "a name with no binding in this body", e->line); return; }
    if (L->slots[L->cur->depth].at[s].kind == TC_SLOT_CAPTURE || ops_plain(e->sem) || ops_is_pack(v)) return;
    tc_op *o = ops_emit(L, TC_OP_SET, e->line, e->col);
    o->a = s; o->b = v;
}

static int assigned(ops_lower *L, tc_expr *e, tc_expr *bin, tc_expr *t, int old) {
    if (e->op == TC_TOK_ASSIGN) return ops_expr(L, e->b);
    if (applies(L, bin)) return apply(L, bin, t, old, e->b);
    ops_expr(L, e->b);
    return TC_OPS_NONE;
}

static int assign(ops_lower *L, tc_expr *e) {
    tc_expr *t = e->a, *bin = e->op != TC_TOK_ASSIGN ? e->c : NULL;
    int plain = e->op == TC_TOK_ASSIGN, calls = applies(L, bin), v;
    if (!t) { ops_expr(L, e->b); return TC_OPS_NONE; }
    if (t->kind == TC_E_IDENT) {
        v = assigned(L, e, bin, t, calls ? ops_expr(L, t) : TC_OPS_NONE);
        if (plain || calls) set_name(L, e, t, v);
        return v;
    }
    if (t->kind == TC_E_MEMBER) {
        const tc_attr *fixed = t->a && !ops_is_value(L, t->a) ? ops_attr(L, t->a->sem, t->name, t->namelen, 1) : NULL;
        if (fixed) {
            v = assigned(L, e, bin, t, calls ? ops_expr(L, t) : TC_OPS_NONE);
            int g = ops_map_get(L, fixed);
            if (g >= 0) ops_publish(L, g, v, e->line, e->col);
            return v;
        }
        int b = ops_expr(L, t->a), ref;
        const tc_sem *holder = ops_bare(L, t->a ? t->a->sem : NULL);
        int part = ops_field_part(L, holder, t->nctor, t->nctorlen, t->name, t->namelen, &ref);
        v = assigned(L, e, bin, t, calls ? ops_field(L, b, holder, t->name, t->namelen, t->sem, t) : TC_OPS_NONE);
        ops_store(L, b, part, ref, v, e, t->sem);
        return v;
    }
    if (t->kind == TC_E_INDEX) {
        int b = ops_expr(L, t->a), from = ops_mark(L), n = index_values(L, t);
        const tc_sem *holder = ops_bare(L, t->a ? t->a->sem : NULL);
        tc_method *set = plain ? t->rmethod : bin ? e->rmethod : NULL;
        if (t->rmethod || set || ops_union_bound(L, holder)) {
            v = assigned(L, e, bin, t, plain ? TC_OPS_NONE : index_get(L, t, b, from, n));
            index_set(L, e, set, t, b, from, n, v);
            L->ntmp = from;
            return v;
        }
        if (holder && holder->kind == TCS_ARRAY) {
            L->ntmp = from;
            v = assigned(L, e, bin, t, calls ? ops_read(L, b, TC_PART_ELEMENT, 0, t->sem, t) : TC_OPS_NONE);
            ops_store(L, b, TC_PART_ELEMENT, 0, v, e, t->sem);
            return v;
        }
        v = ops_expr(L, e->b);
        ops_push(L, v);
        unknown_call(L, e, "[]=", 3, b, from, &ops_void);
        return v;
    }
    ops_expr(L, t);
    ops_expr(L, e->b);
    ops_unhandled(L, "ASSIGN", "a target that is no name, field or element", e->line);
    return TC_OPS_NONE;
}

static int tuple(ops_lower *L, tc_expr *e) {
    int mark = ops_mark(L);
    for (int i = 0; i < e->nlist; i++) {
        int v = ops_expr(L, e->list[i]);
        if (ops_is_pack(v)) { ops_unhandled(L, "TUPLE", "a tuple inside a tuple", e->line); v = TC_OPS_NONE; }
        ops_push(L, v);
    }
    return ops_pack(L, mark);
}

int ops_make(ops_lower *L, const tc_expr *e, int kind, int mark, int ref) {
    int list = ops_list(L, mark);
    tc_op *o = ops_emit(L, TC_OP_NEW, e->line, e->col);
    o->part = (uint8_t)kind; o->args = (uint32_t)list; o->ref = (uint32_t)ref;
    return o->res = ops_value(L);
}

static int copied(ops_lower *L, int v) {
    if (v >= 0) L->ops[L->nops - 1].flags |= TC_OPF_COPIED;
    return v;
}

static int array(ops_lower *L, tc_expr *e) {
    int mark = ops_mark(L), spread = 0;
    for (int i = 0; i < e->nlist; i++) {
        tc_expr *x = e->list[i];
        if (!x) continue;
        int v;
        if (x->kind == TC_E_UNARY && x->op == TC_TOK_ELLIPSIS) {
            const tc_sem *from = ops_bare(L, x->a ? x->a->sem : NULL);
            v = copied(L, ops_read(L, ops_expr(L, x->a), TC_PART_ELEMENT, 0, from && from->kind == TCS_ARRAY ? from->elem : NULL, x));
            spread = 1;
        } else v = ops_expr(L, x);
        if (v >= 0) ops_push(L, v);
    }
    int made = ops_make(L, e, TC_NEW_ARRAY, mark, TC_OPS_NONE);
    return spread ? copied(L, made) : made;
}

static void push_field(ops_lower *L, int mark, int v, const char *name, int len) {
    const tc_ops_name *names = L->names + L->cur->name0;
    for (int i = mark; i + 1 < L->ntmp; i += 2) {
        int ref = L->tmp[i + 1];
        if (ref >= 0 && name_eq(names[ref].s, names[ref].len, name, len)) { L->tmp[i] = v; return; }
    }
    if (v < 0) return;
    ops_push(L, v);
    ops_push(L, ops_name(L, name, len));
}

static void push_fields(ops_lower *L, int mark, int v, const tc_sem *t, const tc_expr *at, const char **skip, const int *skiplens, int nskip, int except) {
    int n = ops_field_count(L, t);
    if (n < 0) {
        int r = copied(L, ops_read(L, v, TC_PART_FIELDS, 0, NULL, at));
        if (r >= 0) { ops_push(L, r); ops_push(L, TC_OPS_NONE); }
        return;
    }
    for (int i = 0; i < n; i++) {
        int len, hidden = 0;
        const tc_sem *ft;
        const char *name = ops_field_at(L, t, i, &len, &ft);
        for (int k = 0; k < nskip && !hidden; k++) hidden = k != except && skip[k] && name_eq(skip[k], skiplens[k], name, len);
        if (hidden) continue;
        push_field(L, mark, copied(L, ops_field(L, v, t, name, len, ft, at)), name, len);
    }
}

int ops_rest_struct(ops_lower *L, int v, const tc_sem *t, const tc_expr *at, const char **skip, const int *skiplens, int nskip, int except) {
    int mark = ops_mark(L);
    push_fields(L, mark, v, t, at, skip, skiplens, nskip, except);
    return copied(L, ops_make(L, at, TC_NEW_STRUCT, mark, TC_OPS_NONE));
}

int ops_rest_array(ops_lower *L, int v, const tc_sem *elem, const tc_expr *at) {
    int mark = ops_mark(L), r = copied(L, ops_read(L, v, TC_PART_ELEMENT, 0, elem, at));
    if (r >= 0) ops_push(L, r);
    return copied(L, ops_make(L, at, TC_NEW_ARRAY, mark, TC_OPS_NONE));
}

static int structure(ops_lower *L, tc_expr *e) {
    int mark = ops_mark(L), any = 0;
    const tc_sem *t = ops_bare(L, e->sem);
    for (int i = 0; i < e->nlist; i++) {
        tc_expr *x = e->list[i];
        if (!x) continue;
        int spread = (e->fspread && e->fspread[i]) || (x->kind == TC_E_UNARY && x->op == TC_TOK_ELLIPSIS);
        if (spread) {
            tc_expr *from = x->kind == TC_E_UNARY && x->op == TC_TOK_ELLIPSIS ? x->a : x;
            push_fields(L, mark, ops_expr(L, from), ops_bare(L, from ? from->sem : NULL), x, NULL, NULL, 0, -1);
            any = 1;
            continue;
        }
        int v = ops_expr(L, x);
        if (!e->fnames || !e->fnames[i]) { ops_unhandled(L, "STRUCT", "an item with no name", x->line); continue; }
        push_field(L, mark, v, e->fnames[i], e->fnamelens[i]);
    }
    int made = ops_make(L, e, TC_NEW_STRUCT, mark, t && t->name && t->namelen ? ops_name(L, t->name, t->namelen) : TC_OPS_NONE);
    return any ? copied(L, made) : made;
}

static int if_value(ops_lower *L, tc_expr *e) {
    ops_expr(L, e->a);
    ops_join j = ops_join_new(L, e->sem);
    int at = ops_open(L, TC_OP_BRANCH, e->line, e->col);
    ops_join_set(L, &j, ops_expr(L, e->b), e->line, e->col);
    ops_next(L, at, TC_OP_ELSE);
    ops_join_set(L, &j, ops_expr(L, e->c), e->line, e->col);
    ops_close(L, at);
    return ops_join_get(L, &j, e->line, e->col);
}

static int do_value(ops_lower *L, tc_expr *e) {
    ops_ctx *c = L->cur;
    ops_join j = ops_join_new(L, e->sem), *result = c->result;
    int block = c->block, loop = c->loop, binds = L->nbinds;
    c->block = ops_open(L, TC_OP_DO, e->line, e->col);
    c->result = &j; c->loop = TC_OPS_NONE;
    ops_stmt(L, e->block);
    ops_close(L, c->block);
    L->nbinds = binds;
    c->block = block; c->loop = loop; c->result = result;
    return ops_join_get(L, &j, e->line, e->col);
}

static int lambda(ops_lower *L, tc_expr *e, int flags) {
    if (!e || e->kind != TC_E_LAMBDA) return ops_expr(L, e);
    int id = ops_function(L, TC_BODY_LAMBDA, flags, NULL, e, NULL, NULL, TC_OPS_NONE);
    return ops_makefn(L, id, e->line, e->col);
}

static int channel(ops_lower *L, tc_expr *e) {
    ops_expr(L, e->a);
    if (e->mode != 2) return ops_make(L, e, TC_NEW_HANDLE, ops_mark(L), TC_OPS_NONE);
    int mark = ops_mark(L);
    ops_push(L, ops_make(L, e, TC_NEW_HANDLE, ops_mark(L), TC_OPS_NONE));
    ops_push(L, ops_make(L, e, TC_NEW_HANDLE, ops_mark(L), TC_OPS_NONE));
    return ops_pack(L, mark);
}

static int with(ops_lower *L, tc_expr *e) {
    int ch = ops_expr(L, e->a && e->a->kind == TC_E_MEMBER ? e->a->a : e->a);
    int fn = lambda(L, e->b, TC_BODYF_BUILDER);
    const tc_sem *ft = e->b ? (const tc_sem *)e->b->sem : NULL;
    tc_op *o = ops_emit(L, TC_OP_RUN, e->line, e->col);
    o->a = fn;
    int r = ops_result(L, o, ft && ft->kind == TCS_FUNCTION ? ft->elem : NULL);
    o = ops_emit(L, TC_OP_SEND, e->line, e->col);
    o->a = ch; o->b = ops_is_pack(r) ? TC_OPS_NONE : r;
    return TC_OPS_NONE;
}

static int when(ops_lower *L, tc_expr *e) {
    int h = ops_expr(L, e->a), fn = lambda(L, e->b, TC_BODYF_WHEN);
    tc_op *o = ops_emit(L, e->mode ? TC_OP_ASK : TC_OP_POST, e->line, e->col);
    o->a = h; o->b = fn;
    if (!e->mode) return TC_OPS_NONE;
    if (e->detached) o->flags |= TC_OPF_DETACHED;
    return ops_plain(e->sem) ? TC_OPS_NONE : (o->res = ops_value(L));
}

static int yield(ops_lower *L, tc_expr *e) {
    int v = ops_expr(L, e->a), mark = ops_mark(L);
    for (int k = 0; ops_is_pack(v) && k < ops_pack_n(L, v); k++) ops_push(L, ops_pack_at(L, v, k));
    int list = ops_list(L, mark);
    tc_op *o = ops_emit(L, TC_OP_YIELD, e->line, e->col);
    if (ops_is_pack(v)) o->args = (uint32_t)list; else o->a = v;
    return ops_result(L, o, e->sem);
}

static int silent(const tc_expr *e) {
    if (!e) return 1;
    switch (e->kind) {
        case TC_E_INT: case TC_E_FLOAT: case TC_E_DOUBLE: case TC_E_STR: case TC_E_BINSTR: case TC_E_BOOL: case TC_E_NULL:
        case TC_E_THIS: case TC_E_IDENT:
            return 1;
        case TC_E_MEMBER:
            return !e->rmethod && silent(e->a);
        case TC_E_INDEX:
            if (e->rmethod || !silent(e->a)) return 0;
            for (int i = 0; i < e->nlist; i++) if (!silent(e->list[i])) return 0;
            return 1;
        case TC_E_UNARY:
            return !e->rmethod && e->op != TC_TOK_INC && e->op != TC_TOK_DEC && e->a && ops_plain(e->a->sem) && silent(e->a);
        case TC_E_BINARY:
            return !e->rmethod && e->a && e->b && ops_plain(e->a->sem) && ops_plain(e->b->sem) && silent(e->a) && silent(e->b);
        case TC_E_IF:
            return silent(e->a) && silent(e->b) && silent(e->c);
        default:
            return 0;
    }
}

static void touch(ops_lower *L, const tc_expr *e) {
    if (!e) return;
    if (e->kind == TC_E_THIS) ops_find(L, ops_this, 4, NULL);
    if (e->kind == TC_E_IDENT && !e->rvar && !ops_plain(e->sem)) ops_find(L, e->name, e->namelen, e->rdecl);
    touch(L, e->a); touch(L, e->b); touch(L, e->c);
    for (int i = 0; i < e->nlist; i++) touch(L, e->list[i]);
}

int ops_expr(ops_lower *L, tc_expr *e) {
    if (!e) return TC_OPS_NONE;
    if (!(L->p->bodies[L->cur->body].flags & TC_BODYF_CORO) && ops_plain(e->sem) && silent(e)) {
        if (L->cur->up) touch(L, e);
        return TC_OPS_NONE;
    }
    int v = TC_OPS_NONE, binds;
    switch (e->kind) {
        case TC_E_INT: case TC_E_FLOAT: case TC_E_DOUBLE: case TC_E_STR: case TC_E_BINSTR: case TC_E_BOOL: case TC_E_NULL:
        case TC_E_WILDCARD: case TC_E_UNREACHABLE: case TC_E_ERROR:
            return TC_OPS_NONE;
        case TC_E_STRCONS: case TC_E_IS:
            ops_expr(L, e->a);
            return TC_OPS_NONE;
        case TC_E_THIS: v = this_value(L, e); break;
        case TC_E_IDENT: v = ident(L, e); break;
        case TC_E_UNARY: v = unary(L, e); break;
        case TC_E_POSTOP: v = step(L, e); break;
        case TC_E_BINARY: v = binary(L, e); break;
        case TC_E_ASSIGN: return assign(L, e);
        case TC_E_MEMBER: case TC_E_CALL: case TC_E_INDEX: case TC_E_DENULL: v = chain_value(L, e); break;
        case TC_E_CAST:
            v = ops_expr(L, e->a);
            if (ops_plain(e->sem)) v = TC_OPS_NONE;
            break;
        case TC_E_TUPLE: return tuple(L, e);
        case TC_E_ARRAY: v = array(L, e); break;
        case TC_E_STRUCT: v = structure(L, e); break;
        case TC_E_IF: v = if_value(L, e); break;
        case TC_E_MATCH: v = ops_match(L, e, NULL); break;
        case TC_E_SELECT: v = ops_select(L, e, NULL); break;
        case TC_E_LETIN:
            binds = L->nbinds;
            ops_stmt(L, e->block);
            v = ops_expr(L, e->a);
            L->nbinds = binds;
            break;
        case TC_E_NEW: v = ops_new(L, e); break;
        case TC_E_LAMBDA: v = lambda(L, e, 0); break;
        case TC_E_CHANNEL: v = channel(L, e); break;
        case TC_E_SPAWN: v = ops_spawn(L, e); break;
        case TC_E_WITH: v = with(L, e); break;
        case TC_E_WHEN: v = when(L, e); break;
        case TC_E_YIELD: v = yield(L, e); break;
        case TC_E_THROW:
            v = ops_expr(L, e->a);
            ops_emit(L, TC_OP_FAIL, e->line, e->col)->a = ops_is_pack(v) ? TC_OPS_NONE : v;
            return TC_OPS_NONE;
        case TC_E_COROUTINE: {
            int fn = ops_expr(L, e->a);
            tc_op *o = ops_emit(L, TC_OP_MAKECORO, e->line, e->col);
            o->a = fn;
            v = o->res = ops_value(L);
            break;
        }
        case TC_E_DO: v = do_value(L, e); break;
    }
    return with_const(L, v, e);
}
