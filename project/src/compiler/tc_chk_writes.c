#include "tc_chk.h"

typedef struct { const char *name; int len; tc_sem *holder; } wr_field;

typedef struct {
    const void *key;
    int any;
    int *fields; int nfields, capfields;
    const void **calls; int ncalls, capcalls;
} wr_unit;

typedef struct tc_writes {
    tc_check *cc;
    wr_unit *units; int nunits, capunits;
    int *slot; size_t cap;
    wr_field *fields; int nfields, capfields;
    int *ftable; size_t fcap;
    wr_unit *cur;
} tc_writes;

static void *grow(void *at, int *cap, int need, size_t size) {
    if (need <= *cap) return at;
    int c = *cap ? *cap * 2 : 16;
    while (c < need) c *= 2;
    void *n = realloc(at, size * (size_t)c);
    if (!n) abort();
    *cap = c;
    return n;
}

static tc_sem *strip(tc_check *cc, tc_sem *t) {
    while (t && t->kind == TCS_NULLABLE) t = t->elem;
    return t ? tc_sem_unqual(cc->sem, t) : NULL;
}

static size_t ptr_hash(const void *p) { return ((size_t)p >> 4) * 0x9E3779B97F4A7C15ull; }

static int unit_find(const tc_writes *x, const void *key) {
    if (!x->cap || !key) return -1;
    for (size_t h = ptr_hash(key) & (x->cap - 1);; h = (h + 1) & (x->cap - 1)) {
        if (x->slot[h] < 0) return -1;
        if (x->units[x->slot[h]].key == key) return x->slot[h];
    }
}

static void unit_add(tc_writes *x, const void *key) {
    if (!key || unit_find(x, key) >= 0) return;
    x->units = grow(x->units, &x->capunits, x->nunits + 1, sizeof *x->units);
    memset(&x->units[x->nunits], 0, sizeof *x->units);
    x->units[x->nunits].key = key;
    x->nunits++;
    if ((size_t)x->nunits * 2 > x->cap) {
        size_t cap = x->cap ? x->cap * 2 : 64;
        while ((size_t)x->nunits * 2 > cap) cap *= 2;
        free(x->slot);
        x->slot = malloc(cap * sizeof *x->slot);
        if (!x->slot) abort();
        for (size_t i = 0; i < cap; i++) x->slot[i] = -1;
        x->cap = cap;
        for (int i = 0; i < x->nunits; i++) {
            size_t h = ptr_hash(x->units[i].key) & (cap - 1);
            while (x->slot[h] >= 0) h = (h + 1) & (cap - 1);
            x->slot[h] = i;
        }
        return;
    }
    size_t h = ptr_hash(key) & (x->cap - 1);
    while (x->slot[h] >= 0) h = (h + 1) & (x->cap - 1);
    x->slot[h] = x->nunits - 1;
}

static size_t field_hash(const char *name, int len, const tc_sem *holder) {
    size_t h = 2166136261u ^ ptr_hash(holder);
    for (int i = 0; i < len; i++) h = (h ^ (unsigned char)name[i]) * 16777619u;
    return h;
}

static int field_id(tc_writes *x, const char *name, int len, tc_sem *holder) {
    if ((size_t)(x->nfields + 1) * 2 > x->fcap) {
        size_t cap = x->fcap ? x->fcap * 2 : 64;
        free(x->ftable);
        x->ftable = calloc(cap, sizeof *x->ftable);
        if (!x->ftable) abort();
        x->fcap = cap;
        for (int i = 0; i < x->nfields; i++) {
            size_t h = field_hash(x->fields[i].name, x->fields[i].len, x->fields[i].holder) & (cap - 1);
            while (x->ftable[h]) h = (h + 1) & (cap - 1);
            x->ftable[h] = i + 1;
        }
    }
    size_t h = field_hash(name, len, holder) & (x->fcap - 1);
    for (; x->ftable[h]; h = (h + 1) & (x->fcap - 1)) {
        const wr_field *f = &x->fields[x->ftable[h] - 1];
        if (f->holder == holder && name_eq(f->name, f->len, name, len)) return x->ftable[h] - 1;
    }
    x->fields = grow(x->fields, &x->capfields, x->nfields + 1, sizeof *x->fields);
    x->fields[x->nfields] = (wr_field){ name, len, holder };
    x->ftable[h] = x->nfields + 1;
    return x->nfields++;
}

