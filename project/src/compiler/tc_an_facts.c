#include "tc_an_in.h"
#include "tc_fresh.h"

typedef struct sort_key { uint64_t a, b; uint32_t obj; } sort_key;

static int key_cmp(const void *x, const void *y) {
    const sort_key *a = x, *b = y;
    if (a->a != b->a) return a->a < b->a ? -1 : 1;
    if (a->b != b->b) return a->b < b->b ? -1 : 1;
    return 0;
}

const an_obj *an_fact_node(const struct tc_an *an, const an_facts *f, uint32_t i) { return &an->fnodes.at[f->nodes + i]; }

int an_fact_holds(const struct tc_an *an, const an_facts *f, int body, uint32_t node) {
    const an_obj *n = an_fact_node(an, f, node);
    while (n->kind == AN_K_PART || n->kind == AN_K_REST) n = an_fact_node(an, f, (uint32_t)n->a);
    return n->kind == AN_K_INPUT && an->p->bodies[body].slots[n->a].kind == TC_SLOT_CAPTURE;
}

static void keep(an_walk *w, uint32_t obj) {
    while (!(w->objs.at[obj].flags & AN_F_KEEP)) {
        an_obj *o = &w->objs.at[obj];
        o->flags |= AN_F_KEEP;
        AN_PUSH(w->work, obj);
        if (o->kind != AN_K_PART && o->kind != AN_K_REST) return;
        obj = (uint32_t)o->a;
    }
}

static void keep_set(an_walk *w, an_set s) {
    for (uint32_t i = 0; i < s.n; i++) keep(w, an_obj_of(w->refs.at[s.at + i]));
}

static void keep_all(an_walk *w) {
    w->work.n = 0;
    for (uint32_t k = 0; k < w->results.n; k++) keep_set(w, w->results.at[k]);
    keep_set(w, w->writes);
    keep_set(w, w->swrites);
    keep_set(w, w->owrites);
    keep_set(w, w->okeeps);
    keep_set(w, w->gave);
    keep_set(w, w->transfers);
    keep_set(w, w->local_flow);
    for (uint32_t i = 0; i < w->retention.n; i++) {
        keep_set(w, w->retention.at[i].objects); keep_set(w, w->retention.at[i].protected); keep_set(w, w->retention.at[i].targets);
        keep_set(w, w->retention.at[i].guard); keep_set(w, w->retention.at[i].access);
        for (uint32_t k = 0; k < w->retention.at[i].nargs; k++) keep_set(w, w->retention_args.at[w->retention.at[i].args + k]);
    }
    for (uint32_t i = 0; i < w->left.n; i++) {
        const an_share *sh = &w->shares.at[w->left.at[i]];
        keep_set(w, sh->roots);
        if (sh->handle && sh->handle != UINT32_MAX) keep(w, sh->handle);
    }
    for (uint32_t r = 0; r < w->runs.n; r++) {
        const an_run *run = &w->runs.at[r];
        keep_set(w, run->fn);
        for (uint32_t j = run->stores; j; j = w->runstores.at[j - 1].edge.next) {
            an_edge e = w->runstores.at[j - 1].edge;
            keep(w, e.obj);
            keep_set(w, e.to);
        }
        for (uint32_t i = 0; i < run->nargs; i++) keep_set(w, w->runargs.at[run->args + i]);
        for (uint32_t k = 0; k < run->nres; k++) keep(w, an_object(w, AN_K_GIVEN, run->site, run->origin, (int)k));
    }
    for (uint32_t i = 0; i < w->needs.n; i++) {
        keep(w, w->needs.at[i].p); keep(w, w->needs.at[i].w);
        for (uint32_t k = 0; k < w->needs.at[i].nargs; k++) keep_set(w, w->needargs.at[w->needs.at[i].args + k]);
    }
    for (uint32_t i = 0; i < w->edges.n; i++)
        if (w->objs.at[w->edges.at[i].obj].kind != AN_K_MADE && w->edges.at[i].to.n) keep(w, w->edges.at[i].obj);
    for (uint32_t i = 0; i < w->xout.n; i++) {
        const uint32_t *x = w->xs.at + w->xout.at + 3 * i;
        if (w->objs.at[x[0]].kind != AN_K_MADE) { keep(w, x[0]); if (x[2] != AN_EMPTY_REF) keep(w, an_obj_of(x[2])); }
    }
    for (uint32_t at = 0; at < w->work.n; at++) {
        uint32_t obj = w->work.at[at];
        for (uint32_t k = w->efirst.at[obj]; k; k = w->edges.at[k - 1].next) keep_set(w, w->edges.at[k - 1].to);
    }
}

