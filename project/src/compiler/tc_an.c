#include "tc_an_in.h"
#include "tc_star.h"

typedef struct an_graph {
    int n;
    uint32_t *first, *to;
    uint8_t *self;
    int *order, *group, ngroups;
} an_graph;

static void prepare(tc_an *an) {
    const tc_ops *p = an->p;
    int n = p->nbodies;
    uint32_t base = 0;
    uint8_t *copied = calloc((size_t)n + 1, 1);
    an->facts = calloc((size_t)n + 1, sizeof *an->facts);
    an->opbase = malloc(sizeof *an->opbase * ((size_t)n + 1));
    an->judged = malloc((size_t)n + 1);
    an->partids = calloc((size_t)n + 1, sizeof *an->partids);
    an->constrained = calloc((size_t)n + 1, 1);
    an->writers = calloc(((size_t)p->ntypes + 1) * 2, 1);
    an->writers_next = an->writers + p->ntypes + 1;
    an->tseen = calloc(((size_t)p->ntypes + 1) * 2, sizeof *an->tseen);
    for (int i = 0; i < n; i++) base += (uint32_t)p->bodies[i].nops + (uint32_t)p->bodies[i].nslots + 1;
    an->wrote = calloc((size_t)base * 2 + 2, sizeof *an->wrote);
    base = 0;
    if (!copied || !an->facts || !an->opbase || !an->judged || !an->partids || !an->constrained || !an->writers || !an->tseen) abort();
    for (int i = 0; i < n; i++) {
        const tc_ops_body *b = &p->bodies[i];
        an->opbase[i] = base;
        base += (uint32_t)b->nops + (uint32_t)b->nslots + 1;
        if (b->origin >= 0) copied[b->origin] = 1;
        for (int k = 0; k < b->nops; k++) if (b->ops[k].kind == TC_OP_CALL && b->ops[k].part == TC_TARGET_OPERATOR) an->constrained[i] = 1;
        an->partids[i] = tc_arena_alloc(&an->arena, sizeof(int32_t) * ((size_t)b->nnames + 1));
        for (int k = 0; k < b->nnames; k++) an->partids[i][k] = (int32_t)an_intern(an, b->names[k].s, b->names[k].len);
    }
    an->gfnpart = tc_arena_alloc(&an->arena, sizeof *an->gfnpart * ((size_t)p->ngfns + 1));
    for (int i = 0; i < p->ngfns; i++)
        an->gfnpart[i] = p->gfns[i].fieldlen ? AN_P_FIELD + an_intern(an, p->gfns[i].field, p->gfns[i].fieldlen) : AN_P_ANY;
    an->pubfirst = tc_arena_alloc(&an->arena, sizeof *an->pubfirst * ((size_t)p->nglobals + 2));
    memset(an->pubfirst, 0, sizeof *an->pubfirst * ((size_t)p->nglobals + 2));
    for (int i = 0; i < n; i++)
        for (int k = 0; k < p->bodies[i].nops; k++) if (p->bodies[i].ops[k].kind == TC_OP_PUBLISH) an->pubfirst[p->bodies[i].ops[k].ref + 1]++;
    for (int g = 0; g < p->nglobals; g++) an->pubfirst[g + 1] += an->pubfirst[g];
    an->pubs = tc_arena_alloc(&an->arena, sizeof *an->pubs * ((size_t)an->pubfirst[p->nglobals] + 1));
    uint32_t *fill = calloc((size_t)p->nglobals + 1, sizeof *fill);
    if (!fill) abort();
    for (int i = 0; i < n; i++)
        for (int k = 0; k < p->bodies[i].nops; k++)
            if (p->bodies[i].ops[k].kind == TC_OP_PUBLISH) {
                uint32_t g = p->bodies[i].ops[k].ref;
                an->pubs[an->pubfirst[g] + fill[g]++] = (uint32_t)i;
            }
    free(fill);
    an->generic = calloc((size_t)n + 1, 1);
    an->onfirst = malloc(sizeof *an->onfirst * ((size_t)n + 1));
    an->bseen = calloc((size_t)n + 1, sizeof *an->bseen);
    if (!an->generic || !an->onfirst || !an->bseen) abort();
    for (int i = 0; i < n; i++) {
        an->onfirst[i] = UINT32_MAX;
        for (int b = i; b >= 0 && !an->generic[i]; b = p->bodies[b].parent) an->generic[i] = (p->bodies[b].flags & TC_BODYF_GENERIC) != 0;
        if (p->bodies[i].mname) an_intern(an, p->bodies[i].mname, p->bodies[i].mnamelen);
    }
    an->mcount = an->nnames;
    an->mfirst = calloc((size_t)an->mcount + 2, sizeof *an->mfirst);
    an->mbodies = malloc(sizeof *an->mbodies * ((size_t)n + 1));
    if (!an->mfirst || !an->mbodies) abort();
    for (int i = 0; i < n; i++) if (p->bodies[i].mname) an->mfirst[an_intern(an, p->bodies[i].mname, p->bodies[i].mnamelen) + 1]++;
    for (uint32_t k = 0; k < an->mcount; k++) an->mfirst[k + 1] += an->mfirst[k];
    fill = calloc((size_t)an->mcount + 1, sizeof *fill);
    if (!fill) abort();
    for (int i = 0; i < n; i++)
        if (p->bodies[i].mname) {
            uint32_t id = an_intern(an, p->bodies[i].mname, p->bodies[i].mnamelen);
            an->mbodies[an->mfirst[id] + fill[id]++] = (uint32_t)i;
        }
    free(fill);
    for (int i = 0; i < n; i++) {
        int root = i;
        while (p->bodies[root].parent >= 0) root = p->bodies[root].parent;
        an->judged[i] = !((p->bodies[root].flags & TC_BODYF_GENERIC) && copied[root]);
    }
    free(copied);
}

