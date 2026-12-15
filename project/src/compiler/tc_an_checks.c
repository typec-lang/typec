#include "tc_an_in.h"

static const tc_op *place(const an_via *via, const tc_op *o) { return via && via->at ? via->at : o; }

static int through_interface(const an_walk *w, const an_via *via);
static int run_of_element(const an_walk *w, const an_via *via);

static void say_pure(an_walk *w, const tc_ops_body *m) {
    if (m->flags & TC_BODYF_ANSWERS)
        an_say(w, m->owner->line, m->owner->col, TC_RULE_TYPE_MISMATCH, "method '%.*s' has a read-only receiver in the interface, but the implementation writes its receiver",
               m->mnamelen, m->mname);
    else an_say(w, m->line, m->col, TC_RULE_MUTABILITY_CONST_WRITE, "'%.*s' writes its receiver and needs 'mut fn'", m->mnamelen, m->mname);
}

uint32_t an_some_param(const an_walk *w) { return w->some_param; }

uint32_t an_from_param(const an_walk *w, uint32_t obj) {
    for (;;) {
        const an_obj *o = &w->objs.at[obj];
        if (o->kind == AN_K_UNKNOWN) return an_some_param(w);
        if (o->kind == AN_K_INPUT)
            return ((w->b->slots[o->a].flags & TC_SLOTF_NO_WRITE) || w->b->slots[o->a].kind == TC_SLOT_RECEIVER) &&
                   an_slot_protected(w->p, w->body, o->a, NULL) ? (uint32_t)o->a + 1 : 0;
        if (o->kind != AN_K_PART && o->kind != AN_K_REST) return an_param_of(w, obj);
        if (o->kind == AN_K_PART && (o->b == AN_P_RESULT || o->b == AN_P_OWNED)) return 0;
        obj = (uint32_t)o->a;
    }
}

void an_say_given(an_walk *w, const tc_op *o, uint32_t slot, const an_via *via) {
    const tc_op *at = via && via->line ? NULL : place(via, o);
    if (slot == AN_SOME_PARAM) {
        an_say(w, at ? at->line : via->line, at ? at->col : via->col, TC_RULE_MUTABILITY_CONST_WRITE,
               "this write may change what a parameter that is not marked 'mut' gave: the analysis does not know where the written value comes from");
        return;
    }
    const tc_ops_slot *s = &w->b->slots[slot - 1];
    int pure = TC_OPS_NONE;
    an_slot_protected(w->p, w->body, (int)slot - 1, &pure);
    if (pure >= 0) { say_pure(w, &w->p->bodies[pure]); return; }
    if (via) an_say(w, at ? at->line : via->line, at ? at->col : via->col, TC_RULE_MUTABILITY_CONST_WRITE,
                    "'%.*s' may write what parameter '%.*s' gave: '%.*s' is not marked 'mut'", via->namelen, via->name, s->namelen, s->name, s->namelen, s->name);
    else an_say(w, o->line, o->col, TC_RULE_MUTABILITY_CONST_WRITE, "this write may change what parameter '%.*s' gave: '%.*s' is not marked 'mut'",
                s->namelen, s->name, s->namelen, s->name);
}

static void say_direct(an_walk *w, const tc_op *o, uint32_t obj, int kept, const an_via *via) {
    an_obj root = w->objs.at[an_root(w, obj)];
    const tc_ops_slot *s = root.kind == AN_K_INPUT ? &w->b->slots[root.a] : NULL;
    int pure = TC_OPS_NONE;
    if (s) an_slot_protected(w->p, w->body, root.a, &pure);
    if (pure >= 0) say_pure(w, &w->p->bodies[pure]);
    else if (!s)
        an_say(w, place(via, o)->line, place(via, o)->col, TC_RULE_MUTABILITY_CONST_WRITE,
               "this write changes what a parameter that is not marked 'mut' gave to this body");
    else if (via && via->line)
        an_say(w, via->line, via->col, TC_RULE_MUTABILITY_CONST_WRITE, "cannot write through parameter '%.*s': it is not marked 'mut'", s->namelen, s->name);
    else if (kept)
        an_say(w, place(via, o)->line, place(via, o)->col, TC_RULE_MUTABILITY_CONST_WRITE,
               "this write lands on what parameter '%.*s' gave, held by an object that holds nothing else: '%.*s' is not marked 'mut'",
               s->namelen, s->name, s->namelen, s->name);
    else if (via)
        an_say(w, place(via, o)->line, place(via, o)->col, TC_RULE_MUTABILITY_CONST_WRITE,
               "'%.*s' may write what parameter '%.*s' reaches: it is not marked 'mut'", via->namelen, via->name, s->namelen, s->name);
    else
        an_say(w, o->line, o->col, TC_RULE_MUTABILITY_CONST_WRITE, "cannot write through parameter '%.*s': it is not marked 'mut'", s->namelen, s->name);
}

