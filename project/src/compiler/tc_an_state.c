#include "tc_an_in.h"

void *an_grow(void *at, uint32_t *cap, uint32_t need, size_t size) {
    uint32_t c = *cap ? *cap : 64;
    while (c < need) c *= 2;
    void *n = realloc(at, size * (size_t)c);
    if (!n) abort();
    *cap = c;
    return n;
}

static void radix(an_walk *w, uint32_t *r, uint32_t n) {
    AN_ROOM(w->sorted, n);
    uint32_t *a = r, *b = w->sorted.at;
    for (int shift = 0; shift < 32; shift += 8) {
        uint32_t count[257] = { 0 };
        for (uint32_t i = 0; i < n; i++) count[((a[i] >> shift) & 255) + 1]++;
        if (count[((a[0] >> shift) & 255) + 1] == n) continue;
        for (int k = 0; k < 256; k++) count[k + 1] += count[k];
        for (uint32_t i = 0; i < n; i++) b[count[(a[i] >> shift) & 255]++] = a[i];
        uint32_t *t = a; a = b; b = t;
    }
    if (a != r) memcpy(r, a, sizeof *r * n);
}

static uint32_t unique(an_walk *w, uint32_t *r, uint32_t n) {
    uint32_t k = 0;
    if (++w->onceepoch == 0) { memset(w->once, 0, sizeof *w->once * w->oncecap); w->onceepoch = 1; }
    for (uint32_t i = 0; i < n; i++) {
        uint32_t x = r[i];
        if (x >= w->oncecap) {
            uint32_t cap = w->oncecap;
            w->once = an_grow(w->once, &cap, x + 1, sizeof *w->once);
            memset(w->once + w->oncecap, 0, sizeof *w->once * (cap - w->oncecap));
            w->oncecap = cap;
        }
        if (w->once[x] != w->onceepoch) { w->once[x] = w->onceepoch; r[k++] = x; }
    }
    return k;
}

an_set an_seal(an_walk *w, uint32_t mark) {
    uint32_t n = w->tmp.n - mark, *r = w->tmp.at + mark, k = 0;
    int ordered = 1;
    for (uint32_t i = 1; i < n && ordered; i++) ordered = r[i - 1] <= r[i];
    if (!ordered && n > 24) n = unique(w, r, n);
    if (!ordered && n > 48) radix(w, r, n);
    else if (!ordered) for (uint32_t i = 1; i < n; i++) {
        uint32_t x = r[i], j = i;
        for (; j > 0 && r[j - 1] > x; j--) r[j] = r[j - 1];
        r[j] = x;
    }
    for (uint32_t i = 0; i < n; i++) if (!k || r[k - 1] != r[i]) r[k++] = r[i];
    w->tmp.n = mark;
    if (!k) return (an_set){ 0, 0 };
    AN_ROOM(w->refs, k);
    an_set s = { w->refs.n, k };
    memcpy(w->refs.at + s.at, w->tmp.at + mark, sizeof(uint32_t) * k);
    w->refs.n += k;
    return s;
}

an_set an_one(an_walk *w, an_ref r) {
    AN_PUSH(w->refs, r);
    return (an_set){ w->refs.n - 1, 1 };
}

an_set an_union(an_walk *w, an_set a, an_set b) {
    if (!b.n || (a.at == b.at && a.n == b.n)) return a;
    if (!a.n) return b;
    if (a.n == b.n && !memcmp(w->refs.at + a.at, w->refs.at + b.at, sizeof(an_ref) * a.n)) return a;
    AN_ROOM(w->refs, a.n + b.n);
    const uint32_t *x = w->refs.at + a.at, *y = w->refs.at + b.at;
    uint32_t *out = w->refs.at + w->refs.n, i = 0, j = 0, k = 0;
    while (i < a.n && j < b.n) {
        if (x[i] < y[j]) out[k++] = x[i++];
        else if (x[i] > y[j]) out[k++] = y[j++];
        else { out[k++] = x[i++]; j++; }
    }
    while (i < a.n) out[k++] = x[i++];
    while (j < b.n) out[k++] = y[j++];
    if (k == a.n) return a;
    if (k == b.n) return b;
    an_set s = { w->refs.n, k };
    w->refs.n += k;
    return s;
}

an_set an_marked(an_walk *w, an_set s, uint32_t add, uint32_t drop) {
    uint32_t same = 1;
    for (uint32_t i = 0; i < s.n && same; i++) {
        uint32_t r = w->refs.at[s.at + i];
        same = ((r | add) & ~drop) == r;
    }
    if (same) return s;
    uint32_t mark = w->tmp.n;
    for (uint32_t i = 0; i < s.n; i++) AN_PUSH(w->tmp, (w->refs.at[s.at + i] | add) & ~drop);
    return an_seal(w, mark);
}

an_set an_placed(an_walk *w, an_set s) {
    uint32_t mark = w->tmp.n;
    for (uint32_t i = 0; i < s.n; i++) {
        an_ref r = w->refs.at[s.at + i];
        AN_PUSH(w->tmp, r & AN_DIRECT ? (r & ~(uint32_t)AN_DIRECT) | AN_KEPT : r);
    }
    return an_seal(w, mark);
}

an_set an_without(an_walk *w, an_set s, uint32_t mark) {
    uint32_t at = w->tmp.n;
    for (uint32_t i = 0; i < s.n; i++) if (!(w->refs.at[s.at + i] & mark)) AN_PUSH(w->tmp, w->refs.at[s.at + i]);
    if (w->tmp.n - at == s.n) { w->tmp.n = at; return s; }
    return an_seal(w, at);
}

int an_subset(const an_walk *w, an_set a, an_set b) {
    if (a.n > b.n) return 0;
    if (a.n == b.n) return !a.n || a.at == b.at || !memcmp(w->refs.at + a.at, w->refs.at + b.at, sizeof(an_ref) * a.n);
    const uint32_t *x = w->refs.at + a.at, *y = w->refs.at + b.at;
    uint32_t j = 0;
    for (uint32_t i = 0; i < a.n; i++) {
        while (j < b.n && y[j] < x[i]) j++;
        if (j == b.n || y[j] != x[i]) return 0;
    }
    return 1;
}

static uint32_t mix(uint32_t a, uint32_t b, uint32_t c) {
    uint64_t h = ((uint64_t)a * 0x9E3779B97F4A7C15ull) ^ ((uint64_t)b * 0xC2B2AE3D27D4EB4Full) ^ ((uint64_t)c * 0x165667B19E3779F9ull);
    return (uint32_t)(h ^ (h >> 29) ^ (h >> 47));
}

static void objects_rehash(an_walk *w) {
    uint32_t cap = w->ocap ? w->ocap * 2 : 256;
    free(w->ohash);
    w->ohash = calloc(cap, sizeof *w->ohash);
    if (!w->ohash) abort();
    w->ocap = cap;
    for (uint32_t i = 0; i < w->objs.n; i++) {
        const an_obj *o = &w->objs.at[i];
        uint32_t first = o->kind == AN_K_REST ? (uint32_t)o->fn * 2654435761u : 0;
        uint32_t at = mix((uint32_t)o->a, (uint32_t)o->b ^ first, (uint32_t)o->kind << 8 | o->idx) & (cap - 1);
        while (w->ohash[at]) at = (at + 1) & (cap - 1);
        w->ohash[at] = i + 1;
    }
}