static int targets(const tc_an *an, int body, const tc_op *o, int k) {
    int names = o->kind == TC_OP_CALL || o->kind == TC_OP_MAKEFN || o->kind == TC_OP_SPAWN || o->kind == TC_OP_OWNER;
    if (o->kind == TC_OP_GET) return !k && an->p->bodies[body].slots[o->a].kind == TC_SLOT_SELF ? body : TC_OPS_NONE;
    if (o->kind == TC_OP_GLOBAL) {
        const tc_ops_global *g = &an->p->globals[o->ref];
        if (k < g->nfns) return an->p->gfns[g->fns + k].body;
        uint32_t at = an->pubfirst[o->ref] + (uint32_t)(k - g->nfns);
        return at < an->pubfirst[o->ref + 1] ? (int)an->pubs[at] : TC_OPS_NONE;
    }
    if (!names) return TC_OPS_NONE;
    if (o->part == TC_TARGET_OPERATOR) {
        uint32_t id = (uint32_t)an->partids[body][o->ref];
        return id < an->mcount && an->mfirst[id] + (uint32_t)k < an->mfirst[id + 1] ? (int)an->mbodies[an->mfirst[id] + (uint32_t)k] : TC_OPS_NONE;
    }
    if (o->part == TC_TARGET_BODY) return k ? TC_OPS_NONE : (int)o->ref;
    if (o->part != TC_TARGET_DECLARED || an->p->contracts[o->ref].kind != TC_CONTRACT_INTERFACE) return TC_OPS_NONE;
    return an_covering(&an->p->contracts[o->ref], k);
}