static void say_const(an_walk *w, const tc_op *o, const an_via *via) {
    const tc_op *at = place(via, o);
    if (via && via->typed) return;
    if (!via) an_say(w, o->line, o->col, TC_RULE_MUTABILITY_CONST_WRITE, "cannot write through a const reference");
    else if (via->role == AN_ROLE_RECEIVER)
        an_say(w, at->line, at->col, TC_RULE_MUTABILITY_CONST_WRITE, "'%.*s' writes its receiver, and it may be const", via->namelen, via->name);
    else if (via->role == AN_ROLE_ARGUMENT) {
        if (via->arg) at = via->arg;
        an_say(w, at->line, at->col, TC_RULE_MUTABILITY_CONST_WRITE, "'%.*s' writes this argument, and it may be const", via->namelen, via->name);
    } else
        an_say(w, at->line, at->col, TC_RULE_MUTABILITY_CONST_WRITE, "this function, read through const data, writes what it captures");
}

void an_need_add(an_walk *w, uint32_t kind, uint32_t p, uint32_t wr, uint32_t args, uint32_t nargs, uint64_t mask) {
    uint32_t at = UINT32_MAX;
    for (uint32_t i = 0; i < w->needs.n && at == UINT32_MAX; i++) {
        an_need n = w->needs.at[i];
        if (n.kind == kind && n.p == p && n.w == wr && n.nargs == nargs) at = i;
    }
    if (at == UINT32_MAX) {
        an_need n = { kind, p, wr, w->needargs.n, nargs, mask };
        for (uint32_t i = 0; i < nargs; i++) AN_PUSH(w->needargs, ((an_set){ 0, 0 }));
        AN_PUSH(w->needs, n);
        at = w->needs.n - 1;
        w->grow++;
    }
    if ((w->needs.at[at].mask | mask) != w->needs.at[at].mask) { w->needs.at[at].mask |= mask; w->grow++; }
    for (uint32_t i = 0; i < nargs; i++) {
        uint32_t k = w->needs.at[at].args + i;
        an_set all = an_union(w, w->needargs.at[k], an_marked(w, w->sets.at[args + i], 0, AN_MARKS));
        if (all.n != w->needargs.at[k].n) w->grow++;
        w->needargs.at[k] = all;
    }
}

/* Spec 3.7, indirect writes: the body writes the outside object `obj`, or runs the function value
 * `obj` it was given, while it promises not to write through each parameter without `mut`. A caller
 * that binds such a parameter to what the write reaches gets the warning (`indirect_check`). */
void an_indirect_needs(an_walk *w, uint32_t kind, uint32_t obj, int own) {
    const tc_ops_body *b = w->b;
    uint32_t root = an_root(w, obj);
    if (w->in != AN_IN_PARENT || w->objs.at[root].kind == AN_K_GLOBAL || w->objs.at[obj].kind == AN_K_MADE || w->objs.at[obj].kind == AN_K_UNKNOWN) return;
    /* an element of a collection: which one is written is not established (spec 3.7) */
    for (uint32_t x = obj; w->objs.at[x].kind == AN_K_PART || w->objs.at[x].kind == AN_K_REST; x = (uint32_t)w->objs.at[x].a)
        if (w->objs.at[x].kind == AN_K_REST || w->objs.at[x].b == AN_P_ELEMENT || w->objs.at[x].b == AN_P_ANY) return;
    for (int s = 0; s < b->nslots; s++) {
        if ((b->slots[s].kind != TC_SLOT_PARAM && b->slots[s].kind != TC_SLOT_CAPTURE && b->slots[s].kind != TC_SLOT_RECEIVER) || !w->init[s].n || !an_slot_protected(w->p, w->body, s, NULL)) continue;
        uint32_t p = an_obj_of(w->refs.at[w->init[s].at]);
        /* `own`: a run of the protected function value itself, whose body may write what it captured */
        if ((p != root || own) && w->objs.at[p].kind == AN_K_INPUT)
            an_need_add(w, kind, p, obj, 0, 0, kind == AN_NEED_INDIRECT && w->objs.at[root].kind == AN_K_GIVEN);
    }
}

/* A certain write, not through the parameter's own name, that lands on what a parameter without
 * `mut` gave: storage the body filled holds it (spec 3.7, established overlap). A value read back
 * from storage that holds nothing else (`AN_KEPT`) is not counted: the mark does not tell a field's
 * one value from an element of a collection. */
static void indirect_here(an_walk *w, const tc_op *o, an_ref r, const an_via *via) {
    uint32_t root = an_root(w, an_obj_of(r));
    an_obj ob = w->objs.at[root];
    if ((r & (AN_DIRECT | AN_CONST | AN_KEPT | AN_LOOSE)) || ob.kind != AN_K_INPUT) return;
    const tc_ops_slot *s = &w->b->slots[ob.a];
    if (s->kind != TC_SLOT_PARAM || !an_slot_protected(w->p, w->body, ob.a, NULL)) return;
    an_say(w, place(via, o)->line, place(via, o)->col, TC_RULE_MUTABILITY_INDIRECT_WRITE,
           "this write changes what parameter '%.*s' gave, through storage this body filled: '%.*s' is not marked 'mut'",
           s->namelen, s->name, s->namelen, s->name);
}

