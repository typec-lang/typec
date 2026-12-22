#include "tc_ops_in.h"

const char ops_this[] = "this";
const tc_sem ops_void = { .kind = TCS_VOID };

int ops_plain(const tc_sem *t) {
    if (!t) return 0;
    switch (t->kind) {
        case TCS_VOID: case TCS_NULL: case TCS_NEVER: case TCS_INT: case TCS_UINT: case TCS_BYTE:
        case TCS_F32: case TCS_F64: case TCS_BOOL: case TCS_STRING:
            return 1;
        case TCS_NULLABLE:
            return ops_plain(t->elem);
        case TCS_UNION:
            for (int i = 0; i < t->nmembers; i++) if (!ops_plain(t->members[i])) return 0;
            return t->nmembers > 0;
        case TCS_NOMINAL: {
            const tc_decl *d = (const tc_decl *)t->decl;
            if (d == &tc_b_chanstatus || d == &tc_b_procstatus) return 1;
            if (!d || sem_is_builtin_decl(d) || d == &tc_b_inbox || d->kind != TC_D_TYPE || !d->aliased) return 0;
            int k = d->aliased->kind;
            return k == TC_T_ENUM || k == TC_T_STRENUM || (k == TC_T_OPAQUE && !d->aliased->is_ptr);
        }
        case TCS_ERROR: case TCS_ANY: case TCS_ARRAY: case TCS_TUPLE: case TCS_JOIN: case TCS_FUNCTION:
        case TCS_STRUCT: case TCS_NAMED:
            return 0;
    }
    return 0;
}

tc_sem *ops_bare(ops_lower *L, const tc_sem *t) {
    tc_sem *b = (tc_sem *)t;
    while (b && b->kind == TCS_NULLABLE) b = b->elem;
    if (!b) return NULL;
    b = tc_sem_unqual(L->cc->sem, b);
    while (b && b->kind == TCS_NULLABLE) b = b->elem;
    return b;
}

void ops_unhandled(ops_lower *L, const char *node, const char *form, uint32_t line) {
    L->p->unhandled++;
    if (!L->report) return;
    const char *path = L->cur ? L->p->bodies[L->cur->body].path : NULL;
    fprintf(L->report, "unhandled: %s/%s at %s:%u\n", node, form, path ? path : L->cc->path ? L->cc->path : "?", line);
}

static void *grow(void *at, int *cap, size_t size, int need) {
    if (need <= *cap) return at;
    int c = *cap ? *cap * 2 : 256;
    while (c < need) c *= 2;
    void *n = realloc(at, size * (size_t)c);
    if (!n) abort();
    *cap = c;
    return n;
}

void *ops_grow(void *at, int *cap, size_t size, int need) { return grow(at, cap, size, need); }

tc_op *ops_emit(ops_lower *L, tc_op_kind kind, uint32_t line, uint32_t col) {
    L->ops = grow(L->ops, &L->capops, sizeof *L->ops, L->nops + 1);
    tc_op *o = &L->ops[L->nops++];
    *o = (tc_op){ .kind = (uint8_t)kind, .line = line, .col = col, .res = TC_OPS_NONE, .a = TC_OPS_NONE, .b = TC_OPS_NONE };
    return o;
}

int ops_value(ops_lower *L) { return L->cur->nvalues++; }

int ops_result(ops_lower *L, tc_op *o, const tc_sem *t) {
    if (t && t->kind == TCS_TUPLE) {
        int n = t->nmembers, first = L->cur->nvalues, mark = ops_mark(L);
        L->cur->nvalues += n;
        o->res = first; o->b = n;
        for (int k = 0; k < n; k++) {
            ops_typed(L, first + k, t->members[k]);
            ops_push(L, ops_plain(t->members[k]) ? TC_OPS_NONE : first + k);
        }
        return ops_pack(L, mark);
    }
    o->b = 1;
    if (ops_plain(t)) return TC_OPS_NONE;
    o->res = ops_value(L);
    ops_typed(L, o->res, t);
    return o->res;
}

int ops_name(ops_lower *L, const char *s, int len) {
    int n0 = L->cur->name0;
    for (int i = L->nnames - 1; i >= n0 && i >= L->nnames - 8; i--)
        if (L->names[i].s == s && L->names[i].len == len) return i - n0;
    L->names = grow(L->names, &L->capnames, sizeof *L->names, L->nnames + 1);
    L->names[L->nnames] = (tc_ops_name){ s, len };
    return L->nnames++ - n0;
}

int ops_mark(ops_lower *L) { return L->ntmp; }

void ops_push(ops_lower *L, int v) {
    L->tmp = grow(L->tmp, &L->captmp, sizeof *L->tmp, L->ntmp + 1);
    L->tmp[L->ntmp++] = v;
}

static int pool_take(ops_lower *L, int mark) {
    int n = L->ntmp - mark, at = L->npool;
    L->pool = grow(L->pool, &L->cappool, sizeof *L->pool, L->npool + n + 1);
    L->pool[L->npool++] = n;
    if (n) memcpy(L->pool + L->npool, L->tmp + mark, sizeof *L->pool * (size_t)n);
    L->npool += n;
    L->ntmp = mark;
    return at - L->cur->pool0;
}

int ops_list(ops_lower *L, int mark) { return L->ntmp == mark ? 0 : pool_take(L, mark); }

int ops_pack(ops_lower *L, int mark) { return -(pool_take(L, mark) + 2); }

int ops_pack_n(ops_lower *L, int v) { return L->pool[L->cur->pool0 - (v + 2)]; }

int ops_pack_at(ops_lower *L, int v, int k) { return L->pool[L->cur->pool0 - (v + 2) + 1 + k]; }

int ops_part(ops_lower *L, int v, int k) {
    if (ops_is_pack(v)) return k < ops_pack_n(L, v) ? ops_pack_at(L, v, k) : TC_OPS_NONE;
    if (v != TC_OPS_NONE) ops_unhandled(L, "value", "one value where several are taken apart", 0);
    return TC_OPS_NONE;
}

static int slot_in(ops_lower *L, ops_ctx *c, int kind, const char *name, int len, int flags, uint32_t line) {
    ops_slots *s = &L->slots[c->depth];
    s->at = grow(s->at, &s->cap, sizeof *s->at, s->n + 1);
    s->at[s->n] = (tc_ops_slot){ name, len, (uint8_t)kind, (uint8_t)flags, TC_OPS_NONE, line, TC_OPS_NONE };
    return s->n++;
}

int ops_slot(ops_lower *L, int kind, const char *name, int len, int flags, uint32_t line) {
    return slot_in(L, L->cur, kind, name, len, flags, line);
}