static uint32_t order(an_walk *w, uint32_t *node) {
    uint32_t kept = w->work.n, n = 0, done = 0;
    sort_key *keys = malloc(sizeof *keys * (kept + 1));
    uint32_t *sorted = malloc(sizeof *sorted * (kept + 1));
    if (!keys || !sorted) abort();
    for (int level = 0; level <= AN_DEPTH + 1; level++) {
        n = 0;
        for (uint32_t i = 0; i < kept; i++) {
            uint32_t obj = w->work.at[i];
            const an_obj *o = &w->objs.at[obj];
            int rest = o->kind == AN_K_REST, part = o->kind == AN_K_PART;
            if (level == 0 && !rest && !part)
                keys[n++] = (sort_key){ (uint64_t)o->kind << 40 | (uint64_t)o->idx << 32 | (uint32_t)o->a, (uint32_t)o->b, obj };
            else if (level > 0 && level <= AN_DEPTH && part && o->depth == level)
                keys[n++] = (sort_key){ node[o->a], (uint32_t)o->b, obj };
            else if (level == AN_DEPTH + 1 && rest)
                keys[n++] = (sort_key){ node[o->a], (uint64_t)(uint32_t)o->fn << 32 | (uint32_t)o->b, obj };
        }
        qsort(keys, n, sizeof *keys, key_cmp);
        for (uint32_t i = 0; i < n; i++) { node[keys[i].obj] = done; sorted[done++] = keys[i].obj; }
    }
    if (kept) memcpy(w->work.at, sorted, sizeof *sorted * kept);
    free(keys); free(sorted);
    return done;
}

typedef struct put_table { an_set *slot; uint32_t cap, n; } put_table;

static uint32_t set_hash(const uint32_t *t, uint32_t n) {
    uint64_t h = 1469598103934665603ull ^ n;
    for (uint32_t i = 0; i < n; i++) h = (h ^ t[i]) * 1099511628211ull;
    return (uint32_t)(h ^ (h >> 32));
}

static void put_grow(const struct tc_an *an, put_table *seen) {
    uint32_t cap = seen->cap ? seen->cap * 2 : 64;
    an_set *slot = calloc(cap, sizeof *slot);
    if (!slot) abort();
    for (uint32_t i = 0; i < seen->cap; i++) {
        an_set s = seen->slot[i];
        if (!s.n) continue;
        uint32_t at = set_hash(an->frefs.at + s.at, s.n) & (cap - 1);
        while (slot[at].n) at = (at + 1) & (cap - 1);
        slot[at] = s;
    }
    free(seen->slot);
    seen->slot = slot; seen->cap = cap;
}

static an_set put_set(an_walk *w, an_set s, const uint32_t *node, put_table *seen, uint32_t sure) {
    struct tc_an *an = w->an;
    uint32_t mark = w->tmp.n;
    for (uint32_t i = 0; i < s.n; i++) {
        an_ref r = w->refs.at[s.at + i];
        uint32_t stored = !sure && (r & (AN_KEPT | AN_DIRECT)) == AN_KEPT ? AN_LOOSE : 0;
        AN_PUSH(w->tmp, an_mk(node[an_obj_of(r)], (r & (AN_CONST | AN_LOOSE | sure)) | stored));
    }
    uint32_t n = w->tmp.n - mark, k = 0, *t = w->tmp.at + mark;
    for (uint32_t i = 1; i < n; i++) {
        uint32_t x = t[i], j = i;
        for (; j > 0 && t[j - 1] > x; j--) t[j] = t[j - 1];
        t[j] = x;
    }
    for (uint32_t i = 0; i < n; i++) {
        if (k && an_obj_of(t[k - 1]) == an_obj_of(t[i])) {
            uint32_t marks = ((t[k - 1] | t[i]) & (AN_CONST | sure)) | (t[k - 1] & t[i] & AN_LOOSE);
            t[k - 1] = an_mk(an_obj_of(t[i]), marks);
        } else t[k++] = t[i];
    }
    w->tmp.n = mark;
    if (!k) return (an_set){ an->frefs.n, 0 };
    if ((seen->n + 1) * 2 > seen->cap) put_grow(an, seen);
    uint32_t at = set_hash(t, k) & (seen->cap - 1);
    for (; seen->slot[at].n; at = (at + 1) & (seen->cap - 1)) {
        an_set old = seen->slot[at];
        if (old.n == k && !memcmp(an->frefs.at + old.at, t, sizeof *t * k)) return old;
    }
    AN_ROOM(an->frefs, k + 1);
    an_set out = { an->frefs.n, k };
    memcpy(an->frefs.at + out.at, t, sizeof *t * k);
    an->frefs.n += k;
    seen->slot[at] = out; seen->n++;
    return out;
}