static void edges(const tc_an *an, an_graph *g) {
    const tc_ops *p = an->p;
    g->n = p->nbodies;
    g->first = calloc((size_t)g->n + 2, sizeof *g->first);
    g->self = calloc((size_t)g->n + 1, 1);
    uint32_t *filled = calloc((size_t)g->n + 1, sizeof *filled);
    if (!g->first || !g->self || !filled) abort();
    for (int pass = 0; pass < 2; pass++) {
        for (int i = 0; i < g->n; i++) {
            const tc_ops_body *b = &p->bodies[i];
            for (int at = 0; at < b->nops; at++)
                for (int k = 0, t; (t = targets(an, i, &b->ops[at], k)) >= 0; k++) {
                    if (pass) g->to[g->first[i] + filled[i]++] = (uint32_t)t; else g->first[i + 1]++;
                    if (t == i) g->self[i] = 1;
                }
        }
        if (pass) break;
        for (int i = 0; i < g->n; i++) g->first[i + 1] += g->first[i];
        g->to = malloc(sizeof *g->to * ((size_t)g->first[g->n] + 1));
        if (!g->to) abort();
    }
    free(filled);
}

static void groups(an_graph *g) {
    int n = g->n, next = 0, top = 0, depth = 0, done = 0;
    int *index = malloc(sizeof *index * ((size_t)n + 1) * 5), *low = index + n + 1, *stack = low + n + 1, *frame = stack + n + 1, *edge = frame + n + 1;
    g->order = malloc(sizeof *g->order * ((size_t)n + 1));
    g->group = malloc(sizeof *g->group * ((size_t)n + 1));
    if (!index || !g->order || !g->group) abort();
    for (int i = 0; i < n; i++) { index[i] = -1; g->group[i] = -1; }
    for (int start = 0; start < n; start++) {
        if (index[start] >= 0) continue;
        frame[depth = 0] = start; edge[0] = (int)g->first[start];
        index[start] = low[start] = next++; stack[top++] = start;
        while (depth >= 0) {
            int v = frame[depth];
            if (edge[depth] < (int)g->first[v + 1]) {
                int t = (int)g->to[edge[depth]++];
                if (index[t] < 0) {
                    index[t] = low[t] = next++; stack[top++] = t;
                    frame[++depth] = t; edge[depth] = (int)g->first[t];
                } else if (g->group[t] < 0 && index[t] < low[v]) low[v] = index[t];
                continue;
            }
            if (low[v] == index[v]) {
                int t;
                do { t = stack[--top]; g->group[t] = g->ngroups; g->order[done++] = t; } while (t != v);
                g->ngroups++;
            }
            if (--depth >= 0 && low[v] < low[frame[depth]]) low[frame[depth]] = low[v];
        }
    }
    free(index);
}

static int solve(tc_an *an, int body, int report, int again) {
    an_walk *w = &an->w;
    uint32_t nodes = an->fnodes.n, fedges = an->fedges.n, refs = an->frefs.n, sets = an->fsets.n, runs = an->fruns.n, needs = an->fneeds.n, lefts = an->flefts.n, exacts = an->fexacts.n, retention = an->fretention.n;
    an_facts fresh, *old = &an->facts[body];
    an_walk_begin(w, an, body, report);
    an_walk_body(w);
    if (again && (old->flags & AN_FACT_READY)) an_facts_join(w, old);
    an_facts_take(w, &fresh);
    if (w->b->kind == TC_BODY_GLOBAL || w->b->kind == TC_BODY_STATIC_ATTR || w->b->kind == TC_BODY_STATIC_BLOCK) an_starts_take(w);
    fresh.flags |= old->flags & AN_FACT_STRICT;
    if ((old->flags & AN_FACT_READY) && an_facts_same(an, old, &fresh)) {
        an->fnodes.n = nodes; an->fedges.n = fedges; an->frefs.n = refs; an->fsets.n = sets; an->fruns.n = runs; an->fneeds.n = needs; an->flefts.n = lefts; an->fexacts.n = exacts; an->fretention.n = retention;
        return 0;
    }
    *old = fresh;
    return 1;
}

