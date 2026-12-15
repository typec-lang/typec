#include "tc_an_in.h"

an_set an_records(const an_walk *w) { return w->cur[w->b->nslots]; }

static int outside(const an_obj *o) { return o->kind != AN_K_MADE && o->kind != AN_K_GLOBAL; }

static int named(const an_obj *o) { return outside(o) && o->kind != AN_K_UNKNOWN && !(o->flags & AN_F_BLOB); }

static uint32_t marks_of(const an_walk *w, an_set recs, uint32_t *i) {
    uint32_t r = w->refs.at[recs.at + *i] >> 4, m = 0;
    for (; *i < recs.n && w->refs.at[recs.at + *i] >> 4 == r; (*i)++) m |= w->refs.at[recs.at + *i] & 15;
    return m;
}

an_set an_records_join(an_walk *w, an_set a, an_set b) {
    if (a.at == b.at && a.n == b.n) return a;
    uint32_t mark = w->tmp.n, i = 0, k = 0;
    while (i < a.n || k < b.n) {
        uint32_t ra = i < a.n ? w->refs.at[a.at + i] >> 4 : UINT32_MAX, rb = k < b.n ? w->refs.at[b.at + k] >> 4 : UINT32_MAX;
        uint32_t r = ra < rb ? ra : rb, m = ra == rb ? 0 : AN_SH_MAYBE;
        if (ra == r) m |= marks_of(w, a, &i);
        if (rb == r) m |= marks_of(w, b, &k);
        AN_PUSH(w->tmp, r << 4 | m);
    }
    return an_seal(w, mark);
}

static void set_entry(an_walk *w, uint32_t r, int keep, uint32_t m) {
    an_set recs = an_records(w);
    uint32_t mark = w->tmp.n;
    for (uint32_t i = 0; i < recs.n; i++) if (w->refs.at[recs.at + i] >> 4 != r) AN_PUSH(w->tmp, w->refs.at[recs.at + i]);
    if (keep) AN_PUSH(w->tmp, r << 4 | m);
    w->cur[w->b->nslots] = an_seal(w, mark);
}

void an_share_end(an_walk *w, uint32_t r) { set_entry(w, r, 0, 0); }

void an_share_loosen(an_walk *w, uint32_t r) {
    an_set recs = an_records(w);
    for (uint32_t i = 0; i < recs.n; i++) if (w->refs.at[recs.at + i] >> 4 == r) { set_entry(w, r, 1, AN_SH_MAYBE); return; }
}

void an_share_given(an_walk *w, an_set v) {
    an_set recs = an_records(w), reach = { 0, 0 };
    for (uint32_t i = 0; i < recs.n && v.n;) {
        uint32_t r = w->refs.at[recs.at + i] >> 4, m = marks_of(w, recs, &i), h = w->shares.at[r].handle;
        if ((m & AN_SH_MAYBE) || !h || h == UINT32_MAX || (w->shares.at[r].flags & AN_SH_FROZEN)) continue;
        if (!reach.n) reach = an_reach_all(w, v);
        for (uint32_t k = 0; k < reach.n; k++)
            if (an_obj_of(w->refs.at[reach.at + k]) == h) { an_set all = an_union(w, w->given, an_one(w, r << 4)); w->given = all; break; }
    }
}

void an_share_settle(an_walk *w) {
    for (uint32_t i = 0; i < w->given.n; i++) an_share_loosen(w, w->refs.at[w->given.at + i] >> 4);
    w->given = (an_set){ 0, 0 };
}

static void stamp_set(an_walk *w, an_set reach) {
    if (w->objs.n > w->stampcap) {
        uint32_t cap = w->stampcap;
        w->stamp = an_grow(w->stamp, &cap, w->objs.n, sizeof *w->stamp);
        memset(w->stamp + w->stampcap, 0, sizeof *w->stamp * (cap - w->stampcap));
        w->stampcap = cap;
    }
    if (++w->sepoch == 0) { memset(w->stamp, 0, sizeof *w->stamp * w->stampcap); w->sepoch = 1; }
    for (uint32_t i = 0; i < reach.n; i++) w->stamp[an_obj_of(w->refs.at[reach.at + i])] = w->sepoch;
    w->stamped = UINT32_MAX;
}

