#include "tc_an_in.h"

static void value(an_walk *w, const an_site *q, an_ref r, uint32_t args, int nargs, uint64_t mask, int32_t origin, an_effects *out, uint32_t res, int nres);

static an_set bare(an_walk *w, an_set s) { return an_marked(w, s, 0, AN_MARKS); }

static void add(an_walk *w, an_set *into, an_set v) {
    an_set all = an_union(w, *into, v);
    *into = all;
}

static an_set inputs(an_walk *w, an_set fns, uint32_t args, int nargs) {
    an_set all = bare(w, fns);
    for (int i = 0; i < nargs; i++) all = an_union(w, all, bare(w, w->sets.at[args + (uint32_t)i]));
    return all;
}

static void qrun(an_walk *w, uint32_t obj, uint32_t args, int nargs, uint64_t mask, int type, an_effects *out) {
    an_qrun q = { obj, w->qargs.n, (uint32_t)nargs, mask, type };
    for (int i = 0; i < nargs; i++) AN_PUSH(w->qargs, w->sets.at[args + (uint32_t)i]);
    AN_PUSH(w->qruns, q);
    out->qn++;
}

static void unknown(an_walk *w, const an_site *q, an_set fns, uint32_t args, int nargs, uint64_t mask, int32_t origin, an_effects *out, uint32_t res,
                    int nres, int limit) {
    an_set all = inputs(w, fns, args, nargs), held = limit ? an_reach(w, all) : all;
    if (out->captures && !limit) {
        held = (an_set){ 0, 0 };
        for (int i = 0; i < nargs; i++) held = an_union(w, held, w->sets.at[args + (uint32_t)i]);
    }
    if (limit) out->limited = 1;
    if (limit) add(w, &out->writes, bare(w, held));
    else
        for (uint32_t i = 0; i < fns.n; i++) qrun(w, an_obj_of(w->refs.at[fns.at + i]), args, nargs, mask, q->type, out);
    for (int i = 0; i < nargs; i++)
        if (mask & tc_ops_mut_bit(i)) add(w, &out->writes, bare(w, an_reach_but(w, w->sets.at[args + (uint32_t)i], fns, AN_BUT_REST | AN_BUT_WHOLE)));
    for (int k = 0; k < nres; k++) {
        uint32_t obj = an_made(w, q->keyall ? q->held : q->at, (int32_t)an_salted(origin, q->salt), k, AN_F_BLOB);
        an_hold(w, obj, AN_P_HELD, held, 0);
        an_gain(w, res, k, an_one(w, an_mk(obj, 0)));
        if (limit) an_gain(w, res, k, held);
    }
}

static int runs(an_walk *w, const an_site *q, int b, const an_facts *f, uint32_t map, an_effects *out) {
    const struct tc_an *an = w->an;
    int grew = 0;
    uint32_t seen = w->grow;
    for (uint32_t r = 0; r < f->nruns; r++) {
        const an_obj *nodes = an->fnodes.at + f->nodes;
        const an_run copy = an->fruns.at[f->runs + r];
        const an_run *run = &copy;
        if (out->captures && run->owner) continue;
        uint32_t args = an_room(w, (int)run->nargs), res = an_room(w, (int)run->nres);
        for (uint32_t i = 0; i < run->nargs; i++) {
            an_set got = an_map_set(w, map, an->fsets.at[run->args + i]);
            w->sets.at[args + i] = got;
        }
        an_set fns = an_map_set(w, map, run->fn);
        an_site inner = *q;
        inner.salt = an_run_salt(run);
        inner.type = (int)run->type;
        inner.several = q->several || run->several || q->salt != 0;
        inner.keyall = q->keyall || (q->held && an_held_run(f, nodes, run));
        for (uint32_t i = 0; i < fns.n; i++) value(w, &inner, w->refs.at[fns.at + i], args, (int)run->nargs, run->mask, run->origin, out, res, (int)run->nres);
        int filled = an_fill_given(w, f, map, run, res);
        w->sets.n = args;
        if (filled || seen != w->grow) { grew |= filled | an_remap(w, q, b, f, map); seen = w->grow; }
    }
    return grew;
}