static void solve_group(tc_an *an, const an_graph *g, int from, int to) {
    int alone = to - from == 1 && !g->self[g->order[from]];
    an->solving = !alone;
    for (int round = 0; !alone; round++) {
        int changed = 0;
        for (int i = from; i < to; i++) changed |= solve(an, g->order[i], 0, 1);
        if (!changed) break;
        if (round < AN_MAX_ROUNDS) continue;
        for (int i = from; i < to; i++) an->facts[g->order[i]].flags |= AN_FACT_STRICT;
        an->stats.unsettled++;
        break;
    }
    for (int i = from; i < to; i++) solve(an, g->order[i], 1, !alone);
}

int an_ready(an_walk *w, int body) {
    tc_an *an = w->an;
    if (an->facts[body].flags & AN_FACT_READY) return 1;
    if (an->solving && an->group[body] == an->group[w->body]) return 0;
    if (an->live && !an->live[an->group[body]]) an->restart = 1;
    an->stats.unready++;
    return -1;
}

static int writers(tc_an *an) {
    const tc_ops *p = an->p;
    int changed = 0;
    memset(an->writers_next, 0, (size_t)p->ntypes + 1);
    for (int i = 0; i < p->nbodies; i++) {
        const tc_ops_body *b = &p->bodies[i];
        for (int k = 0; k < b->nops; k++) {
            const tc_op *o = &b->ops[k];
            if (o->kind != TC_OP_MAKEFN || o->part != TC_TARGET_BODY) continue;
            const an_facts *f = &an->facts[o->ref];
            int writes = (f->flags & AN_FACT_UNKNOWN) || f->nruns || f->owrites.n || f->okeeps.n, t = tc_ops_type_of(b, o->res);
            for (uint32_t r = 0; r < f->writes.n && !writes; r++) writes = an_fact_holds(an, f, (int)o->ref, an_obj_of(an->frefs.at[f->writes.at + r]));
            for (uint32_t r = 0; r < f->swrites.n && !writes; r++) writes = an_fact_holds(an, f, (int)o->ref, an_obj_of(an->frefs.at[f->swrites.at + r]));
            if (writes) an->writers_next[t >= 0 ? t : p->ntypes] = an->writers_next[p->ntypes] = 1;
        }
    }
    for (int k = 0; k <= p->ntypes; k++) {
        changed |= (an->asked & 1) && an->writers[k] != an->writers_next[k];
        an->writers[k] = an->writers_next[k];
    }
    return changed;
}

int an_writers(tc_an *an, int type) {
    const tc_ops *p = an->p;
    an->asked |= 1;
    if (type < 0 || p->types[type].kind != TC_TYPE_FUNCTION || !(p->types[type].flags & TC_TYPEF_RUN)) return an->writers[p->ntypes];
    const tc_ops_type *t = &p->types[type];
    for (uint32_t k = 0; k < t->nfits; k++) if (an->writers[p->tpool[t->fits + k]]) return 1;
    return 0;
}

uint64_t an_mask(const tc_ops_body *b, uint32_t ref) { return ref < (uint32_t)b->nmasks ? b->masks[ref] : 0; }

uint32_t an_op_names(tc_an *an, int body, uint32_t *count) {
    const tc_ops *p = an->p;
    if (an->onfirst[body] == UINT32_MAX) {
        uint32_t at = an->onames.n;
        int *stack = malloc(sizeof *stack * ((size_t)p->nbodies + 1)), top = 0;
        if (!stack) abort();
        AN_PUSH(an->onames, 0);
        if (++an->bepoch == 0) { memset(an->bseen, 0, sizeof *an->bseen * ((size_t)p->nbodies + 1)); an->bepoch = 1; }
        an->bseen[body] = an->bepoch;
        stack[top++] = body;
        while (top) {
            int b = stack[--top];
            for (int k = 0; k < p->bodies[b].nops; k++) {
                const tc_op *o = &p->bodies[b].ops[k];
                int names = o->kind == TC_OP_CALL || o->kind == TC_OP_MAKEFN || o->kind == TC_OP_SPAWN || o->kind == TC_OP_OWNER;
                if (o->kind == TC_OP_CALL && o->part == TC_TARGET_OPERATOR) {
                    uint32_t id = (uint32_t)an->partids[b][o->ref], seen = 0;
                    for (uint32_t i = at + 1; i < an->onames.n && !seen; i++) seen = an->onames.at[i] == id;
                    if (!seen) AN_PUSH(an->onames, id);
                } else if (names && o->part == TC_TARGET_BODY && an->generic[o->ref] && an->bseen[o->ref] != an->bepoch) {
                    an->bseen[o->ref] = an->bepoch;
                    stack[top++] = (int)o->ref;
                }
            }
        }
        free(stack);
        an->onames.at[at] = an->onames.n - at - 1;
        an->onfirst[body] = at;
    }
    *count = an->onames.at[an->onfirst[body]];
    return an->onfirst[body] + 1;
}