static int within(const an_walk *w, uint32_t obj) {
    if (an_several_above(w, obj)) return 0;
    for (;;) {
        if (obj < w->stampcap && w->stamp[obj] == w->sepoch) return 1;
        an_obj o = w->objs.at[obj];
        if (o.kind != AN_K_PART && o.kind != AN_K_REST) return 0;
        const an_edge *e = o.kind == AN_K_PART ? an_edge_of(w, (uint32_t)o.a, (uint32_t)o.b) : NULL;
        if (o.kind == AN_K_PART && (o.b == AN_P_OWNED || (e && (o.b != AN_P_ELEMENT || (e->flags & AN_E_CHANGED))))) return 0;
        obj = (uint32_t)o.a;
    }
}

static int all_within(const an_walk *w, an_set v) {
    for (uint32_t i = 0; i < v.n; i++) if (an_many(w, w->refs.at[v.at + i]) || !within(w, an_obj_of(w->refs.at[v.at + i]))) return 0;
    return v.n > 0;
}

static an_set stamp_record(an_walk *w, uint32_t r) {
    if (w->shares.at[r].grow != w->grow) {
        an_set reach = an_reach_sure(w, w->shares.at[r].roots);
        w->shares.at[r].reach = reach;
        w->shares.at[r].grow = w->grow;
    }
    an_set reach = w->shares.at[r].reach;
    if (w->stamped == r && w->stampgrow == w->grow) return reach;
    stamp_set(w, reach);
    w->stamped = r; w->stampgrow = w->grow;
    return reach;
}

static int own_final(const an_walk *w, uint32_t r) {
    uint32_t h = w->shares.at[r].handle;
    return w->in == AN_IN_OWNER && (w->shares.at[r].flags & AN_SH_FROZEN) && (w->own_handle == UINT32_MAX || h == w->own_handle || h == UINT32_MAX);
}

static an_set recs_of(an_walk *w) { return w->in == AN_IN_CHILD ? an_one(w, (uint32_t)w->rec << 4) : an_records(w); }

static int parent_reaches(an_walk *w, an_set v) {
    an_set all = { 0, 0 };
    for (int i = 0; i < w->b->nslots; i++) all = an_union(w, all, w->cur[i]);
    stamp_set(w, an_reach(w, all));
    for (uint32_t i = 0; i < v.n; i++) {
        uint32_t obj = an_obj_of(w->refs.at[v.at + i]);
        if (!outside(&w->objs.at[obj]) && !within(w, obj)) return 0;
    }
    return 1;
}

static int hit(an_walk *w, an_set v, uint32_t *rec) {
    an_set recs = recs_of(w);
    for (uint32_t i = 0; i < recs.n && v.n;) {
        uint32_t r = w->refs.at[recs.at + i] >> 4, m = marks_of(w, recs, &i);
        if ((m & AN_SH_MAYBE) || own_final(w, r)) continue;
        stamp_record(w, r);
        if (!all_within(w, v) || (w->in == AN_IN_OWNER && (w->shares.at[r].flags & AN_SH_OWNER) && !parent_reaches(w, v))) continue;
        *rec = r;
        return 1;
    }
    return 0;
}

static void need_tops(an_walk *w, uint32_t kind, an_set reach, uint32_t obj, uint32_t args, uint32_t nargs, uint64_t mask) {
    uint32_t mark = w->tmp2.n;
    for (uint32_t i = 0; i < reach.n; i++) {
        uint32_t top = an_obj_of(w->refs.at[reach.at + i]);
        an_obj o = w->objs.at[top];
        if (an_several_above(w, top) || an_several_above(w, obj)) continue;
        if (named(&o) && ((o.kind != AN_K_PART && o.kind != AN_K_REST) || !within(w, (uint32_t)o.a))) AN_PUSH(w->tmp2, top);
    }
    for (uint32_t i = mark; i < w->tmp2.n; i++) an_need_add(w, kind, w->tmp2.at[i], obj, args, nargs, mask);
    w->tmp2.n = mark;
}

