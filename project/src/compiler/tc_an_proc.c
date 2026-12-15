#include "tc_an_in.h"

static an_site site_of(an_walk *w, const tc_op *o, int at) {
    an_site s = { o, at, w->b->pool + o->args + 1, "this function", 13, 0, 0, TC_OPS_NONE };
    if (o->part == TC_TARGET_BODY) {
        const tc_ops_body *t = &w->p->bodies[o->ref];
        s.name = t->mname ? t->mname : t->name; s.namelen = t->mname ? t->mnamelen : t->namelen;
    } else if (o->part == TC_TARGET_VALUE) s.type = tc_ops_type_of(w->b, o->a);
    return s;
}

static an_set roots_of(an_walk *w, an_set v, an_set roots) {
    an_set bare = an_marked(w, v, 0, AN_MARKS), sure = an_sure_of(w, v);
    return an_union(w, roots, an_union(w, bare, sure));
}

void an_spawn(an_walk *w, int at) {
    const tc_op *o = &w->b->ops[at];
    int nargs, owner = o->kind == TC_OP_OWNER;
    int32_t origin = (int32_t)an_origin(w, at);
    uint32_t args = an_args(w, o, &nargs);
    an_set first = an_value(w, o->a), roots = roots_of(w, first, (an_set){ 0, 0 });
    for (int i = 0; i < nargs; i++) roots = roots_of(w, w->sets.at[args + (uint32_t)i], roots);
    an_transfer(w, roots);
    uint32_t handle = an_made(w, at, origin, 0, AN_F_HANDLE);
    uint32_t r = an_share_start(w, at, origin, roots, o->line, o->col, owner ? AN_SH_OWNER : 0);
    w->shares.at[r].handle = handle;
    an_share_own_payload(w, roots, o);
    int in = w->in, rec = w->rec, t = o->res >= 0 ? tc_ops_type_of(w->b, o->res) : TC_OPS_NONE;
    int nres = owner || t < 0 || w->p->types[t].nparts ? 1 : 0;
    const tc_op *in_at = w->in_at;
    uint32_t flags = w->flags, res = an_room(w, 1);
    an_site s = site_of(w, o, at);
    w->in = AN_IN_CHILD; w->rec = (int)r; w->in_at = o;
    if (o->part == TC_TARGET_BODY) an_apply(w, &s, (int)o->ref, first, args, nargs, 0, 0, res, nres);
    else if (o->part == TC_TARGET_VALUE) an_run_set(w, &s, origin, first, args, nargs, 0, res, nres);
    w->in = in; w->rec = rec; w->in_at = in_at; w->flags = flags;
    if (owner) {
        an_set value = an_marked(w, w->sets.at[res], 0, AN_MARKS & ~(uint32_t)AN_CONST);
        an_hold(w, handle, AN_P_OWNED, value, an_sure_of(w, value).n ? AN_E_SURE : 0);
        an_share_inbound(w, an_sure_of(w, value));
    } else an_hold(w, handle, AN_P_RESULT, an_marked(w, w->sets.at[res], 0, AN_MARKS), 0);
    w->sets.n = res;
    if (o->res >= 0) w->val[o->res] = an_one(w, an_mk(handle, 0));
}

static void end_all(an_walk *w, an_set handles, int maybe) {
    for (uint32_t i = 0; i < handles.n; i++) {
        an_obj o = w->objs.at[an_obj_of(w->refs.at[handles.at + i])];
        const tc_op *op = o.kind == AN_K_MADE && !o.idx && o.a >= 0 && o.a < w->b->nops && (uint32_t)o.b == an_origin(w, o.a) ? &w->b->ops[o.a] : NULL;
        if (op && op->kind == TC_OP_READ && (op->flags & TC_OPF_OWNER)) { end_all(w, an_value(w, op->a), maybe); continue; }
        for (uint32_t r = 0; r < w->shares.n; r++)
            if ((w->shares.at[r].site == o.a && w->shares.at[r].origin == o.b) || (w->shares.at[r].handle == an_obj_of(w->refs.at[handles.at + i]) && !(w->shares.at[r].flags & AN_SH_FROZEN))) {
                if (maybe) an_share_loosen(w, r); else an_share_end(w, r);
            }
    }
}