static uint32_t object(an_walk *w, int kind, int32_t a, int32_t b, int idx, int32_t first) {
    if (idx > 255) idx = 255;
    if ((w->objs.n + 1) * 2 > w->ocap) objects_rehash(w);
    uint32_t salt = kind == AN_K_REST ? (uint32_t)first * 2654435761u : 0;
    uint32_t at = mix((uint32_t)a, (uint32_t)b ^ salt, (uint32_t)kind << 8 | (uint32_t)idx) & (w->ocap - 1);
    for (; w->ohash[at]; at = (at + 1) & (w->ocap - 1)) {
        const an_obj *o = &w->objs.at[w->ohash[at] - 1];
        if (o->kind == kind && o->a == a && o->b == b && o->idx == idx && (kind != AN_K_REST || o->fn == first)) return w->ohash[at] - 1;
    }
    if (w->objs.n >= AN_MAX_OBJECTS && w->fold) return kind == AN_K_MADE ? w->fold : 0;
    an_obj o = { .kind = (uint8_t)kind, .idx = (uint8_t)idx, .a = a, .b = b, .fn = first };
    if (kind == AN_K_UNKNOWN || (kind == AN_K_REST && b == AN_P_ANY)) o.flags = AN_F_BLOB;
    if (kind == AN_K_PART) o.depth = (uint8_t)(w->objs.at[a].depth + 1);
    if (kind == AN_K_REST) o.depth = AN_DEPTH;
    AN_PUSH(w->objs, o);
    AN_PUSH(w->efirst, 0);
    w->ohash[at] = w->objs.n;
    w->grow++;
    uint32_t made = w->objs.n - 1;
    if (w->objs.n == AN_MAX_OBJECTS) {
        w->an->stats.folded++;
        w->flags |= AN_FACT_UNKNOWN;
        w->flags |= AN_FACT_STRICT;
        w->fold = object(w, AN_K_MADE, -1, -1, 0, -1);
        w->objs.at[w->fold].flags = AN_F_BLOB;
    }
    return made;
}

uint32_t an_object(an_walk *w, int kind, int32_t a, int32_t b, int idx) { return object(w, kind, a, b, idx, -1); }

uint32_t an_rest(an_walk *w, uint32_t root, int32_t first, uint32_t last) {
    return object(w, AN_K_REST, (int32_t)root, (int32_t)last, 0, last == AN_P_ANY ? -1 : first);
}

static int32_t first_of(const an_walk *w, uint32_t obj) {
    const an_obj *o = &w->objs.at[obj];
    if (o->kind == AN_K_REST) return o->fn;
    while (o->kind == AN_K_PART && o->depth > 1) o = &w->objs.at[o->a];
    return o->kind == AN_K_PART ? o->b : -1;
}

uint32_t an_made(an_walk *w, int site, int32_t origin, int idx, int flags) {
    uint32_t n = w->objs.n, o = an_object(w, AN_K_MADE, site, origin, idx);
    if (o == w->fold && w->fold) return o;
    if (o >= n) w->objs.at[o].flags = (uint8_t)flags;
    else if ((w->objs.at[o].flags | flags) != w->objs.at[o].flags) { w->objs.at[o].flags |= (uint8_t)flags; w->grow++; }
    return o;
}

int an_of_global(const an_walk *w, uint32_t obj) {
    for (const an_obj *o = &w->objs.at[obj];; o = &w->objs.at[o->a]) {
        if (o->kind == AN_K_REST || (o->kind == AN_K_PART && o->b == AN_P_OWNED)) return 0;
        if (o->kind != AN_K_PART) return o->kind == AN_K_GLOBAL;
    }
}

uint32_t an_root(const an_walk *w, uint32_t obj) {
    const an_obj *o = &w->objs.at[obj];
    while (o->kind == AN_K_PART || o->kind == AN_K_REST) { obj = (uint32_t)o->a; o = &w->objs.at[obj]; }
    return obj;
}

uint32_t an_part(an_walk *w, uint32_t obj, uint32_t part) {
    const an_obj *o = &w->objs.at[obj];
    if (o->flags & AN_F_BLOB) return obj;
    if (o->depth >= AN_DEPTH || part == AN_P_FIELDS) {
        if (part != AN_P_FIELDS) w->an->stats.deep++;
        return an_rest(w, an_root(w, obj), first_of(w, obj), part == AN_P_FIELDS ? AN_P_ANY : part);
    }
    uint32_t made = an_object(w, AN_K_PART, (int32_t)obj, (int32_t)part, 0);
    for (uint32_t i = 0; i + 1 < w->aliases.n; i += 2)
        if (w->aliases.at[i] == made) return w->aliases.at[i + 1];
    return made;
}

static void edges_rehash(an_walk *w) {
    uint32_t cap = w->ecap ? w->ecap * 2 : 256;
    free(w->ehash);
    w->ehash = calloc(cap, sizeof *w->ehash);
    if (!w->ehash) abort();
    w->ecap = cap;
    for (uint32_t i = 0; i < w->edges.n; i++) {
        uint32_t at = mix(w->edges.at[i].obj, w->edges.at[i].part, 7) & (cap - 1);
        while (w->ehash[at]) at = (at + 1) & (cap - 1);
        w->ehash[at] = i + 1;
    }
}

static uint32_t edge_slot(const an_walk *w, uint32_t obj, uint32_t part) {
    uint32_t at = mix(obj, part, 7) & (w->ecap - 1);
    for (; w->ehash[at]; at = (at + 1) & (w->ecap - 1)) {
        const an_edge *e = &w->edges.at[w->ehash[at] - 1];
        if (e->obj == obj && e->part == part) break;
    }
    return at;
}

const an_edge *an_edge_of(const an_walk *w, uint32_t obj, uint32_t part) {
    if (!w->ecap) return NULL;
    uint32_t at = edge_slot(w, obj, part);
    return w->ehash[at] ? &w->edges.at[w->ehash[at] - 1] : NULL;
}

static an_set *exact_now(const an_walk *w) { return &w->cur[w->b->nslots + 1]; }

an_ref an_exact_get(const an_walk *w, uint32_t obj, uint32_t part) {
    an_set x = *exact_now(w);
    for (uint32_t i = 0; i < x.n; i++)
        if (w->xs.at[x.at + 3 * i] == obj && w->xs.at[x.at + 3 * i + 1] == part) return w->xs.at[x.at + 3 * i + 2];
    return AN_NO_REF;
}

uint8_t an_more(const an_walk *w, uint32_t obj) { return obj < w->more.n ? w->more.at[obj] : 0; }

void an_more_set(an_walk *w, uint32_t obj, uint8_t bits) {
    if (obj >= w->more.n) {
        AN_ROOM(w->more, obj + 1 - w->more.n);
        memset(w->more.at + w->more.n, 0, obj + 1 - w->more.n);
        w->more.n = obj + 1;
    }
    if ((w->more.at[obj] & bits) == bits) return;
    w->more.at[obj] |= bits;
    if (bits & AN_M_SEVERAL) w->grow++;
}

uint32_t an_param_of(const an_walk *w, uint32_t obj) { return obj < w->param_of.n ? w->param_of.at[obj] : 0; }