void ops_bind_name(ops_lower *L, const char *name, int len, int slot, const void *key) {
    L->binds = grow(L->binds, &L->capbinds, sizeof *L->binds, L->nbinds + 1);
    L->binds[L->nbinds++] = (ops_bind){ name, len, slot, key };
}

static int resolve(ops_lower *L, ops_ctx *c, int hi, const char *name, int len, const void *key) {
    for (int i = hi - 1; i >= c->bind0; i--) {
        const ops_bind *b = &L->binds[i];
        if (key ? b->key == key : !b->key && b->len == len && (b->name == name || !memcmp(b->name, name, (size_t)len))) return b->slot;
    }
    if (!c->up) return TC_OPS_NONE;
    int outer = resolve(L, c->up, c->bind0, name, len, key);
    if (outer < 0) return TC_OPS_NONE;
    ops_slots *s = &L->slots[c->depth];
    for (int i = 0; i < s->n; i++)
        if ((s->at[i].kind == TC_SLOT_CAPTURE || s->at[i].kind == TC_SLOT_SELF) && s->at[i].outer == outer) return i;
    const tc_ops_slot *from = &L->slots[c->up->depth].at[outer];
    int slot = slot_in(L, c, outer == c->self_outer ? TC_SLOT_SELF : TC_SLOT_CAPTURE, from->name, from->namelen,
                       from->flags & (TC_SLOTF_CONST | TC_SLOTF_CONST_TYPE | TC_SLOTF_PLAIN | TC_SLOTF_NO_WRITE), from->line);
    L->slots[c->depth].at[slot].outer = outer;
    L->slots[c->depth].at[slot].type = L->slots[c->up->depth].at[outer].type;
    return slot;
}

int ops_find(ops_lower *L, const char *name, int len, const void *key) {
    int s = key ? resolve(L, L->cur, L->nbinds, name, len, key) : TC_OPS_NONE;
    return s >= 0 || !name ? s : resolve(L, L->cur, L->nbinds, name, len, NULL);
}

int ops_get(ops_lower *L, int slot, uint32_t line, uint32_t col) {
    if (L->slots[L->cur->depth].at[slot].flags & TC_SLOTF_PLAIN) return TC_OPS_NONE;
    tc_op *o = ops_emit(L, TC_OP_GET, line, col);
    o->a = slot;
    return o->res = ops_value(L);
}

void ops_set(ops_lower *L, int slot, int v, uint32_t line, uint32_t col) {
    if (v == TC_OPS_NONE || slot < 0) return;
    if (ops_is_pack(v)) { ops_unhandled(L, "value", "several values bound to one name", line); return; }
    tc_op *o = ops_emit(L, TC_OP_SET, line, col);
    o->a = slot; o->b = v;
}

void ops_clear(ops_lower *L, int slot, uint32_t line, uint32_t col) {
    ops_emit(L, TC_OP_SET, line, col)->a = slot;
}

int ops_basic_type(const tc_type *t) {
    tc_sem_kind k;
    while (t && (t->kind == TC_T_NULLABLE || t->kind == TC_T_CONST)) t = t->of;
    return t && t->kind == TC_T_NAME && prim_ctor_kind(t->name, t->namelen, &k);
}

int ops_declare(ops_lower *L, const char *name, int len, int flags, int v, uint32_t line, uint32_t col) {
    if (!name || (len == 1 && name[0] == '_')) return TC_OPS_NONE;
    int slot = ops_slot(L, TC_SLOT_LOCAL, name, len, flags, line);
    ops_bind_name(L, name, len, slot, NULL);
    ops_set(L, slot, v, line, col);
    return slot;
}

ops_join ops_join_new(ops_lower *L, const tc_sem *t) {
    ops_join j = { TC_OPS_NONE, 0, NULL };
    if (t && t->kind == TCS_TUPLE) {
        j.t = t;
        for (int k = 0; k < t->nmembers; k++) {
            if (ops_plain(t->members[k])) continue;
            int s = ops_slot(L, TC_SLOT_TEMP, NULL, 0, 0, 0);
            if (!j.n++) j.first = s;
        }
        return j;
    }
    if (ops_plain(t)) return j;
    j.first = ops_slot(L, TC_SLOT_TEMP, NULL, 0, 0, 0);
    j.n = 1;
    return j;
}

void ops_join_set(ops_lower *L, const ops_join *j, int v, uint32_t line, uint32_t col) {
    if (!j->t) { if (j->n) ops_set(L, j->first, v, line, col); return; }
    for (int k = 0, s = j->first; k < j->t->nmembers; k++)
        if (!ops_plain(j->t->members[k])) ops_set(L, s++, ops_part(L, v, k), line, col);
}

int ops_join_get(ops_lower *L, const ops_join *j, uint32_t line, uint32_t col) {
    if (!j->t) return j->n ? ops_get(L, j->first, line, col) : TC_OPS_NONE;
    int mark = ops_mark(L);
    for (int k = 0, s = j->first; k < j->t->nmembers; k++)
        ops_push(L, ops_plain(j->t->members[k]) ? TC_OPS_NONE : ops_get(L, s++, line, col));
    return ops_pack(L, mark);
}

int ops_open(ops_lower *L, tc_op_kind kind, uint32_t line, uint32_t col) {
    tc_op *o = ops_emit(L, kind, line, col);
    int at = L->nops - 1 - L->cur->op0;
    o->b = at;
    return at;
}

static void link_to(ops_lower *L, int open, tc_op_kind kind) {
    tc_op *first = &L->ops[L->cur->op0 + open];
    tc_op *o = ops_emit(L, kind, first->line, first->col);
    int at = (int)(o - L->ops) - L->cur->op0;
    first = &L->ops[L->cur->op0 + open];
    L->ops[L->cur->op0 + first->b].a = at;
    first->b = at;
}

void ops_next(ops_lower *L, int open, tc_op_kind kind) { link_to(L, open, kind); }

void ops_close(ops_lower *L, int open) { link_to(L, open, TC_OP_END); }

static size_t map_at(const ops_lower *L, const void *key, const void *key2) {
    uintptr_t h = ((uintptr_t)key >> 3) ^ ((uintptr_t)key2 << 7);
    size_t i = (size_t)((h ^ (h >> 15)) * (uintptr_t)2654435761u) & (L->mapcap - 1);
    while (L->keys[i] && (L->keys[i] != key || L->keys2[i] != key2)) i = (i + 1) & (L->mapcap - 1);
    return i;
}