static uint32_t single(const an_walk *w, an_set v) {
    for (uint32_t i = 1; i < v.n; i++) if (an_obj_of(w->refs.at[v.at + i]) != an_obj_of(w->refs.at[v.at])) return UINT32_MAX;
    return v.n ? an_obj_of(w->refs.at[v.at]) : UINT32_MAX;
}

static void say_hit(an_walk *w, const tc_op *o, const an_via *via, uint32_t r) {
    const tc_op *at = via && via->at ? via->at : o;
    uint32_t line = w->shares.at[r].line;
    if (w->in == AN_IN_CHILD)
        an_say(w, w->in_at->line, w->in_at->col, TC_RULE_SHARING_SHARED_WRITE, "this spawned function writes what it captures: its parent shares that data");
    else if (w->shares.at[r].flags & AN_SH_FROZEN)
        an_say(w, at->line, at->col, TC_RULE_SHARING_SHARED_WRITE, "this write changes the final value of a shared owner: it is frozen");
    else if (w->in == AN_IN_OWNER)
        an_say(w, w->in_at->line, w->in_at->col, TC_RULE_SHARING_SHARED_WRITE, "this 'when' body runs in the owner and writes data shared with the process started on line %u", line);
    else if (via && via->name)
        an_say(w, at->line, at->col, TC_RULE_SHARING_SHARED_WRITE, "'%.*s' writes data shared with the process spawned on line %u", via->namelen, via->name, line);
    else
        an_say(w, at->line, at->col, TC_RULE_SHARING_SHARED_WRITE, "this write changes data shared with the process spawned on line %u", line);
}

static void add_to(an_walk *w, an_set *into, an_set v, uint32_t marks) {
    uint32_t mark = w->tmp.n;
    for (uint32_t i = 0; i < v.n; i++) {
        uint32_t obj = an_obj_of(w->refs.at[v.at + i]);
        if (outside(&w->objs.at[obj])) AN_PUSH(w->tmp, an_mk(obj, marks));
    }
    an_set all = an_union(w, *into, an_seal(w, mark));
    if (all.n != into->n) w->grow++;
    *into = all;
}

void an_share_write(an_walk *w, const tc_op *o, an_set v, const an_via *via) {
    if (w->unsure) return;
    uint32_t mark = w->tmp.n, r;
    for (uint32_t i = 0; i < v.n; i++) if (!(w->objs.at[an_obj_of(w->refs.at[v.at + i])].flags & AN_F_NONE)) AN_PUSH(w->tmp, w->refs.at[v.at + i]);
    v = an_seal(w, mark);
    uint32_t one = single(w, v);
    if (w->in == AN_IN_OWNER) add_to(w, &w->owrites, v, one != UINT32_MAX ? AN_SURE : 0);
    if (hit(w, v, &r)) { say_hit(w, o, via, r); return; }
    if (w->in == AN_IN_CHILD || one == UINT32_MAX || !named(&w->objs.at[one])) return;
    an_set recs = an_records(w);
    for (uint32_t i = 0; i < recs.n;) {
        uint32_t rr = w->refs.at[recs.at + i] >> 4, m = marks_of(w, recs, &i);
        if (!(m & AN_SH_MAYBE) && !own_final(w, rr)) need_tops(w, AN_NEED_SHARED_WRITE, stamp_record(w, rr), one, 0, 0, 0);
    }
}

void an_swrite(an_walk *w, const tc_op *o, an_set v, const an_via *via) {
    v = an_written(w, v);
    an_share_write(w, o, v, via);
    if (w->in == AN_IN_PARENT && !w->quiet) add_to(w, &w->swrites, v, single(w, v) != UINT32_MAX && !w->unsure ? AN_SURE : 0);
}

void an_share_run(an_walk *w, an_set fns, uint32_t args, int nargs, uint64_t mask) {
    if (w->unsure) return;
    an_set recs = recs_of(w);
    for (uint32_t i = 0; i < recs.n;) {
        uint32_t r = w->refs.at[recs.at + i] >> 4, m = marks_of(w, recs, &i);
        if ((m & AN_SH_MAYBE) || own_final(w, r)) continue;
        an_set reach = stamp_record(w, r);
        for (uint32_t k = 0; k < fns.n; k++) need_tops(w, AN_NEED_SHARED_RUN, reach, an_obj_of(w->refs.at[fns.at + k]), args, (uint32_t)nargs, mask);
    }
}