static int pure_write(an_walk *w, const tc_op *o, uint32_t obj, const an_via *via) {
    const tc_ops_body *b = w->b;
    an_obj copy = w->objs.at[obj], *ob = &copy;
    uint32_t receiver = an_obj_of(w->refs.at[w->init[b->receiver].at]), root = an_root(w, obj);
    const tc_op *at = place(via, o);
    int open = ob->kind == AN_K_UNKNOWN || ob->kind == AN_K_GIVEN, reaches = root == receiver;
    if ((ob->flags & AN_F_BLOB) && ob->kind == AN_K_MADE) {
        an_set reach = an_reach(w, an_one(w, an_mk(obj, 0)));
        for (uint32_t i = 0; i < reach.n && !reaches; i++) reaches = open = an_root(w, an_obj_of(w->refs.at[reach.at + i])) == receiver;
    }
    if (reaches) say_pure(w, b);
    if (open)
        an_say(w, at->line, at->col, TC_RULE_MUTABILITY_CONST_WRITE, "this write may reach what parameter 'this' reaches: no proof that they are separate");
    return reaches || open;
}

static void const_elsewhere(an_walk *w, an_set v) {
    for (uint32_t i = 0; i < v.n; i++) {
        an_ref r = w->refs.at[v.at + i];
        if (!(r & AN_CONST) && !an_of_global(w, an_obj_of(r))) continue;
        an_say(w, w->in_at->line, w->in_at->col, TC_RULE_MUTABILITY_CONST_WRITE,
               w->in == AN_IN_OWNER ? "this 'when' body runs in the owner and writes a const value: a global, or a value the owner got as const"
                                    : "this spawned function writes a const value: a global, or a value it got as const");
        return;
    }
}

an_set an_written(an_walk *w, an_set v) {
    uint32_t mark = w->tmp.n;
    for (uint32_t i = 0; i < v.n; i++) {
        an_obj ob = w->objs.at[an_obj_of(w->refs.at[v.at + i])];
        if (ob.kind != AN_K_MADE || !(ob.flags & AN_F_FN)) AN_PUSH(w->tmp, w->refs.at[v.at + i]);
    }
    if (w->tmp.n - mark == v.n) { w->tmp.n = mark; return v; }
    return an_seal(w, mark);
}

static void changed(an_walk *w, an_set v) {
    for (uint32_t i = 0; i < v.n; i++) {
        uint32_t obj = an_obj_of(w->refs.at[v.at + i]);
        const an_edge *e = an_edge_of(w, obj, AN_P_ELEMENT);
        if (e && !(e->flags & AN_E_CHANGED)) { w->edges.at[e - w->edges.at].flags = (e->flags & ~(uint32_t)AN_E_SURE) | AN_E_CHANGED; w->grow++; }
        else if (!e && w->objs.at[obj].kind != AN_K_MADE && !(w->objs.at[obj].flags & AN_F_BLOB)) an_hold(w, obj, AN_P_ELEMENT, (an_set){ 0, 0 }, AN_E_CHANGED);
    }
}

static int captured_write(const an_walk *w, uint32_t obj) {
    for (;;) {
        an_obj o = w->objs.at[obj];
        if (o.kind == AN_K_INPUT) return w->b->slots[o.a].kind == TC_SLOT_CAPTURE;
        if (o.kind != AN_K_PART && o.kind != AN_K_REST) return 0;
        if (o.kind == AN_K_PART && (o.b == AN_P_RESULT || o.b == AN_P_OWNED)) return 0;
        obj = (uint32_t)o.a;
    }
}

