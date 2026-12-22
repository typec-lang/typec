#include "tc_ops_in.h"

static int is_spread(const tc_expr *e) { return e && e->kind == TC_E_UNARY && e->op == TC_TOK_ELLIPSIS; }

static int binds(const tc_expr *p) {
    if (!p) return 0;
    if (p->kind == TC_E_IDENT) return !p->rdecl && !p->pat_type;
    if (is_spread(p)) return p->a && p->a->kind == TC_E_IDENT;
    if (p->kind != TC_E_CALL && p->kind != TC_E_ARRAY && p->kind != TC_E_TUPLE && p->kind != TC_E_STRUCT) return 0;
    for (int i = 0; i < p->nlist; i++) if (binds(p->list[i])) return 1;
    return 0;
}

static void bind_in(ops_lower *L, const tc_expr *p, const char *name, int len, int v, int scope) {
    for (int i = L->nbinds - 1; i >= scope; i--) {
        const ops_bind *b = &L->binds[i];
        if (!b->key && name_eq(b->name, b->len, name, len)) { ops_set(L, b->slot, v, p->line, p->col); return; }
    }
    ops_declare(L, name, len, 0, v, p->line, p->col);
}

static void pattern(ops_lower *L, tc_expr *p, int v, const tc_sem *t, int scope) {
    if (!p) return;
    const tc_sem *bare = ops_bare(L, t);
    switch (p->kind) {
        case TC_E_WILDCARD: case TC_E_INT: case TC_E_FLOAT: case TC_E_DOUBLE: case TC_E_STR: case TC_E_BINSTR: case TC_E_BOOL:
        case TC_E_NULL: case TC_E_MEMBER:
            return;
        case TC_E_UNARY:
            if (!ops_literal(p)) ops_unhandled(L, "PATTERN", "an operator that is no literal", p->line);
            return;
        case TC_E_IDENT:
            if (binds(p)) bind_in(L, p, p->name, p->namelen, v, scope);
            return;
        case TC_E_CALL:
            for (int i = 0; i < p->nlist; i++)
                if (binds(p->list[i])) pattern(L, p->list[i], ops_read(L, v, TC_PART_PAYLOAD, i, NULL, p), NULL, scope);
            return;
        case TC_E_TUPLE:
            for (int i = 0; i < p->nlist; i++)
                pattern(L, p->list[i], ops_part(L, v, i), t && t->kind == TCS_TUPLE && i < t->nmembers ? t->members[i] : NULL, scope);
            return;
        case TC_E_ARRAY: {
            const tc_sem *elem = bare && bare->kind == TCS_ARRAY ? bare->elem : NULL;
            for (int i = 0; i < p->nlist; i++) {
                tc_expr *x = p->list[i];
                if (!binds(x)) continue;
                if (is_spread(x)) bind_in(L, x->a, x->a->name, x->a->namelen, ops_rest_array(L, v, elem, p), scope);
                else pattern(L, x, ops_read(L, v, TC_PART_ELEMENT, 0, elem, p), elem, scope);
            }
            return;
        }
        case TC_E_STRUCT: {
            const char *listed[TC_MAX_STRUCT_FIELDS + 1];
            int lens[TC_MAX_STRUCT_FIELDS + 1], n = 0;
            for (int i = 0; i < p->nlist; i++) {
                tc_expr *x = p->list[i];
                int rest = p->fspread && p->fspread[i], bare_item = tc_struct_item_bare(p, i);
                const char *name = p->fnames && p->fnames[i] ? p->fnames[i] : x && x->kind == TC_E_IDENT ? x->name : NULL;
                int len = p->fnames && p->fnames[i] ? p->fnamelens[i] : name ? x->namelen : 0;
                if (rest) {
                    if (x && x->kind == TC_E_IDENT) bind_in(L, x, x->name, x->namelen, ops_rest_struct(L, v, bare, p, listed, lens, n, -1), scope);
                    continue;
                }
                if (!name) { ops_unhandled(L, "PATTERN", "a struct field with no name", p->line); continue; }
                if (n < TC_MAX_STRUCT_FIELDS) { listed[n] = name; lens[n++] = len; }
                if (!binds(x)) continue;
                int r = ops_field(L, v, bare, name, len, NULL, p);
                if (bare_item || !(p->fnames && p->fnames[i])) bind_in(L, x, x->name, x->namelen, r, scope);
                else pattern(L, x, r, NULL, scope);
            }
            return;
        }
        case TC_E_THIS: case TC_E_UNREACHABLE: case TC_E_POSTOP: case TC_E_DENULL: case TC_E_BINARY: case TC_E_ASSIGN:
        case TC_E_INDEX: case TC_E_IS: case TC_E_CAST: case TC_E_IF: case TC_E_MATCH: case TC_E_LETIN: case TC_E_SELECT:
        case TC_E_NEW: case TC_E_LAMBDA: case TC_E_CHANNEL: case TC_E_SPAWN: case TC_E_WITH: case TC_E_WHEN: case TC_E_YIELD:
        case TC_E_THROW: case TC_E_COROUTINE: case TC_E_DO: case TC_E_STRCONS: case TC_E_ERROR:
            ops_unhandled(L, "PATTERN", "an expression that is no pattern", p->line);
            return;
    }
}

