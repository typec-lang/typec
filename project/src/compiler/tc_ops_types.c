#include "tc_ops_in.h"

#define OPS_MAX_TYPES (1 << 16)
#define OPS_MAX_DEPTH 12

static const char type_key;

typedef struct sem_list { tc_sem **at; uint8_t *fixed; int n, cap, fcap; } sem_list;

static int kind_of(const tc_sem *b, const void **decl) {
    *decl = NULL;
    switch (b->kind) {
        case TCS_FUNCTION: return TC_TYPE_FUNCTION;
        case TCS_ARRAY: return TC_TYPE_ARRAY;
        case TCS_STRUCT: return TC_TYPE_STRUCT;
        case TCS_TUPLE: return TC_TYPE_OTHER;
        case TCS_JOIN: return TC_TYPE_INTERFACE;
        case TCS_NOMINAL: {
            const tc_decl *d = (const tc_decl *)b->decl;
            *decl = d;
            if (!d || sem_is_builtin_decl(d) || d == &tc_b_inbox) return TC_TYPE_OTHER;
            if (d->kind != TC_D_TYPE || !d->aliased) return TC_TYPE_OPEN;
            switch (d->aliased->kind) {
                case TC_T_CLASS: return TC_TYPE_CLASS;
                case TC_T_STRUCT: return TC_TYPE_STRUCT;
                case TC_T_VARIANT: return TC_TYPE_VARIANT;
                case TC_T_INTERFACE: return TC_TYPE_INTERFACE;
                case TC_T_OPAQUE: return TC_TYPE_HANDLE;
                default: return TC_TYPE_OPEN;
            }
        }
        default:
            return TC_TYPE_OPEN;
    }
}

int ops_type(ops_lower *L, const tc_sem *t) {
    if (!t || ops_plain(t)) return TC_OPS_NONE;
    tc_sem *b = ops_bare(L, t);
    if (!b || ops_plain(b)) return TC_OPS_NONE;
    int at = ops_map_get2(L, b, &type_key);
    if (at >= 0) return at;
    tc_ops *p = L->p;
    p->types = ops_grow(p->types, &p->captypes, sizeof *p->types, p->ntypes + 1);
    tc_ops_type *ty = &p->types[p->ntypes];
    memset(ty, 0, sizeof *ty);
    ty->sem = b;
    ty->kind = (uint8_t)kind_of(b, &ty->decl);
    if (ty->kind == TC_TYPE_FUNCTION) ty->nparams = (uint16_t)(b->nmembers < 0xffff ? b->nmembers : 0xffff);
    ops_map_put2(L, b, &type_key, p->ntypes);
    return p->ntypes++;
}

static void add(ops_lower *L, sem_list *s, tc_sem *t, int fixed) {
    if (!t) t = tc_sem_prim(L->cc->sem, TCS_ANY);
    s->at = ops_grow(s->at, &s->cap, sizeof *s->at, s->n + 1);
    s->fixed = ops_grow(s->fixed, &s->fcap, sizeof *s->fixed, s->n + 1);
    s->fixed[s->n] = (uint8_t)(fixed || sem_readonly(t));
    s->at[s->n++] = t;
}

static void parts_of(ops_lower *L, int id, sem_list *s) {
    tc_sem *b = (tc_sem *)L->p->types[id].sem;
    const tc_decl *d = L->p->types[id].decl;
    tc_check *cc = L->cc;
    s->n = 0;
    switch ((tc_ops_type_kind)L->p->types[id].kind) {
        case TC_TYPE_FUNCTION:
            for (int i = 0; i < b->nmembers; i++) add(L, s, b->members[i], 0);
            add(L, s, b->elem, 0);
            break;
        case TC_TYPE_ARRAY:
            add(L, s, b->elem, 0);
            break;
        case TC_TYPE_STRUCT:
            if (b->kind == TCS_STRUCT) for (int i = 0; i < b->nmembers; i++) add(L, s, b->members[i], 0);
            else for (int i = 0; i < d->aliased->nfields; i++)
                add(L, s, member_type(cc, NULL, b, d->aliased->fields[i].name, d->aliased->fields[i].namelen), 0);
            break;
        case TC_TYPE_CLASS:
            for (int i = 0; i < d->aliased->nattrs; i++)
                if (!d->aliased->attrs[i].is_static)
                    add(L, s, member_type(cc, NULL, b, d->aliased->attrs[i].name, d->aliased->attrs[i].namelen), d->aliased->attrs[i].is_const);
            break;
        case TC_TYPE_VARIANT: {
            tc_binds args;
            tc_binds_of_v(&args, (tc_decl *)d, b);
            for (int c = 0; c < d->aliased->nctors; c++) {
                const tc_vctor *v = &d->aliased->ctors[c];
                for (int k = 0; k < v->nparams; k++) {
                    tc_sem *t = v->params[k].type ? lower_decl_type(cc, (tc_decl *)d, v->params[k].type) : NULL;
                    add(L, s, t ? tc_subst(cc->sem, t, args.p, args.n) : NULL, 0);
                }
            }
            tc_binds_free(&args);
            break;
        }
        case TC_TYPE_OTHER:
            for (int i = 0; i < b->nmembers; i++) add(L, s, b->members[i], 0);
            break;
        case TC_TYPE_HANDLE: case TC_TYPE_INTERFACE: case TC_TYPE_OPEN:
            break;
    }
}