void an_write(an_walk *w, const tc_op *o, an_set v, const an_via *via) {
    v = an_written(w, v);
    an_share_write(w, o, v, via);
    if (!w->pushing) changed(w, v);
    if (w->in != AN_IN_PARENT) { const_elsewhere(w, v); return; }
    uint32_t mark = w->tmp.n, direct = 0, given = 0, fixed = 0, captured = 0, said = 0, kept = 1, sure = !w->unsure && v.n == 1 ? AN_SURE : 0;
    int pure = (w->b->flags & TC_BODYF_PURE) && w->b->receiver >= 0, coro = (w->b->flags & TC_BODYF_CORO) != 0;
    for (uint32_t i = 0; i < v.n; i++) {
        an_ref r = w->refs.at[v.at + i];
        uint32_t obj = an_obj_of(r);
        captured |= (uint32_t)captured_write(w, obj);
        if ((r & AN_DIRECT) && (!direct || (kept && !(r & AN_KEPT)))) { direct = obj + 1; kept = (r & AN_KEPT) != 0; }
        else if (!direct && !given) given = an_from_param(w, obj);
        if (r & AN_CONST) fixed = 1;
        if (w->objs.at[obj].kind == AN_K_UNKNOWN) w->flags |= AN_FACT_UNKNOWN;
        uint32_t stored = (r & AN_LOOSE) || (r & (AN_KEPT | AN_DIRECT)) == AN_KEPT ? AN_LOOSE : 0;
        int global = w->objs.at[an_root(w, obj)].kind == AN_K_GLOBAL;
        if (!via && w->objs.at[an_root(w, obj)].kind == AN_K_INPUT && w->b->slots[w->objs.at[an_root(w, obj)].a].kind == TC_SLOT_CAPTURE) {
            uint32_t *at = &w->an->wrote[2 * (w->an->opbase[w->body] + (uint32_t)w->b->nops + (uint32_t)w->objs.at[an_root(w, obj)].a)];
            if (!at[0]) { at[0] = o->line; at[1] = o->col; }
        }
        if ((w->objs.at[obj].kind != AN_K_MADE || (coro && !(w->objs.at[obj].flags & AN_F_NONE))) && !global && !(r & (AN_CONST | AN_DIRECT)))
            AN_PUSH(w->tmp, an_mk(obj, stored | sure));
        else if (pure && (w->objs.at[obj].flags & AN_F_BLOB) && !(r & (AN_CONST | AN_DIRECT))) AN_PUSH(w->tmp, an_mk(obj, 0));
    }
    if (direct) { say_direct(w, o, direct - 1, (int)kept, via); said = 1; }
    else if (given) { an_say_given(w, o, given, via); said = 1; }
    else if (fixed) { say_const(w, o, via); said = 1; }
    else if (sure && !w->vague && !through_interface(w, via) && !run_of_element(w, via)) indirect_here(w, o, w->refs.at[v.at], via);
    for (uint32_t i = mark; pure && !said && i < w->tmp.n; i++)
        if (pure_write(w, o, an_obj_of(w->tmp.at[i]), via)) w->tmp.at[i] = an_mk(0, AN_MARKS);
    if (captured && !said) {
        const tc_op *at = place(via, o);
        an_say(w, at->line, at->col, TC_RULE_MUTABILITY_CONST_WRITE, "a closure cannot write an object it captured");
    }
    if (said) w->tmp.n = mark;
    for (uint32_t i = mark, k = mark; i <= w->tmp.n; i++) {
        if (i == w->tmp.n) { w->tmp.n = k; break; }
        if (w->tmp.at[i] != an_mk(0, AN_MARKS) && (coro || w->objs.at[an_obj_of(w->tmp.at[i])].kind != AN_K_MADE)) w->tmp.at[k++] = w->tmp.at[i];
    }
    an_set got = an_seal(w, mark);
    if (w->quiet) return;
    for (uint32_t i = 0; i < got.n && !w->vague && !through_interface(w, via) && !run_of_element(w, via); i++)
        if ((w->refs.at[got.at + i] & AN_SURE) && !(w->refs.at[got.at + i] & AN_LOOSE)) an_indirect_needs(w, AN_NEED_INDIRECT, an_obj_of(w->refs.at[got.at + i]), 0);
    an_set all = an_union(w, w->writes, got);
    if (all.n != w->writes.n) w->grow++;
    w->writes = all;
}

void an_escape(an_walk *w, an_set v, const an_via *via, const tc_op *at) {
    if (via && via->typed) return;
    for (uint32_t i = 0; i < v.n; i++) {
        if (!(w->refs.at[v.at + i] & AN_CONST)) continue;
        if (via && via->role == AN_ROLE_OTHER)
            an_say(w, at->line, at->col, TC_RULE_MUTABILITY_CONST_ESCAPE, "'%.*s' keeps a const value in a slot that is not const", via->namelen, via->name);
        else if (via) an_say(w, at->line, at->col, TC_RULE_MUTABILITY_CONST_ESCAPE,
                             "'%.*s' keeps this argument in a slot that is not const, and the argument is const", via->namelen, via->name);
        else an_say(w, at->line, at->col, TC_RULE_MUTABILITY_CONST_ESCAPE, "this value may be const: it cannot go into a place that allows writes");
        return;
    }
}

static int made_in_loop(const an_walk *w, uint32_t obj);

static void exact_store(an_walk *w, const tc_op *o, an_set target, uint32_t part, an_set v) {
    if ((o->flags & TC_OPF_PUSH) || target.n != 1 || v.n > 1) return;
    if (!v.n && !(o->flags & TC_OPF_OBJECT)) return;
    an_exact_put(w, w->refs.at[target.at], part, v.n ? w->refs.at[v.at] : AN_EMPTY_REF);
}