static uint64_t mixed(const an_walk *w, uint64_t h, an_set s) {
    h = (h ^ s.n) * 1099511628211ull;
    for (uint32_t i = 0; i < s.n; i++) h = (h ^ w->refs.at[s.at + i]) * 1099511628211ull;
    return h;
}

static uint64_t query_key(const an_walk *w, const an_site *q, int b, an_ref fn, uint32_t args, int nargs, uint64_t mask) {
    uint64_t h = (1469598103934665603ull ^ (uint64_t)b ^ (uint64_t)fn << 24) * 1099511628211ull;
    h = (h ^ mask ^ (uint64_t)q->salt << 32 ^ (uint64_t)(uint32_t)q->held << 1 ^ (uint64_t)q->keyall) * 1099511628211ull;
    h = (h ^ (uint64_t)w->in ^ (uint64_t)(uint32_t)w->rec << 8) * 1099511628211ull;
    for (int i = 0; i < nargs; i++) h = mixed(w, h, w->sets.at[args + (uint32_t)i]);
    return h;
}

static int query_known(an_walk *w, uint64_t key, int b, an_effects *out, uint32_t res, int nres) {
    uint32_t at = an_index_find(&w->qindex, w->qmemo.at, sizeof *w->qmemo.at, w->qmemo.n, key);
    if (at == UINT32_MAX) return 0;
    an_qmemo m = w->qmemo.at[at];
    if (m.body != b || m.scope != w->qscope || m.grow != an_stamp(w) || m.nres < (uint32_t)nres) return 0;
    add(w, &out->writes, m.writes);
    if (m.need) out->need = 1;
    if (m.limited) out->limited = 1;
    if (m.grant) out->grant = m.grant;
    for (uint32_t k = m.qfrom; k < m.qto; k++) { an_qrun r = w->qruns.at[k]; AN_PUSH(w->qruns, r); out->qn++; }
    for (int k = 0; k < nres; k++) an_gain(w, res, k, w->qkept.at[m.res + (uint32_t)k]);
    return 1;
}