static void put_edges(an_walk *w, uint32_t obj, uint32_t at, const uint32_t *node, put_table *seen) {
    struct tc_an *an = w->an;
    uint32_t first = an->fedges.n;
    for (uint32_t k = w->efirst.at[obj]; k; k = w->edges.at[k - 1].next) {
        an_edge e = w->edges.at[k - 1];
        if (!e.to.n) continue;
        e.obj = at; e.next = 0;
        AN_PUSH(an->fedges, e);
    }
    for (uint32_t k = 0; k < w->nones.n; k += 2) {
        if (w->nones.at[k] != obj) continue;
        an_edge e = { at, w->nones.at[k + 1], { 0, 0 }, 0, AN_E_NONE };
        AN_PUSH(an->fedges, e);
    }
    an_edge *es = an->fedges.at + first;
    uint32_t n = an->fedges.n - first;
    for (uint32_t i = 1; i < n; i++) {
        an_edge x = es[i];
        uint32_t j = i;
        for (; j > 0 && es[j - 1].part > x.part; j--) es[j] = es[j - 1];
        es[j] = x;
    }
    for (uint32_t i = 0; i < n; i++) {
        an_set to = put_set(w, an->fedges.at[first + i].to, node, seen, 0);
        an->fedges.at[first + i].to = to;
    }
}

static int run_cmp(const void *x, const void *y) {
    const an_run *a = x, *b = y;
    if (a->site != b->site) return a->site < b->site ? -1 : 1;
    if (a->origin != b->origin) return a->origin < b->origin ? -1 : 1;
    return a->owner < b->owner ? -1 : a->owner > b->owner;
}

static int need_cmp(const void *x, const void *y) {
    const an_need *a = x, *b = y;
    if (a->kind != b->kind) return a->kind < b->kind ? -1 : 1;
    if (a->p != b->p) return a->p < b->p ? -1 : 1;
    if (a->w != b->w) return a->w < b->w ? -1 : 1;
    return a->nargs < b->nargs ? -1 : a->nargs > b->nargs;
}

static int left_cmp(const void *x, const void *y) {
    const an_left *a = x, *b = y;
    if (a->site != b->site) return a->site < b->site ? -1 : 1;
    return a->origin < b->origin ? -1 : a->origin > b->origin;
}

static int retention_set_cmp(const struct tc_an *an, an_set a, an_set b) {
    if (a.n != b.n) return a.n < b.n ? -1 : 1;
    for (uint32_t i = 0; i < a.n; i++) {
        an_ref x = an->frefs.at[a.at + i], y = an->frefs.at[b.at + i];
        if (x != y) return x < y ? -1 : 1;
    }
    return 0;
}

static int retention_cmp(const struct tc_an *an, const an_retention *a, const an_retention *b) {
    if (a->mode != b->mode) return a->mode < b->mode ? -1 : 1;
    if (a->type != b->type) return a->type < b->type ? -1 : 1;
    if (a->mask != b->mask) return a->mask < b->mask ? -1 : 1;
    if (a->nargs != b->nargs) return a->nargs < b->nargs ? -1 : 1;
    an_set x[5] = { a->objects, a->protected, a->targets, a->guard, a->access };
    an_set y[5] = { b->objects, b->protected, b->targets, b->guard, b->access };
    for (uint32_t i = 0; i < 5 + a->nargs; i++) {
        int order = retention_set_cmp(an, i < 5 ? x[i] : an->fsets.at[a->args + i - 5], i < 5 ? y[i] : an->fsets.at[b->args + i - 5]);
        if (order) return order;
    }
    return 0;
}