int ops_match(ops_lower *L, tc_expr *e, tc_stmt *s) {
    tc_expr *subject = e ? e->a : s->cond;
    int n = e ? e->ncases : s->nscases, exhaustive = e ? e->exhaustive : s->exhaustive;
    uint32_t line = e ? e->line : s->line, col = e ? e->col : s->col;
    int v = ops_expr(L, subject), base = ops_mark(L), outer = L->nbinds;
    const tc_sem *t = subject ? (const tc_sem *)subject->sem : NULL;
    ops_join j = { TC_OPS_NONE, 0, NULL };
    if (e) j = ops_join_new(L, e->sem);
    for (int i = 0; i < n; i++) {
        tc_expr *pat = e ? e->cases[i].pat : s->scases[i].pat, *guard = e ? e->cases[i].guard : s->scases[i].guard;
        tc_expr **alts = e ? e->cases[i].alts : s->scases[i].alts;
        int nalts = e ? e->cases[i].nalts : s->scases[i].nalts, scope = L->nbinds;
        if (!nalts) pattern(L, pat, v, t, scope);
        else {
            int at = ops_open(L, TC_OP_BRANCH, line, col);
            pattern(L, pat, v, t, scope);
            for (int k = 0; k < nalts; k++) { ops_next(L, at, TC_OP_ELSE); pattern(L, alts[k], v, t, scope); }
            ops_close(L, at);
        }
        ops_expr(L, guard);
        int last = i == n - 1 && exhaustive && !guard;
        if (!last) ops_push(L, ops_open(L, TC_OP_BRANCH, pat ? pat->line : line, pat ? pat->col : col));
        if (e) ops_join_set(L, &j, ops_expr(L, e->cases[i].body), line, col);
        else { ops_expr(L, s->scases[i].body_expr); ops_stmt(L, s->scases[i].body_block); }
        if (!last) ops_next(L, L->tmp[L->ntmp - 1], TC_OP_ELSE);
        L->nbinds = scope;
    }
    while (L->ntmp > base) ops_close(L, L->tmp[--L->ntmp]);
    L->nbinds = outer;
    return e ? ops_join_get(L, &j, line, col) : TC_OPS_NONE;
}

int ops_select(ops_lower *L, tc_expr *e, tc_stmt *s) {
    int n = e ? e->ncases : s->nscases, base = ops_mark(L), at = TC_OPS_NONE;
    uint32_t line = e ? e->line : s->line, col = e ? e->col : s->col;
    ops_join j = { TC_OPS_NONE, 0, NULL };
    if (e) j = ops_join_new(L, e->sem);
    for (int i = 0; i < n; i++) {
        tc_expr *pat = e ? e->cases[i].pat : s->scases[i].pat;
        int binary = pat && pat->kind == TC_E_BINARY, send = binary && pat->op == TC_OP_SHR;
        if (pat && !binary && pat->kind != TC_E_WILDCARD) ops_unhandled(L, "SELECT", "an arm that is no receive, send or default", pat->line);
        ops_push(L, binary ? ops_expr(L, send ? pat->a : pat->b) : TC_OPS_NONE);
        ops_push(L, send ? ops_expr(L, pat->b) : TC_OPS_NONE);
    }
    for (int i = 0; i < n; i++) {
        tc_expr *pat = e ? e->cases[i].pat : s->scases[i].pat;
        int binary = pat && pat->kind == TC_E_BINARY, outer = L->nbinds;
        int ch = L->tmp[base + 2 * i], v = L->tmp[base + 2 * i + 1];
        if (i) ops_next(L, at, TC_OP_ELSE); else at = ops_open(L, TC_OP_BRANCH, line, col);
        if (binary && pat->op == TC_OP_SHR) {
            tc_op *o = ops_emit(L, TC_OP_SEND, pat->line, pat->col);
            o->a = ch; o->b = ops_is_pack(v) ? TC_OPS_NONE : v;
        } else if (binary && pat->op == TC_TOK_SHL) {
            const tc_sem *ct = ops_bare(L, pat->b ? pat->b->sem : NULL);
            int copy = TC_OPS_NONE;
            if (!(ct && ct->kind == TCS_NOMINAL && ct->nmembers > 0 && ops_plain(ct->members[0]))) {
                copy = ops_make(L, pat, TC_NEW_COPY, ops_mark(L), TC_OPS_NONE);
                if (ct && ct->kind == TCS_NOMINAL && ct->nmembers > 0) ops_typed(L, copy, ct->members[0]);
            }
            if (pat->a && pat->a->kind == TC_E_IDENT) ops_declare(L, pat->a->name, pat->a->namelen, 0, copy, pat->line, pat->col);
        } else if (binary) ops_unhandled(L, "SELECT", "an arm with another operator", pat->line);
        if (e) ops_join_set(L, &j, ops_expr(L, e->cases[i].body), line, col);
        else { ops_expr(L, s->scases[i].body_expr); ops_stmt(L, s->scases[i].body_block); }
        L->nbinds = outer;
    }
    if (n) ops_close(L, at);
    L->ntmp = base;
    return e ? ops_join_get(L, &j, line, col) : TC_OPS_NONE;
}

