#include "tc_ops_in.h"

static int is_name(const tc_expr *e, const char *s) {
    return e->namelen == (int)strlen(s) && !memcmp(e->name, s, (size_t)e->namelen);
}

const tc_decl *ops_fn_instance(ops_lower *L, const tc_decl *d, const tc_expr *e) {
    if (d && !d->is_nested && d->ngenerics > 0 && e && e->ntargs == d->ngenerics) {
        const tc_decl *inst = tc_check_instance_body(L->cc, d, (tc_sem *const *)e->targs, e->ntargs);
        if (inst) return inst;
    }
    return d;
}

ops_target ops_fn_target(ops_lower *L, const tc_decl *d, const tc_expr *e) {
    const tc_decl *use = ops_fn_instance(L, d, e);
    int id = use->body_expr || use->body_block ? ops_map_get(L, use) : TC_OPS_NONE;
    if (id >= 0) return (ops_target){ TC_TARGET_BODY, (uint32_t)id, use->params, use->nparams };
    return (ops_target){ TC_TARGET_DECLARED, (uint32_t)ops_contract(L, TC_CONTRACT_FN, NULL, NULL, d, NULL), d->params, d->nparams };
}

static ops_target method_target(ops_lower *L, const tc_method *m, const tc_sem *recv_type, const tc_expr *e) {
    const tc_method *use = m;
    const tc_sem *r = ops_bare(L, recv_type);
    const tc_decl *cls = ops_type_decl(r, -1);
    if (!cls && r && r->kind == TCS_STRUCT && m->lexical_owner && m->lexical_owner->kind == TC_D_PROTOTYPE)
        cls = r->decl;
    int nt = e ? e->ntargs : 0, has_body = m->body_expr || m->body_block;
    int nclass = instance_owner_arity(cls, m);
    if (has_body && cls && (nclass || nt) && (r->kind == TCS_NOMINAL ? r->nmembers : 0) == nclass && nt == m->ngenerics &&
        nclass + nt <= 2 * TC_MAX_GENERICS) {
        tc_sem *args[2 * TC_MAX_GENERICS];
        for (int i = 0; i < nclass; i++) args[i] = r->members[i];
        for (int i = 0; i < nt; i++) args[nclass + i] = (tc_sem *)e->targs[i];
        const tc_method *inst = tc_check_instance_method_body(L->cc, cls, m, args, nclass + nt);
        if (inst) use = inst;
    }
    const tc_decl *lex = m->lexical_owner;
    if (has_body && lex && lex->kind == TC_D_TYPE && lex->aliased && lex->aliased->kind == TC_T_IMPL) {
        const tc_decl *host = cls;
        const ops_ctx *c = L->cur;
        while (c && !c->impl) c = c->up;
        if ((!host || host == lex) && c && c->impl == lex) host = c->owner;
        for (int i = 0; host && host != lex && i < host->aliased->nmethods; i++) {
            const tc_method *h = &host->aliased->methods[i];
            if (h->nparams == m->nparams && !h->is_static == !m->is_static && tc_method_names_overlap(h, m)) return method_target(L, h, recv_type, NULL);
        }
        int id = host ? ops_map_get2(L, m, host) : TC_OPS_NONE;
        if (id >= 0) return (ops_target){ TC_TARGET_BODY, (uint32_t)id, m->params, m->nparams };
        return (ops_target){ TC_TARGET_UNKNOWN, (uint32_t)ops_name(L, m->name, m->namelen), m->params, m->nparams };
    }
    if (has_body) {
        int id = ops_map_get(L, use);
        if (id >= 0) return (ops_target){ TC_TARGET_BODY, (uint32_t)id, use->params, use->nparams };
        return (ops_target){ TC_TARGET_UNKNOWN, (uint32_t)ops_name(L, m->name, m->namelen), m->params, m->nparams };
    }
    const tc_decl *owner = m->lexical_owner;
    int iface = owner && owner->kind == TC_D_TYPE && owner->aliased && owner->aliased->kind == TC_T_INTERFACE;
    const tc_sem *through = r && r->kind == TCS_NAMED ? ops_bound(L, r) : r;
    int at = ops_contract(L, iface ? TC_CONTRACT_INTERFACE : TC_CONTRACT_METHOD, owner, m, NULL, through);
    return (ops_target){ TC_TARGET_DECLARED, (uint32_t)at, m->params, m->nparams };
}