void an_param_mark(an_walk *w, uint32_t obj, uint32_t slot) {
    if (obj >= w->param_of.n) {
        AN_ROOM(w->param_of, obj + 1 - w->param_of.n);
        memset(w->param_of.at + w->param_of.n, 0, sizeof *w->param_of.at * (obj + 1 - w->param_of.n));
        w->param_of.n = obj + 1;
    }
    if (w->param_of.at[obj]) return;
    w->param_of.at[obj] = slot;
    w->grow++;
}

/* Code this body does not see was given `roots`: whatever they reach may have another name after it. */
void an_named_reach(an_walk *w, an_set roots) {
    an_set reach = an_reach(w, roots);
    for (uint32_t i = 0; i < reach.n; i++) an_more_set(w, an_obj_of(w->refs.at[reach.at + i]), AN_M_NAMED);
}

/* A callee's made node `node` is given the caller's object `obj` in the application running now. A
 * second node of that application with the same object means the id stands for two objects. */
void an_made_by(an_walk *w, uint32_t obj, uint32_t node) {
    if (2 * obj + 1 >= w->madeby.n) {
        uint32_t want = 2 * obj + 2;
        AN_ROOM(w->madeby, want - w->madeby.n);
        memset(w->madeby.at + w->madeby.n, 0, sizeof(uint32_t) * (want - w->madeby.n));
        w->madeby.n = want;
    }
    if (w->madeby.at[2 * obj] == w->apps && w->madeby.at[2 * obj + 1] != node) an_more_set(w, obj, AN_M_SEVERAL);
    w->madeby.at[2 * obj] = w->apps; w->madeby.at[2 * obj + 1] = node;
}

/* An object that another reference may name: every outside object, an object of unknown content, and
 * a made object once a part of some object holds it or unseen code was given it. Two such objects
 * may be one object under two names. */
static int exact_outside(const an_walk *w, uint32_t obj) {
    an_obj o = w->objs.at[obj];
    return o.kind != AN_K_MADE || (o.flags & AN_F_BLOB) || (an_more(w, obj) & AN_M_NAMED);
}

/* The current slice without the entries a store to (obj, part) may change; `add` is appended. */
static void exact_rebuild(an_walk *w, uint32_t obj, uint32_t part, int whole, an_ref add) {
    an_set x = *exact_now(w);
    uint32_t at = w->xs.n, kept = 0;
    int outside = exact_outside(w, obj), changed = 0;
    AN_ROOM(w->xs, 3 * (x.n + 1));
    for (uint32_t i = 0; i < x.n; i++) {
        uint32_t o = w->xs.at[x.at + 3 * i], p = w->xs.at[x.at + 3 * i + 1], r = w->xs.at[x.at + 3 * i + 2];
        int same = o == obj || (outside && exact_outside(w, o));
        if (same && (whole || p == part)) { changed = 1; continue; }
        w->xs.at[at + 3 * kept] = o; w->xs.at[at + 3 * kept + 1] = p; w->xs.at[at + 3 * kept + 2] = r;
        kept++;
    }
    if (add != AN_NO_REF && kept < AN_EXACT_MAX) {
        w->xs.at[at + 3 * kept] = obj; w->xs.at[at + 3 * kept + 1] = part; w->xs.at[at + 3 * kept + 2] = add;
        kept++; changed = 1;
    }
    if (!changed) return;
    w->xs.n = at + 3 * kept;
    *exact_now(w) = (an_set){ at, kept };
    w->xgen++;
}

void an_exact_set(an_walk *w, uint32_t obj, uint32_t part, an_ref r) {
    if (an_exact_get(w, obj, part) != r) exact_rebuild(w, obj, part, 0, r);
}

void an_exact_drop(an_walk *w, uint32_t obj, uint32_t part) {
    if (exact_now(w)->n) exact_rebuild(w, obj, part, part == AN_P_ANY || part == AN_P_HELD || part == AN_P_FIELDS, AN_NO_REF);
}

void an_exact_clear(an_walk *w) {
    if (!exact_now(w)->n) return;
    *exact_now(w) = (an_set){ 0, 0 };
    w->xgen++;
}

/* Code that this body does not see runs with `roots`: it may store into whatever they reach. */
void an_exact_drop_reach(an_walk *w, an_set roots) {
    an_set x = *exact_now(w);
    if (!x.n) return;
    an_set reach = an_reach(w, roots);
    uint32_t at = w->xs.n, kept = 0;
    AN_ROOM(w->xs, 3 * x.n);
    for (uint32_t i = 0; i < x.n; i++) {
        int hit = 0;
        for (uint32_t k = 0; k < reach.n && !hit; k++) hit = an_obj_of(w->refs.at[reach.at + k]) == w->xs.at[x.at + 3 * i];
        if (hit) continue;
        memcpy(w->xs.at + at + 3 * kept, w->xs.at + x.at + 3 * i, 3 * sizeof(uint32_t));
        kept++;
    }
    if (kept == x.n) return;
    w->xs.n = at + 3 * kept;
    *exact_now(w) = (an_set){ at, kept };
    w->xgen++;
}

/* An object made, or given back by a call, at a place of this body after `from` and before `to`. */
int an_made_between(const an_walk *w, uint32_t obj, int from, int to) {
    an_obj o = w->objs.at[obj];
    return (o.kind == AN_K_MADE || o.kind == AN_K_GIVEN) && o.a > from && o.a < to;
}

void an_exact_drop_made(an_walk *w, int from, int to) {
    an_set x = *exact_now(w);
    uint32_t at = w->xs.n, kept = 0;
    if (!x.n) return;
    AN_ROOM(w->xs, 3 * x.n);
    for (uint32_t i = 0; i < x.n; i++) {
        const uint32_t *e = w->xs.at + x.at + 3 * i;
        if (an_made_between(w, e[0], from, to) || (e[2] != AN_EMPTY_REF && an_made_between(w, an_obj_of(e[2]), from, to))) continue;
        memcpy(w->xs.at + at + 3 * kept, e, 3 * sizeof(uint32_t));
        kept++;
    }
    if (kept == x.n) return;
    w->xs.n = at + 3 * kept;
    *exact_now(w) = (an_set){ at, kept };
    w->xgen++;
}

/* A point where the body returns: its facts keep the entries every such point has. */
void an_exact_leave(an_walk *w) {
    w->xout = w->xout_any ? an_exact_join(w, w->xout, *exact_now(w)) : *exact_now(w);
    w->xout_any = 1;
}

/* After two paths: the entries both have. */
an_set an_exact_join(an_walk *w, an_set a, an_set b) {
    uint32_t at = w->xs.n, kept = 0;
    if (!a.n || !b.n) return (an_set){ 0, 0 };
    AN_ROOM(w->xs, 3 * a.n);
    for (uint32_t i = 0; i < a.n; i++)
        for (uint32_t k = 0; k < b.n; k++)
            if (!memcmp(w->xs.at + a.at + 3 * i, w->xs.at + b.at + 3 * k, 3 * sizeof(uint32_t))) {
                memcpy(w->xs.at + at + 3 * kept, w->xs.at + a.at + 3 * i, 3 * sizeof(uint32_t));
                kept++;
                break;
            }
    if (kept == a.n) return a;
    w->xs.n = at + 3 * kept;
    return (an_set){ at, kept };
}