static uint32_t keep_record(an_walk *w, int32_t site, int32_t origin, an_set roots, uint32_t line, uint32_t col, uint32_t flags) {
    uint32_t r = UINT32_MAX;
    for (uint32_t i = 0; i < w->shares.n && r == UINT32_MAX; i++) if (w->shares.at[i].site == site && w->shares.at[i].origin == origin) r = i;
    roots = an_marked(w, roots, 0, AN_MARKS & ~(uint32_t)AN_SURE);
    if (r == UINT32_MAX) {
        an_share sh = { site, origin, roots, { 0, 0 }, line, col, flags, UINT32_MAX, 0, 0, 0 };
        AN_PUSH(w->shares, sh);
        w->grow++;
        return w->shares.n - 1;
    }
    an_set all = an_union(w, w->shares.at[r].roots, roots);
    if (all.n != w->shares.at[r].roots.n || (w->shares.at[r].flags | flags) != w->shares.at[r].flags) w->grow++;
    w->shares.at[r].roots = all;
    w->shares.at[r].flags |= flags;
    w->shares.at[r].grow = UINT32_MAX;
    if (w->stamped == r) w->stamped = UINT32_MAX;
    return r;
}

void an_share_holder(an_walk *w, uint32_t r, an_set handle) {
    uint32_t h = handle.n == 1 ? an_obj_of(w->refs.at[handle.at]) : UINT32_MAX;
    if (!w->shares.at[r].handle) w->shares.at[r].handle = h;
    else if (w->shares.at[r].handle != h) w->shares.at[r].handle = UINT32_MAX;
}

static uint32_t in_left(const an_walk *w, uint32_t r) {
    for (uint32_t i = 0; i < w->left.n; i++) if (w->left.at[i] == r) return 1;
    return 0;
}

void an_share_keep(an_walk *w, int32_t site, int32_t origin, an_set roots, uint32_t line, uint32_t flags, an_set handle) {
    uint32_t r = keep_record(w, site, origin, roots, line, 0, flags & AN_SH_FROZEN);
    if (flags & AN_SH_FROZEN) an_share_holder(w, r, handle);
    if (in_left(w, r)) { w->shares.at[r].sure &= (flags & AN_SH_SURE) != 0; return; }
    AN_PUSH(w->left, r);
    w->shares.at[r].exits = w->exits;
    w->shares.at[r].sure = (flags & AN_SH_SURE) != 0;
}

void an_share_leave(an_walk *w) {
    an_set recs = an_records(w);
    w->exits++;
    for (uint32_t i = 0; i < recs.n;) {
        uint32_t r = w->refs.at[recs.at + i] >> 4, m = marks_of(w, recs, &i);
        if (w->shares.at[r].flags & AN_SH_LOCAL) continue;
        if (!in_left(w, r)) { AN_PUSH(w->left, r); w->shares.at[r].exits = 0; w->shares.at[r].sure = w->exits == 1; w->grow++; }
        w->shares.at[r].exits++;
        if (m & AN_SH_MAYBE) w->shares.at[r].sure = 0;
    }
}

int an_share_sure(const an_walk *w, uint32_t r) { return w->shares.at[r].sure && w->shares.at[r].exits == w->exits; }

static an_set read_only(an_walk *w) {
    an_set fixed = { 0, 0 };
    for (uint32_t r = 0; r < w->shares.n; r++) {
        uint32_t h = w->shares.at[r].handle;
        if ((w->shares.at[r].flags & AN_SH_FROZEN) && (w->own_handle == UINT32_MAX || h != w->own_handle))
            fixed = an_union(w, fixed, an_reach(w, w->shares.at[r].roots));
    }
    uint32_t mark = w->tmp.n;
    for (uint32_t i = 0; i < w->objs.n; i++) if (an_of_global(w, i)) AN_PUSH(w->tmp, an_mk(i, 0));
    return an_union(w, fixed, an_seal(w, mark));
}

