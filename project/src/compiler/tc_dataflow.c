/**
 * tc_dataflow.c - The backward flow-graph walk. See tc_dataflow.h.
 *
 * Three properties are worth knowing before changing anything here:
 *
 *   - Straight-line code is a LOOP, not recursion. A node with one antecedent that
 *     does not concern the queried reference just reassigns `f` and continues, so a
 *     thousand sequential statements cost a thousand iterations and one stack frame.
 *     The binder's single-antecedent label elision is what produces those long chains.
 *
 *   - Joins are cached at SHARED nodes (more than one path flows in). Without that a
 *     diamond-shaped CFG of depth d would visit 2^d paths; with it the walk is linear
 *     in the graph. The binder marks shared nodes for us.
 *
 *   - Loops converge via `incomplete`, not via iteration to a fixpoint. See the header.
 */

#include "tc_dataflow.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "tc_sync.h"

typedef struct { void *fact; int incomplete, unsettled; } dfres;

/* A loop label being processed, with the antecedent facts computed so far. Re-entry
 * merges exactly these — which is why the entry edge must be antecedent 0. */
typedef struct {
    const tc_flow *flow;
    int32_t        ref;
    uint32_t       tag;
    uint64_t       ckey;
    void         **facts; int nfacts, cap;
} loop_frame;

typedef struct { uint64_t ckey; void *fact; uint32_t fid, tag; int32_t ref, used; } cache_ent;

/* Per-thread: parallel body checking runs many of these walks at once, and each
 * walk's in-progress loop stack is private to its own recursion. */
static TC_TLS loop_frame *tl_loops;  static TC_TLS int tl_nloops, tl_loopcap;
static TC_TLS cache_ent  *tl_cache;  static TC_TLS size_t tl_cachecap, tl_ncache;
static TC_TLS int tl_depth, tl_limit_hit, tl_visits, tl_unsettled;

typedef struct { uint32_t id, gen; } seen_ent;
static TC_TLS seen_ent *tl_seen; static TC_TLS uint32_t tl_seenmask, tl_seenused, tl_seengen;
static TC_TLS const tc_flow **tl_work; static TC_TLS int tl_nwork, tl_workcap;

/* Nodes the current trampoline walked past. Every one of them has the SAME answer as
 * the node the walk stopped at, so memoising the whole run turns repeated queries over
 * one straight-line body from quadratic into linear. Without this, self-host went from
 * 0.14s to over ten minutes. */
static TC_TLS uint32_t *tl_path; static TC_TLS int tl_npath, tl_pathcap;


/* Keys cached PROVISIONALLY, i.e. computed while a loop label was still being resolved
 * (their fact is marked `incomplete`). They are valid only for the duration of that
 * resolution, so they are purged the moment the loop stack empties. Caching them is not
 * an optimisation but a necessity: without it a diamond-shaped CFG under a loop re-expands
 * exponentially, because `incomplete` propagates to every enclosing node and used to
 * suppress caching everywhere. Measured: 2.7 billion queries for one function body. */
typedef struct { uint32_t fid, tag; int32_t ref; uint64_t ckey; } prov_key;
static TC_TLS prov_key *tl_prov; static TC_TLS int tl_nprov, tl_provcap;

static void prov_push(uint32_t fid, int32_t ref, uint32_t tag, uint64_t ckey) {
    if (tl_nprov == tl_provcap) {
        int nc = tl_provcap ? tl_provcap * 2 : 256;
        prov_key *np = realloc(tl_prov, sizeof *np * (size_t)nc);
        if (!np) return;
        tl_prov = np; tl_provcap = nc;
    }
    tl_prov[tl_nprov].fid = fid; tl_prov[tl_nprov].ref = ref; tl_prov[tl_nprov].tag = tag; tl_prov[tl_nprov].ckey = ckey;
    tl_nprov++;
}

static void cache_del(uint32_t fid, int32_t ref, uint32_t tag, uint64_t ckey);