static void retention_sort(const tc_an *an, an_retention *items, uint32_t n, an_retention *tmp) {
    if (n <= 16) {
        for (uint32_t i = 1; i < n; i++) {
            an_retention e = items[i];
            uint32_t j = i;
            while (j && retention_cmp(an, &items[j - 1], &e) > 0) { items[j] = items[j - 1]; j--; }
            items[j] = e;
        }
        return;
    }
    uint32_t mid = n / 2;
    retention_sort(an, items, mid, tmp);
    retention_sort(an, items + mid, n - mid, tmp);
    if (retention_cmp(an, &items[mid - 1], &items[mid]) <= 0) return;
    memcpy(tmp, items, mid * sizeof *tmp);
    uint32_t l = 0, r = mid, k = 0;
    while (l < mid) {
        if (r == n || retention_cmp(an, &tmp[l], &items[r]) <= 0) items[k++] = tmp[l++];
        else items[k++] = items[r++];
    }
}

void an_run_store(an_walk *w, an_run *run, an_edge e) {
    e.flags &= AN_E_OPEN | AN_E_STORED;
    uint32_t id = (uint32_t)(run - w->runs.at);
    uint64_t key = ((uint64_t)id * 1099511628211ull ^ e.obj) * 1099511628211ull ^ e.part;
    for (;;) {
        uint32_t at = an_index_find(&w->store_index, w->runstores.at, sizeof *w->runstores.at, w->runstores.n, key);
        if (at == UINT32_MAX) break;
        an_run_edge *entry = &w->runstores.at[at];
        an_edge *old = &entry->edge;
        if (entry->run != id || old->obj != e.obj || old->part != e.part) { key++; continue; }
        an_set all = an_union(w, old->to, e.to);
        old->to = all;
        old->flags |= e.flags;
        return;
    }
    e.next = run->stores;
    AN_PUSH(w->runstores, ((an_run_edge){ key, id, e }));
    an_index_put(&w->store_index, w->runstores.at, sizeof *w->runstores.at, w->runstores.n, key);
    run->stores = w->runstores.n;
    run->nstores++;
}

static int store_cmp(const void *x, const void *y) {
    const an_edge *a = x, *b = y;
    if (a->obj != b->obj) return a->obj < b->obj ? -1 : 1;
    return (a->part > b->part) - (a->part < b->part);
}