int an_type_owners(tc_an *an, const int *types, int n, const void **decls, int *nd, int cap, int *proto) {
    const tc_ops *p = an->p;
    uint32_t *stack = an->tseen + p->ntypes + 1, top = 0;
    int open = 0;
    if (++an->tepoch == 0) { memset(an->tseen, 0, sizeof *an->tseen * ((size_t)p->ntypes + 1)); an->tepoch = 1; }
    for (int i = 0; i < n; i++) {
        if (types[i] < 0) { open = 1; continue; }
        if (an->tseen[types[i]] != an->tepoch) { an->tseen[types[i]] = an->tepoch; stack[top++] = (uint32_t)types[i]; }
    }
    while (top) {
        const tc_ops_type *t = &p->types[stack[--top]];
        int seen = 0;
        if (t->kind == TC_TYPE_OPEN || t->kind == TC_TYPE_INTERFACE) open = 1;
        if (t->kind == TC_TYPE_STRUCT && !t->decl) *proto = 1;
        for (int k = 0; t->decl && k < *nd && !seen; k++) seen = decls[k] == t->decl;
        if (t->decl && !seen) { if (*nd < cap) decls[(*nd)++] = t->decl; else open = 1; }
        for (uint32_t k = 0; k < t->nparts; k++) {
            uint32_t part = (uint32_t)p->tpool[t->parts + k];
            if (an->tseen[part] != an->tepoch) { an->tseen[part] = an->tepoch; stack[top++] = part; }
        }
    }
    return open;
}

static int holds_any(const tc_ops_type *t) { return t->kind == TC_TYPE_OPEN || t->kind == TC_TYPE_INTERFACE || t->kind == TC_TYPE_FUNCTION; }

static int fields(const tc_ops_type *t) {
    const tc_decl *d = t->decl;
    return t->sem->kind == TCS_STRUCT ? t->sem->nmembers : d && d->aliased ? d->aliased->nfields : -1;
}

static const char *field(const tc_ops_type *t, int i, int *len) {
    const tc_decl *d = t->decl;
    if (t->sem->kind == TCS_STRUCT) { *len = t->sem->fnamelens[i]; return t->sem->fnames[i]; }
    *len = d->aliased->fields[i].namelen;
    return d->aliased->fields[i].name;
}

static int prefix(const tc_ops_type *x, const tc_ops_type *y) {
    int nx = fields(x), ny = fields(y);
    if (nx < 0 || ny < 0) return 1;
    for (int i = 0; i < nx && i < ny; i++) {
        int lx, ly;
        const char *fx = field(x, i, &lx), *fy = field(y, i, &ly);
        if (lx != ly || memcmp(fx, fy, (size_t)lx)) return 0;
    }
    return 1;
}