/* What one call at one place gave back is one value, as an object made at one place is one object. */
static int one_value(const an_walk *w, uint32_t obj) {
    an_obj o = w->objs.at[obj];
    if (o.kind == AN_K_GIVEN) return o.a >= 0 && o.a < w->b->nops && !(w->opf.at[o.a] & AN_OP_LOOP);
    return an_one_object(w, obj) && !made_in_loop(w, obj);
}

void an_exact_put(an_walk *w, an_ref t, uint32_t part, an_ref x) {
    uint32_t holder = an_obj_of(t);
    an_obj h = w->objs.at[holder];
    if (!(part >= AN_P_FIELD || (part >= AN_P_PAYLOAD && part < AN_P_ARG)) || an_records(w).n) return;
    if ((t & (AN_DIRECT | AN_KEPT | AN_LOOSE)) || (x != AN_EMPTY_REF && (x & (AN_KEPT | AN_LOOSE)))) return;
    /* a part of an outside object (`a.g`) names what the part held on entry, and a store through
     * another name of `a` changes what `a.g` is: it is no holder and no value of an entry */
    if ((h.kind != AN_K_MADE && h.kind != AN_K_INPUT) || !an_one_object(w, holder) || made_in_loop(w, holder) ||
        (h.flags & (AN_F_COPY | AN_F_HANDLE | AN_F_FN | AN_F_CORO))) return;
    if (x != AN_EMPTY_REF && (w->objs.at[an_obj_of(x)].kind == AN_K_PART || !one_value(w, an_obj_of(x)))) return;
    an_exact_set(w, holder, part, x == AN_EMPTY_REF ? x : x & ~(uint32_t)AN_DIRECT);
}

void an_store(an_walk *w, const tc_op *o, an_set target, uint32_t part, an_set v) {
    int open = !(o->flags & TC_OPF_CONST);
    uint32_t sure = (w->opf.at[o - w->b->ops] & AN_OP_SURE) && an_sure_of(w, target).n && an_sure_of(w, v).n ? AN_E_SURE : 0;
    w->pushing = (o->flags & TC_OPF_PUSH) != 0;
    an_write(w, o, target, NULL);
    w->pushing = 0;
    if (o->flags & TC_OPF_PUSH) sure |= AN_E_ADD;
    if (open && o->b >= 0) an_escape(w, v, NULL, &w->b->ops[w->def[o->b]]);
    if (open) v = an_without(w, v, AN_CONST);
    for (uint32_t i = 0; i < target.n; i++) {
        uint32_t obj = an_obj_of(w->refs.at[target.at + i]);
        an_hold(w, obj, part, w->objs.at[obj].flags & AN_F_COPY ? an_placed(w, v) : v, (open ? AN_E_OPEN : 0) | sure);
        if (!v.n && (o->flags & TC_OPF_OBJECT) && (part >= AN_P_FIELD || (part >= AN_P_PAYLOAD && part < AN_P_ARG))) an_none(w, obj, part);
    }
    exact_store(w, o, target, part, v);
}

static int within(const an_walk *w, an_set reach, uint32_t obj) {
    for (;;) {
        const an_obj *o = &w->objs.at[obj];
        for (uint32_t k = 0; k < reach.n; k++) {
            const an_obj *r = &w->objs.at[an_obj_of(w->refs.at[reach.at + k])];
            if (r == o || (o->kind == AN_K_REST && r->kind == AN_K_REST && r->a == o->a && r->b == AN_P_ANY)) return 1;
        }
        if (o->kind != AN_K_PART && o->kind != AN_K_REST) return 0;
        obj = (uint32_t)o->a;
    }
}

static int captured_object(const an_walk *w, an_set held, uint32_t obj) {
    for (;;) {
        for (uint32_t i = 0; i < held.n; i++)
            if (an_obj_of(w->refs.at[held.at + i]) == obj) return 1;
        an_obj o = w->objs.at[obj];
        if (o.kind != AN_K_PART && o.kind != AN_K_REST) return 0;
        if (o.kind == AN_K_PART && (o.b == AN_P_OWNED || o.b == AN_P_RESULT)) return 0;
        obj = (uint32_t)o.a;
    }
}