static uint32_t pool_take(ops_lower *L, int mark, uint32_t *n) {
    tc_ops *p = L->p;
    int k = L->ntmp - mark;
    uint32_t at = (uint32_t)p->ntpool;
    p->tpool = ops_grow(p->tpool, &p->captpool, sizeof *p->tpool, p->ntpool + k + 1);
    if (k) memcpy(p->tpool + p->ntpool, L->tmp + mark, sizeof *p->tpool * (size_t)k);
    p->ntpool += k;
    L->ntmp = mark;
    *n = (uint32_t)k;
    return at;
}

static int grows(const tc_ops *p, const int *from, int holder, int t) {
    for (int a = holder; a >= 0; a = from[a])
        if (p->types[a].decl && p->types[a].decl == p->types[t].decl && p->types[a].sem != p->types[t].sem) return 1;
    return 0;
}

static void fill_parts(ops_lower *L) {
    tc_ops *p = L->p;
    sem_list s = { NULL, NULL, 0, 0, 0 };
    int cap = p->ntypes + 1, fcap = cap, nfixed = 0, icap = 0;
    int32_t *indices = NULL;
    int *depth = calloc((size_t)cap, sizeof *depth), *from = malloc(sizeof *from * (size_t)cap);
    if (!depth || !from) abort();
    for (int i = 0; i < p->ntypes; i++) from[i] = TC_OPS_NONE;
    for (int i = 0; i < p->ntypes; i++) {
        if (i >= OPS_MAX_TYPES || depth[i] >= OPS_MAX_DEPTH) { p->types[i].kind = TC_TYPE_OPEN; continue; }
        parts_of(L, i, &s);
        int mark = ops_mark(L), kept = 0;
        indices = ops_grow(indices, &icap, sizeof *indices, s.n + 1);
        for (int k = 0; k < s.n; k++) {
            int known = p->ntypes, t = ops_type(L, s.at[k]);
            if (t < 0) continue;
            if (t >= known) {
                depth = ops_grow(depth, &cap, sizeof *depth, t + 1);
                from = ops_grow(from, &fcap, sizeof *from, t + 1);
                depth[t] = depth[i] + 1; from[t] = i;
                if (grows(p, from, i, t)) p->types[t].kind = TC_TYPE_OPEN;
            }
            ops_push(L, t);
            indices[kept] = k;
            s.fixed[kept++] = s.fixed[k];
        }
        uint32_t n, at = pool_take(L, mark, &n);
        p->types[i].parts = at; p->types[i].nparts = n;
        p->tfixed = realloc(p->tfixed, (size_t)p->ntpool + 1);
        p->tindex = realloc(p->tindex, sizeof *p->tindex * ((size_t)p->ntpool + 1));
        if (!p->tfixed || !p->tindex) abort();
        memset(p->tfixed + nfixed, 0, (size_t)at - (size_t)nfixed);
        if (n) { memcpy(p->tfixed + at, s.fixed, n); memcpy(p->tindex + at, indices, sizeof *indices * n); }
        nfixed = (int)(at + n);
    }
    free(depth); free(from); free(indices);
    free(s.at); free(s.fixed);
}