static int may_be(const tc_ops *p, int a, int b) {
    const tc_ops_type *x = &p->types[a], *y = &p->types[b];
    if (a == b || x->kind == TC_TYPE_OPEN || y->kind == TC_TYPE_OPEN) return 1;
    if (x->kind == TC_TYPE_INTERFACE || y->kind == TC_TYPE_INTERFACE)
        return (x->kind == TC_TYPE_INTERFACE || x->kind == TC_TYPE_CLASS) && (y->kind == TC_TYPE_INTERFACE || y->kind == TC_TYPE_CLASS);
    if (x->kind != y->kind) return 0;
    if (x->kind == TC_TYPE_CLASS || x->kind == TC_TYPE_VARIANT || x->kind == TC_TYPE_HANDLE || (x->kind == TC_TYPE_OTHER && x->decl && y->decl))
        return x->decl == y->decl;
    if (x->kind == TC_TYPE_STRUCT) return prefix(x, y);
    if (x->kind == TC_TYPE_ARRAY && x->nparts && y->nparts) return may_be(p, p->tpool[x->parts], p->tpool[y->parts]);
    if (x->kind == TC_TYPE_ARRAY) return !x->nparts && !y->nparts && x->sem->elem == y->sem->elem;
    return 1;
}

static int reaches(tc_an *an, int from, int to) {
    const tc_ops *p = an->p;
    uint32_t *stack = an->tseen + p->ntypes + 1, n = 0;
    if (++an->tepoch == 0) { memset(an->tseen, 0, sizeof *an->tseen * ((size_t)p->ntypes + 1)); an->tepoch = 1; }
    an->tseen[from] = an->tepoch;
    stack[n++] = (uint32_t)from;
    while (n) {
        int t = (int)stack[--n];
        const tc_ops_type *ty = &p->types[t];
        if (may_be(p, t, to) || holds_any(ty)) return 1;
        for (uint32_t k = 0; k < ty->nparts; k++) {
            uint32_t part = (uint32_t)p->tpool[ty->parts + k];
            if (an->tseen[part] != an->tepoch) { an->tseen[part] = an->tepoch; stack[n++] = part; }
        }
    }
    return 0;
}

int an_type_may_be(const tc_an *an, int a, int b) { return a < 0 || b < 0 || may_be(an->p, a, b); }

enum { REACH_DATA = 1, REACH_OPEN = 2 };

static uint32_t reached(tc_an *an, int from, uint32_t *out, int how) {
    const tc_ops *p = an->p;
    uint32_t n = 0, done = 0;
    if (++an->tepoch == 0) { memset(an->tseen, 0, sizeof *an->tseen * ((size_t)p->ntypes + 1)); an->tepoch = 1; }
    an->tseen[from] = an->tepoch;
    if (!(how & REACH_DATA) || p->types[from].kind != TC_TYPE_FUNCTION) out[n++] = (uint32_t)from;
    while (done < n) {
        const tc_ops_type *ty = &p->types[out[done++]];
        for (uint32_t k = 0; k < ty->nparts; k++) {
            uint32_t part = (uint32_t)p->tpool[ty->parts + k];
            if (((how & REACH_OPEN) && p->tfixed[ty->parts + k]) || an->tseen[part] == an->tepoch) continue;
            an->tseen[part] = an->tepoch;
            if (!(how & REACH_DATA) || p->types[part].kind != TC_TYPE_FUNCTION) out[n++] = part;
        }
    }
    return n;
}

static int share(tc_an *an, int a, int how_a, int b, int how_b) {
    const tc_ops *p = an->p;
    uint32_t *as = malloc(sizeof *as * ((size_t)p->ntypes + 1) * 2), *bs = as + p->ntypes + 1;
    if (!as) abort();
    uint32_t na = reached(an, a, as, how_a), nb = reached(an, b, bs, how_b);
    int hit = 0;
    for (uint32_t i = 0; i < na && !hit; i++)
        for (uint32_t k = 0; k < nb && !hit; k++) hit = holds_any(&p->types[as[i]]) || holds_any(&p->types[bs[k]]) || may_be(p, (int)as[i], (int)bs[k]);
    free(as);
    return hit;
}

int an_type_writes(tc_an *an, int from, int to) { return from < 0 || to < 0 || share(an, from, REACH_DATA | REACH_OPEN, to, REACH_DATA); }

int an_type_gives(tc_an *an, int from, int to) { return from < 0 || to < 0 || share(an, from, REACH_DATA, to, 0); }

