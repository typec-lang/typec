#include "tc_chk.h"

typedef struct rec_edge {
    size_t caller;
    struct rec_edge *next;
} rec_edge;

typedef struct {
    tc_decl *decl;
    unsigned mask;
    int ctor;
    int value, queued;
    rec_edge *callers;
} rec_state;

typedef struct {
    tc_check *cc;
    int flat;
    rec_state *states;
    size_t count, capacity;
    size_t *slots, slot_count;
    size_t *queue, pending, queue_capacity;
    tc_arena edges;
} rec_ctx;

static void *rec_resize(void *p, size_t count, size_t size) {
    if (count > SIZE_MAX / size) abort();
    void *q = realloc(p, (count ? count : 1) * size);
    if (!q) abort();
    return q;
}

static unsigned rec_all_params(const tc_decl *d) {
    int n = d->ngenerics < TC_MAX_GENERICS ? d->ngenerics : TC_MAX_GENERICS;
    return (1u << n) - 1u;
}

static size_t rec_hash(const tc_decl *d, unsigned mask, int ctor) {
    size_t h = (size_t)((uintptr_t)d >> 3);
    h ^= (size_t)mask * 2654435761u;
    h ^= (size_t)(ctor + 1) * 2246822519u;
    return h ^ (h >> 16);
}

static void rec_rehash(rec_ctx *r, size_t count) {
    size_t *slots = rec_resize(NULL, count, sizeof(*slots));
    memset(slots, 0, count * sizeof(*slots));
    for (size_t i = 0; i < r->count; i++) {
        rec_state *s = &r->states[i];
        size_t k = rec_hash(s->decl, s->mask, s->ctor) & (count - 1);
        while (slots[k]) k = (k + 1) & (count - 1);
        slots[k] = i + 1;
    }
    free(r->slots);
    r->slots = slots;
    r->slot_count = count;
}

static void rec_enqueue(rec_ctx *r, size_t index) {
    if (r->states[index].queued) return;
    if (r->pending == r->queue_capacity) {
        r->queue_capacity = r->queue_capacity ? r->queue_capacity * 2 : 64;
        r->queue = rec_resize(r->queue, r->queue_capacity, sizeof(*r->queue));
    }
    r->states[index].queued = 1;
    r->queue[r->pending++] = index;
}

static size_t rec_state_get(rec_ctx *r, tc_decl *d, unsigned mask, int ctor) {
    if (!r->slot_count || r->count >= r->slot_count / 2)
        rec_rehash(r, r->slot_count ? r->slot_count * 2 : 64);
    size_t k = rec_hash(d, mask, ctor) & (r->slot_count - 1);
    while (r->slots[k]) {
        size_t i = r->slots[k] - 1;
        rec_state *s = &r->states[i];
        if (s->decl == d && s->mask == mask && s->ctor == ctor) return i;
        k = (k + 1) & (r->slot_count - 1);
    }
    if (r->count == r->capacity) {
        r->capacity = r->capacity ? r->capacity * 2 : 64;
        r->states = rec_resize(r->states, r->capacity, sizeof(*r->states));
    }
    size_t i = r->count++;
    r->states[i] = (rec_state){ .decl = d, .mask = mask, .ctor = ctor };
    r->slots[k] = i + 1;
    rec_enqueue(r, i);
    return i;
}

static int rec_query(rec_ctx *r, size_t caller, tc_decl *d, unsigned mask, int ctor) {
    size_t index = rec_state_get(r, d, mask, ctor);
    rec_state *s = &r->states[index];
    if (s->value) return 1;
    for (rec_edge *e = s->callers; e; e = e->next)
        if (e->caller == caller) return 0;
    rec_edge *e = tc_arena_alloc(&r->edges, sizeof(*e));
    e->caller = caller;
    e->next = s->callers;
    s->callers = e;
    return 0;
}

/* Only syntax and the resolved module scope: namespace checker scopes can force lowering. */
static tc_decl *rec_resolve(rec_ctx *r, tc_decl *home, const tc_type *t, int *ctor) {
    int end = 0;
    while (end < t->namelen && t->name[end] != '.') end++;
    tc_decl *d = NULL;
    for (tc_decl *ns = home->parent_ns; ns && !d; ns = ns->parent_ns)
        d = tc_namespace_child(ns, t->name, end, NULL);
    if (!d) {
        tc_scope *g = r->cc->global_scope ? r->cc->global_scope : r->cc->scope;
        tc_sym *s = tc_scope_lookup(g, t->name, end);
        if (s && (s->kind == TC_SYM_TYPE || s->kind == TC_SYM_NAMESPACE)) d = s->decl;
    }
    while (d && d->kind == TC_D_NAMESPACE && end < t->namelen) {
        int start = end + 1;
        end = start;
        while (end < t->namelen && t->name[end] != '.') end++;
        d = tc_namespace_child(d, t->name + start, end - start, NULL);
    }
    if (!d || d->kind != TC_D_TYPE || !d->aliased) return NULL;
    *ctor = -1;
    if (end == t->namelen) return d;
    if (d->aliased->kind != TC_T_VARIANT) return NULL;
    const char *name = t->name + end + 1;
    int len = t->namelen - end - 1;
    for (int i = 0; i < d->aliased->nctors; i++) {
        tc_vctor *c = &d->aliased->ctors[i];
        if (name_eq(c->name, c->namelen, name, len)) { *ctor = i; return d; }
    }
    return NULL;
}