void an_facts_take(an_walk *w, an_facts *out) {
    struct tc_an *an = w->an;
    keep_all(w);
    uint32_t *node = malloc(sizeof *node * (w->objs.n + 1));
    if (!node) abort();
    uint32_t n = order(w, node);
    *out = (an_facts){ .nodes = an->fnodes.n, .nnodes = n, .edges = an->fedges.n, .flags = AN_FACT_READY | w->flags };
    out->fresh.at = an->frefs.n;
    for (uint32_t i = 0; i < n; i++) {
        if (tc_fresh_root(w, w->work.at[i])) {
            AN_PUSH(an->frefs, an_mk(i, 0));
            out->fresh.n++;
        }
        an_obj o = w->objs.at[w->work.at[i]];
        o.flags &= (uint8_t)~AN_F_KEEP;
        if (o.kind == AN_K_PART || o.kind == AN_K_REST) o.a = (int32_t)node[o.a];
        if (o.kind == AN_K_MADE) out->flags |= AN_FACT_MAKES;
        /* a node that stands for several objects stands for several in the callers too: two objects
         * under one id, or an object a loop of this body makes each round */
        if (o.kind == AN_K_MADE && ((an_more(w, w->work.at[i]) & AN_M_SEVERAL) || (o.a >= 0 && o.a < w->b->nops && (w->opf.at[o.a] & AN_OP_LOOP))))
            o.flags |= AN_F_MANY;
        AN_PUSH(an->fnodes, o);
    }
    put_table seen = { NULL, 0, 0 };
    for (uint32_t i = 0; i < n; i++) put_edges(w, w->work.at[i], i, node, &seen);
    out->nedges = an->fedges.n - out->edges;
    out->retention = an->fretention.n; out->nretention = w->retention.n;
    for (uint32_t i = 0; i < w->retention.n; i++) {
        an_retention e = w->retention.at[i];
        e.objects = put_set(w, e.objects, node, &seen, 0);
        e.protected = put_set(w, e.protected, node, &seen, 0);
        e.targets = put_set(w, e.targets, node, &seen, 0);
        e.guard = put_set(w, e.guard, node, &seen, 0); e.access = put_set(w, e.access, node, &seen, 0);
        uint32_t args = e.args; e.args = an->fsets.n;
        for (uint32_t k = 0; k < e.nargs; k++) { an_set v = put_set(w, w->retention_args.at[args + k], node, &seen, 0); AN_PUSH(an->fsets, v); }
        AN_PUSH(an->fretention, e);
    }
    if (out->nretention > 1) {
        uint32_t n = out->nretention;
        an_retention *tmp = n > 16 ? malloc(n / 2 * sizeof *tmp) : NULL;
        if (n > 16 && !tmp) abort();
        retention_sort(an, an->fretention.at + out->retention, n, tmp);
        free(tmp);
    }
    out->results = an->fsets.n; out->nresults = w->results.n;
    for (uint32_t k = 0; k < w->results.n; k++) { an_set s = put_set(w, w->results.at[k], node, &seen, 0); AN_PUSH(an->fsets, s); }
    out->writes = put_set(w, w->writes, node, &seen, AN_SURE);
    out->swrites = put_set(w, w->swrites, node, &seen, AN_SURE);
    out->owrites = put_set(w, w->owrites, node, &seen, AN_SURE);
    out->okeeps = put_set(w, w->okeeps, node, &seen, AN_SURE);
    out->local_flow = put_set(w, w->local_flow, node, &seen, 0);
    out->transfers = put_set(w, w->transfers, node, &seen, 0);
    out->gives = put_set(w, w->gave, node, &seen, AN_SURE);
    out->exacts = an->fexacts.n;
    for (uint32_t i = 0; i < w->xout.n; i++) {
        const uint32_t *x = w->xs.at + w->xout.at + 3 * i;
        if (w->objs.at[x[0]].kind == AN_K_MADE) continue;
        AN_PUSH(an->fexacts, node[x[0]]); AN_PUSH(an->fexacts, x[1]); AN_PUSH(an->fexacts, x[2] == AN_EMPTY_REF ? AN_EMPTY_REF : an_mk(node[an_obj_of(x[2])], x[2] & AN_CONST));
    }
    out->nexacts = (an->fexacts.n - out->exacts) / 3;
    out->lefts = an->flefts.n; out->nlefts = w->left.n;
    for (uint32_t i = 0; i < w->left.n; i++) {
        const an_share *sh = &w->shares.at[w->left.at[i]];
        an_left l = { put_set(w, sh->roots, node, &seen, AN_SURE), (sh->flags & AN_SH_FROZEN) | (an_share_sure(w, w->left.at[i]) ? AN_SH_SURE : 0), sh->line, sh->site,
                      sh->origin, UINT32_MAX };
        if (sh->handle && sh->handle != UINT32_MAX) l.handle = node[sh->handle];
        AN_PUSH(an->flefts, l);
    }
    if (out->nlefts) qsort(an->flefts.at + out->lefts, out->nlefts, sizeof(an_left), left_cmp);
    out->runs = an->fruns.n; out->nruns = w->runs.n;
    for (uint32_t r = 0; r < w->runs.n; r++) {
        an_run run = w->runs.at[r];
        uint32_t args = an->fsets.n;
        for (uint32_t i = 0; i < run.nargs; i++) { an_set s = put_set(w, w->runargs.at[run.args + i], node, &seen, 0); AN_PUSH(an->fsets, s); }
        run.fn = put_set(w, run.fn, node, &seen, 0);
        run.args = args;
        uint32_t first = an->fedges.n;
        for (uint32_t j = run.stores; j; j = w->runstores.at[j - 1].edge.next) {
            an_edge e = w->runstores.at[j - 1].edge;
            e.obj = node[e.obj];
            e.next = 0;
            e.to = put_set(w, e.to, node, &seen, 0);
            AN_PUSH(an->fedges, e);
        }
        run.stores = first;
        if (run.nstores > 1) qsort(an->fedges.at + first, run.nstores, sizeof(an_edge), store_cmp);
        for (uint32_t j = an->fruns.n; run.nstores && j > out->runs && an->fruns.n - j < 8; j--) {
            const an_run *prior = &an->fruns.at[j - 1];
            if (prior->nstores != run.nstores) continue;
            uint32_t k = 0;
            for (; k < run.nstores; k++) {
                const an_edge *x = &an->fedges.at[first + k], *y = &an->fedges.at[prior->stores + k];
                if (store_cmp(x, y) || x->flags != y->flags || x->to.at != y->to.at || x->to.n != y->to.n) break;
            }
            if (k == run.nstores) { run.stores = prior->stores; an->fedges.n = first; break; }
        }
        AN_PUSH(an->fruns, run);
    }
    if (out->nruns) qsort(an->fruns.at + out->runs, out->nruns, sizeof(an_run), run_cmp);
    out->needs = an->fneeds.n; out->nneeds = w->needs.n;
    for (uint32_t i = 0; i < w->needs.n; i++) {
        an_need need = w->needs.at[i];
        need.p = node[need.p]; need.w = node[need.w]; need.args = an->fsets.n;
        for (uint32_t k = 0; k < need.nargs; k++) { an_set s = put_set(w, w->needargs.at[w->needs.at[i].args + k], node, &seen, 0); AN_PUSH(an->fsets, s); }
        AN_PUSH(an->fneeds, need);
    }
    if (out->nneeds) qsort(an->fneeds.at + out->needs, out->nneeds, sizeof(an_need), need_cmp);
    for (uint32_t i = 0; i < w->work.n; i++) w->objs.at[w->work.at[i]].flags &= (uint8_t)~AN_F_KEEP;
    w->work.n = 0;
    free(node); free(seen.slot);
}