static void body(an_walk *w, const an_site *q, int b, an_ref fn, uint32_t args, int nargs, uint64_t mask, int32_t origin, an_effects *out, uint32_t res,
                 int nres) {
    const struct tc_an *an = w->an;
    const an_facts *f = &an->facts[b];
    int ready = an_ready(w, b);
    if (!ready) return;
    if (ready > 0 && an_covered(w, b, an_obj_of(fn), (an_set){ 0, 0 }, args, nargs, 1)) {
        out->limited = 1;
        for (int k = 0; k < nres; k++) an_gain(w, res, k, an_reach(w, inputs(w, an_one(w, fn), args, nargs)));
        return;
    }
    if (ready < 0 || (f->flags & AN_FACT_STRICT) || w->nested >= AN_MAX_NESTED) {
        unknown(w, q, an_one(w, fn), args, nargs, mask, origin, out, res, nres, 1);
        return;
    }
    uint64_t key = query_key(w, q, b, fn, args, nargs, mask);
    if (query_known(w, key, b, out, res, nres)) return;
    alias_fact_mark temporary = an_alias_mark(an);
    an_facts specialized;
    int report = w->report, check = w->alias_check, error = w->alias_error;
    w->report = 0; w->alias_check = 1; w->alias_error = 0;
    int aliases = an_alias_facts(w, q, b, f, (an_set){ 0, 0 }, args, nargs, fn, 1, &specialized);
    int uncertain = aliases < 0 || w->alias_error;
    w->report = report; w->alias_check = check; w->alias_error = error;
    if (uncertain) {
        an_alias_reset(w->an, temporary);
        unknown(w, q, an_one(w, fn), args, nargs, mask, origin, out, res, nres, 1);
        return;
    }
    if (aliases) f = &specialized;
    const tc_ops_body *t = &w->p->bodies[b];
    uint32_t map = an_room(w, (int)f->nnodes), qfrom = w->qruns.n, kept = w->qkept.n;
    for (int k = 0; k < nres; k++) AN_PUSH(w->qkept, ((an_set){ 0, 0 }));
    w->maps++;
    an_enter(w, b, an_obj_of(fn), (an_set){ 0, 0 }, args, nargs, 1);
    w->apps++;
    for (uint32_t i = 0; i < f->nnodes; i++) an_map_node(w, q, b, f, map, i, (an_set){ 0, 0 }, args, nargs, fn, 1);
    an_map_edges(w, q, t, f, map, 1, 0);
    for (int round = 0; f->nruns && runs(w, q, b, f, map, out); round++) {
        if (round < 2) continue;
        an_remap_unknown(w, f, map);
        out->limited = 1;
        break;
    }
    if (f->nruns) an_map_edges(w, q, t, f, map, 1, 0);
    add(w, &out->writes, an_map_sure(w, map, f->writes, 0));
    add(w, &out->writes, an_map_sure(w, map, f->swrites, 0));
    if (!out->captures) {
        add(w, &out->writes, an_map_sure(w, map, f->owrites, 0));
        add(w, &out->writes, bare(w, an_reach(w, an_map_set(w, map, f->okeeps))));
    }
    if (out->stores) an_map_edges(w, q, t, f, map, 0, 0);
    for (uint32_t i = 0; out->stores && !out->qualified && !out->grant && i < f->nretention; i++) {
        an_retention r = an->fretention.at[f->retention + i];
        if (!(r.mode & (RETAIN_RUN | RETAIN_CONTENTS | RETAIN_WRITE)) || (r.mode & (RETAIN_CALL | RETAIN_USE | RETAIN_STORE))) continue;
        out->grant = an_hidden_grant(w, an_map_set(w, map, r.objects), r.type);
    }
    if (out->qualified) {
        for (uint32_t i = 0; i < f->nedges; i++) {
            an_edge edge = an->fedges.at[f->edges + i];
            an_set to = an_map_set(w, map, edge.to), targets = w->sets.at[map + edge.obj];
            for (uint32_t j = 0; j < targets.n; j++)
                an_hold(w, an_obj_of(w->refs.at[targets.at + j]), edge.part, to, edge.flags);
        }
    }
    for (uint32_t i = 0; i < f->nneeds && !out->need; i++) {
        an_need need = an->fneeds.at[f->needs + i];
        if (need.kind < AN_NEED_SHARED_WRITE) continue;
        uint32_t a = an_room(w, (int)need.nargs);
        for (uint32_t k = 0; k < need.nargs; k++) { an_set got = an_map_set(w, map, an->fsets.at[need.args + k]); w->sets.at[a + k] = got; }
        out->need = (uint32_t)an_share_need_hit(w, &need, w->sets.at[map + need.p], w->sets.at[map + need.w], a);
        w->sets.n = a;
    }
    for (int k = 0; k < nres && (uint32_t)k < f->nresults; k++) {
        an_set got = an_map_set(w, map, an->fsets.at[f->results + (uint32_t)k]);
        an_gain(w, res, k, got);
        w->qkept.at[kept + (uint32_t)k] = got;
    }
    an_qmemo done = { key, an_stamp(w), b, w->qscope, out->writes, out->need, qfrom, w->qruns.n, kept, (uint32_t)nres, out->limited, out->grant };
    AN_PUSH(w->qmemo, done);
    an_index_put(&w->qindex, w->qmemo.at, sizeof *w->qmemo.at, w->qmemo.n, key);
    w->nested--;
    w->sets.n = map;
    an_alias_reset(w->an, temporary);
}