void an_closure_check(an_walk *w, const tc_op *o, uint32_t obj) {
    if (!w->report || !o) return;
    int body = w->objs.at[obj].fn;
    if (!(w->objs.at[obj].flags & AN_F_FN) || body < 0) return;
    const tc_ops_body *b = &w->p->bodies[body];
    const an_facts *f = &w->an->facts[body];
    if ((b->flags & TC_BODYF_BUILDER) || !f->nruns || !(f->flags & AN_FACT_READY)) return;
    an_set held = an_reach_stored(w, an_one(w, an_mk(obj, 0)));
    int data = 0;
    for (uint32_t i = 0; i < held.n; i++)
        if (!(w->objs.at[an_obj_of(w->refs.at[held.at + i])].flags & (AN_F_FN | AN_F_CORO))) { data = 1; break; }
    if (!data) return;
    uint32_t base = w->sets.n, args = an_room(w, b->nparams), qmark = w->qruns.n, amark = w->qargs.n;
    uint64_t mask = 0;
    int n = 0;
    for (int i = 0; i < b->nslots; i++) {
        if (b->slots[i].kind != TC_SLOT_PARAM) continue;
        uint32_t own = an_made(w, AN_SITE_CAPTURE, (int32_t)obj, n, AN_F_BLOB);
        w->sets.at[args + (uint32_t)n] = an_one(w, an_mk(own, 0));
        if (b->slots[i].flags & TC_SLOTF_MUT) mask |= tc_ops_mut_bit(n);
        n++;
    }
    an_effects e = an_effects_captures(w, an_mk(obj, 0), args, n, mask);
    int hit = 0;
    for (uint32_t i = 0; !e.limited && i < e.writes.n && !hit; i++) {
        uint32_t written = an_obj_of(w->refs.at[e.writes.at + i]);
        if (w->objs.at[written].kind != AN_K_UNKNOWN && !(w->objs.at[written].flags & (AN_F_FN | AN_F_CORO))) hit = captured_object(w, held, written);
    }
    w->qruns.n = qmark; w->qargs.n = amark; w->sets.n = base;
    if (hit) an_say(w, o->line, o->col, TC_RULE_MUTABILITY_CONST_WRITE, "this closure writes an object reached through a captured callback");
}

static void need_on(an_walk *w, uint32_t kind, an_set reach, uint32_t obj) {
    for (uint32_t k = 0; k < reach.n; k++) {
        uint32_t q = an_obj_of(w->refs.at[reach.at + k]);
        int qk = w->objs.at[q].kind;
        if (qk == AN_K_INPUT || qk == AN_K_PART || (qk == AN_K_REST && !(w->objs.at[q].flags & AN_F_BLOB))) an_need_add(w, kind, q, obj, 0, 0, 0);
    }
}

/* An outside object of this body, as a need names one. */
static int outside(const an_walk *w, uint32_t obj) {
    int k = w->objs.at[obj].kind;
    return (k == AN_K_INPUT || k == AN_K_PART || k == AN_K_REST) && w->objs.at[an_root(w, obj)].kind == AN_K_INPUT;
}

/* A call of an interface method: what it does is not known (spec 3.7), even where one class answers it. */
static int through_interface(const an_walk *w, const an_via *via) {
    const tc_op *o = via ? via->at : NULL;
    return o && o->kind == TC_OP_CALL && o->part == TC_TARGET_DECLARED && w->p->contracts[o->ref].kind == TC_CONTRACT_INTERFACE;
}

/* The value `v` was read out of a collection, through copies and `!`. */
static int element_value(const an_walk *w, int v) {
    const tc_ops_body *b = w->b;
    while (v >= 0 && w->def[v] >= 0 && (b->ops[w->def[v]].kind == TC_OP_COPY ||
           (b->ops[w->def[v]].kind == TC_OP_READ && b->ops[w->def[v]].part == TC_PART_UNWRAPPED))) v = b->ops[w->def[v]].a;
    return v >= 0 && w->def[v] >= 0 && b->ops[w->def[v]].kind == TC_OP_READ && b->ops[w->def[v]].part == TC_PART_ELEMENT;
}

/* A run of a function value read out of a collection: which function runs is not established. */
static int run_of_element(const an_walk *w, const an_via *via) {
    const tc_op *o = via ? via->at : NULL;
    return o && o >= w->b->ops && o < w->b->ops + w->b->nops && o->kind == TC_OP_RUN && element_value(w, o->a);
}

/* `obj` came out of a collection at this call: an argument read as an element holds it. Writing an
 * element read from a collection does not establish that it is the one stored there (spec 3.7). */
static int from_element(an_walk *w, const tc_op *call, uint32_t obj) {
    const tc_ops_body *b = w->b;
    if (!call || call < b->ops || call >= b->ops + b->nops || (call->kind != TC_OP_CALL && call->kind != TC_OP_RUN)) return 0;
    const int32_t *list = b->pool + call->args;
    for (int i = -1; i < list[0]; i++) {
        int v = i < 0 ? call->a : list[1 + i];
        if (!element_value(w, v)) continue;
        an_set got = an_value(w, v);
        for (uint32_t k = 0; k < got.n; k++) if (an_obj_of(w->refs.at[got.at + k]) == obj) return 1;
    }
    return 0;
}

/* An object made at a place inside a loop, or by a callee whose place is not this body's: the object
 * of this round and the one of an earlier round have one id, so two values that name it are not
 * established to be one object (`head = new Node(i, head)`). */