int ops_default(ops_lower *L, const tc_param *p, const tc_expr *at) {
    if (ops_literal(p->def)) return TC_OPS_NONE;
    int id = ops_map_get(L, p), slot = id < 0 ? ops_find(L, NULL, 0, p) : TC_OPS_NONE;
    if (id < 0 && slot < 0) { ops_unhandled(L, "CALL", "a default argument with no body", at->line); return TC_OPS_NONE; }
    int fn = id < 0 ? ops_get(L, slot, at->line, at->col) : TC_OPS_NONE;
    tc_op *o = ops_emit(L, id < 0 ? TC_OP_RUN : TC_OP_CALL, at->line, at->col);
    if (id < 0) o->a = fn; else { o->part = TC_TARGET_BODY; o->ref = (uint32_t)id; }
    return ops_result(L, o, p->def->sem);
}

/* An array of read-only elements given to a parameter without `mut` is passed as a const value:
 * the callee may not keep its elements where writes are allowed. */
static void const_elements(ops_lower *L, const tc_expr *at, ops_target t, int mark) {
    if (!at || (at->kind != TC_E_CALL && at->kind != TC_E_NEW) || !t.params) return;
    for (int i = 0; i < at->nlist && i < t.nparams && mark + i < L->ntmp; i++) {
        const tc_expr *a = at->list[i];
        int v = L->tmp[mark + i];
        if (v < 0 || t.params[i].is_mut || !a || sem_readonly(a->sem) || !sem_holds_readonly(a->sem)) continue;
        tc_op *o = ops_emit(L, TC_OP_COPY, a->line, a->col);
        o->a = v; o->flags = TC_OPF_CONST;
        o->res = ops_value(L);
        ops_typed(L, o->res, a->sem);
        L->tmp[mark + i] = o->res;
    }
}

static int emit_call(ops_lower *L, tc_op_kind kind, const tc_expr *at, ops_target t, int recv, int mark, const tc_sem *result) {
    const_elements(L, at, t, mark);
    for (int i = L->ntmp - mark; i < t.nparams; i++) ops_push(L, ops_default(L, &t.params[i], at));
    int list = ops_list(L, mark);
    tc_op *o = ops_emit(L, kind, at->line, at->col);
    o->part = (uint8_t)t.part; o->ref = t.ref; o->a = recv; o->args = (uint32_t)list;
    ops_target_used(L, o);
    return ops_result(L, o, result);
}

int ops_method_call(ops_lower *L, const tc_expr *at, tc_method *m, const tc_sem *recv_type, int recv, int mark, const tc_sem *result) {
    return emit_call(L, TC_OP_CALL, at, method_target(L, m, recv_type, at), m->is_static ? TC_OPS_NONE : recv, mark, result);
}

static void push_args(ops_lower *L, tc_expr *e) {
    for (int i = 0; i < e->nlist; i++) {
        int v = ops_expr(L, e->list[i]);
        ops_push(L, ops_is_pack(v) ? TC_OPS_NONE : v);
    }
}

static int array_method(ops_lower *L, tc_expr *e, const tc_sem *holder, int recv, int a0, int a1) {
    const tc_expr *c = e->a;
    const tc_sem *elem = holder->elem;
    int mark = ops_mark(L), r;
    if (is_name(c, "push")) {
        int n = L->nops;
        ops_store(L, recv, TC_PART_ELEMENT, 0, a0, e, elem);
        if (L->nops > n) L->ops[L->nops - 1].flags |= TC_OPF_PUSH;
        return TC_OPS_NONE;
    }
    if (is_name(c, "insert")) { ops_store(L, recv, TC_PART_ELEMENT, 0, a1, e, elem); return TC_OPS_NONE; }
    if (is_name(c, "resize")) {
        if (e->nlist == 2) ops_store(L, recv, TC_PART_ELEMENT, 0, a1, e, elem); else ops_write(L, e, recv);
        return TC_OPS_NONE;
    }
    if (is_name(c, "pop") || is_name(c, "remove")) {
        ops_write(L, e, recv);
        return ops_read(L, recv, TC_PART_ELEMENT, 0, e->sem, e);
    }
    if (is_name(c, "copyFrom")) {
        ops_write(L, e, recv);
        ops_store(L, recv, TC_PART_ELEMENT, 0, ops_read(L, a1, TC_PART_ELEMENT, 0, elem, e), e, elem);
        return TC_OPS_NONE;
    }
    if (is_name(c, "concat") || is_name(c, "slice") || is_name(c, "copy")) {
        if ((r = ops_read(L, recv, TC_PART_ELEMENT, 0, elem, e)) >= 0) { L->ops[L->nops - 1].flags |= TC_OPF_COPIED; ops_push(L, r); }
        if (is_name(c, "concat") && (r = ops_read(L, a0, TC_PART_ELEMENT, 0, elem, e)) >= 0) { L->ops[L->nops - 1].flags |= TC_OPF_COPIED; ops_push(L, r); }
        r = ops_make(L, e, TC_NEW_ARRAY, mark, TC_OPS_NONE);
        L->ops[L->nops - 1].flags |= TC_OPF_COPIED;
        return r;
    }
    if (is_name(c, "indexOf") || is_name(c, "contains")) return TC_OPS_NONE;
    ops_unhandled(L, "CALL", "an array method with no row", e->line);
    return TC_OPS_NONE;
}