/* Drop every provisional entry. Called once the outermost loop resolution finishes. */
static void prov_purge(void) {
    for (int i = 0; i < tl_nprov; i++) cache_del(tl_prov[i].fid, tl_prov[i].ref, tl_prov[i].tag, tl_prov[i].ckey);
    tl_nprov = 0;
}

static void path_push(uint32_t id) {
    if (tl_npath == tl_pathcap) {
        int nc = tl_pathcap ? tl_pathcap * 2 : 256;
        uint32_t *np = realloc(tl_path, sizeof *np * (size_t)nc);
        if (!np) return;                     /* memoisation is an optimisation; drop it */
        tl_path = np; tl_pathcap = nc;
    }
    tl_path[tl_npath++] = id;
}

/* ---- result cache: open addressing on (flow id, reference, lattice) ------ */

static uint32_t key_hash(uint32_t fid, int32_t ref, uint32_t tag, uint64_t ckey) {
    uint64_t k = ((uint64_t)fid << 32) ^ ((uint32_t)ref ^ (tag * 0x85EBCA6Bu));
    k ^= ckey * 0xC2B2AE3D27D4EB4Full;
    k *= 0x9E3779B97F4A7C15ull;
    return (uint32_t)(k >> 32);
}

static int cache_full(void) { return tl_ncache * 10 >= tl_cachecap * 7; }

static void cache_grow(void) {
    if (tl_cachecap >= TC_DATAFLOW_CACHE_MAX) return;
    size_t ncap = tl_cachecap ? tl_cachecap * 2 : 256, nmask = ncap - 1;
    cache_ent *nt = calloc(ncap, sizeof *nt);
    if (!nt) return;                        /* the cache is an optimisation; skip growing */
    for (size_t i = 0; i < tl_cachecap; i++) {
        if (!tl_cache[i].used) continue;
        size_t h = key_hash(tl_cache[i].fid, tl_cache[i].ref, tl_cache[i].tag, tl_cache[i].ckey) & nmask;
        while (nt[h].used) h = (h + 1) & nmask;
        nt[h] = tl_cache[i];
    }
    free(tl_cache);
    tl_cache = nt; tl_cachecap = ncap;
}

static int cache_get(uint32_t fid, int32_t ref, uint32_t tag, uint64_t ckey, void **out, int *unsettled) {
    if (!tl_cachecap) return 0;
    size_t mask = tl_cachecap - 1, h = key_hash(fid, ref, tag, ckey) & mask;
    for (size_t probe = 0; probe < tl_cachecap; probe++) {
        cache_ent *e = &tl_cache[h];
        if (!e->used) return 0;
        if (e->fid == fid && e->ref == ref && e->tag == tag && e->ckey == ckey) {
            *out = e->fact;
            if (unsettled) *unsettled = e->used == 2;
            return 1;
        }
        h = (h + 1) & mask;
    }
    return 0;
}

static void cache_put(uint32_t fid, int32_t ref, uint32_t tag, uint64_t ckey, void *fact, int unsettled) {
    if (!tl_cachecap || cache_full()) cache_grow();
    if (!tl_cachecap) return;
    size_t mask = tl_cachecap - 1, h = key_hash(fid, ref, tag, ckey) & mask;
    for (size_t probe = 0; probe < tl_cachecap; probe++) {
        cache_ent *e = &tl_cache[h];
        if (!e->used) {
            if (cache_full()) return;       /* at the size limit: leave the rest uncached */
            e->used = unsettled ? 2 : 1; e->fid = fid; e->ref = ref; e->tag = tag; e->ckey = ckey; e->fact = fact;
            tl_ncache++;
            return;
        }
        if (e->fid == fid && e->ref == ref && e->tag == tag && e->ckey == ckey) { e->fact = fact; e->used = unsettled ? 2 : 1; return; }
        h = (h + 1) & mask;
    }
}

/* Linear probing makes true deletion awkward, so an entry is invalidated by clearing it
 * and reinserting the rest of its probe cluster. Clusters are short at <=70% load. */