static int made_in_loop(const an_walk *w, uint32_t obj) {
    an_obj o = w->objs.at[obj];
    return o.kind == AN_K_MADE && (o.a < 0 || o.a >= w->b->nops || (w->opf.at[o.a] & AN_OP_LOOP));
}

/* The indirect needs at a call: a warning only where the overlap is established (one object on each
 * side, the written one certainly in what the protected one reaches); between two outside objects of
 * this body the need is this body's; nothing otherwise. */
static void indirect_check(an_walk *w, const an_via *via, uint32_t kind, an_set p, an_set wr, uint64_t given) {
    /* a run found inside a callee's facts with an argument that came from a call there, or out of a
     * collection, establishes nothing: which object it is was not kept */
    if (w->vague || through_interface(w, via) || run_of_element(w, via)) return;
    an_set ps = an_sure_of(w, p);
    if (!ps.n) return;
    uint32_t pobj = an_obj_of(w->refs.at[ps.at]);
    /* through the captures of a function value only when the callee runs it: storing one runs nothing */
    an_set reach = w->ran && !given ? an_reach_sure(w, ps) : an_reach_sure_data(w, ps);
    if (kind == AN_NEED_INDIRECT) {
        an_set ws = an_sure_of(w, wr);
        if (!ws.n) return;
        uint32_t obj = an_obj_of(w->refs.at[ws.at]);
        /* an object of a loop reached through storage may be the one of an earlier round; the written
         * and the protected value themselves are of this round (`round_begin`) */
        /* an object a coroutine keeps, or one whose place is not this body's, has one id for every time it is made */
        an_obj made = w->objs.at[obj];
        int placed = made.kind == AN_K_MADE && made.a >= 0 && made.a < w->b->nops;
        if (from_element(w, via->at, obj) || (made_in_loop(w, obj) && !(obj == pobj && placed))) return;
        if (within(w, reach, obj))
            an_say(w, via->at->line, via->at->col, TC_RULE_MUTABILITY_INDIRECT_WRITE,
                   "'%.*s' writes, through one argument, what another argument reaches, and that parameter is not marked 'mut'", via->namelen, via->name);
        else if (outside(w, pobj) && outside(w, obj)) an_need_add(w, kind, pobj, obj, 0, 0, given);
        return;
    }
    for (uint32_t i = 0; i < wr.n; i++) {
        an_ref r = w->refs.at[wr.at + i];
        uint32_t qmark = w->qruns.n, amark = w->qargs.n;
        an_effects e = an_effects_of(w, r, 0, 0, 0);
        int hit = 0;
        for (uint32_t k = 0; k < e.writes.n && !hit; k++) {
            an_ref x = w->refs.at[e.writes.at + k];
            hit = (x & AN_SURE) && !(x & AN_LOOSE) && an_one_object(w, an_obj_of(x)) && !made_in_loop(w, an_obj_of(x)) && within(w, reach, an_obj_of(x));
        }
        for (uint32_t k = 0; k < e.qn; k++) {
            uint32_t q = w->qruns.at[e.qfirst + k].obj;
            if (outside(w, pobj) && outside(w, q)) an_need_add(w, kind, pobj, q, 0, 0, 0);
        }
        w->qruns.n = qmark; w->qargs.n = amark;
        if (hit) {
            an_say(w, via->at->line, via->at->col, TC_RULE_MUTABILITY_INDIRECT_WRITE,
                   "'%.*s' calls a function value that writes what an argument reaches, and that parameter is not marked 'mut'", via->namelen, via->name);
            return;
        }
        if (outside(w, an_obj_of(r)) && outside(w, pobj)) an_need_add(w, kind, pobj, an_obj_of(r), 0, 0, 0);
    }
}

void an_need_check(an_walk *w, const an_via *via, const an_need *need, an_set p, an_set wr, uint32_t args) {
    uint32_t kind = need->kind;
    if (kind >= AN_NEED_SHARED_WRITE) { an_share_need(w, via, need, p, wr, args); return; }
    if (kind == AN_NEED_INDIRECT || kind == AN_NEED_INDIRECT_RUN) { indirect_check(w, via, kind, p, wr, need->mask); return; }
    if (!p.n || !wr.n) return;
    an_set reach = an_reach(w, p);
    for (uint32_t i = 0; i < wr.n; i++) {
        an_ref r = w->refs.at[wr.at + i];
        uint32_t obj = an_obj_of(r);
        uint32_t qmark = w->qruns.n, amark = w->qargs.n;
        an_effects e = an_effects_of(w, r, 0, 0, 0);
        int hit = 0;
        for (uint32_t k = 0; k < e.writes.n && !hit; k++) hit = within(w, reach, an_obj_of(w->refs.at[e.writes.at + k]));
        for (uint32_t k = 0; k < e.qn && !hit; k++) {
            uint32_t q = w->qruns.at[e.qfirst + k].obj;
            int qk = w->objs.at[q].kind;
            if (qk == AN_K_UNKNOWN || qk == AN_K_MADE) {
                an_set held = an_reach(w, an_one(w, an_mk(q, 0)));
                for (uint32_t j = 0; j < held.n && !hit; j++) hit = within(w, reach, an_obj_of(w->refs.at[held.at + j]));
            } else need_on(w, kind, reach, q);
        }
        w->qruns.n = qmark; w->qargs.n = amark;
        if (hit) {
            an_say(w, via->at->line, via->at->col, TC_RULE_MUTABILITY_CONST_WRITE,
                   "'%.*s' may invoke a callback that writes a protected input", via->namelen, via->name);
            return;
        }
    }
}