static int has_field(const wr_unit *u, int id) {
    int lo = 0, hi = u->nfields;
    while (lo < hi) {
        int mid = (lo + hi) / 2;
        if (u->fields[mid] < id) lo = mid + 1; else hi = mid;
    }
    return lo < u->nfields && u->fields[lo] == id ? -1 - lo : lo;
}

static int put_field(wr_unit *u, int id) {
    int at = has_field(u, id);
    if (at < 0) return 0;
    u->fields = grow(u->fields, &u->capfields, u->nfields + 1, sizeof *u->fields);
    memmove(u->fields + at + 1, u->fields + at, sizeof *u->fields * (size_t)(u->nfields - at));
    u->fields[at] = id;
    u->nfields++;
    return 1;
}

static void wrote(tc_writes *x, const char *name, int len, tc_sem *holder) {
    if (name) put_field(x->cur, field_id(x, name, len, strip(x->cc, holder)));
}

static void calls(tc_writes *x, const void *key) {
    wr_unit *u = x->cur;
    for (int i = 0; i < u->ncalls; i++) if (u->calls[i] == key) return;
    u->calls = grow(u->calls, &u->capcalls, u->ncalls + 1, sizeof *u->calls);
    u->calls[u->ncalls++] = key;
}

static int plain_receiver(tc_writes *x, const tc_expr *recv) {
    tc_sem *r = recv ? strip(x->cc, (tc_sem *)recv->sem) : NULL;
    return r && (r->kind == TCS_STRING || r->kind == TCS_ARRAY);
}

static int has_body(const tc_method *m) { return m->body_expr || m->body_block; }

static void walk_expr(tc_writes *x, const tc_expr *e);
static void walk_stmt(tc_writes *x, const tc_stmt *s);

static void target(tc_writes *x, const tc_expr *t) {
    if (!t) return;
    if (t->kind == TC_E_MEMBER) {
        wrote(x, t->name, t->namelen, t->a ? (tc_sem *)t->a->sem : NULL);
        walk_expr(x, t->a);
        return;
    }
    if (t->kind == TC_E_IDENT) {
        const tc_flow_use *use = t->flow;
        if (!use || (use->flags & TC_FLOW_USE_PATH)) wrote(x, t->name, t->namelen, NULL);
        return;
    }
    walk_expr(x, t);
}

static void builtin_call(tc_writes *x, const tc_expr *e) {
    for (int i = 0; e && i < e->nlist; i++) {
        tc_sem *a = e->list[i] ? strip(x->cc, (tc_sem *)e->list[i]->sem) : NULL;
        if (!a || a->kind == TCS_FUNCTION) x->cur->any = 1;
    }
}

static void method_call(tc_writes *x, const tc_method *m, const tc_expr *recv, const tc_expr *e) {
    if (unit_find(x, m) >= 0) calls(x, m);
    else if (plain_receiver(x, recv)) builtin_call(x, e);
    else x->cur->any = 1;
}

static int variant_decl(const tc_sem *t) {
    const tc_decl *d = t && t->kind == TCS_NOMINAL && !sem_is_builtin_decl(t->decl) ? (const tc_decl *)t->decl : NULL;
    return d && d->kind == TC_D_TYPE && d->aliased && (d->aliased->kind == TC_T_VARIANT || d->aliased->kind == TC_T_NAME);
}

int tc_writes_variant_ctor(tc_check *cc, const tc_expr *e) {
    const tc_expr *c = e->a;
    tc_sem *r = strip(cc, (tc_sem *)e->sem);
    if (!c || c->kind != TC_E_MEMBER || !c->a || e->rmethod || c->rmethod || c->rfn || e->rdecl) return 0;
    if (!r || !r->ctor || !variant_decl(r) || !variant_decl(strip(cc, (tc_sem *)c->a->sem))) return 0;
    return name_eq(c->name, c->namelen, r->ctor, r->ctorlen);
}