void ops_map_put2(ops_lower *L, const void *key, const void *key2, int value) {
    if ((L->mapn + 1) * 2 > L->mapcap) {
        size_t cap = L->mapcap ? L->mapcap * 2 : 1024, old = L->mapcap;
        const void **keys = L->keys, **keys2 = L->keys2; int32_t *vals = L->vals;
        L->keys = calloc(cap, sizeof *L->keys); L->keys2 = calloc(cap, sizeof *L->keys2); L->vals = malloc(cap * sizeof *L->vals);
        if (!L->keys || !L->keys2 || !L->vals) abort();
        L->mapcap = cap;
        for (size_t i = 0; i < old; i++) if (keys[i]) {
            size_t at = map_at(L, keys[i], keys2[i]);
            L->keys[at] = keys[i]; L->keys2[at] = keys2[i]; L->vals[at] = vals[i];
        }
        free(keys); free(keys2); free(vals);
    }
    size_t at = map_at(L, key, key2);
    if (!L->keys[at]) L->mapn++;
    L->keys[at] = key; L->keys2[at] = key2; L->vals[at] = value;
}

int ops_map_get2(const ops_lower *L, const void *key, const void *key2) {
    if (!L->mapcap || !key) return TC_OPS_NONE;
    size_t at = map_at(L, key, key2);
    return L->keys[at] ? L->vals[at] : TC_OPS_NONE;
}

void ops_map_put(ops_lower *L, const void *key, int value) { ops_map_put2(L, key, NULL, value); }

int ops_map_get(const ops_lower *L, const void *key) { return ops_map_get2(L, key, NULL); }

void ops_target_used(ops_lower *L, tc_op *o) {
    const tc_ops_body *t = &L->p->bodies[o->ref];
    const ops_ctx *c = L->cur;
    if (o->part != TC_TARGET_BODY || !(t->flags & TC_BODYF_GENERIC)) return;
    while (c->up) c = c->up;
    if (L->p->bodies[c->body].flags & TC_BODYF_GENERIC) return;
    o->flags |= TC_OPF_GENERIC;
    L->p->generic_uses[t->kind]++;
}

uint64_t tc_ops_mut_bit(int param) { return 1ull << (param < 61 ? param : 61); }

int tc_ops_type_of(const tc_ops_body *b, int value) {
    return b->types && value >= 0 && value < b->nvalues ? b->types[value] : TC_OPS_NONE;
}

uint32_t ops_mask(ops_lower *L, uint64_t mask) {
    ops_vals *f = &L->frames[L->cur->depth];
    if (!mask) return 0;
    for (int i = 1; i < f->nmasks; i++) if (f->masks[i] == mask) return (uint32_t)i;
    f->masks = grow(f->masks, &f->capmasks, sizeof *f->masks, f->nmasks + 2);
    if (!f->nmasks) f->masks[f->nmasks++] = 0;
    f->masks[f->nmasks] = mask;
    return (uint32_t)f->nmasks++;
}

void ops_typed(ops_lower *L, int v, const tc_sem *t) {
    if (v < 0 || !t) return;
    ops_vals *f = &L->frames[L->cur->depth];
    if (v >= f->ntypes) {
        f->types = grow(f->types, &f->captypes, sizeof *f->types, v + 1);
        for (int i = f->ntypes; i <= v; i++) f->types[i] = TC_OPS_NONE;
        f->ntypes = v + 1;
    }
    if (f->types[v] < 0) f->types[v] = ops_type(L, t);
}

static uint32_t result_const(const tc_type *ret, int ret_const, const tc_sem *sem) {
    uint32_t mask = ret_const || (ret && ret->kind == TC_T_CONST) || (sem && sem->kind != TCS_TUPLE && sem_readonly(sem)) ? 1u : 0;
    for (int i = 0; ret && ret->kind == TC_T_TUPLE && i < ret->nlist && i < 32; i++)
        if (ret->list[i] && ret->list[i]->kind == TC_T_CONST) mask |= 1u << i;
    for (int i = 0; sem && sem->kind == TCS_TUPLE && i < sem->nmembers && i < 32; i++)
        if (sem_readonly(sem->members[i])) mask |= 1u << i;
    return mask;
}

int ops_contract(ops_lower *L, int kind, const tc_decl *owner, const tc_method *method, const tc_decl *fn, const tc_sem *iface) {
    const void *key = method ? (const void *)method : (const void *)fn;
    if (kind != TC_CONTRACT_INTERFACE) iface = NULL;
    int at = ops_map_get2(L, key, iface);
    if (at >= 0) return at;
    tc_ops *p = L->p;
    p->contracts = grow(p->contracts, &p->capcontracts, sizeof *p->contracts, p->ncontracts + 1);
    const tc_param *ps = method ? method->params : fn->params;
    int n = method ? method->nparams : fn->nparams, receiver = method && kind != TC_CONTRACT_EXTERN && !method->is_static;
    tc_ops_contract c = { .kind = (uint8_t)kind, .owner = owner, .method = method, .fn = fn, .nparams = n, .iface = iface };
    if (kind == TC_CONTRACT_INTERFACE && iface && method) {
        tc_method *found = NULL;
        tc_sem *signature = member_method(L->cc, (tc_sem *)iface, method->name, method->namelen, &found);
        if (found == method && signature && signature->kind == TCS_FUNCTION) {
            c.signature = signature;
            for (int i = 0; i < signature->nmembers; i++) (void)ops_type(L, signature->members[i]);
        }
    }
    c.name = method ? method->name : fn->name; c.namelen = method ? method->namelen : fn->namelen;
    c.flags = (uint8_t)((method && method->is_pure ? TC_CONTRACTF_PURE : 0) | (method && method->is_static ? TC_CONTRACTF_STATIC : 0) |
                        (receiver ? TC_CONTRACTF_RECEIVER : 0));
    for (int i = 0; i < n; i++) if (ps[i].is_mut && !(ps[i].type && ps[i].type->kind == TC_T_CONST)) c.mut |= tc_ops_mut_bit(i);
    p->contracts[p->ncontracts] = c;
    ops_map_put2(L, key, iface, p->ncontracts);
    return p->ncontracts++;
}

static int global_add(ops_lower *L, const void *key, const tc_decl *owner, const tc_vardecl *var, const tc_attr *attr) {
    tc_ops *p = L->p;
    p->globals = grow(p->globals, &p->capglobals, sizeof *p->globals, p->nglobals + 1);
    const char *name = var ? var->name : attr->name;
    int len = var ? var->namelen : attr->namelen;
    if (owner && name && var) name = tc_decl_dotted_name(&p->arena, owner, name, len, &len);
    else if (owner && name) {
        char *full = tc_arena_alloc(&p->arena, (size_t)(owner->namelen + len + 2));
        len = snprintf(full, (size_t)(owner->namelen + len + 2), "%.*s.%.*s", owner->namelen, owner->name, len, name);
        name = full;
    }
    p->globals[p->nglobals] = (tc_ops_global){ name, len, owner, var, attr, TC_OPS_NONE, 0, 0, 0 };
    ops_map_put(L, key, p->nglobals);
    return p->nglobals++;
}