static void cache_del(uint32_t fid, int32_t ref, uint32_t tag, uint64_t ckey) {
    if (!tl_cachecap) return;
    size_t mask = tl_cachecap - 1, h = key_hash(fid, ref, tag, ckey) & mask;
    for (size_t probe = 0; probe < tl_cachecap; probe++) {
        cache_ent *e = &tl_cache[h];
        if (!e->used) return;
        if (e->fid == fid && e->ref == ref && e->tag == tag && e->ckey == ckey) {
            e->used = 0; tl_ncache--;
            size_t j = (h + 1) & mask;
            while (tl_cache[j].used) {                 /* reinsert the rest of the cluster */
                cache_ent moved = tl_cache[j];
                tl_cache[j].used = 0; tl_ncache--;
                size_t k = key_hash(moved.fid, moved.ref, moved.tag, moved.ckey) & mask;
                while (tl_cache[k].used) k = (k + 1) & mask;
                tl_cache[k] = moved; tl_ncache++;
                j = (j + 1) & mask;
            }
            return;
        }
        h = (h + 1) & mask;
    }
}

void tc_dataflow_reset(void) {
    tl_nprov = 0;
    if (tl_cachecap > ((size_t)1 << 16)) { free(tl_cache); tl_cache = NULL; tl_cachecap = 0; }
    else if (tl_cache) memset(tl_cache, 0, sizeof *tl_cache * tl_cachecap);
    tl_ncache = 0; tl_nloops = 0; tl_depth = 0; tl_limit_hit = 0; tl_npath = 0;
}

void tc_dataflow_release(void) {
    free(tl_cache); tl_cache = NULL; tl_cachecap = tl_ncache = 0;
    free(tl_path); tl_path = NULL; tl_npath = tl_pathcap = 0;
    free(tl_prov); tl_prov = NULL; tl_nprov = tl_provcap = 0;
    free(tl_seen); tl_seen = NULL; tl_seenmask = tl_seenused = tl_seengen = 0;
    free(tl_work); tl_work = NULL; tl_nwork = tl_workcap = 0;
    for (int i = 0; i < tl_loopcap; i++) free(tl_loops[i].facts);
    free(tl_loops); tl_loops = NULL; tl_nloops = tl_loopcap = 0;
}

/* ---- lattice helpers ---------------------------------------------------- */

static void *lat_never(const tc_lattice *L) { return L->at_never ? L->at_never(L->ctx) : NULL; }

static int lat_eq(const tc_lattice *L, void *a, void *b) {
    return L->equal ? L->equal(L->ctx, a, b) : a == b;
}

static void *lat_join(const tc_lattice *L, void *a, void *b) {
    if (lat_eq(L, a, b)) return a;
    return L->join ? L->join(L->ctx, a, b) : a;
}

/* ---- loop frames -------------------------------------------------------- */

static int loop_push(const tc_lattice *L, const tc_flow *f, int32_t ref) {
    if (tl_nloops == tl_loopcap) {
        int nc = tl_loopcap ? tl_loopcap * 2 : 16;
        loop_frame *nl = realloc(tl_loops, sizeof *nl * (size_t)nc);
        if (!nl) { fprintf(stderr, "typec: out of memory in flow analysis\n"); abort(); }
        memset(nl + tl_loopcap, 0, sizeof *nl * (size_t)(nc - tl_loopcap));
        tl_loops = nl; tl_loopcap = nc;
    }
    loop_frame *fr = &tl_loops[tl_nloops];
    fr->flow = f; fr->ref = ref; fr->nfacts = 0;      /* `facts` capacity is reused */
    fr->tag = L->tag; fr->ckey = L->ckey;
    return tl_nloops++;
}

static void loop_add_fact(int fi, void *fact) {
    loop_frame *fr = &tl_loops[fi];
    if (fr->nfacts == fr->cap) {
        int nc = fr->cap ? fr->cap * 2 : 8;
        void **nf = realloc(fr->facts, sizeof *nf * (size_t)nc);
        if (!nf) { fprintf(stderr, "typec: out of memory in flow analysis\n"); abort(); }
        fr->facts = nf; fr->cap = nc;
    }
    fr->facts[fr->nfacts++] = fact;
}

/* ---- the walk ----------------------------------------------------------- */