static an_set old_set(an_walk *w, an_set s, const uint32_t *obj) {
    uint32_t mark = w->tmp.n;
    for (uint32_t i = 0; i < s.n; i++) {
        an_ref r = w->an->frefs.at[s.at + i];
        AN_PUSH(w->tmp, an_mk(obj[an_obj_of(r)], r & AN_MARKS));
    }
    return an_seal(w, mark);
}

static void old_run(an_walk *w, const an_run *run, const uint32_t *obj) {
    const struct tc_an *an = w->an;
    an_run *mine = NULL;
    for (uint32_t i = 0; i < w->runs.n && !mine; i++)
        if (w->runs.at[i].site == run->site && w->runs.at[i].origin == run->origin && w->runs.at[i].nargs == run->nargs && w->runs.at[i].owner == run->owner)
            mine = &w->runs.at[i];
    if (!mine) {
        an_run fresh = { run->site, run->origin, { 0, 0 }, w->runargs.n, run->nargs, run->nres, run->type, run->mask, run->owner, run->several, run->unseen, run->path, run->resume, run->repeated, 0, 0 };
        for (uint32_t i = 0; i < run->nargs; i++) AN_PUSH(w->runargs, ((an_set){ 0, 0 }));
        AN_PUSH(w->runs, fresh);
    }
    uint32_t at = mine ? (uint32_t)(mine - w->runs.at) : w->runs.n - 1;
    for (uint32_t j = 0; j < run->nstores; j++) {
        an_edge e = an->fedges.at[run->stores + j];
        e.obj = obj[e.obj];
        e.to = old_set(w, e.to, obj);
        an_run_store(w, &w->runs.at[at], e);
    }
    an_set fn = an_union(w, w->runs.at[at].fn, old_set(w, run->fn, obj));
    w->runs.at[at].fn = fn; w->runs.at[at].mask |= run->mask; w->runs.at[at].several |= run->several; w->runs.at[at].repeated |= run->repeated; w->runs.at[at].unseen &= run->unseen;
    for (uint32_t i = 0; i < run->nargs; i++) {
        an_set arg = an_union(w, w->runargs.at[w->runs.at[at].args + i], old_set(w, an->fsets.at[run->args + i], obj));
        w->runargs.at[w->runs.at[at].args + i] = arg;
    }
}