static int body_add(ops_lower *L, int kind, int flags) {
    tc_ops *p = L->p;
    p->bodies = grow(p->bodies, &p->capbodies, sizeof *p->bodies, p->nbodies + 1);
    tc_ops_body *b = &p->bodies[p->nbodies];
    memset(b, 0, sizeof *b);
    b->kind = (uint8_t)kind; b->flags = (uint16_t)flags;
    b->parent = TC_OPS_NONE; b->receiver = TC_OPS_NONE; b->origin = TC_OPS_NONE;
    return p->nbodies++;
}

static void body_name(ops_lower *L, int id, const char *fmt, ...) {
    char buf[512];
    va_list ap;
    va_start(ap, fmt);
    int n = vsnprintf(buf, sizeof buf, fmt, ap);
    va_end(ap);
    if (n < 0) n = 0;
    if (n >= (int)sizeof buf) n = (int)sizeof buf - 1;
    tc_ops_body *b = &L->p->bodies[id];
    b->name = tc_arena_strndup(&L->p->arena, buf, (size_t)n);
    b->namelen = n;
}

static int type_args(char *buf, int cap, tc_sem **targs, int n) {
    int at = 0;
    if (!n || cap < 4) { buf[0] = 0; return 0; }
    buf[at++] = '<';
    for (int i = 0; i < n && at < cap - 2; i++) {
        if (i) at += snprintf(buf + at, (size_t)(cap - at), ", ");
        if (at >= cap - 2) break;
        tc_sem_to_string(targs[i], buf + at, (size_t)(cap - at - 1));
        at += (int)strlen(buf + at);
    }
    if (at > cap - 2) at = cap - 2;
    buf[at++] = '>'; buf[at] = 0;
    return at;
}

int ops_literal(const tc_expr *e) {
    if (!e) return 1;
    switch (e->kind) {
        case TC_E_INT: case TC_E_FLOAT: case TC_E_DOUBLE: case TC_E_BOOL: case TC_E_NULL: case TC_E_STR: case TC_E_BINSTR:
            return 1;
        case TC_E_UNARY:
            return e->op == TC_TOK_MINUS && e->a && (e->a->kind == TC_E_INT || e->a->kind == TC_E_FLOAT || e->a->kind == TC_E_DOUBLE);
        default:
            return 0;
    }
}

void ops_defaults(ops_lower *L, const tc_param *ps, int n, int owner) {
    for (int i = 0; i < n; i++) {
        if (ops_literal(ps[i].def) || ops_map_get(L, &ps[i]) >= 0) continue;
        int id = body_add(L, TC_BODY_DEFAULT, 0);
        tc_ops_body *b = &L->p->bodies[id], *o = owner >= 0 ? &L->p->bodies[owner] : NULL;
        b->parent = owner; b->expr = ps[i].def;
        b->path = o ? o->path : L->cc->path; b->src = o ? o->src : b->path; b->line = ps[i].def->line; b->col = ps[i].def->col;
        b->decl = o ? o->decl : NULL; b->owner = o ? o->owner : NULL; b->method = o ? o->method : NULL;
        if (o) body_name(L, id, "%.*s.%.*s=", o->namelen, o->name, ps[i].namelen, ps[i].name);
        else body_name(L, id, "%.*s=", ps[i].namelen, ps[i].name);
        ops_map_put(L, &ps[i], id);
    }
}

static const char *path_of(const ops_lower *L, const tc_decl *d) { return d && d->src_path ? d->src_path : L->cc->path; }

static void reg_fn(ops_lower *L, tc_decl *d, const tc_decl *original, tc_sem **targs, int ntargs) {
    if (ops_map_get(L, d) >= 0) return;
    const tc_decl *named = original ? original : d;
    int nlen = named->namelen;
    const char *name = named->parent_ns ? tc_decl_dotted_name(&L->p->arena, named->parent_ns, named->name, named->namelen, &nlen) : named->name;
    if (!d->body_expr && !d->body_block) {
        ops_defaults(L, d->params, d->nparams, TC_OPS_NONE);
        return;
    }
    int flags = (d->is_cfn ? TC_BODYF_CORO : 0) | (d->ngenerics ? TC_BODYF_GENERIC : 0) | (original ? TC_BODYF_INSTANCE : 0);
    int id = body_add(L, TC_BODY_FN, flags);
    tc_ops_body *b = &L->p->bodies[id];
    b->decl = d; b->path = b->src = path_of(L, named); b->line = d->line; b->col = d->col;
    b->params = d->params; b->nparams = d->nparams; b->targs = targs; b->ntargs = ntargs;
    b->origin = original ? ops_map_get(L, original) : TC_OPS_NONE;
    b->rconst = result_const(d->ret, d->ret_const, d->sem_ret);
    char ta[256];
    type_args(ta, sizeof ta, targs, ntargs);
    body_name(L, id, "%.*s%s", nlen, name, ta);
    ops_map_put(L, d, id);
    ops_defaults(L, d->params, d->nparams, id);
}

static int answers_pure(ops_lower *L, const tc_decl *cls, const tc_method *m, const tc_type *body, int depth) {
    if (!body || depth > 8) return 0;
    for (int i = 0; i < body->nsupers; i++) {
        tc_sem *s = lower_decl_type(L->cc, (tc_decl *)cls, body->supers[i]);
        const tc_decl *sd = s && s->kind == TCS_NOMINAL ? (const tc_decl *)s->decl : NULL;
        if (!sd || sd->kind != TC_D_TYPE || !sd->aliased || sd->aliased->kind != TC_T_INTERFACE) continue;
        for (int k = 0; k < sd->aliased->nmethods; k++)
            if (sd->aliased->methods[k].is_pure && tc_method_names_overlap(&sd->aliased->methods[k], m)) return 1;
        if (answers_pure(L, sd, m, sd->aliased, depth + 1)) return 1;
    }
    return 0;
}