static dfres query(const tc_lattice *L, const tc_flow *f, int32_t ref);

static dfres merge_frame(const tc_lattice *L, int fi) {
    loop_frame *fr = &tl_loops[fi];
    if (fr->nfacts == 0) return (dfres){ lat_never(L), 1 };
    void *acc = fr->facts[0];
    for (int i = 1; i < fr->nfacts; i++) acc = lat_join(L, acc, fr->facts[i]);
    return (dfres){ acc, 1 };
}

static dfres query_branch(const tc_lattice *L, const tc_flow *f, int32_t ref) {
    void *hit; int u = 0;
    if ((f->flags & TC_FLOW_SHARED) && cache_get(f->id, ref, L->tag, L->ckey, &hit, &u))
        return (dfres){ hit, u, u };

    void *acc = NULL; int have = 0, incomplete = 0, unsettled = 0;
    for (const tc_flow_edge *e = f->antecedents; e; e = e->next) {
        dfres r = query(L, e->flow, ref);
        incomplete |= r.incomplete; unsettled |= r.unsettled;
        if (!have) { acc = r.fact; have = 1; }
        else acc = lat_join(L, acc, r.fact);
    }
    if (!have) return (dfres){ lat_never(L), 0 };
    if (!incomplete && (f->flags & TC_FLOW_SHARED)) cache_put(f->id, ref, L->tag, L->ckey, acc, 0);
    return (dfres){ acc, incomplete, unsettled };
}

static dfres query_loop(const tc_lattice *L, const tc_flow *f, int32_t ref) {
    void *hit; int u = 0;
    if (cache_get(f->id, ref, L->tag, L->ckey, &hit, &u)) return (dfres){ hit, u, u };

    /* Already walking this label for this reference: hand back the merge of the
     * antecedents resolved so far. Antecedent 0 is the loop's ENTRY edge (tc_flow.h
     * invariant 1), so on the first re-entry that merge is precisely the non-looping
     * fact — the base case the recursion needs. */
    for (int i = tl_nloops - 1; i >= 0; i--)
        if (tl_loops[i].flow == f && tl_loops[i].ref == ref &&
            tl_loops[i].tag == L->tag && tl_loops[i].ckey == L->ckey)
            return merge_frame(L, i);

    int fi = loop_push(L, f, ref);
    int first = 1, first_incomplete = 0, unsettled = 0;
    for (const tc_flow_edge *e = f->antecedents; e; e = e->next) {
        dfres r = query(L, e->flow, ref);         /* may push frames — never hold a
                                                   * loop_frame* across this call */
        if (first) { first_incomplete = r.incomplete; first = 0; }
        unsettled |= r.unsettled;
        int seen = 0;
        for (int k = 0; k < tl_loops[fi].nfacts; k++)
            if (lat_eq(L, tl_loops[fi].facts[k], r.fact)) { seen = 1; break; }
        if (!seen) loop_add_fact(fi, r.fact);
    }
    dfres out = merge_frame(L, fi);
    tl_nloops = fi;                               /* pop */

    /* This resolution is over. Its provisional entries were only ever valid inside it —
     * a partial "merge of what we have so far" must not be observed by anything else —
     * so drop them the moment the outermost resolution finishes. Keeping them for the
     * duration is what stops the walk re-expanding exponentially; dropping them here is
     * what keeps it correct. */
    if (fi == 0) prov_purge();

    if (first_incomplete || unsettled) return (dfres){ out.fact, 1, unsettled };
    cache_put(f->id, ref, L->tag, L->ckey, out.fact, 0);
    return (dfres){ out.fact, 0, 0 };
}

static int cond_is_dead(const tc_flow *f) {
    return f->node && f->node->const_truth == ((f->flags & TC_FLOW_TRUE_COND) ? 2 : 1);
}

static int bypass_is_closed(const tc_flow *f) {
    return f->covered && *f->covered;
}