/* A field of an object this body did not make is given no object. The holds table has nothing to
 * keep for it, so it is kept here, for the callers: their entry of that field is true no longer. */
void an_none(an_walk *w, uint32_t obj, uint32_t part) {
    if (w->objs.at[obj].kind == AN_K_MADE) return;
    for (uint32_t i = 0; i < w->nones.n; i += 2) if (w->nones.at[i] == obj && w->nones.at[i + 1] == part) return;
    AN_PUSH(w->nones, obj); AN_PUSH(w->nones, part);
    w->grow++;
}

void an_hold(an_walk *w, uint32_t obj, uint32_t part, an_set v, uint32_t flags) {
    if (!v.n && !flags) { an_exact_drop(w, obj, part); return; }   /* a store of no object still replaces what the part held */
    if (w->cur[w->b->nslots].n) an_exact_clear(w); else an_exact_drop(w, obj, part);
    if (v.at != w->named.at || v.n != w->named.n) {
        for (uint32_t i = 0; i < v.n; i++) an_more_set(w, an_obj_of(w->refs.at[v.at + i]), AN_M_NAMED);
        w->named = v;
    }
    if (!(flags & AN_E_SURE)) flags &= ~(uint32_t)AN_E_ADD;
    if ((w->objs.at[obj].flags & AN_F_BLOB) && part != AN_P_HELD) {
        if (part != AN_P_ANY && v.n) flags |= AN_E_STORED;
        part = AN_P_ANY;
    }
    if ((w->edges.n + 1) * 2 > w->ecap) edges_rehash(w);
    uint32_t at = edge_slot(w, obj, part);
    uint32_t index = w->ehash[at] ? w->ehash[at] - 1 : w->edges.n;
    if (v.n && (index == w->edges.n || !w->edges.at[index].to.n) && !an_part_inner(part) &&
        w->objs.at[an_root(w, obj)].kind == AN_K_INPUT) {
        AN_PUSH(w->input_edges, index);
        if (part != AN_P_HELD && an_alias_input(w->b, w->objs.at, obj)) AN_PUSH(w->writable_edges, index);
    }
    if (!w->ehash[at]) {
        an_edge e = { obj, part, v, w->efirst.at[obj], flags & ~(uint32_t)AN_E_ADD };
        AN_PUSH(w->edges, e);
        w->ehash[at] = w->efirst.at[obj] = w->edges.n;
        w->grow++;
        return;
    }
    uint32_t i = w->ehash[at] - 1;
    an_set all = an_union(w, w->edges.at[i].to, v);
    an_edge *e = &w->edges.at[i];
    uint32_t f = (e->flags | flags | (all.n != e->to.n && !(flags & AN_E_ADD) ? AN_E_CHANGED : 0)) & ~(uint32_t)AN_E_ADD;
    if (f & AN_E_CHANGED) f &= ~(uint32_t)AN_E_SURE;
    if (all.n != e->to.n || f != e->flags) w->grow++;
    e->flags = f;
    e->to = all;
}

static int field_part(uint32_t part) { return part >= AN_P_PAYLOAD && part < AN_P_ARG ? 1 : part >= AN_P_FIELD; }

enum { READ_STORED = 1, READ_LOOSE = 2, READ_PLACED = 4 };

static void read_edge(an_walk *w, const an_edge *e, uint32_t marks, int *seen) {
    int carried = e && e->part >= AN_P_COROFN && e->part < AN_P_FIELD && e->part != AN_P_FIELDS && !field_part(e->part);
    int copy = e && (w->objs.at[e->obj].flags & AN_F_COPY);
    for (uint32_t i = 0; e && i < e->to.n; i++) {
        an_ref t = w->refs.at[e->to.at + i];
        if ((marks & AN_DIRECT) || carried) { AN_PUSH(w->tmp, t | marks); continue; }
        *seen |= t & AN_DIRECT ? READ_STORED : READ_STORED | READ_LOOSE;
        if (!copy && !AN_DIRECT_THROUGH_STORAGE) *seen |= READ_PLACED;
        AN_PUSH(w->tmp2, t | marks);
    }
}

static void global_field(an_walk *w, int global, uint32_t part, uint32_t marks) {
    const tc_ops_global *g = &w->p->globals[global];
    for (int i = g->fns; i < g->fns + g->nfns; i++) {
        if (!w->p->gfns[i].fieldlen || w->an->gfnpart[i] != part) continue;
        uint32_t obj = an_made(w, -16 - i, -16, 0, AN_F_FN);
        w->objs.at[obj].fn = w->p->gfns[i].body;
        AN_PUSH(w->tmp, an_mk(obj, marks));
    }
}

static void judge(an_walk *w, uint32_t from, int seen) {
    for (uint32_t i = from; i < w->tmp2.n; i++) {
        an_ref r = w->tmp2.at[i];
        if (seen == READ_STORED) r |= AN_KEPT;
        else if (seen == (READ_STORED | READ_PLACED)) r = (r & ~(uint32_t)AN_DIRECT) | AN_KEPT;
        else if (seen & READ_STORED) r = (r & ~(uint32_t)(AN_DIRECT | AN_KEPT)) | AN_LOOSE;
        AN_PUSH(w->tmp, r);
    }
    w->tmp2.n = from;
}

static const an_edge *sure_part(const an_walk *w, an_set v, uint32_t o, uint32_t part, uint32_t marks) {
    const an_edge *e = an_edge_of(w, o, part);
    for (uint32_t i = 1; i < v.n; i++) if (an_obj_of(w->refs.at[v.at + i]) != o) return NULL;
    if (!e || !(e->flags & AN_E_SURE) || e->to.n != 1 || (marks & AN_DIRECT) || (w->refs.at[e->to.at] & AN_DIRECT) || w->objs.at[o].kind != AN_K_MADE) return NULL;
    return an_edge_of(w, o, AN_P_ANY) || an_edge_of(w, o, AN_P_HELD) ? NULL : e;
}

/* The part read from the exact map: all of `v` is one object, not reached through a parameter
 * without `mut`, with no content of unknown code. */
static an_ref exact_part(const an_walk *w, an_set v, uint32_t part) {
    uint32_t o = an_obj_of(w->refs.at[v.at]), marks = 0;
    for (uint32_t i = 0; i < v.n; i++) {
        if (an_obj_of(w->refs.at[v.at + i]) != o) return AN_NO_REF;
        marks |= w->refs.at[v.at + i] & AN_MARKS;
    }
    if (w->blind) return AN_NO_REF;
    an_ref x = an_exact_get(w, o, part);
    if (x == AN_NO_REF || (marks & AN_DIRECT) || an_edge_of(w, o, AN_P_ANY) || an_edge_of(w, o, AN_P_HELD)) return AN_NO_REF;
    return x == AN_EMPTY_REF ? x : x | marks;
}