static void reg_method(ops_lower *L, const tc_decl *owner, tc_method *m, const tc_method *original, tc_sem **targs, int ntargs,
                       const tc_decl *impl, const tc_type *binding) {
    const void *host = impl ? owner : NULL;
    if (ops_map_get2(L, m, host) >= 0) return;
    const tc_decl *lex = m->lexical_owner ? m->lexical_owner : owner;
    int kind = lex && lex->kind == TC_D_PROTOTYPE ? TC_BODY_PROTOTYPE : TC_BODY_METHOD;
    char ta[256], on[256];
    int nc = instance_owner_arity(owner, m);
    type_args(ta, sizeof ta, targs, ntargs < nc ? ntargs : nc);
    snprintf(on, sizeof on, "%.*s%s", owner ? owner->namelen : 0, owner ? owner->name : "", ta);
    if (!m->body_expr && !m->body_block) {
        ops_defaults(L, m->params, m->nparams, TC_OPS_NONE);
        return;
    }
    int flags = (m->is_pure ? TC_BODYF_PURE : 0) | (m->is_static ? TC_BODYF_STATIC : 0) |
                ((owner && owner->ngenerics) || m->ngenerics || (impl && impl->ngenerics) ? TC_BODYF_GENERIC : 0) | (original ? TC_BODYF_INSTANCE : 0);
    if (original) flags &= ~TC_BODYF_GENERIC;
    if (!m->is_pure && !m->is_static && owner && owner->kind == TC_D_TYPE && answers_pure(L, owner, m, owner->aliased, 0))
        flags |= TC_BODYF_PURE | TC_BODYF_ANSWERS;
    int id = body_add(L, kind, flags);
    tc_ops_body *b = &L->p->bodies[id];
    b->method = m; b->owner = owner; b->impl = impl; b->binding = binding;
    b->path = path_of(L, impl ? owner : lex); b->src = impl ? path_of(L, impl) : b->path; b->line = m->line; b->col = m->col;
    b->params = m->params; b->nparams = m->nparams; b->targs = targs; b->ntargs = ntargs;
    b->mname = m->name; b->mnamelen = m->namelen;
    b->origin = original ? ops_map_get(L, original) : TC_OPS_NONE;
    b->rconst = result_const(m->ret, m->ret_const, m->sem_ret);
    type_args(ta, sizeof ta, targs + (ntargs < nc ? ntargs : nc), ntargs > nc ? ntargs - nc : 0);
    body_name(L, id, "%s.%.*s%s", on, m->namelen, m->name, ta);
    ops_map_put2(L, m, host, id);
    ops_defaults(L, m->params, m->nparams, id);
}

static int overridden(const tc_type *host, const tc_method *m) {
    for (int i = 0; i < host->nmethods; i++) {
        const tc_method *h = &host->methods[i];
        if (h != m && h->nparams == m->nparams && !h->is_static == !m->is_static && tc_method_names_overlap(h, m)) return 1;
    }
    return 0;
}

static void reg_bundles(ops_lower *L, tc_decl *d) {
    tc_type *t = d->aliased;
    for (int i = 0; i < t->nsupers; i++) {
        tc_sem *st = lower_decl_type(L->cc, d, t->supers[i]);
        const tc_decl *impl = st && st->kind == TCS_NOMINAL ? (const tc_decl *)st->decl : NULL;
        if (!impl || sem_is_builtin_decl(impl) || impl->kind != TC_D_TYPE || !impl->aliased || impl->aliased->kind != TC_T_IMPL) continue;
        for (int k = 0; k < impl->aliased->nmethods; k++)
            if (!overridden(t, &impl->aliased->methods[k])) reg_method(L, d, &impl->aliased->methods[k], NULL, NULL, 0, impl, t->supers[i]);
    }
}

static void reg_init(ops_lower *L, int kind, const tc_decl *owner, const tc_attr *attr, const tc_vardecl *var, tc_expr *init,
                     const tc_stmt *block, int rank, const char *name, int len, int nth, const tc_instance_view *instance) {
    int flags = kind == TC_BODY_ATTR && owner->ngenerics ? TC_BODYF_GENERIC : 0;
    int id = body_add(L, kind, instance ? TC_BODYF_INSTANCE : flags);
    tc_ops_body *b = &L->p->bodies[id];
    b->owner = owner; b->attr = attr; b->var = var; b->expr = init; b->block = block; b->rank = rank;
    b->path = b->src = path_of(L, owner);
    b->line = init ? init->line : block ? block->line : 0; b->col = init ? init->col : block ? block->col : 0;
    if (instance) {
        char ta[256];
        b->origin = ops_map_get(L, &owner->aliased->attrs[nth]);
        b->targs = instance->args; b->ntargs = instance->nargs;
        type_args(ta, sizeof ta, b->targs, b->ntargs);
        body_name(L, id, "%.*s%s.%.*s=", owner->namelen, owner->name, ta, len, name);
    } else if (kind == TC_BODY_STATIC_BLOCK) body_name(L, id, "%.*s.static#%d", owner->namelen, owner->name, nth);
    else if (owner && kind != TC_BODY_GLOBAL) body_name(L, id, "%.*s.%.*s=", owner->namelen, owner->name, len, name);
    else body_name(L, id, "%.*s=", len, name);
}

static void reg_type(ops_lower *L, tc_decl *d) {
    tc_type *t = d->aliased;
    if (!t) return;
    switch (t->kind) {
        case TC_T_CLASS: case TC_T_IMPL: case TC_T_INTERFACE:
            if (ops_map_get(L, t) >= 0) return;
            ops_map_put(L, t, 0);
            for (int i = 0; t->kind != TC_T_IMPL && i < t->nmethods; i++) reg_method(L, d, &t->methods[i], NULL, NULL, 0, NULL, NULL);
            if (t->kind == TC_T_CLASS) reg_bundles(L, d);
            for (int i = 0; i < t->nattrs; i++) {
                tc_attr *a = &t->attrs[i];
                if (ops_map_get(L, a) >= 0) continue;
                if (a->is_static) {
                    int g = global_add(L, a, d, NULL, a);
                    if (ops_literal(a->init)) continue;
                    L->p->globals[g].body = L->p->nbodies;
                    reg_init(L, TC_BODY_STATIC_ATTR, d, a, NULL, a->init, NULL, a->init_rank, a->name, a->namelen, 0, NULL);
                } else if (!ops_literal(a->init)) {
                    ops_map_put(L, a, L->p->nbodies);
                    reg_init(L, TC_BODY_ATTR, d, a, NULL, a->init, NULL, 0, a->name, a->namelen, 0, NULL);
                }
            }
            for (int i = 0; i < t->n_static_blocks; i++)
                if (t->static_blocks[i]) reg_init(L, TC_BODY_STATIC_BLOCK, d, NULL, NULL, NULL, t->static_blocks[i], 0, NULL, 0, i, NULL);
            break;
        case TC_T_NAME: case TC_T_ARRAY: case TC_T_NULLABLE: case TC_T_TUPLE: case TC_T_UNION: case TC_T_JOIN: case TC_T_FN:
        case TC_T_STRUCT: case TC_T_VARIANT: case TC_T_ENUM: case TC_T_OPAQUE: case TC_T_STRENUM: case TC_T_GUARD:
        case TC_T_CONST: case TC_T_ERROR:
            break;
    }
}