static an_set payload(an_walk *w) {
    an_set fixed = read_only(w);
    uint32_t mark = w->tmp.n;
    for (uint32_t i = 0; i < w->edges.n; i++)
        if (w->edges.at[i].part == AN_P_OWNED && w->edges.at[i].to.n == 1) AN_PUSH(w->tmp, an_mk(an_obj_of(w->refs.at[w->edges.at[i].to.at]), AN_SURE));
    for (uint32_t i = 0; i < w->objs.n; i++)
        if (w->objs.at[i].kind == AN_K_PART && w->objs.at[i].b == AN_P_OWNED) AN_PUSH(w->tmp, an_mk(i, AN_SURE));
    an_set reach = an_reach_sure_but(w, an_seal(w, mark), fixed);
    for (uint32_t i = 0; i < reach.n; i++)
        if (!(w->objs.at[an_obj_of(w->refs.at[reach.at + i])].flags & AN_F_HANDLE)) AN_PUSH(w->tmp, w->refs.at[reach.at + i]);
    return an_seal(w, mark);
}

static void escape(an_walk *w, an_set given) {
    if (w->in != AN_IN_OWNER || !given.n || w->unsure) return;
    an_set kept = payload(w);
    if (!kept.n) return;
    an_set reach = an_reach_sure(w, given);
    stamp_set(w, kept);
    for (uint32_t i = 0; i < reach.n; i++) {
        if (!within(w, an_obj_of(w->refs.at[reach.at + i]))) continue;
        an_say(w, w->in_at->line, w->in_at->col, TC_RULE_SHARED_PAYLOAD_ESCAPE, "this 'when' body gives the owner's payload to another process: it must stay in its owner");
        return;
    }
}

void an_share_own_payload(an_walk *w, an_set roots, const tc_op *o) {
    if (w->in != AN_IN_PARENT || w->maybe || w->unsure || !(w->b->flags & TC_BODYF_WHEN) || !roots.n) return;
    int slot = 0;
    while (slot < w->b->nslots && w->b->slots[slot].kind != TC_SLOT_PARAM) slot++;
    if (slot == w->b->nslots) return;
    uint32_t x = an_object(w, AN_K_INPUT, slot, 0, 0), mark = w->tmp.n;
    an_set given = an_reach_sure(w, roots), fixed = read_only(w);
    for (uint32_t i = 0; i < w->objs.n; i++) if (an_root(w, i) == x) AN_PUSH(w->tmp, an_mk(i, AN_SURE));
    stamp_set(w, an_reach_sure_but(w, an_seal(w, mark), fixed));
    for (uint32_t i = 0; i < given.n; i++) {
        uint32_t obj = an_obj_of(w->refs.at[given.at + i]);
        if (outside(&w->objs.at[obj]) || (w->objs.at[obj].flags & AN_F_HANDLE) || !within(w, obj)) continue;
        an_say(w, o->line, o->col, TC_RULE_SHARED_PAYLOAD_ESCAPE, "this 'when' body gives the owner's payload to another process: it must stay in its owner");
        return;
    }
}

void an_transfer(an_walk *w, an_set v) {
    if (!v.n) return;
    an_set all = an_union(w, w->transfers, an_marked(w, v, 0, AN_MARKS));
    if (all.n != w->transfers.n) w->grow++;
    w->transfers = all;
}

static void gave(an_walk *w, an_set roots) {
    an_set reach = an_reach_sure(w, roots);
    stamp_set(w, reach);
    uint32_t mark = w->tmp.n;
    for (uint32_t i = 0; i < reach.n; i++) {
        an_obj o = w->objs.at[an_obj_of(w->refs.at[reach.at + i])];
        if (named(&o) && ((o.kind != AN_K_PART && o.kind != AN_K_REST) || !within(w, (uint32_t)o.a))) AN_PUSH(w->tmp, an_mk(an_obj_of(w->refs.at[reach.at + i]), AN_SURE));
    }
    an_set all = an_union(w, w->gave, an_seal(w, mark));
    if (all.n != w->gave.n) w->grow++;
    w->gave = all;
}

void an_share_gave(an_walk *w, an_set v) {
    if (w->in == AN_IN_CHILD || !v.n || w->unsure) return;
    escape(w, v);
    gave(w, v);
}