void an_facts_join(an_walk *w, const an_facts *old) {
    const struct tc_an *an = w->an;
    uint32_t *obj = malloc(sizeof *obj * (old->nnodes + 1));
    if (!obj) abort();
    for (uint32_t i = 0; i < old->nnodes; i++) {
        an_obj n = *an_fact_node(an, old, i);
        int32_t a = n.kind == AN_K_PART || n.kind == AN_K_REST ? (int32_t)obj[n.a] : n.a;
        obj[i] = n.kind == AN_K_UNKNOWN ? 0 : n.kind == AN_K_REST ? an_rest(w, (uint32_t)a, n.fn, (uint32_t)n.b) : an_object(w, n.kind, a, n.b, n.idx);
        if ((n.kind != AN_K_MADE && n.kind != AN_K_GIVEN) || obj[i] == w->fold) continue;
        w->objs.at[obj[i]].flags |= n.flags & (uint8_t)~AN_F_MANY;
        if (n.flags & AN_F_MANY) an_more_set(w, obj[i], AN_M_SEVERAL);
        if (n.kind == AN_K_MADE) w->objs.at[obj[i]].fn = n.fn;
    }
    for (uint32_t i = 0; i < old->nedges; i++) {
        const an_edge *e = &an->fedges.at[old->edges + i];
        if (e->flags & AN_E_NONE) { an_none(w, obj[e->obj], e->part); continue; }
        an_hold(w, obj[e->obj], e->part, old_set(w, e->to, obj), e->flags);
    }
    for (uint32_t k = 0; k < old->nresults; k++) {
        while (w->results.n <= k) AN_PUSH(w->results, ((an_set){ 0, 0 }));
        an_set all = an_union(w, w->results.at[k], old_set(w, an->fsets.at[old->results + k], obj));
        w->results.at[k] = all;
    }
    an_set writes = an_union(w, w->writes, old_set(w, old->writes, obj));
    w->writes = writes;
    writes = an_union(w, w->swrites, old_set(w, old->swrites, obj));
    w->swrites = writes;
    writes = an_union(w, w->owrites, old_set(w, old->owrites, obj));
    w->owrites = writes;
    writes = an_union(w, w->okeeps, old_set(w, old->okeeps, obj));
    w->okeeps = writes;
    writes = an_union(w, w->gave, old_set(w, old->gives, obj));
    w->gave = writes;
    an_transfer(w, old_set(w, old->transfers, obj));
    w->local_flow = an_union(w, w->local_flow, old_set(w, old->local_flow, obj));
    for (uint32_t i = 0; i < old->nlefts; i++) {
        const an_left *l = &an->flefts.at[old->lefts + i];
        an_share_keep(w, l->site, l->origin, old_set(w, l->roots, obj), l->line, l->flags, l->handle != UINT32_MAX ? an_one(w, an_mk(obj[l->handle], 0)) : (an_set){ 0, 0 });
    }
    for (uint32_t i = 0; i < old->nruns; i++) old_run(w, &an->fruns.at[old->runs + i], obj);
    for (uint32_t i = 0; i < old->nretention; i++) {
        an_retention e = an->fretention.at[old->retention + i];
        e.objects = old_set(w, e.objects, obj); e.protected = old_set(w, e.protected, obj); e.targets = old_set(w, e.targets, obj);
        e.guard = old_set(w, e.guard, obj); e.access = old_set(w, e.access, obj);
        uint32_t args = e.args; e.args = w->retention_args.n;
        for (uint32_t k = 0; k < e.nargs; k++) { an_set v = old_set(w, an->fsets.at[args + k], obj); AN_PUSH(w->retention_args, v); }
        an_retention_event(w, e);
    }
    for (uint32_t i = 0; i < old->nneeds; i++) {
        an_need n = an->fneeds.at[old->needs + i];
        uint32_t args = an_room(w, (int)n.nargs);
        for (uint32_t k = 0; k < n.nargs; k++) { an_set s = old_set(w, an->fsets.at[n.args + k], obj); w->sets.at[args + k] = s; }
        an_need_add(w, n.kind, obj[n.p], obj[n.w], args, n.nargs, n.mask);
        w->sets.n = args;
    }
    w->flags |= old->flags & (AN_FACT_UNKNOWN | AN_FACT_BREAKS | AN_FACT_GIVES | AN_FACT_HANDS | AN_FACT_ALIAS);
    free(obj);
}

static int set_same(const struct tc_an *an, an_set a, an_set b) {
    return a.n == b.n && (!a.n || !memcmp(an->frefs.at + a.at, an->frefs.at + b.at, sizeof(uint32_t) * a.n));
}