static int holds_something(an_walk *w, uint32_t fn) {
    for (uint32_t k = w->efirst.at[fn]; k; k = w->edges.at[k - 1].next)
        if (w->edges.at[k - 1].part >= AN_P_CAPTURE && w->edges.at[k - 1].part < AN_P_FIELD && w->edges.at[k - 1].to.n) return 1;
    return 0;
}

static int published_fn(an_walk *w, const tc_op *o, uint32_t fn, const char *what) {
    const struct tc_an *an = w->an;
    int body = w->objs.at[fn].fn;
    if (body < 0 || !holds_something(w, fn)) return 0;
    const an_facts *f = &an->facts[body];
    int writes = 0, gives = 0;
    if (an_ready(w, body) <= 0) return 0;
    for (uint32_t i = 0; i < f->writes.n; i++) writes |= an_fact_holds(an, f, body, an_obj_of(an->frefs.at[f->writes.at + i]));
    for (uint32_t r = 0; r < f->nruns; r++) {
        an_set fns = an->fruns.at[f->runs + r].fn;
        for (uint32_t i = 0; i < fns.n; i++) writes |= an_fact_holds(an, f, body, an_obj_of(an->frefs.at[fns.at + i]));
    }
    uint8_t *seen = calloc((size_t)f->nnodes + 1, 1);
    if (!seen) abort();
    for (uint32_t k = 0; k < f->nresults; k++) {
        an_set res = an->fsets.at[f->results + k];
        if (k < 32 && (an->p->bodies[body].rconst >> k & 1)) continue;
        for (uint32_t i = 0; i < res.n; i++) {
            an_ref r = an->frefs.at[res.at + i];
            if (!(r & AN_CONST)) seen[an_obj_of(r)] = 1;
        }
    }
    for (uint32_t i = 0; i < f->nedges; i++) {
        const an_edge *e = &an->fedges.at[f->edges + i];
        if (an_fact_node(an, f, e->obj)->kind == AN_K_MADE || an_fact_holds(an, f, body, e->obj)) continue;
        for (uint32_t k = 0; k < e->to.n; k++)
            if (!(an->frefs.at[e->to.at + k] & AN_CONST)) seen[an_obj_of(an->frefs.at[e->to.at + k])] = 1;
    }
    for (int grew = 1; grew;) {
        grew = 0;
        for (uint32_t i = 0; i < f->nedges; i++) {
            const an_edge *e = &an->fedges.at[f->edges + i];
            if (!seen[e->obj] || an_fact_node(an, f, e->obj)->kind != AN_K_MADE) continue;
            for (uint32_t k = 0; k < e->to.n; k++) {
                an_ref r = an->frefs.at[e->to.at + k];
                if (!(r & AN_CONST) && !seen[an_obj_of(r)]) seen[an_obj_of(r)] = 1, grew = 1;
            }
        }
    }
    for (uint32_t i = 0; i < f->nnodes; i++) gives |= seen[i] && an_fact_holds(an, f, body, i);
    free(seen);
    if (writes)
        an_say(w, o->line, o->col, TC_RULE_SHARING_SHARED_WRITE, "this %s would hold a function value that writes what it captures: a %s is frozen", what, what);
    else if (gives)
        an_say(w, o->line, o->col, TC_RULE_SHARING_SHARED_WRITE, "this %s would hold a function value that gives back what it captures: a %s is frozen", what, what);
    return writes || gives;
}

void an_publish(an_walk *w, const tc_op *o) {
    const char *what = w->p->globals[o->ref].attr ? "static attribute" : "global";
    an_set reach = an_reach(w, an_value(w, o->a));
    for (uint32_t i = 0; i < reach.n; i++) {
        uint32_t obj = an_obj_of(w->refs.at[reach.at + i]);
        an_obj ob = w->objs.at[obj];
        if (ob.kind != AN_K_MADE) continue;
        if (ob.flags & AN_F_CORO) {
            an_say(w, o->line, o->col, TC_RULE_SHARING_SHARED_WRITE, "this %s would hold a coroutine instance: a %s is frozen", what, what);
            return;
        }
        if ((ob.flags & AN_F_FN) && published_fn(w, o, obj, what)) return;
    }
}