static void call(tc_writes *x, const tc_expr *e) {
    const tc_expr *c = e->a;
    const tc_method *m = e->rmethod ? e->rmethod : c && c->kind == TC_E_MEMBER ? c->rmethod : NULL;
    if (m) { method_call(x, m, c && c->kind == TC_E_MEMBER ? c->a : NULL, e); return; }
    const tc_decl *d = e->rdecl;
    if (!d && c && (c->kind == TC_E_IDENT || c->kind == TC_E_MEMBER)) d = c->rfn;
    if (d && d->kind == TC_D_FN && !d->is_nested && unit_find(x, d) >= 0) calls(x, d);
    else if (c && c->kind == TC_E_MEMBER && plain_receiver(x, c->a)) builtin_call(x, e);
    else if (!tc_writes_variant_ctor(x->cc, e)) x->cur->any = 1;
}

static void construct(tc_writes *x, const tc_expr *e) {
    if (e->rmethod) method_call(x, e->rmethod, NULL, e);
    tc_sem *t = strip(x->cc, (tc_sem *)e->sem);
    const tc_decl *d = t && t->kind == TCS_NOMINAL ? t->decl : NULL;
    if (d && d->kind == TC_D_TYPE && d->aliased && unit_find(x, d->aliased) >= 0) calls(x, d->aliased);
}

static void walk_list(tc_writes *x, tc_expr *const *list, int n) { for (int i = 0; i < n; i++) walk_expr(x, list[i]); }

static void walk_expr(tc_writes *x, const tc_expr *e) {
    if (!e || x->cur->any) return;
    switch (e->kind) {
        case TC_E_ASSIGN:
            target(x, e->a);
            if (e->rmethod) method_call(x, e->rmethod, NULL, NULL);
            walk_expr(x, e->b); walk_expr(x, e->c);
            return;
        case TC_E_UNARY: case TC_E_POSTOP:
            if (e->op == TC_TOK_INC || e->op == TC_TOK_DEC) { target(x, e->a); walk_expr(x, e->rstore); }
            else walk_expr(x, e->a);
            if (e->rmethod) method_call(x, e->rmethod, NULL, NULL);
            return;
        case TC_E_CALL:
            call(x, e);
            if (e->a && e->a->kind == TC_E_MEMBER) walk_expr(x, e->a->a); else walk_expr(x, e->a);
            walk_list(x, e->list, e->nlist);
            return;
        case TC_E_NEW:
            construct(x, e);
            walk_list(x, e->list, e->nlist);
            return;
        case TC_E_LAMBDA:
            return;
        case TC_E_SPAWN: case TC_E_WITH: case TC_E_WHEN: case TC_E_YIELD: case TC_E_SELECT: case TC_E_COROUTINE: case TC_E_LETIN:
            x->cur->any = 1;
            return;
        case TC_E_BINARY: case TC_E_INDEX:
            if (e->rmethod) method_call(x, e->rmethod, NULL, NULL);
            break;
        case TC_E_DO:
            walk_stmt(x, e->block);
            return;
        default: break;
    }
    walk_expr(x, e->a); walk_expr(x, e->b); walk_expr(x, e->c);
    walk_list(x, e->list, e->nlist);
    for (int i = 0; i < e->ncases; i++) {
        const tc_case *k = &e->cases[i];
        walk_expr(x, k->pat); walk_expr(x, k->guard); walk_expr(x, k->body);
        walk_list(x, k->alts, k->nalts);
    }
}