static int channel_method(ops_lower *L, tc_expr *e, int recv, int a0) {
    const tc_expr *c = e->a;
    const tc_sem *t = (const tc_sem *)e->sem;
    if (is_name(c, "send") || is_name(c, "trySend")) {
        tc_op *o = ops_emit(L, TC_OP_SEND, e->line, e->col);
        o->a = recv; o->b = a0;
        return TC_OPS_NONE;
    }
    if (is_name(c, "recv") || is_name(c, "tryRecv")) {
        int mark = ops_mark(L);
        int copied = t && t->kind == TCS_TUPLE && t->nmembers == 2 && !ops_plain(t->members[0]);
        int v = copied ? ops_make(L, e, TC_NEW_COPY, ops_mark(L), TC_OPS_NONE) : TC_OPS_NONE;
        if (copied) ops_typed(L, v, t->members[0]);
        ops_push(L, v);
        ops_push(L, TC_OPS_NONE);
        return ops_pack(L, mark);
    }
    if (is_name(c, "close")) return TC_OPS_NONE;
    if (is_name(c, "getSender") || is_name(c, "getReceiver")) return recv;
    ops_unhandled(L, "CALL", "a channel method with no row", e->line);
    return TC_OPS_NONE;
}

static int process_method(ops_lower *L, tc_expr *e, int recv) {
    const tc_expr *c = e->a;
    if (is_name(c, "await") || is_name(c, "tryAwait") || is_name(c, "notify")) {
        tc_op *o = ops_emit(L, TC_OP_AWAIT, e->line, e->col);
        o->a = recv;
        if (!is_name(c, "await")) o->flags |= TC_OPF_TRY;
        return ops_result(L, o, e->sem);
    }
    if (is_name(c, "kill") || is_name(c, "getError") || is_name(c, "pid")) return TC_OPS_NONE;
    ops_unhandled(L, "CALL", "a process method with no row", e->line);
    return TC_OPS_NONE;
}

static int builtin(ops_lower *L, tc_expr *e, const tc_sem *holder, int *open) {
    tc_expr *c = e->a;
    int recv = ops_base(L, c->a, open);
    if (c->op == TC_TOK_QDOT) ops_open_branch(L, c, open);
    int mark = ops_mark(L);
    push_args(L, e);
    int a0 = e->nlist > 0 ? L->tmp[mark] : TC_OPS_NONE, a1 = e->nlist > 1 ? L->tmp[mark + 1] : TC_OPS_NONE;
    L->ntmp = mark;
    if (holder->kind == TCS_ARRAY) return array_method(L, e, holder, recv, a0, a1);
    if (is_string_sem(holder)) {
        const tc_sem *r = ops_bare(L, e->sem);
        return r && r->kind == TCS_ARRAY ? ops_make(L, e, TC_NEW_ARRAY, mark, TC_OPS_NONE) : TC_OPS_NONE;
    }
    if (holder->decl == &tc_b_process) return process_method(L, e, recv);
    if (holder->decl == &tc_b_channel || holder->decl == &tc_b_sender || holder->decl == &tc_b_receiver || holder->decl == &tc_b_inbox)
        return channel_method(L, e, recv, a0);
    ops_unhandled(L, "CALL", "a method of a built-in type with no row", e->line);
    return TC_OPS_NONE;
}