int an_facts_same(const struct tc_an *an, const an_facts *a, const an_facts *b) {
    if (a->flags != b->flags || a->nnodes != b->nnodes || a->nedges != b->nedges || a->nresults != b->nresults || a->nruns != b->nruns ||
        a->nneeds != b->nneeds || a->nlefts != b->nlefts || a->nexacts != b->nexacts || a->nretention != b->nretention ||
        (a->nexacts && memcmp(an->fexacts.at + a->exacts, an->fexacts.at + b->exacts, sizeof(uint32_t) * 3 * a->nexacts)) || !set_same(an, a->writes, b->writes) || !set_same(an, a->swrites, b->swrites) ||
        !set_same(an, a->owrites, b->owrites) || !set_same(an, a->okeeps, b->okeeps) || !set_same(an, a->gives, b->gives) ||
        !set_same(an, a->transfers, b->transfers) || !set_same(an, a->local_flow, b->local_flow) || !set_same(an, a->fresh, b->fresh)) return 0;
    for (uint32_t i = 0; i < a->nretention; i++) {
        const an_retention *x = &an->fretention.at[a->retention + i], *y = &an->fretention.at[b->retention + i];
        if (x->mode != y->mode || x->type != y->type || x->mask != y->mask || x->nargs != y->nargs || !set_same(an, x->access, y->access) || !set_same(an, x->guard, y->guard) || !set_same(an, x->objects, y->objects) || !set_same(an, x->protected, y->protected) || !set_same(an, x->targets, y->targets)) return 0;
        for (uint32_t k = 0; k < x->nargs; k++) if (!set_same(an, an->fsets.at[x->args + k], an->fsets.at[y->args + k])) return 0;
    }
    for (uint32_t i = 0; i < a->nlefts; i++) {
        const an_left *x = &an->flefts.at[a->lefts + i], *y = &an->flefts.at[b->lefts + i];
        if (x->site != y->site || x->origin != y->origin || x->flags != y->flags || x->handle != y->handle || !set_same(an, x->roots, y->roots)) return 0;
    }
    if (a->nnodes && memcmp(an->fnodes.at + a->nodes, an->fnodes.at + b->nodes, sizeof(an_obj) * a->nnodes)) return 0;
    for (uint32_t i = 0; i < a->nneeds; i++) {
        const an_need *x = &an->fneeds.at[a->needs + i], *y = &an->fneeds.at[b->needs + i];
        if (x->kind != y->kind || x->p != y->p || x->w != y->w || x->nargs != y->nargs || x->mask != y->mask) return 0;
        for (uint32_t k = 0; k < x->nargs; k++) if (!set_same(an, an->fsets.at[x->args + k], an->fsets.at[y->args + k])) return 0;
    }
    for (uint32_t i = 0; i < a->nedges; i++) {
        const an_edge *x = &an->fedges.at[a->edges + i], *y = &an->fedges.at[b->edges + i];
        if (x->obj != y->obj || x->part != y->part || x->flags != y->flags || !set_same(an, x->to, y->to)) return 0;
    }
    for (uint32_t i = 0; i < a->nresults; i++) if (!set_same(an, an->fsets.at[a->results + i], an->fsets.at[b->results + i])) return 0;
    for (uint32_t i = 0; i < a->nruns; i++) {
        const an_run *x = &an->fruns.at[a->runs + i], *y = &an->fruns.at[b->runs + i];
        if (x->nstores != y->nstores) return 0;
        for (uint32_t j = 0; j < x->nstores; j++) {
            const an_edge *p = &an->fedges.at[x->stores + j], *q = &an->fedges.at[y->stores + j];
            if (store_cmp(p, q) || p->flags != q->flags || !set_same(an, p->to, q->to)) return 0;
        }
        if (x->site != y->site || x->origin != y->origin || x->nargs != y->nargs || x->mask != y->mask || x->nres != y->nres || x->owner != y->owner || x->several != y->several ||
            x->unseen != y->unseen || x->repeated != y->repeated ||
            !set_same(an, x->fn, y->fn)) return 0;
        for (uint32_t k = 0; k < x->nargs; k++) if (!set_same(an, an->fsets.at[x->args + k], an->fsets.at[y->args + k])) return 0;
    }
    return 1;
}