static dfres query(const tc_lattice *L, const tc_flow *f, int32_t ref) {
    if (++tl_depth > TC_DATAFLOW_MAX_DEPTH) {
        tl_depth--;
        if (!tl_limit_hit) {                       /* report once, then degrade */
            tl_limit_hit = 1;
            if (L->on_limit) L->on_limit(L->ctx);
        }
        return (dfres){ L->at_start(L->ctx), 0 };
    }

    int path0 = tl_npath;                  /* our slice of the shared path buffer */
    dfres out;
    for (;;) {
        if (!f) { out = (dfres){ L->at_start(L->ctx), 0 }; break; }

        if (L->budget && ++tl_visits > L->budget) {
            if (L->on_limit) L->on_limit(L->ctx);
            out = (dfres){ L->at_start(L->ctx), 0 }; break;
        }
        if (f == L->anchor) { out = (dfres){ L->anchor_fact, 0 }; break; }

        void *hit; int u = 0;
        if (cache_get(f->id, ref, L->tag, L->ckey, &hit, &u)) { out = (dfres){ hit, u, u }; break; }
        /* Record EVERY visited node, not just the ones we trampoline past: a query that
         * lands straight on a matching assignment (by far the common case) would otherwise
         * never be memoised, and the same three-step walk gets redone for every re-walk of
         * the expression. That was ~30M uncached queries on the self-host corpus. */
        path_push(f->id);

        if (f->flags & TC_FLOW_UNREACHABLE) { out = (dfres){ lat_never(L), 0 }; break; }
        if (f->flags & TC_FLOW_NULL_GUARD) {
            if (L->can_follow_null && f->node &&
                !L->can_follow_null(L->ctx, f->node->a, (f->flags & TC_FLOW_TRUE_COND) != 0)) {
                out = (dfres){ lat_never(L), 0 }; break;
            }
            f = f->antecedent; continue;
        }
        if (L->at_node && (f->flags & (TC_FLOW_ASSIGN | TC_FLOW_CALL))) {
            void *decided = L->at_node(L->ctx, f, ref);
            if (decided) { out = (dfres){ decided, 0 }; break; }
        }
        if (f->flags & TC_FLOW_CALL) {
            if (!L->through_dead && L->at_call && L->at_call(L->ctx, f)) { out = (dfres){ lat_never(L), 0 }; break; }
            if (L->reset_at_call && L->reset_at_call(L->ctx, f)) { out = (dfres){ L->at_start(L->ctx), 0 }; break; }
            f = f->antecedent; continue;
        }
        if (f->flags & TC_FLOW_MATCH_BYPASS) {
            if (!L->through_dead && bypass_is_closed(f)) { out = (dfres){ lat_never(L), 0 }; break; }
            f = f->antecedent; continue;
        }
        if (f->flags & TC_FLOW_CLOSURE) {
            if (L->reset_on_closure) { out = (dfres){ L->at_start(L->ctx), 0 }; break; }
            f = f->antecedent; continue;
        }
        if (f->flags & TC_FLOW_EFFECT) {
            if (L->reset_at_effect && L->reset_at_effect(L->ctx, f)) {
                out = (dfres){ L->at_start(L->ctx), 0 }; break;
            }
            f = f->antecedent; continue;
        }
        if (f->flags & TC_FLOW_START)       { out = (dfres){ L->at_start(L->ctx), 0 }; break; }

        if (f->flags & TC_FLOW_ASSIGN) {
            if (f->ref == ref) {
                int outer = tl_unsettled; tl_unsettled = 0;
                void *fact = L->at_assign(L->ctx, f);
                out = (dfres){ fact, tl_unsettled, tl_unsettled };
                tl_unsettled = outer;
                break;
            }
            if (L->reset_at_assign && L->reset_at_assign(L->ctx, f)) { out = (dfres){ L->at_start(L->ctx), 0 }; break; }
            f = f->antecedent; continue;                       /* not ours — trampoline on */
        }

        if (f->flags & TC_FLOW_CONDITION) {
            if (!L->through_dead && cond_is_dead(f)) { out = (dfres){ lat_never(L), 0 }; break; }
            if ((f->flags & TC_FLOW_PATTERN) && f->ref != ref && !L->narrow_arm) { f = f->antecedent; continue; }
            dfres in = query(L, f->antecedent, ref);
            int sense = (f->flags & TC_FLOW_TRUE_COND) ? 1 : 0;
            void *nf = (f->flags & TC_FLOW_PATTERN) && L->narrow_arm
                           ? L->narrow_arm(L->ctx, in.fact, f, sense)
                           : (f->flags & TC_FLOW_PATTERN)
                           ? (L->narrow_pattern ? L->narrow_pattern(L->ctx, in.fact, f->node, sense) : in.fact)
                           : (L->narrow ? L->narrow(L->ctx, in.fact, f->node, sense) : in.fact);
            out = (dfres){ nf, in.incomplete, in.unsettled };
            break;
        }

        if (f->flags & TC_FLOW_LOOP_LABEL)   { out = query_loop(L, f, ref);   break; }
        if (f->flags & TC_FLOW_BRANCH_LABEL) { out = query_branch(L, f, ref); break; }

        f = f->antecedent;                                     /* unknown kind: pass through */
    }

    /* Every node visited resolves to the same fact — remember them all. Provisional
     * results are cached too, then tracked so they can be purged. */
    for (int i = path0; i < tl_npath; i++) {
        cache_put(tl_path[i], ref, L->tag, L->ckey, out.fact, out.unsettled);
        if (out.incomplete) prov_push(tl_path[i], ref, L->tag, L->ckey);
    }
    tl_npath = path0;

    tl_depth--;
    return out;
}