static void walk_stmt(tc_writes *x, const tc_stmt *s) {
    if (!s || x->cur->any) return;
    if (s->kind == TC_S_SELECT) { x->cur->any = 1; return; }
    if (s->kind == TC_S_FNDECL) return;
    if (s->kind == TC_S_FOREACH && !s->is_range && !plain_receiver(x, s->iter)) { x->cur->any = 1; return; }
    for (int i = 0; i < s->nstmts; i++) walk_stmt(x, s->stmts[i]);
    for (int i = 0; i < s->nvars; i++) walk_expr(x, s->vars[i].init);
    walk_expr(x, s->expr); walk_expr(x, s->cond); walk_expr(x, s->update);
    walk_expr(x, s->iter); walk_expr(x, s->iter_end); walk_expr(x, s->iter_step);
    walk_stmt(x, s->then_s); walk_stmt(x, s->else_s); walk_stmt(x, s->init);
    for (int i = 0; i < s->nscases; i++) {
        const tc_scase *c = &s->scases[i];
        walk_expr(x, c->pat); walk_expr(x, c->guard); walk_expr(x, c->body_expr); walk_stmt(x, c->body_block);
        walk_list(x, c->alts, c->nalts);
    }
}

static void add_units(tc_writes *x, const tc_decl *d) {
    if (!d) return;
    switch (d->kind) {
        case TC_D_FN: unit_add(x, d); break;
        case TC_D_NAMESPACE: for (int i = 0; i < d->nsubdecls; i++) add_units(x, d->subdecls[i]); break;
        case TC_D_PROTOTYPE: for (int i = 0; i < d->nmethods; i++) unit_add(x, &d->methods[i]); break;
        case TC_D_TYPE: {
            const tc_type *b = d->aliased;
            if (!b || (b->kind != TC_T_CLASS && b->kind != TC_T_IMPL)) break;
            unit_add(x, b);
            for (int i = 0; i < b->nmethods; i++) if (has_body(&b->methods[i])) unit_add(x, &b->methods[i]);
            break;
        }
        default: break;
    }
}

static void walk_params(tc_writes *x, const tc_param *ps, int n) { for (int i = 0; i < n; i++) walk_expr(x, ps[i].def); }

static void walk_units(tc_writes *x, const tc_decl *d) {
    if (!d) return;
    switch (d->kind) {
        case TC_D_FN:
            x->cur = &x->units[unit_find(x, d)];
            x->cur->any = d->body_stale || (!d->body_expr && !d->body_block);
            walk_params(x, d->params, d->nparams); walk_expr(x, d->body_expr); walk_stmt(x, d->body_block);
            break;
        case TC_D_NAMESPACE: for (int i = 0; i < d->nsubdecls; i++) walk_units(x, d->subdecls[i]); break;
        case TC_D_PROTOTYPE:
            for (int i = 0; i < d->nmethods; i++) {
                const tc_method *m = &d->methods[i];
                x->cur = &x->units[unit_find(x, m)];
                x->cur->any = m->body_stale || !has_body(m);
                walk_params(x, m->params, m->nparams); walk_expr(x, m->body_expr); walk_stmt(x, m->body_block);
            }
            break;
        case TC_D_TYPE: {
            const tc_type *b = d->aliased;
            if (!b || (b->kind != TC_T_CLASS && b->kind != TC_T_IMPL)) break;
            x->cur = &x->units[unit_find(x, b)];
            for (int i = 0; i < b->nattrs; i++) if (!b->attrs[i].is_static) walk_expr(x, b->attrs[i].init);
            for (int i = 0; i < b->nmethods; i++) {
                const tc_method *m = &b->methods[i];
                if (!has_body(m)) continue;
                x->cur = &x->units[unit_find(x, m)];
                x->cur->any = m->body_stale;
                walk_params(x, m->params, m->nparams); walk_expr(x, m->body_expr); walk_stmt(x, m->body_block);
            }
            break;
        }
        default: break;
    }
}

static void settle(tc_writes *x) {
    for (int changed = 1; changed;) {
        changed = 0;
        for (int i = 0; i < x->nunits; i++) {
            wr_unit *u = &x->units[i];
            for (int k = 0; k < u->ncalls && !u->any; k++) {
                const wr_unit *c = &x->units[unit_find(x, u->calls[k])];
                if (c->any) { u->any = 1; changed = 1; break; }
                for (int f = 0; f < c->nfields; f++) changed |= put_field(u, c->fields[f]);
            }
        }
    }
}