static int spawn_call(ops_lower *L, const tc_expr *at, tc_expr *call, tc_op_kind kind) {
    tc_expr *c = call->a;
    const tc_decl *d = call->rdecl ? (const tc_decl *)call->rdecl : c->kind == TC_E_IDENT || c->kind == TC_E_MEMBER ? c->rfn : NULL;
    if (d && d->kind != TC_D_FN) d = NULL;
    if (d && !d->is_nested) {
        int mark = ops_mark(L);
        push_args(L, call);
        return emit_call(L, kind, at, ops_fn_target(L, d, call), TC_OPS_NONE, mark, at->sem);
    }
    int fn = ops_expr(L, c), mark = ops_mark(L);
    push_args(L, call);
    ops_target t = { TC_TARGET_VALUE, 0, d ? d->params : NULL, d ? d->nparams : 0 };
    return emit_call(L, kind, at, t, fn, mark, at->sem);
}

int ops_spawn(ops_lower *L, tc_expr *e) {
    if (e->a && e->a->kind == TC_E_CALL && e->a->a) return spawn_call(L, e, e->a, TC_OP_SPAWN);
    ops_expr(L, e->a);
    ops_unhandled(L, "SPAWN", "an entry that is no call", e->line);
    return TC_OPS_NONE;
}

static int owner(ops_lower *L, tc_expr *e) {
    tc_expr *init = e->list[0];
    if (init && init->kind == TC_E_LAMBDA && init->shared_init && init->a && init->a->kind == TC_E_CALL && init->a->a)
        return spawn_call(L, e, init->a, TC_OP_OWNER);
    int fn = ops_expr(L, init);
    ops_target t = { TC_TARGET_VALUE, 0, NULL, 0 };
    return emit_call(L, TC_OP_OWNER, e, t, fn, ops_mark(L), e->sem);
}

static int process_call(ops_lower *L, tc_expr *e) {
    const tc_expr *c = e->a;
    int mark = ops_mark(L);
    push_args(L, e);
    int a0 = e->nlist > 0 ? L->tmp[mark] : TC_OPS_NONE, a1 = e->nlist > 1 ? L->tmp[mark + 1] : TC_OPS_NONE;
    L->ntmp = mark;
    if (is_name(c, "pid") || is_name(c, "yield") || is_name(c, "closeOnDrop")) return TC_OPS_NONE;
    if (is_name(c, "exit")) { ops_emit(L, TC_OP_FAIL, e->line, e->col); return TC_OPS_NONE; }
    if (is_name(c, "awaitAll")) {
        tc_op *o = ops_emit(L, TC_OP_AWAITALL, e->line, e->col);
        o->a = a0;
        return ops_result(L, o, e->sem);
    }
    if (is_name(c, "sharedSpawn")) {
        ops_push(L, a0);
        ops_target t = { TC_TARGET_VALUE, 0, NULL, 0 };
        return emit_call(L, TC_OP_SPAWN, e, t, a1, mark, e->sem);
    }
    ops_unhandled(L, "CALL", "a 'process' function with no row", e->line);
    return TC_OPS_NONE;
}

uint64_t ops_mut_mask(ops_lower *L, const tc_sem *callee, const tc_decl *d) {
    const tc_sem *t = ops_bare(L, callee);
    uint64_t mask = 0;
    if (t && t->kind == TCS_NOMINAL && t->decl == &tc_b_coroutine && t->nmembers > 0) t = ops_bare(L, t->members[0]);
    if (t && t->kind == TCS_NAMED) t = ops_bare(L, generic_constraint(L->cc, t));
    for (int i = 0; d && i < d->nparams; i++) if (d->params[i].is_mut) mask |= tc_ops_mut_bit(i);
    if (d || !t || t->kind != TCS_FUNCTION || !t->contract || !t->contract->param_mut) return mask;
    for (int i = 0; i < t->nmembers; i++) if (tc_sem_param_mut(t, i)) mask |= tc_ops_mut_bit(i);
    return mask;
}

static int run(ops_lower *L, tc_op_kind kind, const tc_expr *e, int fn, int mark, const tc_decl *defaults) {
    for (int i = L->ntmp - mark; defaults && i < defaults->nparams; i++) ops_push(L, ops_default(L, &defaults->params[i], e));
    int list = ops_list(L, mark);
    tc_op *o = ops_emit(L, kind, e->line, e->col);
    o->a = fn; o->args = (uint32_t)list;
    o->ref = ops_mask(L, ops_mut_mask(L, e->a ? e->a->sem : NULL, defaults));
    ops_typed(L, fn, kind == TC_OP_RUN && defaults ? fn_sig(L->cc, (tc_decl *)defaults) : e->a ? e->a->sem : NULL);
    return ops_result(L, o, e->sem);
}