static void reg_let(ops_lower *L, tc_decl *d) {
    for (int i = 0; i < d->nvars; i++) {
        tc_vardecl *v = &d->vars[i];
        if (ops_map_get(L, v) >= 0) continue;
        int g = global_add(L, v, d->parent_ns, v, NULL), body = ops_literal(v->init) ? TC_OPS_NONE : L->p->nbodies;
        for (int k = 0; v->dkind && v->dvars && k < v->ndelems; k++) {
            int e = global_add(L, &v->dvars[k], d->parent_ns, &v->dvars[k], NULL);
            L->p->globals[e].body = body;
        }
        L->p->globals[g].body = body;
        if (body < 0) continue;
        const char *name = v->name ? v->name : "(pattern)";
        int len = v->name ? v->namelen : 9;
        if (d->parent_ns) name = tc_decl_dotted_name(&L->p->arena, d->parent_ns, name, len, &len);
        reg_init(L, TC_BODY_GLOBAL, d, NULL, v, v->init, NULL, v->init_rank, name, len, 0, NULL);
    }
}

static void reg_decl(ops_lower *L, tc_decl *d) {
    if (!d) return;
    switch (d->kind) {
        case TC_D_FN: reg_fn(L, d, NULL, NULL, 0); break;
        case TC_D_TYPE: reg_type(L, d); break;
        case TC_D_LET: reg_let(L, d); break;
        case TC_D_PROTOTYPE: {
            const tc_decl *target = proto_target_decl(L->cc, d);
            for (int i = 0; i < d->nmethods; i++) reg_method(L, target ? target : d, &d->methods[i], NULL, NULL, 0, NULL, NULL);
            break;
        }
        case TC_D_NAMESPACE:
            for (int i = 0; i < d->nsubdecls; i++) reg_decl(L, d->subdecls[i]);
            break;
        case TC_D_IMPORT: case TC_D_EXTERN: case TC_D_ERROR:
            break;
    }
}

static void reg_instances(ops_lower *L) {
    int n = tc_check_instance_count(L->cc);
    for (int i = 0; i < n; i++) {
        tc_instance_view v;
        if (!tc_check_instance_at(L->cc, i, &v)) continue;
        if (v.method_body && v.original->aliased->kind == TC_T_IMPL) continue;
        if (v.method_body) reg_method(L, v.original, v.method_body, v.method, v.args, v.nargs, NULL, NULL);
        else if (v.body && v.original->kind == TC_D_TYPE) {
            const tc_type *t = v.body->aliased;
            for (int k = 0; k < t->nattrs; k++) {
                const tc_attr *a = &t->attrs[k];
                if (!a->init || ops_literal(a->init)) continue;
                int id = L->p->nbodies;
                ops_map_put(L, a, id);
                reg_init(L, TC_BODY_ATTR, v.original, a, NULL, a->init, NULL, 0, a->name, a->namelen, k, &v);
            }
        } else if (v.body && !v.original->is_nested) reg_fn(L, v.body, v.original, v.args, v.nargs);
    }
}

static void ctx_begin(ops_lower *L, ops_ctx *c, int body) {
    memset(c, 0, sizeof *c);
    c->up = L->cur; c->body = body; c->depth = c->up ? c->up->depth + 1 : 0;
    c->op0 = L->nops; c->pool0 = L->npool; c->bind0 = L->nbinds; c->name0 = L->nnames;
    c->loop = c->block = c->self_outer = TC_OPS_NONE;
    if (c->depth >= L->nslots) {
        int cap = L->nslots, fcap = L->nslots;
        L->slots = grow(L->slots, &cap, sizeof *L->slots, c->depth + 1);
        L->frames = grow(L->frames, &fcap, sizeof *L->frames, c->depth + 1);
        memset(L->slots + L->nslots, 0, sizeof *L->slots * (size_t)(cap - L->nslots));
        memset(L->frames + L->nslots, 0, sizeof *L->frames * (size_t)(cap - L->nslots));
        L->nslots = cap;
    }
    L->slots[c->depth].n = 0;
    L->frames[c->depth].ntypes = L->frames[c->depth].nmasks = 0;
    L->cur = c;
    int mark = ops_mark(L);
    pool_take(L, mark);
}

static void *keep(ops_lower *L, const void *from, int n, size_t size) {
    if (!n) return NULL;
    void *to = tc_arena_alloc(&L->p->arena, size * (size_t)n);
    memcpy(to, from, size * (size_t)n);
    return to;
}

static void slots_typed(ops_lower *L, const ops_ctx *c) {
    ops_slots *s = &L->slots[c->depth];
    const ops_vals *f = &L->frames[c->depth];
    for (int i = 0; i < s->n; i++) {
        tc_ops_slot *slot = &s->at[i];
        int type = TC_OPS_NONE, same = 1;
        if (!(slot->flags & TC_SLOTF_NO_WRITE)) continue;
        for (int k = c->op0; k < L->nops && same; k++) {
            const tc_op *o = &L->ops[k];
            int t = o->kind == TC_OP_GET && o->a == i && o->res >= 0 && o->res < f->ntypes ? f->types[o->res] : TC_OPS_NONE;
            if (t < 0) continue;
            same = type < 0 || t == type;
            type = t;
        }
        if (type < 0 || !same) continue;
        if (L->p->types[type].kind == TC_TYPE_FUNCTION) slot->flags &= (uint8_t)~TC_SLOTF_NO_WRITE;
        else if (slot->type >= 0 && L->p->types[slot->type].kind == TC_TYPE_OPEN) slot->type = type;
    }
}

static void ctx_end(ops_lower *L, ops_ctx *c) {
    tc_ops_body *b = &L->p->bodies[c->body];
    ops_slots *s = &L->slots[c->depth];
    slots_typed(L, c);
    b->nops = L->nops - c->op0; b->ops = keep(L, L->ops + c->op0, b->nops, sizeof *b->ops);
    b->npool = L->npool - c->pool0; b->pool = keep(L, L->pool + c->pool0, b->npool, sizeof *b->pool);
    b->nnames = L->nnames - c->name0; b->names = keep(L, L->names + c->name0, b->nnames, sizeof *b->names);
    b->nslots = s->n; b->slots = keep(L, s->at, s->n, sizeof *b->slots);
    for (int i = 0; i < s->n; i++) if (s->at[i].kind == TC_SLOT_CAPTURE) b->ncaptures++;
    b->nvalues = c->nvalues;
    const ops_vals *f = &L->frames[c->depth];
    if (c->nvalues) b->types = tc_arena_alloc(&L->p->arena, sizeof *b->types * (size_t)c->nvalues);
    for (int i = 0; i < c->nvalues; i++) b->types[i] = i < f->ntypes ? f->types[i] : TC_OPS_NONE;
    b->nmasks = f->nmasks; b->masks = keep(L, f->masks, f->nmasks, sizeof *b->masks);
    b->flags |= TC_BODYF_DONE;
    L->p->nops += b->nops;
    L->nops = c->op0; L->npool = c->pool0; L->nbinds = c->bind0; L->nnames = c->name0;
    L->cur = c->up;
}