void tc_writes_free(tc_check *cc) {
    tc_writes *x = cc->writes;
    if (!x) return;
    for (int i = 0; i < x->nunits; i++) { free(x->units[i].fields); free(x->units[i].calls); }
    free(x->units); free(x->slot); free(x->fields); free(x->ftable);
    free(x);
    cc->writes = NULL;
}

void tc_writes_build(tc_check *cc, tc_module *m) {
    tc_writes_free(cc);
    tc_writes *x = calloc(1, sizeof *x);
    if (!x) abort();
    x->cc = cc;
    for (int i = 0; i < m->ndecls; i++) add_units(x, m->decls[i]);
    for (int i = 0; i < m->ndecls; i++) walk_units(x, m->decls[i]);
    x->cur = NULL;
    settle(x);
    cc->writes = x;
}

const void *tc_writes_of(const tc_check *cc, const void *fn) {
    const tc_writes *x = cc->writes;
    int i = x ? unit_find(x, fn) : -1;
    return i < 0 ? NULL : &x->units[i];
}

static int nominal_struct(const tc_sem *t) {
    const tc_decl *d = t->kind == TCS_NOMINAL ? (const tc_decl *)t->decl : NULL;
    return d && d->kind == TC_D_TYPE && d->aliased && d->aliased->kind == TC_T_STRUCT;
}

static int closed_nominal(const tc_sem *t) {
    const tc_decl *d = t->kind == TCS_NOMINAL ? (const tc_decl *)t->decl : NULL;
    return d && d->kind == TC_D_TYPE && d->aliased && (d->aliased->kind == TC_T_CLASS || d->aliased->kind == TC_T_VARIANT);
}

static int struct_names(const tc_sem *t, const char ***nm, int **ln, int *n, const tc_field **fs) {
    *fs = NULL;
    if (t->kind == TCS_STRUCT) { *nm = t->fnames; *ln = t->fnamelens; *n = t->nmembers; return 1; }
    if (!nominal_struct(t)) return 0;
    const tc_type *b = ((const tc_decl *)t->decl)->aliased;
    *fs = b->fields; *n = b->nfields;
    return 1;
}

static int names_within(const tc_sem *a, const tc_sem *b) {
    const char **an, **bn; int *al, *bl, na, nb; const tc_field *af, *bf;
    if (!struct_names(a, &an, &al, &na, &af) || !struct_names(b, &bn, &bl, &nb, &bf)) return 1;
    for (int i = 0; i < na; i++) {
        const char *n1 = af ? af[i].name : an[i]; int l1 = af ? af[i].namelen : al[i];
        int found = 0;
        for (int j = 0; j < nb && !found; j++) found = name_eq(n1, l1, bf ? bf[j].name : bn[j], bf ? bf[j].namelen : bl[j]);
        if (!found) return 0;
    }
    return 1;
}

int tc_writes_alias(tc_check *cc, tc_sem *a, tc_sem *b) {
    a = strip(cc, a); b = strip(cc, b);
    if (!a || !b || a == b) return 1;
    if (a->kind == TCS_NOMINAL && b->kind == TCS_NOMINAL && a->decl == b->decl) return 1;
    int sa = a->kind == TCS_STRUCT || nominal_struct(a), sb = b->kind == TCS_STRUCT || nominal_struct(b);
    if (sa && sb) return names_within(a, b) || names_within(b, a);
    if (sa) return !closed_nominal(b);
    if (sb) return !closed_nominal(a);
    return !closed_nominal(a) || !closed_nominal(b);
}

int tc_writes_field(tc_check *cc, const void *summary, const char *name, int len, tc_sem *holder) {
    const tc_writes *x = cc->writes;
    const wr_unit *u = summary;
    if (!x || !u || u->any) return 1;
    for (int i = 0; i < u->nfields; i++) {
        const wr_field *w = &x->fields[u->fields[i]];
        if (name_eq(w->name, w->len, name, len) && tc_writes_alias(cc, w->holder, holder)) return 1;
    }
    return 0;
}