static void let(ops_lower *L, tc_vardecl *v, const tc_stmt *s) {
    tc_expr *init = v->init;
    uint32_t line = init ? init->line : s->line, col = init ? init->col : s->col;
    int flags = (v->is_const ? TC_SLOTF_CONST : 0) | (v->type && v->type->kind == TC_T_CONST ? TC_SLOTF_CONST_TYPE : 0);
    int value = ops_expr(L, init);
    if (!v->dkind) {
        int holds = v->type ? !ops_basic_type(v->type) : !ops_plain(init ? init->sem : NULL);
        int slot = ops_declare(L, v->name, v->namelen, flags | (holds ? 0 : TC_SLOTF_PLAIN), value, line, col);
        if (slot >= 0 && value == TC_OPS_NONE && holds) ops_clear(L, slot, line, col);
        return;
    }
    const tc_sem *t = ops_bare(L, init ? init->sem : NULL), *elem = t && t->kind == TCS_ARRAY ? t->elem : NULL;
    for (int k = 0; k < v->ndelems; k++) {
        int part = TC_OPS_NONE;
        if (v->dkind == '(') part = ops_part(L, value, k);
        else if (v->dkind == '[') part = k == v->drest ? ops_rest_array(L, value, elem, init) : ops_read(L, value, TC_PART_ELEMENT, 0, elem, init);
        else if (v->dkind == '{')
            part = k == v->drest ? ops_rest_struct(L, value, t, init, v->dfields, v->dfieldlens, v->ndelems, k)
                                 : ops_field(L, value, t, v->dfields[k], v->dfieldlens[k], NULL, init);
        else ops_unhandled(L, "LET", "a pattern that is no tuple, array or struct", line);
        ops_declare(L, v->delems[k], v->delemlens[k], flags, part, line, col);
    }
}

static void condition(ops_lower *L, tc_expr *cond, int loop) {
    ops_expr(L, cond);
    if (cond && cond->const_truth != 1) ops_emit(L, TC_OP_BREAKIF, cond->line, cond->col)->a = loop;
}

static void loop(ops_lower *L, tc_stmt *s) {
    ops_ctx *c = L->cur;
    int outer = c->loop, scope = L->nbinds;
    if (s->kind == TC_S_FOR) ops_stmt(L, s->init);
    int at = c->loop = ops_open(L, TC_OP_LOOP, s->line, s->col);
    if (s->kind == TC_S_DOWHILE) {
        ops_stmt(L, s->then_s);
        ops_next(L, at, TC_OP_STEP);
        condition(L, s->cond, at);
    } else {
        condition(L, s->cond, at);
        ops_stmt(L, s->then_s);
        if (s->kind == TC_S_FOR && s->update) { ops_next(L, at, TC_OP_STEP); ops_expr(L, s->update); }
    }
    ops_close(L, at);
    c->loop = outer;
    L->nbinds = scope;
}