void ops_return(ops_lower *L, int v, uint32_t line, uint32_t col) {
    int mark = ops_mark(L);
    for (int k = 0; ops_is_pack(v) && k < ops_pack_n(L, v); k++) ops_push(L, ops_pack_at(L, v, k));
    int list = ops_list(L, mark);
    tc_op *o = ops_emit(L, TC_OP_RETURN, line, col);
    if (ops_is_pack(v)) o->args = (uint32_t)list; else o->a = v;
}

static tc_sem *param_no_write(ops_lower *L, const tc_ops_body *b, const tc_param *p, int generic) {
    if (p->is_mut) return NULL;
    tc_sem *t = (tc_sem *)p->sem;
    if (!t && p->type) {
        tc_decl *home = b->decl ? (tc_decl *)b->decl : (tc_decl *)b->owner;
        t = tc_lower_type_scoped(L->cc->sem, generic || !home ? L->cc->scope : decl_home_scope(L->cc, home), p->type);
    }
    if (!t || t->kind == TCS_ERROR || t->kind == TCS_ANY) return NULL;
    const tc_sem *bare = t;
    while (bare->kind == TCS_NULLABLE && bare->elem) bare = bare->elem;
    if (bare->kind == TCS_FUNCTION) return NULL;
    return tc_sem_is_const(t) || tc_sem_const(L->cc->sem, t) != t ? t : NULL;
}

static int param_flags(const tc_param *p) {
    return (p->is_mut ? TC_SLOTF_MUT : 0) | (p->type && p->type->kind == TC_T_CONST ? TC_SLOTF_CONST_TYPE : 0);
}

static void lower_function(ops_lower *L, int id, int self_outer) {
    ops_ctx c;
    ctx_begin(L, &c, id);
    tc_ops_body *b = &L->p->bodies[id];
    const tc_decl *d = b->decl;
    const tc_method *m = b->method;
    const tc_expr *lam = b->kind == TC_BODY_LAMBDA ? b->expr : NULL;
    tc_expr *value = m ? m->body_expr : lam ? lam->a : d ? d->body_expr : (tc_expr *)b->expr;
    tc_stmt *block = m ? m->body_block : lam ? lam->block : d ? d->body_block : NULL;
    c.self_outer = self_outer;
    c.params = b->params; c.nparams = b->nparams;
    c.decl = d; c.method = m; c.owner = b->owner; c.impl = b->impl; c.binding = b->binding;
    tc_scope *outer = L->cc->scope;
    int generic = !(b->flags & TC_BODYF_INSTANCE) &&
                  ((d && d->ngenerics) || (m && m->ngenerics) || (b->owner && b->owner->ngenerics) || (b->impl && b->impl->ngenerics));
    if (generic) {
        tc_scope *sc = tc_scope_new(L->cc->scratch, c.up ? outer : decl_home_scope(L->cc, (tc_decl *)(d ? d : b->owner)));
        L->cc->scope = sc;
        if (!c.up && b->owner) bind_generics(L->cc, sc, b->owner->generics, b->owner->ngenerics);
        if (!c.up && b->impl) bind_generics(L->cc, sc, b->impl->generics, b->impl->ngenerics);
        if (m) bind_generics(L->cc, sc, m->generics, m->ngenerics);
        if (d) bind_generics(L->cc, sc, d->generics, d->ngenerics);
    }
    if (m && !m->is_static) {
        int s = ops_slot(L, TC_SLOT_RECEIVER, ops_this, 4, 0, m->line);
        ops_bind_name(L, ops_this, 4, s, NULL);
        L->p->bodies[id].receiver = s;
    }
    for (int i = 0; i < c.nparams; i++) {
        const tc_param *p = &c.params[i];
        tc_sem *given = param_no_write(L, b, p, generic);
        int s = ops_slot(L, TC_SLOT_PARAM, p->name, p->namelen, param_flags(p) | (given ? TC_SLOTF_NO_WRITE : 0), b->line);
        if (given) L->slots[L->cur->depth].at[s].type = ops_type(L, given);
        if (p->name) ops_bind_name(L, p->name, p->namelen, s, NULL);
    }
    if (block) ops_stmt(L, block);
    else if (value) ops_return(L, ops_expr(L, value), value->line, value->col);
    L->cc->scope = outer;
    ctx_end(L, &c);
}

int ops_function(ops_lower *L, int kind, int flags, const tc_decl *d, const tc_expr *lam, const tc_param *def, const tc_decl *of, int self_outer) {
    int cfn = d ? d->is_cfn : lam ? lam->is_cfn : 0;
    int id = body_add(L, kind, flags | (cfn ? TC_BODYF_CORO : 0) | (d && d->ngenerics ? TC_BODYF_GENERIC : 0));
    tc_ops_body *b = &L->p->bodies[id], *up = &L->p->bodies[L->cur->body];
    const tc_expr *at = def ? def->def : lam;
    b->parent = L->cur->body; b->decl = d; b->expr = at; b->path = up->path; b->src = up->src;
    b->owner = up->owner;
    const tc_sem *ft = lam ? (const tc_sem *)lam->sem : NULL;
    b->rconst = d ? result_const(d->ret, d->ret_const, d->sem_ret)
                  : lam ? result_const(lam->type, lam->ret_const, ft && ft->kind == TCS_FUNCTION ? ft->elem : NULL) : 0;
    b->line = d ? d->line : at->line; b->col = d ? d->col : at->col;
    b->params = d ? d->params : lam ? lam->params : NULL; b->nparams = d ? d->nparams : lam ? lam->nparams : 0;
    if (d) body_name(L, id, "%.*s.%.*s", up->namelen, up->name, d->namelen, d->name);
    else if (def) body_name(L, id, "%.*s.%.*s.%.*s=", up->namelen, up->name, of->namelen, of->name, def->namelen, def->name);
    else body_name(L, id, "%.*s.fn@%u:%u", up->namelen, up->name, lam->line, lam->col);
    if (d) ops_map_put(L, d, id);
    lower_function(L, id, self_outer);
    return id;
}

int ops_makefn(ops_lower *L, int body, uint32_t line, uint32_t col) {
    int mark = ops_mark(L), n = L->p->bodies[body].nslots;
    for (int i = 0; i < n; i++) {
        const tc_ops_slot *s = &L->p->bodies[body].slots[i];
        if (s->kind == TC_SLOT_CAPTURE) ops_push(L, ops_get(L, s->outer, line, col));
    }
    int list = ops_list(L, mark);
    tc_op *o = ops_emit(L, TC_OP_MAKEFN, line, col);
    o->part = TC_TARGET_BODY; o->ref = (uint32_t)body; o->args = (uint32_t)list;
    ops_target_used(L, o);
    return o->res = ops_value(L);
}