int an_type_holds(tc_an *an, int type, int kind) {
    const tc_ops *p = an->p;
    if (type < 0) return kind == TC_TYPE_FUNCTION;
    uint32_t *ts = malloc(sizeof *ts * ((size_t)p->ntypes + 1));
    if (!ts) abort();
    uint32_t n = reached(an, type, ts, 0);
    int holds = 0;
    for (uint32_t i = 0; i < n && !holds; i++) holds = p->types[ts[i]].kind == kind && (kind != TC_TYPE_FUNCTION || p->types[ts[i]].nparts);
    free(ts);
    return holds;
}

int an_type_reaches(tc_an *an, int from, int to) {
    if (from < 0 || to < 0) return 1;
    if ((an->npairs + 1) * 2 > an->pcap) {
        uint32_t cap = an->pcap ? an->pcap * 2 : 256;
        an_pair *old = an->pairs;
        an->pairs = calloc(cap, sizeof *an->pairs);
        if (!an->pairs) abort();
        for (uint32_t i = 0; i < an->pcap; i++) {
            if (!old[i].answer) continue;
            uint32_t at = (old[i].from * 2654435761u ^ old[i].to * 40503u) & (cap - 1);
            while (an->pairs[at].answer) at = (at + 1) & (cap - 1);
            an->pairs[at] = old[i];
        }
        free(old);
        an->pcap = cap;
    }
    uint32_t at = ((uint32_t)from * 2654435761u ^ (uint32_t)to * 40503u) & (an->pcap - 1);
    for (; an->pairs[at].answer; at = (at + 1) & (an->pcap - 1))
        if (an->pairs[at].from == (uint32_t)from && an->pairs[at].to == (uint32_t)to) return an->pairs[at].answer - 1;
    int r = reaches(an, from, to);
    an->pairs[at] = (an_pair){ (uint32_t)from, (uint32_t)to, (int8_t)(r + 1) };
    an->npairs++;
    return r;
}

static uint32_t *starts_now(const tc_an *an, uint32_t *n) {
    uint32_t count = 0, k = 0;
    for (uint32_t i = 0; i < an->starts.n; i++) count += 5 + an->starts.at[i].npath;
    uint32_t *out = malloc(sizeof *out * ((size_t)count + 1));
    if (!out) abort();
    for (uint32_t i = 0; i < an->starts.n; i++) {
        an_start s = an->starts.at[i];
        out[k++] = (uint32_t)s.body; out[k++] = (uint32_t)s.global; out[k++] = s.rec; out[k++] = s.npath; out[k++] = s.line;
        for (uint32_t j = 0; j < s.npath; j++) out[k++] = an->spath.at[s.path + j];
    }
    *n = count;
    return out;
}

static uint8_t *needed_groups(tc_an *an, const an_graph *g) {
    const tc_ops *p = an->p;
    uint8_t *live = calloc((size_t)g->ngroups + 1, 1);
    if (!live) abort();
    const void *owners[32];
    int count = 0, proto = 0;
    for (int i = 0; i < p->nbodies; i++) {
        const tc_ops_body *b = &p->bodies[i];
        if (an->judged[i] || b->parent >= 0 || b->kind == TC_BODY_GLOBAL ||
            b->kind == TC_BODY_STATIC_ATTR || b->kind == TC_BODY_STATIC_BLOCK) live[g->group[i]] = 1;
        for (int k = 0; k < b->nops; k++) {
            const tc_op *o = &b->ops[k];
            if (o->kind == TC_OP_MAKEFN && o->part == TC_TARGET_BODY) live[g->group[o->ref]] = 1;
            if (o->kind != TC_OP_RUN || count == 32) continue;
            const int32_t *args = b->pool + o->args;
            for (int j = 1; j <= args[0]; j++) {
                int type = tc_ops_type_of(b, args[j]);
                if (type >= 0) an_type_owners(an, &type, 1, owners, &count, 32, &proto);
            }
        }
    }
    for (int i = 0; i < p->nbodies; i++) {
        const tc_ops_body *b = &p->bodies[i];
        if (live[g->group[i]] || !b->mname) continue;
        for (int j = 0; j < count; j++)
            if (b->owner == owners[j]) { live[g->group[i]] = 1; break; }
    }
    for (int i = 0; i < p->ngfns; i++) live[g->group[p->gfns[i].body]] = 1;
    for (int i = g->n - 1; i >= 0; i--) {
        int b = g->order[i];
        if (live[g->group[b]]) for (uint32_t j = g->first[b]; j < g->first[b + 1]; j++)
            live[g->group[g->to[j]]] = 1;
    }
    return live;
}