an_set an_read(an_walk *w, an_set v, uint32_t part) {
    if (part == AN_P_SELF || !v.n) return v;
    uint32_t mark = w->tmp.n, mark2 = w->tmp2.n;
    if (part != AN_P_FIELDS && part != AN_P_ANY && w->cur[w->b->nslots + 1].n) {
        an_ref x = exact_part(w, v, part);
        if (x == AN_EMPTY_REF) return (an_set){ 0, 0 };
        if (x != AN_NO_REF) return an_one(w, x);
    }
    if (part != AN_P_FIELDS && part != AN_P_ANY) {
        const an_edge *e = sure_part(w, v, an_obj_of(w->refs.at[v.at]), part, w->refs.at[v.at] & AN_MARKS);
        if (e) return an_one(w, w->refs.at[e->to.at] | (w->refs.at[v.at] & AN_MARKS));
    }
    for (uint32_t i = 0; i < v.n; i++) {
        an_ref h = w->refs.at[v.at + i];
        uint32_t o = an_obj_of(h), marks = h & (part == AN_P_OWNED ? AN_MARKS & ~(uint32_t)AN_CONST : AN_MARKS);
        an_obj ob = w->objs.at[o];
        int blob = ob.flags & AN_F_BLOB, outside = ob.kind != AN_K_MADE, seen = 0;
        if (blob || outside) {
            an_ref own = an_mk(blob ? o : an_part(w, o, part), marks);
            if (marks & AN_DIRECT) AN_PUSH(w->tmp, own); else { AN_PUSH(w->tmp2, own); seen |= READ_LOOSE; }
        }
        if (ob.kind == AN_K_GLOBAL) global_field(w, (int)ob.a, part, marks);
        if (part == AN_P_FIELDS && !blob) {
            for (uint32_t k = w->efirst.at[o]; k; k = w->edges.at[k - 1].next)
                if (field_part(w->edges.at[k - 1].part) || w->edges.at[k - 1].part == AN_P_ANY) read_edge(w, &w->edges.at[k - 1], marks, &seen);
        } else {
            if (!blob) read_edge(w, an_edge_of(w, o, part), marks, &seen);
            read_edge(w, an_edge_of(w, o, AN_P_ANY), marks, &seen);
        }
        judge(w, mark2, seen);
        const an_edge *held = part < AN_P_HELD || part == AN_P_FIELDS || (part >= AN_P_PAYLOAD && part < AN_P_ARG) || part >= AN_P_FIELD ? an_edge_of(w, o, AN_P_HELD) : NULL;
        if (held && held->to.n) {
            an_set all = an_reach(w, held->to);
            for (uint32_t k = 0; k < all.n; k++) AN_PUSH(w->tmp, (w->refs.at[all.at + k] & ~(uint32_t)(AN_MARKS & ~AN_CONST)) | (marks & AN_CONST) | AN_LOOSE);
        }
    }
    return an_seal(w, mark);
}

enum { READ_SLOTS = 128, FAR_SLOTS = 32 };
typedef struct an_read_cache {
    an_set from, result;
    uint32_t part, stamp;
    int blind;
} an_read_cache;

static an_set mapped_read(an_walk *w, an_set v, uint32_t part) {
    if (v.n < 2 || an_obj_of(w->refs.at[v.at]) == an_obj_of(w->refs.at[v.at + v.n - 1])) return an_read(w, v, part);
    if (!w->mapped_reads) {
        w->mapped_reads = calloc(READ_SLOTS, sizeof *w->mapped_reads);
        if (!w->mapped_reads) abort();
    }
    uint32_t slot = mix(part, w->refs.at[v.at], w->refs.at[v.at + v.n - 1] ^ v.n) % READ_SLOTS;
    an_read_cache *q = &w->mapped_reads[slot];
    uint32_t stamp = an_stamp(w);
    if (q->stamp == stamp && q->part == part && q->blind == w->blind && q->from.n == v.n &&
        !memcmp(w->refs.at + q->from.at, w->refs.at + v.at, v.n * sizeof(an_ref))) return q->result;
    an_set result = an_read(w, v, part);
    if (stamp == an_stamp(w)) *q = (an_read_cache){ v, result, part, stamp, w->blind };
    return result;
}

an_set an_read_value(an_walk *w, an_set v, uint32_t part) {
    an_set out = mapped_read(w, v, part);
    if (out.n) return out;
    for (uint32_t i = 0; i < v.n; i++)
        if (w->refs.at[v.at + i] & AN_CONST) return an_one(w, an_mk(an_made(w, INT32_MIN, INT32_MIN, 0, AN_F_NONE), AN_CONST));
    return out;
}

static void visit(an_walk *w, an_ref r) {
    if (r >= w->seencap) {
        uint32_t cap = w->seencap;
        w->seen = an_grow(w->seen, &cap, r + 1, sizeof *w->seen);
        memset(w->seen + w->seencap, 0, sizeof *w->seen * (cap - w->seencap));
        w->seencap = cap;
    }
    if (w->seen[r] == w->epoch) return;
    w->seen[r] = w->epoch;
    AN_PUSH(w->work, r);
}

static int stopped(const an_walk *w, an_set stops, uint32_t obj) {
    for (uint32_t i = 0; i < stops.n; i++) if (an_obj_of(w->refs.at[stops.at + i]) == obj) return 1;
    return 0;
}

static an_set closure(an_walk *w, an_set from, int natural, int owned, an_set stops, int whole, int data) {
    uint32_t mark = w->tmp.n, base = w->work.n;
    w->epoch++;
    for (uint32_t i = 0; i < from.n; i++) visit(w, w->refs.at[from.at + i]);
    while (w->work.n > base) {
        an_ref r = w->work.at[--w->work.n];
        uint32_t o = an_obj_of(r), marks = r & AN_MARKS;
        if (whole && stopped(w, stops, o)) continue;
        AN_PUSH(w->tmp, r);
        if (natural && w->objs.at[o].kind != AN_K_MADE && !(w->objs.at[o].flags & AN_F_BLOB))
            visit(w, an_mk(an_object(w, AN_K_REST, (int32_t)an_root(w, o), AN_P_ANY, 0), marks));
        for (uint32_t k = w->efirst.at[o]; k; k = w->edges.at[k - 1].next) {
            an_set to = w->edges.at[k - 1].to;
            if (w->edges.at[k - 1].part == AN_P_OWNED && !owned) continue;
            if (data && an_part_inner(w->edges.at[k - 1].part)) continue;
            if (w->edges.at[k - 1].part == AN_P_RESULT && stops.n && stopped(w, stops, o)) continue;
            for (uint32_t i = 0; i < to.n; i++) visit(w, an_mk(an_obj_of(w->refs.at[to.at + i]), marks | (w->refs.at[to.at + i] & AN_CONST)));
        }
    }
    return an_seal(w, mark);
}

static an_set reach_cached(an_walk *w, an_set from, int natural, int owned, int data) {
    int mode = 2 + natural + 2 * owned + 4 * data;
    if (!from.n) return from;
    if (w->reach_grow != w->grow) { w->reach_queries.n = 0; w->reach_grow = w->grow; }
    for (uint32_t i = 0; i < w->reach_queries.n; i++) {
        an_reach_query q = w->reach_queries.at[i];
        if (q.data == mode && q.from.n == from.n &&
            !memcmp(w->refs.at + q.from.at, w->refs.at + from.at, from.n * sizeof(an_ref))) return q.result;
    }
    an_set result = closure(w, from, natural, owned, (an_set){ 0, 0 }, 0, data);
    if (w->reach_queries.n >= 256) w->reach_queries.n = 0;
    AN_PUSH(w->reach_queries, ((an_reach_query){ from, result, mode }));
    return result;
}