static void publish(ops_lower *L, const void *key, int v, uint32_t line, uint32_t col) {
    int g = ops_map_get(L, key);
    if (g < 0) { ops_unhandled(L, "PUBLISH", "a global that no declaration of the program holds", line); return; }
    ops_publish(L, g, v, line, col);
}

static void lower_global(ops_lower *L, int id) {
    ops_ctx c;
    ctx_begin(L, &c, id);
    const tc_vardecl *v = L->p->bodies[id].var;
    tc_expr *init = v->init;
    int value = ops_expr(L, init);
    if (!v->dkind) publish(L, v, value, init->line, init->col);
    else {
        const tc_sem *t = ops_bare(L, init->sem), *elem = t && t->kind == TCS_ARRAY ? t->elem : NULL;
        for (int k = 0; k < v->ndelems && v->dvars; k++) {
            int part = TC_OPS_NONE;
            if (v->dkind == '(') part = ops_part(L, value, k);
            else if (v->dkind == '[') part = k == v->drest ? ops_rest_array(L, value, elem, init) : ops_read(L, value, TC_PART_ELEMENT, 0, elem, init);
            else part = k == v->drest ? ops_rest_struct(L, value, t, init, v->dfields, v->dfieldlens, v->ndelems, k)
                                      : ops_field(L, value, t, v->dfields[k], v->dfieldlens[k], NULL, init);
            publish(L, &v->dvars[k], part, init->line, init->col);
        }
    }
    ctx_end(L, &c);
}

static void lower_init(ops_lower *L, int id) {
    ops_ctx c;
    ctx_begin(L, &c, id);
    tc_ops_body *b = &L->p->bodies[id];
    tc_expr *e = (tc_expr *)b->expr;
    const tc_attr *a = b->attr;
    int kind = b->kind;
    c.owner = b->owner; c.decl = b->decl; c.method = b->method;
    if (kind == TC_BODY_STATIC_BLOCK) ops_stmt(L, (tc_stmt *)b->block);
    else if (kind == TC_BODY_STATIC_ATTR) publish(L, a, ops_expr(L, e), e->line, e->col);
    else ops_return(L, ops_expr(L, e), e->line, e->col);
    ctx_end(L, &c);
}

static void lower_body(ops_lower *L, int id) {
    tc_ops_body *b = &L->p->bodies[id];
    const tc_decl *home = b->decl ? b->decl : b->owner;
    tc_scope_prefer_src(home ? home->src_path : NULL, L->cc->module);
    switch ((tc_ops_body_kind)b->kind) {
        case TC_BODY_FN: case TC_BODY_METHOD: case TC_BODY_PROTOTYPE: lower_function(L, id, TC_OPS_NONE); break;
        case TC_BODY_GLOBAL: lower_global(L, id); break;
        case TC_BODY_ATTR: case TC_BODY_STATIC_ATTR: case TC_BODY_STATIC_BLOCK: case TC_BODY_DEFAULT: lower_init(L, id); break;
        case TC_BODY_LAMBDA: case TC_BODY_NESTED: break;
    }
}

int tc_ops_rule_judged(tc_rule rule) {
    return rule == TC_RULE_MUTABILITY_FLOW || rule == TC_RULE_MUTABILITY_FRESH ||
           rule == TC_RULE_MUTABILITY_CONST_WRITE || rule == TC_RULE_MUTABILITY_CONST_ARGUMENT || rule == TC_RULE_MUTABILITY_CONST_ESCAPE ||
           rule == TC_RULE_SHARING_SHARED_WRITE;
}

int tc_ops_can_lower(const tc_check *cc, const tc_module *m) {
    for (int i = 0; i < m->ndiags; i++) if (!m->diags[i].warn) return 0;
    for (int i = 0; i < cc->ndiags; i++) if (!cc->diags[i].warn && !tc_ops_rule_judged(cc->diags[i].rule)) return 0;
    return 1;
}

static uint32_t text_hash(const char *s, int n) {
    uint32_t h = 2166136261u;
    for (int i = 0; i < n; i++) h = (h ^ (unsigned char)s[i]) * 16777619u;
    return h;
}

static void unique_names(ops_lower *L) {
    tc_ops *p = L->p;
    size_t cap = 16;
    while (cap < (size_t)p->nbodies * 2) cap *= 2;
    int *first = malloc(cap * sizeof *first);
    char *twice = calloc((size_t)p->nbodies + 1, 1);
    if (!first || !twice) abort();
    for (size_t i = 0; i < cap; i++) first[i] = -1;
    for (int i = 0; i < p->nbodies; i++) {
        const tc_ops_body *b = &p->bodies[i];
        size_t at = text_hash(b->name, b->namelen) & (cap - 1);
        while (first[at] >= 0 && (p->bodies[first[at]].namelen != b->namelen || memcmp(p->bodies[first[at]].name, b->name, (size_t)b->namelen)))
            at = (at + 1) & (cap - 1);
        if (first[at] < 0) first[at] = i; else twice[i] = twice[first[at]] = 1;
    }
    for (int i = 0; i < p->nbodies; i++)
        if (twice[i]) body_name(L, i, "%.*s@%u", p->bodies[i].namelen, p->bodies[i].name, p->bodies[i].line);
    free(first); free(twice);
}

tc_ops *tc_ops_lower(tc_check *cc, tc_module *m, FILE *report) {
    if (!tc_ops_can_lower(cc, m)) return NULL;
    tc_ops *p = calloc(1, sizeof *p);
    if (!p) abort();
    tc_arena_init(&p->arena, 1u << 16);
    ops_lower L = { .cc = cc, .p = p, .report = report };
    const char *src = tc_scope_cur_src();
    const tc_module *mod = tc_scope_cur_module();
    for (int i = 0; i < m->ndecls; i++) reg_decl(&L, m->decls[i]);
    reg_instances(&L);
    for (int i = 0; i < p->nbodies; i++)
        if (!(p->bodies[i].flags & TC_BODYF_DONE)) lower_body(&L, i);
    tc_scope_prefer_src(src, mod);
    ops_types_finish(&L);
    unique_names(&L);
    for (int i = 0; i < L.nslots; i++) { free(L.slots[i].at); free(L.frames[i].types); free(L.frames[i].masks); }
    free(L.slots); free(L.frames); free(L.ops); free(L.pool); free(L.binds); free(L.names); free(L.tmp);
    free(L.keys); free(L.keys2); free(L.vals);
    return p;
}

void tc_ops_free(tc_ops *p) {
    if (!p) return;
    free(p->bodies); free(p->contracts); free(p->globals); free(p->gfns); free(p->types); free(p->tpool); free(p->tfixed); free(p->tindex);
    tc_arena_destroy(&p->arena);
    free(p);
}