void an_share_inbound(an_walk *w, an_set v) {
    if (!v.n || w->unsure) return;
    an_set reach = an_reach_sure(w, v);
    uint32_t mark = w->tmp.n;
    for (uint32_t i = 0; i < reach.n; i++) {
        const an_obj *o = &w->objs.at[an_obj_of(w->refs.at[reach.at + i])];
        if (outside(o) && !(o->flags & AN_F_HANDLE)) AN_PUSH(w->tmp, an_mk(an_obj_of(w->refs.at[reach.at + i]), AN_SURE));
    }
    an_set all = an_union(w, w->okeeps, an_seal(w, mark));
    if (all.n != w->okeeps.n) w->grow++;
    w->okeeps = all;
}

uint32_t an_share_start(an_walk *w, int32_t site, int32_t origin, an_set roots, uint32_t line, uint32_t col, uint32_t flags) {
    an_exact_drop_reach(w, roots);
    if (w->in == AN_IN_CHILD && !(flags & AN_SH_FROZEN)) {
        uint32_t r = (uint32_t)w->rec;
        an_set all = an_union(w, w->shares.at[r].roots, an_marked(w, roots, 0, AN_MARKS & ~(uint32_t)AN_SURE));
        if (all.n != w->shares.at[r].roots.n) w->grow++;
        w->shares.at[r].roots = all; w->shares.at[r].grow = UINT32_MAX;
        w->stamped = UINT32_MAX;
        if (w->maybe || w->unsure) return r;
        r = keep_record(w, site, origin, roots, line, col, flags);
        set_entry(w, r, 1, 0);
        return r;
    }
    uint32_t r = keep_record(w, site, origin, roots, line, col, flags);
    set_entry(w, r, 1, w->maybe || w->unsure ? AN_SH_MAYBE : 0);
    an_set reach = an_reach(w, w->shares.at[r].roots);
    for (uint32_t i = 0; !(flags & AN_SH_LOCAL) && i < reach.n; i++)
        if (outside(&w->objs.at[an_obj_of(w->refs.at[reach.at + i])])) { w->flags |= AN_FACT_GIVES; break; }
    if (!(flags & (AN_SH_LOCAL | AN_SH_FROZEN))) { escape(w, roots); if (!w->unsure) gave(w, roots); }
    return r;
}

static int sure_written(an_walk *w, an_set writes) {
    for (uint32_t i = 0; i < writes.n; i++) {
        an_ref r = w->refs.at[writes.at + i];
        if ((r & AN_SURE) && within(w, an_obj_of(r))) return 1;
    }
    return 0;
}

int an_share_need_hit(an_walk *w, const an_need *need, an_set p, an_set wr, uint32_t args) {
    an_set sp = an_sure_of(w, p);
    if (!sp.n || !wr.n) return 0;
    if (need->kind == AN_NEED_SHARED_WRITE) { stamp_set(w, an_reach_sure(w, sp)); return all_within(w, wr); }
    for (uint32_t i = 0; i < wr.n; i++) {
        uint32_t qmark = w->qruns.n, amark = w->qargs.n;
        an_effects e = an_effects_of(w, w->refs.at[wr.at + i], args, (int)need->nargs, need->mask);
        stamp_set(w, an_reach_sure(w, sp));
        int h = e.need || sure_written(w, e.writes);
        w->qruns.n = qmark; w->qargs.n = amark;
        if (h) return 1;
    }
    return 0;
}

static void pass_runs(an_walk *w, const an_need *need, an_set sp, an_set wr, uint32_t args) {
    for (uint32_t i = 0; i < wr.n; i++) {
        uint32_t obj = an_obj_of(w->refs.at[wr.at + i]);
        if (named(&w->objs.at[obj])) {
            need_tops(w, AN_NEED_SHARED_RUN, an_reach_sure(w, sp), obj, args, need->nargs, need->mask);
            continue;
        }
        uint32_t qmark = w->qruns.n, amark = w->qargs.n;
        an_effects e = an_effects_of(w, w->refs.at[wr.at + i], args, (int)need->nargs, need->mask);
        an_set reach = an_reach_sure(w, sp);
        stamp_set(w, reach);
        for (uint32_t k = 0; k < e.qn; k++) {
            an_qrun q = w->qruns.at[e.qfirst + k];
            if (!named(&w->objs.at[q.obj])) continue;
            uint32_t a = an_room(w, (int)q.nargs);
            for (uint32_t j = 0; j < q.nargs; j++) w->sets.at[a + j] = w->qargs.at[q.args + j];
            need_tops(w, AN_NEED_SHARED_RUN, reach, q.obj, a, q.nargs, q.mask);
            w->sets.n = a;
        }
        w->qruns.n = qmark; w->qargs.n = amark;
    }
}