static void resume(an_walk *w, const an_site *q, an_ref r, uint32_t args, int nargs, uint64_t mask, int32_t origin, an_effects *out, uint32_t res,
                   int nres) {
    uint32_t obj = an_obj_of(r);
    if (!out->captures) add(w, &out->writes, an_one(w, an_mk(obj, AN_SURE)));
    an_set fns = an_read(w, an_one(w, an_mk(obj, 0)), AN_P_COROFN);
    if (!fns.n) { unknown(w, q, an_one(w, an_mk(obj, 0)), args, nargs, mask, origin, out, res, nres, 1); return; }
    for (uint32_t i = 0; i < fns.n; i++) {
        an_ref fn = w->refs.at[fns.at + i];
        an_obj fo = w->objs.at[an_obj_of(fn)];
        if (fo.kind != AN_K_MADE || !(fo.flags & AN_F_FN) || fo.fn < 0) {
            unknown(w, q, an_one(w, fn), args, nargs, mask, origin, out, res, nres, 0);
            continue;
        }
        int n = w->p->bodies[fo.fn].nparams;
        uint32_t all = an_room(w, n);
        for (int k = 0; k < n; k++) {
            const an_edge *e = an_edge_of(w, obj, AN_P_ARG + (uint32_t)k);
            an_set held = e ? e->to : (an_set){ 0, 0 };
            if (k < nargs) held = an_union(w, held, w->sets.at[args + (uint32_t)k]);
            w->sets.at[all + (uint32_t)k] = held;
        }
        an_site inner = *q;
        inner.held = an_held_key(obj); inner.keyall = 0; inner.salt = 0;
        {   /* as in `resume`: an instance made in a loop is another instance each round */
            an_obj inst = w->objs.at[obj];
            if ((an_more(w, obj) & AN_M_SEVERAL) || (inst.kind == AN_K_MADE && (inst.a < 0 || inst.a >= w->b->nops || (w->opf.at[inst.a] & AN_OP_LOOP)))) inner.instances = 1;
        }
        body(w, &inner, fo.fn, fn, all, n, mask, origin, out, res, nres);
        w->sets.n = all;
    }
}

static void value(an_walk *w, const an_site *q, an_ref r, uint32_t args, int nargs, uint64_t mask, int32_t origin, an_effects *out, uint32_t res, int nres) {
    uint32_t obj = an_obj_of(r);
    an_obj ob = w->objs.at[obj];
    if (ob.flags & AN_F_NONE) return;
    if (ob.kind == AN_K_MADE && (ob.flags & AN_F_CORO)) resume(w, q, r, args, nargs, mask, origin, out, res, nres);
    else if (ob.kind == AN_K_MADE && (ob.flags & AN_F_FN) && ob.fn >= 0) body(w, q, ob.fn, out->qualified ? r : an_mk(obj, 0), args, nargs, mask, origin, out, res, nres);
    else if (ob.kind == AN_K_MADE && (ob.flags & AN_F_FN)) unknown(w, q, (an_set){ 0, 0 }, args, nargs, mask, origin, out, res, nres, 0);
    else if (ob.kind != AN_K_MADE || (ob.flags & AN_F_BLOB)) unknown(w, q, an_one(w, an_mk(obj, 0)), args, nargs, mask, origin, out, res, nres, 0);
}

static an_effects query(an_walk *w, an_ref r, uint32_t args, int nargs, uint64_t mask, uint32_t res, int nres, uint32_t stores, uint32_t captures, uint32_t qualified) {
    an_effects e = { { 0, 0 }, w->qruns.n, 0, 0, stores, 0, captures, qualified, 0 };
    an_site q = { NULL, AN_SITE_QUERY, NULL, NULL, 0, 0, 0, TC_OPS_NONE, 0, 0, 0, 0 };
    uint32_t base = w->sets.n, scope = w->qscope, memo = w->qmemo.n, kept = w->qkept.n;
    if (qualified) q.salt = 0x6a09e667u;
    w->qscope = ++w->qscopes;
    w->blind++;                                  /* when the value runs is not known here */
    value(w, &q, qualified ? r : an_mk(an_obj_of(r), 0), args, nargs, mask, INT32_MIN + 7, &e, res, nres);
    w->blind--;
    w->sets.n = base;
    w->qscope = scope; w->qmemo.n = memo; w->qkept.n = kept;
    return e;
}

an_effects an_effects_of(an_walk *w, an_ref r, uint32_t args, int nargs, uint64_t mask) { return query(w, r, args, nargs, mask, 0, 0, 0, 0, 0); }

an_effects an_effects_given(an_walk *w, an_ref r, uint32_t args, int nargs, uint64_t mask, uint32_t res, int nres) {
    return query(w, r, args, nargs, mask, res, nres, 1, 0, 0);
}

an_effects an_effects_captures(an_walk *w, an_ref r, uint32_t args, int nargs, uint64_t mask) {
    return query(w, r, args, nargs, mask, 0, 0, 0, 1, 0);
}

an_effects an_effects_const(an_walk *w, an_ref r, uint32_t args, int nargs, uint64_t mask, uint32_t res, int nres) {
    return query(w, r, args, nargs, mask, res, nres, 1, 0, 1);
}