static int iterator_call(ops_lower *L, const tc_expr *at, const tc_sem *holder, const char *name, int recv, int pair, const tc_sem *result) {
    int len = (int)strlen(name);
    tc_sem *bare = ops_bare(L, holder);
    if (bare && bare->kind == TCS_NAMED) bare = ops_bound(L, bare);
    if (bare && bare->kind == TCS_JOIN) bare = join_member_declaring(L->cc, bare, name, len);
    tc_method *m = bare ? method_of(L->cc, bare, name, len) : NULL;
    tc_sem *sig = bare ? member_type(L->cc, NULL, bare, name, len) : NULL;
    if (sig && sig->kind == TCS_FUNCTION) result = sig->elem;
    if (m) return ops_method_call(L, at, m, bare, recv, ops_mark(L), result);
    if (bare) ops_unhandled(L, "FOREACH", "an iterator method that is not found", at->line);
    tc_op *o = ops_emit(L, TC_OP_CALL, at->line, at->col);
    o->part = TC_TARGET_UNKNOWN; o->ref = (uint32_t)ops_name(L, name, len); o->a = recv;
    if (result || !pair) return ops_result(L, o, result ? result : &ops_void);
    int first = L->cur->nvalues, mark = ops_mark(L);
    L->cur->nvalues += 2;
    o->res = first; o->b = 2;
    ops_push(L, first);
    ops_push(L, first + 1);
    return ops_pack(L, mark);
}

static int item(ops_lower *L, int v, int of, uint32_t line, uint32_t col) {
    if (v < 0 || of < 0) return v;
    const ops_vals *f = &L->frames[L->cur->depth];
    int type = v < f->ntypes ? f->types[v] : TC_OPS_NONE;
    tc_op *o = ops_emit(L, TC_OP_COPY, line, col);
    o->a = v; o->b = of; o->flags = TC_OPF_ITEM;
    o->res = ops_value(L);
    if (type >= 0) ops_typed(L, o->res, L->p->types[type].sem);
    return o->res;
}

static void foreach(ops_lower *L, tc_stmt *s) {
    ops_ctx *c = L->cur;
    tc_expr *it = s->iter;
    int outer = c->loop, scope = L->nbinds, base = ops_mark(L), at;
    uint32_t line = s->line, col = s->col;
    const tc_sem *t = ops_bare(L, it ? it->sem : NULL);
    if (s->is_range) {
        ops_expr(L, it); ops_expr(L, s->iter_end); ops_expr(L, s->iter_step);
        at = c->loop = ops_open(L, TC_OP_LOOP, line, col);
        ops_emit(L, TC_OP_BREAKIF, line, col)->a = at;
        ops_declare(L, s->var1, s->var1len, 0, TC_OPS_NONE, line, col);
        ops_declare(L, s->var2, s->var2len, 0, TC_OPS_NONE, line, col);
    } else if (s->coro_inst && it && it->kind == TC_E_CALL) {
        int co = ops_expr(L, it->a), n = it->nlist;
        for (int i = 0; i < n; i++) ops_push(L, ops_expr(L, it->list[i]));
        const tc_decl *src = ops_fn_instance(L, it->coro_src, it);
        for (int i = n; src && i < src->nparams; i++, n++) ops_push(L, ops_default(L, &src->params[i], it));
        at = c->loop = ops_open(L, TC_OP_LOOP, line, col);
        ops_emit(L, TC_OP_BREAKIF, line, col)->a = at;
        int mark = ops_mark(L);
        for (int k = 0; k < n; k++) ops_push(L, L->tmp[base + k]);
        int list = ops_list(L, mark);
        tc_op *o = ops_emit(L, TC_OP_RESUME, it->line, it->col);
        o->a = co; o->args = (uint32_t)list; o->ref = ops_mask(L, ops_mut_mask(L, it->a ? it->a->sem : NULL, it->coro_src));
        int r = ops_result(L, o, it->sem);
        if (!s->ntnames) ops_declare(L, s->var1, s->var1len, 0, r, line, col);
        for (int k = 0; k < s->ntnames; k++) ops_declare(L, s->tnames[k], s->tlens[k], 0, ops_part(L, r, k), line, col);
    } else {
        int v = ops_expr(L, it);
        tc_expr probe = { .kind = TC_E_CALL, .line = line, .col = col };
        if (t && (t->kind == TCS_ARRAY || is_string_sem(t))) {
            at = c->loop = ops_open(L, TC_OP_LOOP, line, col);
            ops_emit(L, TC_OP_BREAKIF, line, col)->a = at;
            ops_declare(L, s->var1, s->var1len, 0, t->kind == TCS_ARRAY ? ops_read(L, v, TC_PART_ELEMENT, 0, t->elem, it) : TC_OPS_NONE, line, col);
            ops_declare(L, s->var2, s->var2len, 0, TC_OPS_NONE, line, col);
        } else {
            int open = ops_union_bound(L, t);
            tc_sem *bare = t && t->kind == TCS_NAMED ? ops_bound(L, t) : (tc_sem *)t;
            if (!bare && !open) ops_unhandled(L, "FOREACH", "an iterable whose methods are not known here", line);
            tc_sem *sig = bare ? member_type(L->cc, NULL, bare, "getIterator", 11) : NULL;
            if (sig && sig->kind != TCS_FUNCTION) sig = NULL;
            const tc_sem *holder = bare;
            int of = v;
            if (sig && sig->kind == TCS_FUNCTION) {
                v = iterator_call(L, &probe, bare, "getIterator", v, 0, sig->elem);
                holder = sig->elem;
            }
            at = c->loop = ops_open(L, TC_OP_LOOP, line, col);
            iterator_call(L, &probe, holder, "hasNext", v, 0, &ops_void);
            ops_emit(L, TC_OP_BREAKIF, line, col)->a = at;
            int r = iterator_call(L, &probe, holder, "next", v, 1, NULL);
            ops_declare(L, s->var2, s->var2len, 0, item(L, ops_part(L, r, 0), of, line, col), line, col);
            ops_declare(L, s->var1, s->var1len, 0, item(L, ops_part(L, r, 1), of, line, col), line, col);
        }
    }
    ops_stmt(L, s->then_s);
    ops_close(L, at);
    L->ntmp = base;
    c->loop = outer;
    L->nbinds = scope;
}