static int variant_constructor(ops_lower *L, const tc_expr *e) {
    const tc_expr *c = e->a;
    const tc_sem *r = ops_bare(L, e->sem);
    const tc_decl *d = ops_type_decl(r, -1);
    return d && d->aliased->kind == TC_T_VARIANT && r->ctor && !e->rmethod && !c->rmethod &&
           name_eq(c->name, c->namelen, r->ctor, r->ctorlen) && !ops_is_value(L, c->a);
}

int ops_call(ops_lower *L, tc_expr *e, int *open) {
    tc_expr *c = e->a;
    if (!c) { int mark = ops_mark(L); push_args(L, e); L->ntmp = mark; return TC_OPS_NONE; }
    int named = c->kind == TC_E_IDENT || c->kind == TC_E_MEMBER, mark;
    const tc_decl *d = e->rdecl ? (const tc_decl *)e->rdecl : named ? c->rfn : NULL;
    if (d && d->kind != TC_D_FN) d = NULL;
    if (d && d->std_mark == TC_STD_SHARED_SPAWN && e->nlist == 1) return owner(L, e);
    if (c->kind == TC_E_MEMBER && c->rextern) {
        mark = ops_mark(L);
        push_args(L, e);
        ops_target t = { TC_TARGET_DECLARED, (uint32_t)ops_contract(L, TC_CONTRACT_EXTERN, NULL, c->rextern, NULL, NULL), NULL, 0 };
        return emit_call(L, TC_OP_CALL, e, t, TC_OPS_NONE, mark, e->sem);
    }
    if (c->kind == TC_E_MEMBER && c->a && variant_constructor(L, e)) {
        mark = ops_mark(L);
        push_args(L, e);
        return ops_make(L, e, TC_NEW_VARIANT, mark, ops_name(L, c->name, c->namelen));
    }
    if (c->kind == TC_E_MEMBER && c->a && c->a->kind == TC_E_IDENT && !ops_is_value(L, c->a)) {
        if (is_name(c->a, "process")) return process_call(L, e);
        if (is_name(c->a, "string") && is_name(c, "validate")) { mark = ops_mark(L); push_args(L, e); L->ntmp = mark; return TC_OPS_NONE; }
    }
    if (c->kind == TC_E_IDENT && !d && is_name(c, "string") && !ops_is_value(L, c)) {
        mark = ops_mark(L); push_args(L, e); L->ntmp = mark;
        return TC_OPS_NONE;
    }
    tc_method *m = e->rmethod ? (tc_method *)e->rmethod : c->kind == TC_E_MEMBER ? (tc_method *)c->rmethod : NULL;
    tc_expr *rx = m ? method_receiver(e) : c->kind == TC_E_MEMBER ? c->a : NULL;
    const tc_sem *holder = rx ? ops_bare(L, rx->sem) : NULL;
    if (rx && c->kind == TC_E_MEMBER && rx == c->a && ops_builtin_holder(holder) && ops_is_value(L, rx)) return builtin(L, e, holder, open);
    if (rx && ops_union_bound(L, holder)) {
        int recv = ops_base(L, rx, open);
        if (rx != c && c->op == TC_TOK_QDOT) ops_open_branch(L, c, open);
        mark = ops_mark(L);
        push_args(L, e);
        const char *name = rx == c ? "()" : c->name;
        ops_target t = { TC_TARGET_UNKNOWN, (uint32_t)ops_name(L, name, rx == c ? 2 : c->namelen), NULL, 0 };
        return emit_call(L, TC_OP_CALL, e, t, recv, mark, e->sem);
    }
    if (m && m->is_static) {
        mark = ops_mark(L);
        push_args(L, e);
        return ops_method_call(L, e, m, rx ? rx->sem : NULL, TC_OPS_NONE, mark, e->sem);
    }
    if (m && rx && rx != c && c->op == TC_TOK_QDOT && rx->sem && ((const tc_sem *)rx->sem)->kind == TCS_NULL) return TC_OPS_NONE;
    if (m && rx) {
        int recv = ops_base(L, rx, open);
        if (rx != c && c->op == TC_TOK_QDOT) ops_open_branch(L, c, open);
        if (rx == c && e->op == TC_TOK_QUESTION) ops_open_branch(L, e, open);
        if (sem_std_shared(holder) && tc_method_answers_to(m, "close", 5)) return TC_OPS_NONE;
        mark = ops_mark(L);
        push_args(L, e);
        return ops_method_call(L, e, m, rx->sem, recv, mark, e->sem);
    }
    if (d && !d->is_nested) {
        mark = ops_mark(L);
        push_args(L, e);
        return emit_call(L, TC_OP_CALL, e, ops_fn_target(L, d, e), TC_OPS_NONE, mark, e->sem);
    }
    int fn;
    if (d) {
        int s = ops_find(L, d->name, d->namelen, d);
        if (s < 0) ops_unhandled(L, "CALL", "a nested function with no binding in this body", e->line);
        fn = s < 0 ? TC_OPS_NONE : ops_get(L, s, c->line, c->col);
    } else fn = ops_base(L, c, open);
    if (e->op == TC_TOK_QUESTION) ops_open_branch(L, e, open);
    const tc_sem *ct = ops_bare(L, c->sem);
    int resume = ct && ct->kind == TCS_NOMINAL && ct->decl == &tc_b_coroutine;
    if (!d && !resume && ct && ct->kind != TCS_FUNCTION && ct->kind != TCS_NAMED)
        ops_unhandled(L, "CALL", "a callee that is no function, method or function value", e->line);
    mark = ops_mark(L);
    push_args(L, e);
    return run(L, resume ? TC_OP_RESUME : TC_OP_RUN, e, fn, mark, resume ? ops_fn_instance(L, e->coro_src, e) : d);
}