void *tc_dataflow_query(const tc_lattice *lat, const tc_flow *flow, int32_t ref) {
    if (!lat || !lat->at_start) return NULL;
    if (lat->tag & UINT32_C(0xf0000000)) {
        fprintf(stderr, "typec: reserved dataflow lattice tag bits\n"); abort();
    }
    if (!flow || ref == TC_REF_NONE) return lat ? lat->at_start(lat->ctx) : NULL;
    tc_lattice keyed = *lat;
    if (keyed.reset_on_closure) keyed.tag |= UINT32_C(0x80000000);
    if (keyed.reset_at_effect) keyed.tag |= UINT32_C(0x40000000);
    if (keyed.can_follow_null) keyed.tag |= UINT32_C(0x20000000);
    if (keyed.through_dead) keyed.tag |= UINT32_C(0x10000000);
    /* A lattice's at_assign may itself type an expression, which can re-enter here.
     * Save the outer walk's depth and loop stack so a nested query neither loses the
     * outer depth budget nor pops frames the outer walk still owns. */
    int saved_loops = tl_nloops, saved_depth = tl_depth, saved_limit = tl_limit_hit, saved_visits = tl_visits;
    if (keyed.budget) tl_visits = 0;
    if (!tl_depth) tl_limit_hit = 0;    /* outermost query: fresh "reported once" flag.
                                         * The depth budget is NOT reset for a nested query —
                                         * it is the only thing that stops two lattices from
                                         * calling each other forever (`x = y` / `y = x`). */
    dfres r = query(&keyed, flow, ref);
    tl_nloops = saved_loops; tl_depth = saved_depth; tl_limit_hit = saved_limit; tl_visits = saved_visits;
    if (r.unsettled && saved_depth) tl_unsettled = 1;
    if (!tl_nloops) prov_purge();      /* no loop resolution is open: provisionals expire */
    return r.fact;
}

/* ---- reachability ------------------------------------------------------- */

/* A plain graph search, not a lattice query: no depth limit can turn a long body into a
 * wrong answer, and a loop's back edge needs no convergence. Nodes proved reachable are
 * remembered, so asking statement by statement through one body stays linear. */
enum { TC_REF_REACHABLE = -2 };

static void seen_grow(void) {
    uint32_t nmask = tl_seen ? tl_seenmask * 2 + 1 : 1023;
    seen_ent *nt = calloc((size_t)nmask + 1, sizeof *nt);
    if (!nt) { fprintf(stderr, "typec: out of memory in flow analysis\n"); abort(); }
    for (uint32_t i = 0; tl_seen && i <= tl_seenmask; i++) {
        if (tl_seen[i].gen != tl_seengen) continue;
        uint32_t h = (tl_seen[i].id * 2654435761u) & nmask;
        while (nt[h].gen) h = (h + 1) & nmask;
        nt[h] = tl_seen[i];
    }
    free(tl_seen); tl_seen = nt; tl_seenmask = nmask;
}