static tc_an *analyze(const tc_ops *p, int full) {
    tc_an *an = calloc(1, sizeof *an);
    an_graph g = { 0 };
    if (!an) abort();
    an->p = p;
    tc_arena_init(&an->arena, 1u << 16);
    prepare(an);
    edges(an, &g);
    groups(&g);
    an->group = g.group;
    an->live = full ? NULL : needed_groups(an, &g);
    an->stats.bodies = p->nbodies;
    memset(an->writers, 1, (size_t)p->ntypes + 1);
    for (int pass = 0, all = 0;; pass++) {
        uint32_t nbefore, nafter, *before = starts_now(an, &nbefore);
        an->asked = 0; an->diags.n = 0;
        for (int from = 0, to; from < g.n; from = to) {
            for (to = from + 1; to < g.n && g.group[g.order[to]] == g.group[g.order[from]]; to++) {}
            if (an->live && !an->live[g.group[g.order[from]]]) { an->skipped = 1; continue; }
            solve_group(an, &g, from, to);
            if (an->restart) break;
        }
        if (an->restart) { free(before); break; }
        uint32_t *after = starts_now(an, &nafter);
        int moved = nbefore != nafter || memcmp(before, after, sizeof *before * nafter);
        free(before); free(after);
        int tables = an->asked && !all && writers(an);
        if ((!tables && !moved) || pass == 5) break;
        if (tables && pass >= 3) { memset(an->writers, 1, (size_t)p->ntypes + 1); all = 1; }
        an->stats.retried++;
    }
    an->stats.fact_nodes = an->fnodes.n; an->stats.fact_edges = an->fedges.n;
    free(an->live); an->live = NULL;
    free(g.first); free(g.to); free(g.self); free(g.order);
    an_walk_free(&an->w);
    star_finish(an);
    an_report_sort(an);
    return an;
}

tc_an *tc_an_run(const tc_ops *p) {
    tc_an *an = analyze(p, 0);
    if (!an->restart) return an;
    tc_an_free(an);
    return analyze(p, 1);
}

void tc_an_print_facts(const tc_an *an, const char *skip_prefix, FILE *out) {
    if (!an->skipped) { an_print_facts(an, skip_prefix, out); return; }
    tc_an *all = analyze(an->p, 1);
    an_print_facts(all, skip_prefix, out);
    tc_an_free(all);
}

void tc_an_free(tc_an *an) {
    if (!an) return;
    free(an->facts); free(an->opbase); free(an->judged); free(an->partids); free(an->names); free(an->namehash);
    free(an->constrained); free(an->writers); free(an->wrote); free(an->pairs); free(an->tseen); free(an->group);
    free(an->fnodes.at); free(an->fedges.at); free(an->frefs.at); free(an->fsets.at); free(an->fruns.at); free(an->fneeds.at); free(an->flefts.at); free(an->fexacts.at); free(an->fretention.at); free(an->diags.at);
    free(an->starts.at); free(an->spath.at);
    free(an->generic); free(an->mfirst); free(an->mbodies); free(an->onfirst); free(an->bseen); free(an->onames.at);
    tc_arena_destroy(&an->arena);
    free(an);
}

const tc_an_stats *tc_an_stats_of(const tc_an *an) { return &an->stats; }