static void holds_functions(tc_ops *p) {
    int changed = 1;
    for (int i = 0; i < p->ntypes; i++) {
        int k = p->types[i].kind;
        if (k == TC_TYPE_FUNCTION || k == TC_TYPE_OPEN || k == TC_TYPE_INTERFACE) p->types[i].flags |= TC_TYPEF_FN;
    }
    while (changed) {
        changed = 0;
        for (int i = 0; i < p->ntypes; i++) {
            tc_ops_type *t = &p->types[i];
            for (uint32_t k = 0; !(t->flags & TC_TYPEF_FN) && k < t->nparts; k++)
                if (p->types[p->tpool[t->parts + k]].flags & TC_TYPEF_FN) { t->flags |= TC_TYPEF_FN; changed = 1; }
        }
    }
}

static void function_fits(ops_lower *L) {
    tc_ops *p = L->p;
    for (int i = 0; i < p->nbodies; i++) {
        const tc_ops_body *b = &p->bodies[i];
        for (int k = 0; k < b->nops; k++) {
            const tc_op *o = &b->ops[k];
            int t = o->kind == TC_OP_MAKEFN ? tc_ops_type_of(b, o->res) : o->kind == TC_OP_RUN ? tc_ops_type_of(b, o->a) : TC_OPS_NONE;
            if (t >= 0 && p->types[t].kind == TC_TYPE_FUNCTION) p->types[t].flags |= o->kind == TC_OP_MAKEFN ? TC_TYPEF_MADE : TC_TYPEF_RUN;
        }
    }
    for (int t = 0; t < p->ntypes; t++) {
        if (!(p->types[t].flags & TC_TYPEF_RUN)) continue;
        int mark = ops_mark(L);
        for (int m = 0; m < p->ntypes; m++) {
            const tc_ops_type *made = &p->types[m], *site = &p->types[t];
            if (!(made->flags & TC_TYPEF_MADE) || made->nparams != site->nparams) continue;
            if (m == t || assignable_ctx(L->cc, NULL, (tc_sem *)made->sem, (tc_sem *)site->sem)) ops_push(L, m);
        }
        uint32_t n, at = pool_take(L, mark, &n);
        p->types[t].fits = at; p->types[t].nfits = n;
    }
}

static int decl_fits(ops_lower *L, const tc_decl *d, const tc_sem *iface) {
    if (!d || d->kind != TC_D_TYPE || !iface) return 1;
    if (iface->kind == TCS_JOIN) {
        for (int i = 0; i < iface->nmembers; i++) if (!decl_fits(L, d, iface->members[i])) return 0;
        return 1;
    }
    const tc_decl *i = iface->kind == TCS_NOMINAL ? (const tc_decl *)iface->decl : NULL;
    if (!i || i->kind != TC_D_TYPE || !i->aliased || i->aliased->kind != TC_T_INTERFACE) return 1;
    return tc_nominal_implements(L->cc->sem, L->cc->scope, (tc_decl *)d, (tc_sem *)iface) ||
           tc_satisfies_iface(L->cc->sem, L->cc->scope, (tc_decl *)d, (tc_decl *)i);
}

static int owner_fits(ops_lower *L, const tc_decl *d, tc_sem **targs, int ntargs, int instance, const tc_sem *iface) {
    if (!iface || !d || d->kind != TC_D_TYPE) return 1;
    const tc_sem *own = NULL;
    if (tc_sem_contains_named((tc_sem *)iface)) own = NULL;
    else if (!d->ngenerics) own = tc_sem_nominal(L->cc->sem, (void *)d, d->name, d->namelen);
    else if (instance && ntargs >= d->ngenerics) own = tc_sem_nominal_g(L->cc->sem, (void *)d, d->name, d->namelen, targs, d->ngenerics);
    const void *key = own ? (const void *)own : (const void *)d;
    int known = ops_map_get2(L, key, iface);
    if (known >= 0) return known;
    int r = own ? assignable_ctx(L->cc, NULL, (tc_sem *)own, (tc_sem *)iface) || tc_nominal_implements(L->cc->sem, L->cc->scope, (tc_decl *)d, (tc_sem *)iface)
                : decl_fits(L, d, iface);
    ops_map_put2(L, key, iface, r);
    return r;
}