/* Marks `id` seen; 1 when this search had already seen it. */
static int seen_mark(uint32_t id) {
    if (!tl_seen || (tl_seenused + 1) * 2 > tl_seenmask) seen_grow();
    uint32_t h = (id * 2654435761u) & tl_seenmask;
    while (tl_seen[h].gen == tl_seengen) {
        if (tl_seen[h].id == id) return 1;
        h = (h + 1) & tl_seenmask;
    }
    tl_seen[h].id = id; tl_seen[h].gen = tl_seengen; tl_seenused++;
    return 0;
}

static void work_push(const tc_flow *f) {
    if (tl_nwork == tl_workcap) {
        int nc = tl_workcap ? tl_workcap * 2 : 64;
        const tc_flow **nw = realloc(tl_work, sizeof *nw * (size_t)nc);
        if (!nw) { fprintf(stderr, "typec: out of memory in flow analysis\n"); abort(); }
        tl_work = nw; tl_workcap = nc;
    }
    tl_work[tl_nwork++] = f;
}

int tc_dataflow_reachable(const tc_lattice *L, const tc_flow *flow) {
    if (!flow) return 1;
    void *hit;
    if (cache_get(flow->id, TC_REF_REACHABLE, TC_DF_REACH, 0, &hit, NULL)) return 1;
    if (++tl_seengen == 0) {
        if (tl_seen) memset(tl_seen, 0, sizeof *tl_seen * ((size_t)tl_seenmask + 1));
        tl_seengen = 1;
    }
    tl_seenused = 0;
    tl_nwork = 0;
    int path0 = tl_npath, in_chain = 1, found = 0;
    work_push(flow);
    while (tl_nwork && !found) {
        const tc_flow *f = tl_work[--tl_nwork];
        for (;;) {
            if (!f || (f->flags & TC_FLOW_START) || f == L->anchor) { found = 1; break; }
            if (cache_get(f->id, TC_REF_REACHABLE, TC_DF_REACH, 0, &hit, NULL)) { found = 1; break; }
            if (seen_mark(f->id)) break;
            if (f->flags & TC_FLOW_UNREACHABLE) break;
            if (f->flags & TC_FLOW_NULL_GUARD) {
                if (L->can_follow_null && f->node &&
                    !L->can_follow_null(L->ctx, f->node->a, (f->flags & TC_FLOW_TRUE_COND) != 0)) break;
            } else if (f->flags & TC_FLOW_CONDITION) {
                if (cond_is_dead(f)) break;
            } else if (f->flags & TC_FLOW_CALL) {
                if (L->at_call && L->at_call(L->ctx, f)) break;
            } else if (f->flags & TC_FLOW_MATCH_BYPASS) {
                if (bypass_is_closed(f)) break;
            }
            if (in_chain) path_push(f->id);
            if (f->flags & TC_FLOW_LABEL) {
                in_chain = 0;
                for (const tc_flow_edge *e = f->antecedents; e; e = e->next) work_push(e->flow);
                break;
            }
            f = f->antecedent;
        }
    }
    if (found && !L->anchor) {
        for (int i = path0; i < tl_npath; i++) cache_put(tl_path[i], TC_REF_REACHABLE, TC_DF_REACH, 0, (void *)flow, 0);
    }
    tl_npath = path0;
    return found;
}

void tc_dataflow_unsettled(void) { tl_unsettled = 1; }

void *tc_dataflow_at_use(const tc_lattice *lat, const tc_expr *use) {
    if (!lat || !lat->at_start) return NULL;
    if (!use || !use->flow) return lat->at_start(lat->ctx);
    const tc_flow_use *u = (const tc_flow_use *)use->flow;
    return tc_dataflow_query(lat, u->flow, u->ref);
}