an_set an_reach(an_walk *w, an_set from) { return reach_cached(w, from, 1, 0, 0); }

an_set an_reach_all(an_walk *w, an_set from) { return reach_cached(w, from, 1, 1, 0); }

an_set an_reach_stored(an_walk *w, an_set from) { return reach_cached(w, from, 0, 0, 0); }

an_set an_reach_data(an_walk *w, an_set from) { return reach_cached(w, from, 0, 0, 1); }

an_set an_reach_but(an_walk *w, an_set from, an_set stops, int how) { return closure(w, from, how & AN_BUT_REST, 0, stops, how & AN_BUT_WHOLE, 0); }

/* The object, or an object it is a part of, has one id for several objects (the mark, or what a
 * run gave back: every run of the place gives under that one id). Which object it is, is not known. */
int an_several_above(const an_walk *w, uint32_t obj) {
    for (;;) {
        an_obj o = w->objs.at[obj];
        if ((an_more(w, obj) & AN_M_SEVERAL) || o.kind == AN_K_GIVEN) return 1;
        if (o.kind != AN_K_PART && o.kind != AN_K_REST) return 0;
        obj = (uint32_t)o.a;
    }
}

int an_one_object(const an_walk *w, uint32_t obj) {
    an_obj o = w->objs.at[obj];
    switch ((an_kind)o.kind) {
        case AN_K_INPUT: return !(an_more(w, obj) & AN_M_SEVERAL);
        case AN_K_GLOBAL: return 1;
        case AN_K_PART:
            /* a part of an id that stands for several objects, or of no known object, is not one object */
            return (o.b == AN_P_RESULT || o.b == AN_P_OWNED || o.b == AN_P_COROFN || (o.b >= AN_P_PAYLOAD && o.b < AN_P_ARG) || o.b >= AN_P_CAPTURE) &&
                   !an_several_above(w, (uint32_t)o.a);
        case AN_K_MADE:
            return !(o.flags & (AN_F_BLOB | AN_F_NONE)) && o.b != AN_ORIGIN_GROUP && (!w->fold || obj != w->fold) && !(an_more(w, obj) & AN_M_SEVERAL);
        case AN_K_UNKNOWN: case AN_K_REST: case AN_K_GIVEN: return 0;
    }
    return 0;
}

int an_many(const an_walk *w, an_ref r) {
    an_obj o = w->objs.at[an_obj_of(r)];
    return (r & (AN_KEPT | AN_LOOSE)) && o.kind == AN_K_MADE && (o.a < 0 || o.a >= w->b->nops || (w->opf.at[o.a] & AN_OP_LOOP));
}

an_set an_sure_of(an_walk *w, an_set v) {
    for (uint32_t i = 0; i < v.n; i++) if (an_obj_of(w->refs.at[v.at + i]) != an_obj_of(w->refs.at[v.at]) || (w->refs.at[v.at + i] & (AN_KEPT | AN_LOOSE))) return (an_set){ 0, 0 };
    return v.n && an_one_object(w, an_obj_of(w->refs.at[v.at])) ? an_one(w, an_mk(an_obj_of(w->refs.at[v.at]), AN_SURE)) : (an_set){ 0, 0 };
}

an_set an_reach_sure(an_walk *w, an_set from) { return an_reach_sure_but(w, from, (an_set){ 0, 0 }); }

/* What `from` certainly reaches as data: the captures of a function value are not followed, as
 * holding a function value runs nothing (spec 3.7). */
an_set an_reach_sure_data(an_walk *w, an_set from) {
    uint32_t mark = w->tmp.n, base = w->work.n;
    w->epoch++;
    for (uint32_t i = 0; i < from.n; i++) if (w->refs.at[from.at + i] & AN_SURE) visit(w, an_mk(an_obj_of(w->refs.at[from.at + i]), 0));
    while (w->work.n > base) {
        an_ref r = w->work.at[--w->work.n];
        AN_PUSH(w->tmp, r);
        for (uint32_t k = w->efirst.at[an_obj_of(r)]; k; k = w->edges.at[k - 1].next) {
            an_edge e = w->edges.at[k - 1];
            if (!(e.flags & AN_E_SURE) || e.part == AN_P_OWNED || (e.part >= AN_P_CAPTURE && e.part < AN_P_FIELD) ||
                (e.to.n != 1 && e.part != AN_P_ELEMENT)) continue;
            for (uint32_t t = 0; t < e.to.n; t++)
                if (an_one_object(w, an_obj_of(w->refs.at[e.to.at + t]))) visit(w, an_mk(an_obj_of(w->refs.at[e.to.at + t]), 0));
        }
    }
    return an_seal(w, mark);
}

an_set an_reach_sure_but(an_walk *w, an_set from, an_set stops) {
    uint32_t mark = w->tmp.n, base = w->work.n;
    w->epoch++;
    for (uint32_t i = 0; i < stops.n; i++) visit(w, an_mk(an_obj_of(w->refs.at[stops.at + i]), 0));
    w->work.n = base;
    for (uint32_t i = 0; i < from.n; i++) if (w->refs.at[from.at + i] & AN_SURE) visit(w, an_mk(an_obj_of(w->refs.at[from.at + i]), 0));
    while (w->work.n > base) {
        an_ref r = w->work.at[--w->work.n];
        AN_PUSH(w->tmp, r);
        for (uint32_t k = w->efirst.at[an_obj_of(r)]; k; k = w->edges.at[k - 1].next) {
            an_edge e = w->edges.at[k - 1];
            if (!(e.flags & AN_E_SURE) || e.part == AN_P_OWNED || (e.to.n != 1 && e.part != AN_P_ELEMENT)) continue;
            for (uint32_t t = 0; t < e.to.n; t++)
                if (an_one_object(w, an_obj_of(w->refs.at[e.to.at + t]))) visit(w, an_mk(an_obj_of(w->refs.at[e.to.at + t]), 0));
        }
    }
    return an_seal(w, mark);
}

static void held(an_walk *w, an_ref r, uint32_t part) {
    uint32_t o = an_obj_of(r), marks = r & AN_MARKS, kept = w->objs.at[o].flags & AN_F_COPY ? AN_CONST | AN_DIRECT | AN_KEPT : AN_CONST;
    for (uint32_t k = w->efirst.at[o]; k; k = w->edges.at[k - 1].next) {
        an_set to = w->edges.at[k - 1].to;
        if (part != AN_P_ANY && w->edges.at[k - 1].part != part && w->edges.at[k - 1].part != AN_P_ANY) continue;
        for (uint32_t t = 0; t < to.n; t++) AN_PUSH(w->tmp, an_mk(an_obj_of(w->refs.at[to.at + t]), marks | (w->refs.at[to.at + t] & kept)));
    }
}

static void below(an_walk *w, an_ref r, int steps) {
    an_obj o = w->objs.at[an_obj_of(r)];
    uint32_t marks = steps && !(r & AN_DIRECT) ? (r & AN_CONST) | AN_LOOSE : r & AN_MARKS;
    if (o.kind == AN_K_MADE) return;
    if (o.flags & AN_F_BLOB) { AN_PUSH(w->tmp2, an_mk(an_obj_of(r), marks)); return; }
    uint32_t root = an_root(w, an_obj_of(r));
    AN_PUSH(w->work, an_mk(steps ? root : an_obj_of(r), marks));
    if (o.depth < steps) AN_PUSH(w->tmp2, an_mk(an_object(w, AN_K_REST, (int32_t)root, AN_P_ANY, 0), marks));
}