static void interface_fits(ops_lower *L) {
    tc_ops *p = L->p;
    for (int c = 0; c < p->ncontracts; c++) {
        tc_ops_contract *k = &p->contracts[c];
        if (k->kind != TC_CONTRACT_INTERFACE || !k->method) continue;
        int mark = ops_mark(L);
        for (int i = 0; i < p->nbodies; i++) {
            const tc_ops_body *b = &p->bodies[i];
            if ((b->kind != TC_BODY_METHOD && b->kind != TC_BODY_PROTOTYPE) || !b->method || (b->flags & TC_BODYF_STATIC)) continue;
            if (b->nparams != k->nparams || !tc_method_names_cover(b->method, k->method)) continue;
            if ((b->flags & TC_BODYF_GENERIC) && !tc_sem_contains_named((tc_sem *)k->iface)) continue;
            if (owner_fits(L, b->owner, b->targs, b->ntargs, (b->flags & TC_BODYF_INSTANCE) != 0, k->iface)) ops_push(L, i);
        }
        k->nfits = L->ntmp - mark;
        k->fits = k->nfits ? tc_arena_alloc(&p->arena, sizeof *k->fits * (size_t)k->nfits) : NULL;
        if (k->nfits) memcpy(k->fits, L->tmp + mark, sizeof *k->fits * (size_t)k->nfits);
        L->ntmp = mark;
    }
}

static const tc_op *made_by(const ops_lower *L, int v) {
    for (int i = L->nops - 1; v >= 0 && i >= L->cur->op0; i--) if (L->ops[i].res == v) return &L->ops[i];
    return NULL;
}

static int fn_body(const ops_lower *L, int v) {
    const tc_op *m = made_by(L, v);
    return m && m->kind == TC_OP_MAKEFN && m->part == TC_TARGET_BODY && !m->args ? (int)m->ref : TC_OPS_NONE;
}

static void hold_fn(ops_lower *L, int g, const char *field, int len, int body) {
    tc_ops *p = L->p;
    for (int i = 0; i < p->ngfns; i++) {
        const tc_ops_global_fn *f = &p->gfns[i];
        if (f->global == g && f->body == body && f->fieldlen == len && (!len || !memcmp(f->field, field, (size_t)len))) return;
    }
    p->gfns = ops_grow(p->gfns, &p->capgfns, sizeof *p->gfns, p->ngfns + 1);
    p->gfns[p->ngfns++] = (tc_ops_global_fn){ g, field, len, body };
}

void ops_publish(ops_lower *L, int g, int v, uint32_t line, uint32_t col) {
    if (v == TC_OPS_NONE) return;
    const tc_op *m = made_by(L, v);
    int body = fn_body(L, v);
    if (body >= 0) hold_fn(L, g, NULL, 0, body); else L->p->globals[g].open = 1;
    if (m && m->kind == TC_OP_NEW && m->part == TC_NEW_STRUCT) {
        const int32_t *list = L->pool + L->cur->pool0 + m->args;
        for (int i = 0; i + 1 < list[0]; i += 2) {
            int fb = list[2 + i] >= 0 ? fn_body(L, list[1 + i]) : TC_OPS_NONE;
            const tc_ops_name *name = fb >= 0 ? &L->names[L->cur->name0 + list[2 + i]] : NULL;
            if (name) hold_fn(L, g, name->s, name->len, fb);
        }
    }
    tc_op *o = ops_emit(L, TC_OP_PUBLISH, line, col);
    o->a = v; o->ref = (uint32_t)g;
}

static void global_fns(tc_ops *p) {
    tc_ops_global_fn *sorted = p->ngfns ? malloc(sizeof *sorted * (size_t)p->ngfns) : NULL;
    int at = 0;
    if (p->ngfns && !sorted) abort();
    for (int g = 0; g < p->nglobals; g++) {
        p->globals[g].fns = at;
        for (int i = 0; i < p->ngfns; i++) if (p->gfns[i].global == g) sorted[at++] = p->gfns[i];
        p->globals[g].nfns = at - p->globals[g].fns;
    }
    free(p->gfns);
    p->gfns = sorted; p->capgfns = p->ngfns;
}

void ops_types_finish(ops_lower *L) {
    global_fns(L->p);
    function_fits(L);
    fill_parts(L);
    holds_functions(L->p);
    interface_fits(L);
}