void an_share_need(an_walk *w, const an_via *via, const an_need *need, an_set p, an_set wr, uint32_t args) {
    if (w->unsure) return;
    if (an_share_need_hit(w, need, p, wr, args)) {
        if (w->in == AN_IN_CHILD)
            an_say(w, w->in_at->line, w->in_at->col, TC_RULE_SHARING_SHARED_WRITE, "this spawned function writes what it captures: its parent shares that data");
        else if (w->in == AN_IN_OWNER)
            an_say(w, w->in_at->line, w->in_at->col, TC_RULE_SHARING_SHARED_WRITE, "this 'when' body runs in the owner and writes data that it shares with a process");
        else
            an_say(w, via->at->line, via->at->col, TC_RULE_SHARING_SHARED_WRITE, "'%.*s' writes data that it shares with a process", via->namelen, via->name);
        return;
    }
    an_set sp = an_sure_of(w, p);
    if (w->in == AN_IN_CHILD || !sp.n || !named(&w->objs.at[an_obj_of(w->refs.at[sp.at])])) return;
    uint32_t one = single(w, wr);
    if (need->kind == AN_NEED_SHARED_RUN) pass_runs(w, need, sp, wr, args);
    else if (one != UINT32_MAX && named(&w->objs.at[one])) {
        an_set reach = an_reach_sure(w, sp);
        stamp_set(w, reach);
        need_tops(w, AN_NEED_SHARED_WRITE, reach, one, 0, 0, 0);
    }
}

void an_share_gives(an_walk *w, uint32_t facts) {
    if (w->in != AN_IN_CHILD && (facts & AN_FACT_GIVES)) w->flags |= AN_FACT_GIVES;
}

static int exact_part(uint32_t part) { return part != AN_P_ANY && part != AN_P_HELD && part != AN_P_SELF && part != AN_P_FIELDS; }

static int sure_step(const an_walk *w, const an_edge *e) {
    return exact_part(e->part) && e->to.n == 1 && ((e->flags & AN_E_SURE) || e->part == AN_P_OWNED) && an_one_object(w, an_obj_of(w->refs.at[e->to.at]));
}

static void start_add(an_walk *w, uint32_t rec, int global, const uint32_t *path, uint32_t npath, uint32_t line) {
    struct tc_an *an = w->an;
    for (uint32_t i = 0; i < an->starts.n; i++) {
        an_start o = an->starts.at[i];
        if (o.body != w->body || o.global != global || o.npath != npath || o.line != line) continue;
        uint32_t k = 0;
        while (k < npath && an->spath.at[o.path + k] == path[k]) k++;
        if (k == npath) return;
    }
    an_start s = { w->body, global, rec, an->spath.n, npath, line };
    for (uint32_t i = 0; i < npath; i++) AN_PUSH(an->spath, path[i]);
    AN_PUSH(an->starts, s);
}

static void start_walk(an_walk *w, uint32_t rec, int global, uint32_t obj, uint32_t *path, uint32_t depth, int covered, uint32_t line) {
    if (!covered && within(w, obj)) { start_add(w, rec, global, path, depth, line); covered = 1; }
    if (depth == AN_DEPTH) return;
    for (uint32_t k = w->efirst.at[obj]; k; k = w->edges.at[k - 1].next) {
        an_edge e = w->edges.at[k - 1];
        if (!sure_step(w, &e) || (covered && e.part != AN_P_OWNED)) continue;
        path[depth] = e.part;
        start_walk(w, rec, global, an_obj_of(w->refs.at[e.to.at]), path, depth + 1, 0, line);
    }
}