void an_owner_process(an_walk *w, int at) {
    const tc_op *o = &w->b->ops[at];
    uint32_t obj = an_made(w, at, (int32_t)an_origin(w, at), 0, AN_F_HANDLE);
    an_set value = an_read(w, an_value(w, o->a), AN_P_OWNED);
    an_hold(w, obj, AN_P_RESULT, value, 0);
    if (value.n) {
        uint32_t r = an_share_start(w, at, (int32_t)an_origin(w, at), roots_of(w, value, (an_set){ 0, 0 }), o->line, o->col, AN_SH_FROZEN);
        an_share_holder(w, r, an_value(w, o->a));
    }
    if (o->res >= 0) w->val[o->res] = an_one(w, an_mk(obj, 0));
}

void an_await(an_walk *w, int at) {
    const tc_op *o = &w->b->ops[at];
    an_set v = an_value(w, o->a);
    if (o->res >= 0) {
        an_set got = an_marked(w, an_read(w, v, AN_P_RESULT), AN_LOOSE, AN_DIRECT | AN_KEPT);
        if (got.n) w->val[o->res] = got;
    }
    end_all(w, v, o->flags & TC_OPF_TRY);
}

void an_awaitall(an_walk *w, int at) {
    const tc_op *o = &w->b->ops[at];
    an_set hs = an_read(w, an_value(w, o->a), AN_P_ELEMENT);
    if (o->res >= 0) {
        an_set got = an_marked(w, an_read(w, hs, AN_P_RESULT), AN_LOOSE, AN_DIRECT | AN_KEPT);
        uint32_t arr = an_made(w, at, (int32_t)an_origin(w, at), 2, 0);
        an_hold(w, arr, AN_P_ELEMENT, got, 0);
        w->val[o->res] = an_one(w, an_mk(arr, 0));
    }
    end_all(w, hs, 0);
}

static uint32_t one_owner(an_walk *w, an_set h) {
    if (h.n != 1) return UINT32_MAX;
    uint32_t handle = an_obj_of(w->refs.at[h.at]);
    an_obj o = w->objs.at[handle];
    for (an_obj up = o; up.kind == AN_K_PART && up.b >= AN_P_FIELD; up = w->objs.at[up.a])
        if (w->objs.at[up.a].kind == AN_K_GLOBAL) return handle;
    if (o.kind == AN_K_GLOBAL) return handle;
    if (o.kind != AN_K_MADE || o.idx || o.a < 0 || o.a >= w->b->nops || w->b->ops[o.a].kind != TC_OP_OWNER || (uint32_t)o.b != an_origin(w, o.a)) return UINT32_MAX;
    return w->opf.at[o.a] & AN_OP_LOOP ? UINT32_MAX : handle;
}

void an_ask(an_walk *w, int at) {
    const tc_op *o = &w->b->ops[at];
    an_set fn = an_value(w, o->b), value = an_read(w, an_value(w, o->a), AN_P_OWNED), got = { 0, 0 };
    uint32_t args = an_room(w, 1), res = an_room(w, 1);
    int in = w->in, rec = w->rec;
    const tc_op *in_at = w->in_at;
    uint32_t flags = w->flags, own = w->own_handle;
    an_site s = { o, at, NULL, "this 'when' body", 16, tc_ops_mut_bit(0), 0, tc_ops_type_of(w->b, o->b) };
    w->sets.at[args] = value;
    w->in = AN_IN_OWNER; w->in_at = in == AN_IN_PARENT ? o : in_at; w->own_handle = one_owner(w, an_value(w, o->a));
    an_run_set(w, &s, (int32_t)an_origin(w, at), fn, args, 1, tc_ops_mut_bit(0), res, 1);
    if (o->res >= 0) got = an_marked(w, w->sets.at[res], AN_LOOSE, AN_DIRECT | AN_KEPT);
    w->in = in; w->rec = rec; w->in_at = in_at; w->flags = flags; w->own_handle = own;
    if (o->res >= 0) w->val[o->res] = got;
    w->sets.n = args;
}