int ops_new(ops_lower *L, tc_expr *e) {
    const tc_sem *t = ops_bare(L, e->sem);
    int mark = ops_mark(L);
    if (t && t->kind == TCS_ARRAY) {
        push_args(L, e);
        int fill = e->nlist > 1 ? L->tmp[mark + 1] : TC_OPS_NONE;
        L->ntmp = mark;
        if (fill >= 0) ops_push(L, fill);
        return ops_make(L, e, TC_NEW_ARRAY, mark, TC_OPS_NONE);
    }
    const tc_decl *cd = ops_type_decl(t, -1);
    if (cd && cd->aliased->kind != TC_T_CLASS) cd = NULL;
    int obj = ops_make(L, e, TC_NEW_CLASS, mark, t && t->name ? ops_name(L, t->name, t->namelen) : TC_OPS_NONE);
    int allocation = L->nops - 1;
    if (!cd) {
        push_args(L, e);
        L->ntmp = mark;
        ops_unhandled(L, "NEW", "a type that is no class and no array", e->line);
        return obj;
    }
    const tc_type *body = cd->aliased;
    const tc_decl *fields = cd->ngenerics && t ? tc_check_instance_body(L->cc, cd, t->members, t->nmembers) : NULL;
    const tc_attr *attrs = fields ? fields->aliased->attrs : body->attrs;
    tc_method *init = (tc_method *)e->rmethod;
    for (int i = 0; i < body->nattrs; i++) {
        const tc_attr *a = &attrs[i];
        if (a->is_static || !a->init) continue;
        int id = ops_literal(a->init) ? TC_OPS_NONE : ops_map_get(L, a), v = TC_OPS_NONE;
        if (id < 0 && !ops_literal(a->init)) { ops_unhandled(L, "NEW", "an attribute initializer with no body", e->line); continue; }
        if (id >= 0) {
            tc_op *o = ops_emit(L, TC_OP_CALL, e->line, e->col);
            o->part = TC_TARGET_BODY; o->ref = (uint32_t)id;
            ops_target_used(L, o);
            v = ops_result(L, o, a->init->sem);
        }
        ops_store(L, obj, TC_PART_FIELD, ops_name(L, a->name, a->namelen), v, e, member_type(L->cc, NULL, (tc_sem *)t, a->name, a->namelen));
        if (a->is_const) L->ops[L->nops - 1].flags |= TC_OPF_CONST;
    }
    for (int i = 0; !init && i < body->nmethods; i++) {
        tc_method *im = &body->methods[i];
        int required = 0;
        for (int p = 0; p < im->nparams; p++) if (!im->params[p].def) required++;
        if (name_eq(im->name, im->namelen, "init", 4) && e->nlist >= required && e->nlist <= im->nparams) init = im;
    }
    push_args(L, e);
    if (init && init->flows_self) L->ops[allocation].flags |= TC_OPF_PUBLISH;
    if (init) ops_method_call(L, e, init, e->sem, obj, mark, &ops_void);
    else L->ntmp = mark;
    return obj;
}