static an_far compute_far(an_walk *w, an_set from, int32_t first) {
    an_set layer = from;
    uint32_t coarse = w->tmp2.n, roots = w->work.n;
    an_far sets = { { 0, 0 }, { 0, 0 }, { 0, 0 }, { 0, 0 } };
    for (int steps = 0; steps < AN_DEPTH && layer.n; steps++) {
        uint32_t mark = w->tmp.n;
        for (uint32_t i = 0; i < layer.n; i++) {
            below(w, w->refs.at[layer.at + i], steps);
            held(w, w->refs.at[layer.at + i], steps || first < 0 ? AN_P_ANY : (uint32_t)first);
        }
        layer = an_seal(w, mark);
        if (!steps) {
            for (uint32_t i = roots; i < w->work.n; i++) AN_PUSH(w->tmp, w->work.at[i]);
            w->work.n = roots;
            sets.nearby = an_seal(w, mark);
        }
    }
    uint32_t kept = w->work.n;
    sets.held = closure(w, layer, 0, 0, (an_set){ 0, 0 }, 0, 0);
    w->work.n = kept;
    for (uint32_t i = 0; i < sets.held.n; i++) below(w, w->refs.at[sets.held.at + i], AN_DEPTH);
    uint32_t mark = w->tmp.n;
    for (uint32_t i = roots; i < w->work.n; i++) AN_PUSH(w->tmp, w->work.at[i]);
    w->work.n = roots;
    sets.roots = an_seal(w, mark);
    for (uint32_t i = coarse; i < w->tmp2.n; i++) AN_PUSH(w->tmp, w->tmp2.at[i]);
    w->tmp2.n = coarse;
    sets.coarse = an_seal(w, mark);
    return sets;
}

typedef struct an_far_query {
    an_set from;
    int32_t first;
    uint32_t grow;
    an_far result;
} an_far_query;

an_far an_far_of(an_walk *w, an_set from, int32_t first) {
    if (!from.n) return (an_far){ 0 };
    if (!w->far_queries) {
        w->far_queries = calloc(FAR_SLOTS, sizeof *w->far_queries);
        if (!w->far_queries) abort();
    }
    an_far_query *q = &w->far_queries[mix((uint32_t)first, from.n, w->refs.at[from.at]) % FAR_SLOTS];
    if (q->grow == w->grow && q->first == first && q->from.n == from.n &&
        !memcmp(w->refs.at + q->from.at, w->refs.at + from.at, from.n * sizeof(an_ref))) return q->result;
    uint32_t grow = w->grow;
    an_far result = compute_far(w, from, first);
    if (grow == w->grow) *q = (an_far_query){ from, first, grow, result };
    return result;
}

an_set an_beyond(an_walk *w, an_far sets, int32_t first, uint32_t part) {
    uint32_t mark = w->tmp.n;
    for (uint32_t i = 0; i < sets.held.n; i++) held(w, w->refs.at[sets.held.at + i], part);
    for (uint32_t i = 0; i < sets.nearby.n; i++) {
        an_ref r = w->refs.at[sets.nearby.at + i];
        int32_t own = first_of(w, an_obj_of(r));
        AN_PUSH(w->tmp, an_mk(an_rest(w, an_root(w, an_obj_of(r)), own < 0 ? first : own, part), r & AN_MARKS));
    }
    for (uint32_t i = 0; i < sets.roots.n; i++) {
        an_ref r = w->refs.at[sets.roots.at + i];
        AN_PUSH(w->tmp, an_mk(an_rest(w, an_obj_of(r), -1, part), r & AN_MARKS));
    }
    for (uint32_t i = 0; i < sets.coarse.n; i++) AN_PUSH(w->tmp, w->refs.at[sets.coarse.at + i]);
    an_set out = an_seal(w, mark);
    return part == AN_P_ANY ? an_reach(w, out) : out;
}

static uint64_t key_at(const void *base, size_t stride, uint32_t i) { return *(const uint64_t *)((const char *)base + stride * i); }

static uint32_t index_slot(const an_index *x, const void *base, size_t stride, uint32_t n, uint64_t key) {
    uint32_t at = (uint32_t)(key ^ key >> 29) & (x->cap - 1);
    while (x->slot[2 * at + 1] == x->gen && (x->slot[2 * at] >= n || key_at(base, stride, x->slot[2 * at]) != key)) at = (at + 1) & (x->cap - 1);
    return at;
}

void an_index_clear(an_index *x) {
    x->live = 0;
    if (++x->gen == 0) { if (x->cap) memset(x->slot, 0, sizeof *x->slot * 2 * x->cap); x->gen = 1; }
}

uint32_t an_index_find(const an_index *x, const void *base, size_t stride, uint32_t n, uint64_t key) {
    if (!x->cap) return UINT32_MAX;
    uint32_t at = index_slot(x, base, stride, n, key);
    return x->slot[2 * at + 1] == x->gen ? x->slot[2 * at] : UINT32_MAX;
}

void an_index_put(an_index *x, const void *base, size_t stride, uint32_t n, uint64_t key) {
    if ((x->live + 1) * 2 > x->cap) {
        uint32_t cap = 256;
        while (cap < 4 * n) cap *= 2;
        free(x->slot);
        x->slot = calloc((size_t)cap * 2, sizeof *x->slot);
        if (!x->slot) abort();
        x->cap = cap; x->live = 0;
        if (!x->gen) x->gen = 1;
        for (uint32_t i = 0; i + 1 < n; i++) an_index_put(x, base, stride, i + 1, key_at(base, stride, i));
    }
    uint32_t at = index_slot(x, base, stride, n, key);
    if (x->slot[2 * at + 1] != x->gen) x->live++;
    x->slot[2 * at] = n - 1; x->slot[2 * at + 1] = x->gen;
}

int an_slot_protected(const tc_ops *p, int body, int slot, int *pure_body) {
    for (;;) {
        const tc_ops_body *b = &p->bodies[body];
        const tc_ops_slot *s = &b->slots[slot];
        if (pure_body) *pure_body = TC_OPS_NONE;
        if (s->kind == TC_SLOT_PARAM) return !(s->flags & TC_SLOTF_MUT);
        if (s->kind == TC_SLOT_RECEIVER) {
            if (pure_body && (b->flags & TC_BODYF_PURE)) *pure_body = body;
            return (b->flags & TC_BODYF_PURE) != 0;
        }
        if (s->kind != TC_SLOT_CAPTURE || b->parent < 0 || s->outer < 0 || (b->flags & TC_BODYF_BUILDER)) return 0;
        slot = s->outer; body = b->parent;
    }
}

uint32_t an_origin(const an_walk *w, int op) { return w->an->opbase[w->body] + (uint32_t)op; }