static void start_other(an_walk *w, int global, uint32_t obj, const uint32_t *path, uint32_t depth) {
    struct tc_an *an = w->an;
    uint32_t below[AN_DEPTH + 1], nbelow = 0, root = obj, known = 1;
    for (; w->objs.at[root].kind == AN_K_PART || w->objs.at[root].kind == AN_K_REST; root = (uint32_t)w->objs.at[root].a) {
        if (w->objs.at[root].kind == AN_K_REST || nbelow == AN_DEPTH) known = 0;
        else below[nbelow++] = (uint32_t)w->objs.at[root].b;
    }
    if (w->objs.at[root].kind != AN_K_GLOBAL || w->objs.at[root].a == global) return;
    for (uint32_t i = 0, n = an->starts.n; i < n; i++) {
        an_start e = an->starts.at[i];
        if (e.global != w->objs.at[root].a) continue;
        uint32_t to[AN_DEPTH + 1], nto = depth, k = 0;
        memcpy(to, path, sizeof *to * depth);
        while (known && k < nbelow && k < e.npath && an->spath.at[e.path + k] == below[nbelow - 1 - k]) k++;
        if (known && k < nbelow && k < e.npath) continue;
        for (; known && k < e.npath && nto < AN_DEPTH; k++) to[nto++] = an->spath.at[e.path + k];
        start_add(w, 0x80000000u | i, global, to, nto, e.line);
    }
}

static void start_globals(an_walk *w, int global, uint32_t obj, uint32_t *path, uint32_t depth) {
    start_other(w, global, obj, path, depth);
    if (depth == AN_DEPTH) return;
    for (uint32_t k = w->efirst.at[obj]; k; k = w->edges.at[k - 1].next) {
        an_edge e = w->edges.at[k - 1];
        if (!sure_step(w, &e)) continue;
        path[depth] = e.part;
        start_globals(w, global, an_obj_of(w->refs.at[e.to.at]), path, depth + 1);
    }
}

void an_starts_take(an_walk *w) {
    struct tc_an *an = w->an;
    uint32_t k = 0, path[AN_DEPTH + 1];
    for (uint32_t i = 0; i < an->starts.n; i++) if (an->starts.at[i].body != w->body) an->starts.at[k++] = an->starts.at[i];
    an->starts.n = k;
    for (int at = 0; k && at < w->b->nops; at++) {
        const tc_op *o = &w->b->ops[at];
        uint32_t one = o->kind == TC_OP_PUBLISH ? single(w, an_value(w, o->a)) : UINT32_MAX;
        if (one != UINT32_MAX) start_globals(w, (int)o->ref, one, path, 0);
    }
    for (uint32_t li = 0; li < w->left.n; li++) {
        uint32_t r = w->left.at[li];
        if (!an_share_sure(w, r) || (w->shares.at[r].flags & AN_SH_FROZEN)) continue;
        for (int at = 0; at < w->b->nops; at++) {
            const tc_op *o = &w->b->ops[at];
            uint32_t one = o->kind == TC_OP_PUBLISH ? single(w, an_value(w, o->a)) : UINT32_MAX;
            if (one == UINT32_MAX) continue;
            w->stamped = UINT32_MAX;
            stamp_record(w, r);
            start_walk(w, li, (int)o->ref, one, path, 0, 0, w->shares.at[r].line);
        }
    }
}

void an_starts_begin(an_walk *w) {
    const struct tc_an *an = w->an;
    for (uint32_t i = 0, end; i < an->starts.n; i = end) {
        an_start first = an->starts.at[i];
        uint32_t mark = w->tmp.n;
        for (end = i; end < an->starts.n && an->starts.at[end].body == first.body && an->starts.at[end].rec == first.rec; end++) {
            an_start s = an->starts.at[end];
            if (s.body == w->body) continue;
            uint32_t obj = an_object(w, AN_K_GLOBAL, s.global, 0, 0);
            for (uint32_t p = 0; p < s.npath; p++) obj = an_part(w, obj, an->spath.at[s.path + p]);
            AN_PUSH(w->tmp, an_mk(obj, an_one_object(w, obj) ? AN_SURE : 0));
        }
        an_set roots = an_seal(w, mark);
        if (roots.n) an_share_start(w, AN_SITE_START, (int32_t)i, roots, first.line, 0, AN_SH_LOCAL);
    }
}