static int rec_eval(rec_ctx *r, size_t caller, tc_decl *home, unsigned mask, const tc_type *t);

static int rec_fields(rec_ctx *r, size_t caller, tc_decl *home, unsigned mask,
                      const tc_field *fields, int n) {
    for (int i = 0; i < n; i++)
        if (!rec_eval(r, caller, home, mask, fields[i].type)) return 0;
    return 1;
}

static int rec_name(rec_ctx *r, size_t caller, tc_decl *home, unsigned mask, const tc_type *t) {
    for (int i = 0; i < home->ngenerics; i++)
        if (name_eq(home->generics[i].name, home->generics[i].namelen, t->name, t->namelen))
            return i < TC_MAX_GENERICS ? !!(mask & (1u << i)) : 1;
    int ctor;
    tc_decl *d = rec_resolve(r, home, t, &ctor);
    if (!d) return 1;
    unsigned args = rec_all_params(d);
    int n = d->ngenerics < TC_MAX_GENERICS ? d->ngenerics : TC_MAX_GENERICS;
    for (int i = 0; i < n && i < t->ngargs; i++)
        if (!rec_eval(r, caller, home, mask, t->gargs[i])) args &= ~(1u << i);
    return rec_query(r, caller, d, args, ctor);
}

static int rec_eval(rec_ctx *r, size_t caller, tc_decl *home, unsigned mask, const tc_type *t) {
    if (!t) return 1;
    if (t->kind == TC_T_NAME) return rec_name(r, caller, home, mask, t);
    if (!r->flat) return 1;
    switch (t->kind) {
        case TC_T_STRUCT:
            return rec_fields(r, caller, home, mask, t->fields, t->nfields);
        case TC_T_VARIANT:
            if (!t->nctors) return 1;
            for (int i = 0; i < t->nctors; i++)
                if (rec_fields(r, caller, home, mask, t->ctors[i].params, t->ctors[i].nparams)) return 1;
            return 0;
        case TC_T_TUPLE: case TC_T_JOIN:
            for (int i = 0; i < t->nlist; i++)
                if (!rec_eval(r, caller, home, mask, t->list[i])) return 0;
            return 1;
        case TC_T_UNION:
            if (!t->nlist) return 1;
            for (int i = 0; i < t->nlist; i++)
                if (rec_eval(r, caller, home, mask, t->list[i])) return 1;
            return 0;
        default:
            return 1;
    }
}

static void rec_run(tc_check *cc, tc_module *m, int flat, unsigned char *values) {
    rec_ctx r = { .cc = cc, .flat = flat };
    tc_arena_init(&r.edges, 4096);
    size_t *roots = rec_resize(NULL, (size_t)m->ndecls, sizeof(*roots));
    for (int i = 0; i < m->ndecls; i++) {
        tc_decl *d = m->decls[i];
        roots[i] = d && d->kind == TC_D_TYPE && d->aliased
                 ? rec_state_get(&r, d, rec_all_params(d), -1) : SIZE_MAX;
    }
    while (r.pending) {
        size_t index = r.queue[--r.pending];
        r.states[index].queued = 0;
        if (r.states[index].value) continue;
        rec_state s = r.states[index];
        const char *prev = enter_decl_src(cc, s.decl);
        int value;
        if (flat && s.ctor >= 0) {
            tc_vctor *c = &s.decl->aliased->ctors[s.ctor];
            value = rec_fields(&r, index, s.decl, s.mask, c->params, c->nparams);
        } else {
            value = rec_eval(&r, index, s.decl, s.mask, s.decl->aliased);
        }
        leave_decl_src(cc, prev);
        if (!value) continue;
        r.states[index].value = 1;
        for (rec_edge *e = r.states[index].callers; e; e = e->next)
            rec_enqueue(&r, e->caller);
    }
    for (int i = 0; i < m->ndecls; i++)
        values[i] = roots[i] == SIZE_MAX || r.states[roots[i]].value;
    free(roots);
    free(r.states);
    free(r.slots);
    free(r.queue);
    tc_arena_destroy(&r.edges);
}

int pre_check_type_recursion(tc_check *cc, tc_module *m) {
    cc->module = m;
    unsigned char *aliases = rec_resize(NULL, (size_t)m->ndecls, sizeof(*aliases));
    unsigned char *flat = rec_resize(NULL, (size_t)m->ndecls, sizeof(*flat));
    rec_run(cc, m, 0, aliases);
    rec_run(cc, m, 1, flat);
    int valid = 1;
    for (int i = 0; i < m->ndecls; i++) {
        if (aliases[i] && flat[i]) continue;
        tc_decl *d = m->decls[i];
        const char *prev = enter_decl_src(cc, d);
        if (!aliases[i])
            diag_at(cc, d->line, d->col, TC_RULE_TYPE_ALIAS_CYCLE, "type '%.*s' has a names-only alias cycle", d->namelen, d->name);
        else
            diag_at(cc, d->line, d->col, TC_RULE_TYPE_INFINITE, "type '%.*s' has no finite value because of flat recursion", d->namelen, d->name);
        leave_decl_src(cc, prev);
        d->type_cyclic = 1;
        valid = 0;
    }
    free(aliases);
    free(flat);
    return valid;
}