static void slots_begin(an_walk *w) {
    const tc_ops_body *b = w->b;
    int capture = 0;
    w->cur[b->nslots] = w->cur[b->nslots + 1] = w->xout = (an_set){ 0, 0 };
    w->xout_any = 0;
    for (int s = 0; s < b->nslots; s++) {
        int kind = b->slots[s].kind;
        w->init[s] = (an_set){ 0, 0 };
        if (kind == TC_SLOT_CAPTURE && (b->flags & TC_BODYF_BUILDER))
            w->init[s] = an_one(w, an_mk(an_made(w, -1 - s, -2 - (int32_t)an_origin(w, s), 0, 0), 0));
        else if (kind == TC_SLOT_RECEIVER || kind == TC_SLOT_PARAM || kind == TC_SLOT_CAPTURE)
            w->init[s] = an_one(w, an_mk(an_object(w, AN_K_INPUT, s, 0, 0), an_slot_protected(w->p, w->body, s, NULL) ? AN_DIRECT : 0));
    }
    for (int s = 0; s < b->nslots; s++) {
        if (b->slots[s].kind != TC_SLOT_SELF) continue;
        uint32_t self = an_made(w, -1 - s, -2 - (int32_t)an_origin(w, s), 0, AN_F_FN);
        w->objs.at[self].fn = w->body;
        capture = 0;
        for (int k = 0; k < b->nslots; k++)
            if (b->slots[k].kind == TC_SLOT_CAPTURE) an_hold(w, self, AN_P_CAPTURE + (uint32_t)capture++, w->init[k], 0);
        w->init[s] = an_one(w, an_mk(self, 0));
    }
    memset(w->init + b->nslots, 0, (size_t)(w->nst - b->nslots) * sizeof *w->init);
    memcpy(w->cur, w->init, sizeof *w->cur * (size_t)w->nst);
}

static void clear_call_cache(an_walk *w) {
    free(w->access_cache); w->access_cache = NULL;
    for (int i = 0; i < AN_DEFERRED_SLOTS; i++) {
        free(w->deferred[i]);
        w->deferred[i] = NULL;
    }
}

void an_walk_begin(an_walk *w, struct tc_an *an, int body, int report) {
    const tc_ops_body *b = &an->p->bodies[body];
    w->an = an; w->p = an->p; w->b = b; w->body = body; w->report = report; w->nested = w->loops = 0;
    w->partid = an->partids[body];
    w->named = (an_set){ 0, 0 };
    clear_call_cache(w);
    w->refs.n = w->tmp.n = w->tmp2.n = w->work.n = 0;
    w->objs.n = w->efirst.n = w->edges.n = w->writable_edges.n = w->result_sources.n = 0;
    an_index_clear(&w->store_index);
    w->more.n = w->param_of.n = w->madeby.n = w->nones.n = 0; w->blind = 0; w->apps = 1;
    w->alias_separate.n = w->aliases.n = w->alias_depth = 0; w->alias_budget = NULL; w->alias_context = NULL; w->alias_check = w->alias_error = 0;
    w->stash.n = w->some_param = w->retained.n = w->retention.n = w->retention_args.n = 0;
    w->boundaries.n = 0; w->reach_queries.n = 0;
    if (w->far_queries) memset(w->far_queries, 0, FAR_SLOTS * sizeof *w->far_queries);
    if (w->mapped_reads) memset(w->mapped_reads, 0, READ_SLOTS * sizeof *w->mapped_reads);
    w->input_edges.n = 0; w->retention_access = 0;
    for (int i = 0; i < b->nslots && !w->some_param; i++)
        if (((b->slots[i].flags & TC_SLOTF_NO_WRITE) || b->slots[i].kind == TC_SLOT_RECEIVER) && an_slot_protected(an->p, body, i, NULL)) w->some_param = AN_SOME_PARAM;
    w->states.n = w->results.n = w->sets.n = w->frames.n = w->runs.n = w->runstores.n = w->runargs.n = w->needs.n = w->needargs.n = w->qargs.n = w->qruns.n = w->kept.n = w->qmemo.n = w->qkept.n = 0;
    an_memo_clear(w);
    an_index_clear(&w->qindex); an_index_clear(&w->retention_index);
    memset(w->retention_heads, 0, sizeof w->retention_heads);
    w->retention_next.n = 0;
    w->shares.n = w->left.n = 0;
    if (w->ocap) memset(w->ohash, 0, sizeof *w->ohash * w->ocap);
    if (w->ecap) memset(w->ehash, 0, sizeof *w->ehash * w->ecap);
    w->writes = w->swrites = w->owrites = w->okeeps = w->gave = w->transfers = w->local_flow = w->given = (an_set){ 0, 0 };
    w->flags = w->grow = w->fold = 0;
    w->own_handle = UINT32_MAX;
    w->dead = 0;
    w->nst = b->nslots + 2 + ((b->flags & TC_BODYF_CORO) ? b->nslots : 0);
    w->xs.n = 0; w->xgen = 0;
    w->in = AN_IN_PARENT; w->rec = -1; w->in_at = NULL; w->exits = 0; w->maybe = w->unsure = w->pushing = 0;
    w->stamped = UINT32_MAX;
    if ((uint32_t)b->nvalues > w->valcap) {
        w->val = an_grow(w->val, &w->valcap, (uint32_t)b->nvalues, sizeof *w->val);
        w->def = realloc(w->def, sizeof *w->def * w->valcap);
        if (!w->def) abort();
    }
    if ((uint32_t)w->nst > w->slotcap) {
        w->cur = an_grow(w->cur, &w->slotcap, (uint32_t)w->nst, sizeof *w->cur);
        w->init = realloc(w->init, sizeof *w->init * w->slotcap);
        if (!w->init) abort();
    }
    if (b->nvalues) memset(w->val, 0, sizeof *w->val * (size_t)b->nvalues);
    AN_PUSH(w->refs, 0);
    an_object(w, AN_K_UNKNOWN, 0, 0, 0);
    slots_begin(w);
    an_starts_begin(w);
}

void an_walk_free(an_walk *w) {
    free(w->refs.at); free(w->tmp.at); free(w->tmp2.at); free(w->work.at); free(w->sorted.at); free(w->once); free(w->objs.at); free(w->efirst.at); free(w->edges.at);
    free(w->ohash); free(w->ehash); free(w->seen); free(w->val); free(w->def); free(w->cur); free(w->init);
    free(w->states.at); free(w->results.at); free(w->sets.at); free(w->frames.at); free(w->runs.at); free(w->runstores.at); free(w->store_index.slot); free(w->writable_edges.at); free(w->result_sources.at); free(w->input_edges.at); free(w->boundaries.at); free(w->runargs.at); free(w->needs.at); free(w->needargs.at); free(w->qargs.at); free(w->qruns.at); free(w->memo.at); free(w->mindex.slot); free(w->qmemo.at); free(w->qindex.slot); free(w->qkept.at); free(w->kept.at);
    clear_call_cache(w);
    free(w->mapped_reads); free(w->far_queries);
    free(w->aliases.at); free(w->alias_separate.at);
    free(w->shares.at); free(w->left.at); free(w->stamp); free(w->opf.at); free(w->previous_yield.at); free(w->xs.at); free(w->more.at); free(w->param_of.at); free(w->stash.at); free(w->retained.at); free(w->retention.at); free(w->retention_args.at); free(w->retention_index.slot); free(w->retention_next.at); free(w->reach_queries.at); free(w->nones.at); free(w->madeby.at);
    memset(w, 0, sizeof *w);
}