static void jump(ops_lower *L, tc_stmt *s, tc_op_kind kind) {
    if (L->cur->loop < 0) { ops_unhandled(L, "BREAK", "no loop around it in this body", s->line); return; }
    ops_emit(L, kind, s->line, s->col)->a = L->cur->loop;
}

void ops_stmt(ops_lower *L, tc_stmt *s) {
    if (!s) return;
    ops_ctx *c = L->cur;
    int scope = L->nbinds, at, v;
    switch (s->kind) {
        case TC_S_BLOCK:
            for (int i = 0; i < s->nstmts; i++) ops_stmt(L, s->stmts[i]);
            L->nbinds = scope;
            return;
        case TC_S_LET:
            for (int i = 0; i < s->nvars; i++) let(L, &s->vars[i], s);
            return;
        case TC_S_RETURN:
            v = ops_expr(L, s->expr);
            if (c->block < 0) { ops_return(L, v, s->line, s->col); return; }
            ops_join_set(L, c->result, v, s->line, s->col);
            ops_emit(L, TC_OP_LEAVE, s->line, s->col)->a = c->block;
            return;
        case TC_S_EXPR:
            ops_expr(L, s->expr);
            return;
        case TC_S_IF:
            ops_expr(L, s->cond);
            at = ops_open(L, TC_OP_BRANCH, s->line, s->col);
            ops_stmt(L, s->then_s);
            ops_next(L, at, TC_OP_ELSE);
            ops_stmt(L, s->else_s);
            ops_close(L, at);
            L->nbinds = scope;
            return;
        case TC_S_WHILE: case TC_S_DOWHILE: case TC_S_FOR: loop(L, s); return;
        case TC_S_FOREACH: foreach(L, s); return;
        case TC_S_BREAK: jump(L, s, TC_OP_BREAK); return;
        case TC_S_CONTINUE: jump(L, s, TC_OP_CONTINUE); return;
        case TC_S_MATCH: ops_match(L, NULL, s); return;
        case TC_S_SELECT: ops_select(L, NULL, s); return;
        case TC_S_FNDECL: {
            const tc_decl *d = s->fndecl;
            if (!d) return;
            for (int i = 0; i < d->nparams; i++) {
                const tc_param *p = &d->params[i];
                if (ops_literal(p->def)) continue;
                int made = ops_makefn(L, ops_function(L, TC_BODY_DEFAULT, 0, NULL, NULL, p, d, TC_OPS_NONE), p->def->line, p->def->col);
                int held = ops_slot(L, TC_SLOT_TEMP, NULL, 0, 0, p->def->line);
                ops_bind_name(L, NULL, 0, held, p);
                ops_set(L, held, made, p->def->line, p->def->col);
            }
            int slot = ops_slot(L, TC_SLOT_LOCAL, d->name, d->namelen, 0, d->line);
            ops_bind_name(L, d->name, d->namelen, slot, d);
            int id = ops_function(L, TC_BODY_NESTED, 0, d, NULL, NULL, NULL, slot), made = ops_makefn(L, id, d->line, d->col);
            ops_typed(L, made, fn_sig(L->cc, (tc_decl *)d));
            ops_set(L, slot, made, d->line, d->col);
            return;
        }
        case TC_S_ERROR:
            return;
    }
}
