#include "tc_an_in.h"

static void range(an_walk *w, int from, int to);

an_set an_value(const an_walk *w, int v) { return v >= 0 ? w->val[v] : (an_set){ 0, 0 }; }

uint32_t an_args(an_walk *w, const tc_op *o, int *n) {
    const int32_t *list = w->b->pool + o->args;
    uint32_t at = w->sets.n;
    *n = list[0];
    AN_ROOM(w->sets, *n + 1);
    for (int i = 0; i < *n; i++) w->sets.at[at + (uint32_t)i] = an_value(w, list[1 + i]);
    w->sets.n += (uint32_t)*n;
    for (int i = 0; i < *n; i++) an_share_given(w, w->sets.at[at + (uint32_t)i]);
    return at;
}

static void give(an_walk *w, const tc_op *o, an_set s) {
    if (o->res < 0) return;
    w->val[o->res] = o->flags & TC_OPF_CONST ? an_marked(w, s, AN_CONST, 0) : s;
}

static uint32_t part_of(const an_walk *w, const tc_op *o) {
    switch ((tc_ops_part)o->part) {
        case TC_PART_FIELD: return AN_P_FIELD + (uint32_t)w->partid[o->ref];
        case TC_PART_ELEMENT: return AN_P_ELEMENT;
        case TC_PART_UNWRAPPED: return AN_P_SELF;
        case TC_PART_PAYLOAD: return AN_P_PAYLOAD + (o->ref < 4000 ? o->ref : 4000);
        case TC_PART_FIELDS: return AN_P_FIELDS;
    }
    return AN_P_ANY;
}

static an_state save(an_walk *w, int dead) {
    uint32_t n = (uint32_t)w->nst;
    AN_ROOM(w->states, n + 1);
    an_state s = { w->states.n, dead };
    if (!dead) memcpy(w->states.at + s.at, w->cur, sizeof(an_set) * n);
    w->states.n += n;
    return s;
}

/* The exact map of the point changed without a store: what was computed with the other one is not reused. */
static void exact_moved(an_walk *w, an_set was) {
    an_set now = w->cur[w->b->nslots + 1];
    if (now.n != was.n || (now.n && now.at != was.at)) w->xgen++;
}

static void load(an_walk *w, an_state s) {
    an_set was = w->cur[w->b->nslots + 1];
    if (!s.dead) memcpy(w->cur, w->states.at + s.at, sizeof(an_set) * (size_t)w->nst);
    w->dead = s.dead;
    exact_moved(w, was);
}

static an_set joined(an_walk *w, int i, an_set a, an_set b) {
    return i == w->b->nslots ? an_records_join(w, a, b) : i == w->b->nslots + 1 ? an_exact_join(w, a, b) : an_union(w, a, b);
}

static int join(an_walk *w, an_state *into) {
    int n = w->nst, grew = 0;
    if (w->dead) return 0;
    if (into->dead) {
        memcpy(w->states.at + into->at, w->cur, sizeof(an_set) * (size_t)n);
        into->dead = 0;
        return 1;
    }
    for (int i = 0; i < n; i++) {
        an_set old = w->states.at[into->at + (uint32_t)i], all = joined(w, i, old, w->cur[i]);
        if (all.n != old.n || (i == w->b->nslots && !an_subset(w, all, old))) grew = 1;
        w->states.at[into->at + (uint32_t)i] = all;
    }
    return grew;
}

static void merge(an_walk *w, an_state from) {
    if (from.dead) return;
    if (w->dead) { load(w, from); return; }
    an_set was = w->cur[w->b->nslots + 1];
    for (int i = 0; i < w->nst; i++) w->cur[i] = joined(w, i, w->cur[i], w->states.at[from.at + (uint32_t)i]);
    exact_moved(w, was);
}

static an_frame *frame_of(an_walk *w, int op) {
    for (uint32_t i = w->frames.n; i > 0; i--) if (w->frames.at[i - 1].op == op) return &w->frames.at[i - 1];
    return NULL;
}

static int branch(an_walk *w, int at) {
    const tc_op *ops = w->b->ops;
    int end = ops[at].b, from = at + 1, next = ops[at].a;
    uint32_t base = w->states.n;
    an_state before = save(w, w->dead), all = save(w, 1);
    for (;;) {
        load(w, before);
        range(w, from, next);
        join(w, &all);
        if (next == end) break;
        from = next + 1; next = ops[next].a;
    }
    load(w, all);
    w->states.n = base;
    return end;
}

static void widen(an_walk *w, const an_state *head) {
    an_set all = { 0, 0 };
    for (int i = 0; i < w->b->nslots; i++) all = an_union(w, all, w->cur[i]);
    for (int i = 0; !head->dead && i < w->b->nslots; i++) all = an_union(w, all, w->states.at[head->at + (uint32_t)i]);
    for (int i = 0; i < w->b->nslots; i++) if (w->b->slots[i].kind == TC_SLOT_LOCAL || w->b->slots[i].kind == TC_SLOT_TEMP) w->cur[i] = all;
}

/* A new round begins: what the names hold of the objects this loop makes is from an earlier round,
 * so it is no longer known to be the object of this round (`AN_LOOSE`), and no exact entry names one. */
static void round_begin(an_walk *w, int at, int end) {
    if (w->dead) return;
    for (int i = 0; i < w->b->nslots; i++) {
        an_set s = w->cur[i];
        int any = 0;
        for (uint32_t k = 0; k < s.n && !any; k++) any = !(w->refs.at[s.at + k] & AN_LOOSE) && an_made_between(w, an_obj_of(w->refs.at[s.at + k]), at, end);
        if (!any) continue;
        uint32_t mark = w->tmp.n;
        for (uint32_t k = 0; k < s.n; k++) {
            an_ref r = w->refs.at[s.at + k];
            AN_PUSH(w->tmp, an_made_between(w, an_obj_of(r), at, end) ? r | AN_LOOSE : r);
        }
        w->cur[i] = an_seal(w, mark);
    }
    an_exact_drop_made(w, at, end);
}

static int loop(an_walk *w, int at) {
    const tc_op *ops = w->b->ops;
    int end = ops[at].b, step = ops[at].a;
    uint32_t base = w->states.n, said, grown;
    int round = 0;
    an_state head = save(w, w->dead);
    an_frame f = { at, save(w, 1), save(w, 1) };
    uint32_t depth = w->frames.n;
    AN_PUSH(w->frames, f);
    w->loops++;
    said = w->an->diags.n;
    for (;; round++) {
        w->an->diags.n = said; grown = w->grow;
        an_memo_clear(w);
        w->an->stats.rounds++;
        w->frames.at[depth].brk.dead = w->frames.at[depth].cont.dead = 1;
        load(w, head);
        if (round >= AN_MAX_ROUNDS && !w->dead) widen(w, &head);
        round_begin(w, at, end);
        range(w, at + 1, step);
        merge(w, w->frames.at[depth].cont);
        if (step != end) range(w, step + 1, end);
        if ((!join(w, &head) || head.dead) && grown == w->grow) break;
    }
    load(w, w->frames.at[depth].brk);
    if (round >= AN_MAX_ROUNDS) {
        w->an->stats.unsettled++; w->flags |= AN_FACT_STRICT;
        if (!w->dead) widen(w, &head);
    }
    w->loops--;
    w->frames.n = depth;
    w->states.n = base;
    return end;
}

static int block(an_walk *w, int at) {
    int end = w->b->ops[at].b;
    uint32_t base = w->states.n, depth = w->frames.n;
    an_frame f = { at, save(w, 1), save(w, 1) };
    AN_PUSH(w->frames, f);
    range(w, at + 1, end);
    merge(w, w->frames.at[depth].brk);
    w->frames.n = depth;
    w->states.n = base;
    return end;
}

static void jump(an_walk *w, int op, int again, int ends) {
    an_frame *f = frame_of(w, op);
    if (f) join(w, again ? &f->cont : &f->brk);
    if (ends) w->dead = 1;
}

static void result_add(an_walk *w, int k, an_set v) {
    while (w->results.n <= (uint32_t)k) AN_PUSH(w->results, ((an_set){ 0, 0 }));
    an_set all = an_union(w, w->results.at[k], v);
    if (all.n != w->results.at[k].n) w->grow++;
    w->results.at[k] = all;
}

static void leave(an_walk *w, const tc_op *o) {
    const int32_t *list = w->b->pool + o->args;
    if (!o->args) result_add(w, 0, an_value(w, o->a));
    for (int k = 0; o->args && k < list[0]; k++) result_add(w, k, an_value(w, list[1 + k]));
}

static an_set *suspended_slots(an_walk *w) { return w->cur + w->b->nslots + 2; }

static void suspended_value(an_walk *w, int before, int value) {
    if (value >= 0 && w->def[value] < before)
        w->local_flow = an_union(w, w->local_flow, an_value(w, value));
}

static void suspended_operands(an_walk *w, int at, const tc_op *o) {
    int before = w->previous_yield.at[at];
    if (before < 1) return;
    if (o->args) {
        const int32_t *args = w->b->pool + o->args;
        int step = o->kind == TC_OP_NEW && o->part == TC_NEW_STRUCT ? 2 : 1;
        for (int i = 0; i < args[0]; i += step) suspended_value(w, before, args[1 + i]);
    }
    switch (o->kind) {
        case TC_OP_COPY: case TC_OP_STORE: case TC_OP_SEND: case TC_OP_ASK: case TC_OP_POST:
            suspended_value(w, before, o->b);
            /* fall through */
        case TC_OP_READ: case TC_OP_WRITE: case TC_OP_CALL: case TC_OP_RUN: case TC_OP_SPAWN:
        case TC_OP_AWAIT: case TC_OP_AWAITALL: case TC_OP_MAKECORO: case TC_OP_RESUME: case TC_OP_PUBLISH:
        case TC_OP_OWNER: case TC_OP_YIELD: case TC_OP_RETURN: case TC_OP_FAIL:
            suspended_value(w, before, o->a); break;
        case TC_OP_SET: suspended_value(w, before, o->b); break;
        default: break;
    }
}

static void kept_across(an_walk *w) {
    if (w->b->flags & TC_BODYF_CORO) memcpy(suspended_slots(w), w->cur, (size_t)w->b->nslots * sizeof *w->cur);
    an_set all = { 0, 0 };
    for (int i = 0; i < w->b->nslots; i++) all = an_union(w, all, w->cur[i]);
    an_set reach = an_reach(w, all);
    for (uint32_t i = 0; i < reach.n; i++) {
        uint32_t obj = an_obj_of(w->refs.at[reach.at + i]);
        int kind = w->objs.at[obj].kind;
        if ((kind != AN_K_MADE && kind != AN_K_GIVEN) || (w->objs.at[obj].flags & (AN_F_HELD | AN_F_NONE))) continue;
        w->objs.at[obj].flags |= AN_F_HELD;
        w->grow++;
    }
}

static void yield(an_walk *w, const tc_op *o) {
    const tc_ops_body *b = w->b;
    int n = o->b > 1 ? o->b : 1, param = 0;
    leave(w, o);
    {   /* the code that resumes this body holds what was yielded */
        const int32_t *list = b->pool + o->args;
        an_set out = o->args ? (an_set){ 0, 0 } : an_value(w, o->a);
        for (int k = 0; o->args && k < list[0]; k++) out = an_union(w, out, an_value(w, list[1 + k]));
        an_named_reach(w, out);
    }
    an_share_leave(w);
    kept_across(w);
    if (o->res < 0) return;
    for (int k = 0; k < n; k++) w->val[o->res + k] = an_one(w, an_mk(0, 0));
    if (n != b->nparams) return;
    for (int s = 0; s < b->nslots && param < n; s++)
        if (b->slots[s].kind == TC_SLOT_PARAM) {     /* each resume gives its own objects under the parameter's one id */
            for (uint32_t i = 0; i < w->init[s].n; i++) an_more_set(w, an_obj_of(w->refs.at[w->init[s].at + i]), AN_M_SEVERAL);
            w->val[o->res + param++] = w->init[s];
        }
}

static an_set part_value(an_walk *w, const tc_op *o, int v) {
    const tc_op *from = v >= 0 ? &w->b->ops[w->def[v]] : NULL;
    if (!(o->flags & TC_OPF_COPIED) || !from || (from->kind == TC_OP_READ && (from->flags & TC_OPF_COPIED))) return an_value(w, v);
    return an_placed(w, an_value(w, v));
}

static void new_part(an_walk *w, uint32_t obj, uint32_t part, an_set v, int sure) { an_hold(w, obj, part, v, (v.n ? AN_E_OPEN : 0) | (sure ? AN_E_SURE : 0)); }

static void make(an_walk *w, int at, const tc_op *o) {
    const int32_t *list = w->b->pool + o->args;
    int n = list[0];
    int t = tc_ops_type_of(w->b, o->res), received = o->part == TC_NEW_COPY && (t < 0 || (w->p->types[t].flags & TC_TYPEF_FN));
    uint32_t obj = an_made(w, at, (int32_t)an_origin(w, at), 0,
                           (o->flags & TC_OPF_COPIED ? AN_F_COPY : 0) | (o->part == TC_NEW_HANDLE ? AN_F_HANDLE : 0) | (received ? AN_F_BLOB : 0));
    if (o->part == TC_NEW_STRUCT)
        for (int i = 0; i + 1 < n; i += 2) {
            an_set v = part_value(w, o, list[1 + i]);
            new_part(w, obj, list[2 + i] < 0 ? AN_P_ANY : AN_P_FIELD + (uint32_t)w->partid[list[2 + i]], v, an_sure_of(w, v).n);
        }
    else if (o->part == TC_NEW_ARRAY) {
        an_set all = { 0, 0 };
        int sure = 1;
        for (int i = 0; i < n; i++) {
            an_set v = part_value(w, o, list[1 + i]);
            if (v.n && !an_sure_of(w, v).n) sure = 0;
            all = an_union(w, all, v);
        }
        new_part(w, obj, AN_P_ELEMENT, all, sure);
    }
    else if (o->part == TC_NEW_VARIANT)
        for (int i = 0; i < n; i++) {
            an_set v = part_value(w, o, list[1 + i]);
            new_part(w, obj, AN_P_PAYLOAD + (uint32_t)(i < 4000 ? i : 4000), v, an_sure_of(w, v).n);
        }
    give(w, o, an_one(w, an_mk(obj, 0)));
}

static void makefn(an_walk *w, int at, const tc_op *o) {
    const int32_t *list = w->b->pool + o->args;
    uint32_t obj = an_made(w, at, (int32_t)an_origin(w, at), 0, AN_F_FN);
    w->objs.at[obj].fn = o->part == TC_TARGET_BODY ? (int32_t)o->ref : -2 - (int32_t)o->ref;
    for (int i = 0; i < list[0]; i++) an_hold(w, obj, AN_P_CAPTURE + (uint32_t)i, an_value(w, list[1 + i]), an_sure_of(w, an_value(w, list[1 + i])).n ? AN_E_SURE : 0);
    give(w, o, an_one(w, an_mk(obj, 0)));
    an_closure_check(w, o, obj);
}

static void fresh(an_walk *w, int at, const tc_op *o) {
    int n = (o->kind == TC_OP_AWAIT || o->kind == TC_OP_AWAITALL) && o->b > 1 ? o->b : 1;
    for (int k = 0; o->res >= 0 && k < n; k++)
        w->val[o->res + k] = an_one(w, an_mk(an_made(w, at, (int32_t)an_origin(w, at), k, 0), 0));
}

static int fresh_at(an_walk *w, an_ref r, int site) {
    an_set reach = an_reach(w, an_one(w, r));
    for (uint32_t i = 0; i < reach.n; i++) {
        const an_obj *ob = &w->objs.at[an_obj_of(w->refs.at[reach.at + i])];
        if (ob->kind != AN_K_MADE || (ob->flags & AN_F_BLOB) || ob->a != site) return 0;
    }
    return 1;
}

static an_set item(an_walk *w, const tc_op *o) {
    an_set of = an_value(w, o->b), v = an_value(w, o->a);
    uint32_t marks = 0, mark = w->tmp.n;
    int site = w->def[o->a];
    for (uint32_t i = 0; i < of.n; i++) marks |= w->refs.at[of.at + i] & (AN_CONST | AN_DIRECT);
    if (!marks) return v;
    for (uint32_t i = 0; i < v.n; i++) {
        an_ref r = w->refs.at[v.at + i];
        AN_PUSH(w->tmp, fresh_at(w, r, site) ? r : r | marks);
    }
    return an_seal(w, mark);
}

static an_set global(an_walk *w, int at, const tc_op *o) {
    const tc_ops_global *g = &w->p->globals[o->ref];
    uint32_t mark = w->tmp.n;
    int whole = 0;
    for (int i = 0; i < g->nfns; i++) {
        const tc_ops_global_fn *f = &w->p->gfns[g->fns + i];
        if (f->fieldlen) continue;
        uint32_t obj = an_made(w, at, (int32_t)an_origin(w, at), i, AN_F_FN);
        w->objs.at[obj].fn = f->body;
        AN_PUSH(w->tmp, an_mk(obj, AN_CONST));
        whole = 1;
    }
    if (g->open || !whole) AN_PUSH(w->tmp, an_mk(an_object(w, AN_K_GLOBAL, (int32_t)o->ref, 0, 0), AN_CONST));
    return an_seal(w, mark);
}

static void get(an_walk *w, const tc_op *o) {
    const tc_ops_slot *s = &w->b->slots[o->a];
    an_set v = w->cur[o->a];
    if (w->b->flags & TC_BODYF_CORO) w->local_flow = an_union(w, w->local_flow, suspended_slots(w)[o->a]);
    int copied = s->kind == TC_SLOT_CAPTURE && (w->b->flags & TC_BODYF_BUILDER);
    if (!copied && (s->flags & (TC_SLOTF_CONST | TC_SLOTF_CONST_TYPE))) v = an_marked(w, v, AN_CONST, 0);
    give(w, o, v);
}

static void operation(an_walk *w, int at) {
    const tc_op *o = &w->b->ops[at];
    uint32_t sets = w->sets.n;
    if (w->b->flags & TC_BODYF_CORO) suspended_operands(w, at, o);
    switch ((tc_op_kind)o->kind) {
        case TC_OP_NEW: make(w, at, o); break;
        case TC_OP_COPY: give(w, o, o->flags & TC_OPF_ITEM ? item(w, o) : an_value(w, o->a)); break;
        case TC_OP_READ:
            if (o->flags & TC_OPF_OWNER) an_owner_process(w, at);
            else give(w, o, an_read_value(w, an_value(w, o->a), part_of(w, o)));
            break;
        case TC_OP_WRITE: an_write(w, o, an_value(w, o->a), NULL); break;
        case TC_OP_STORE: an_store(w, o, an_value(w, o->a), part_of(w, o), an_value(w, o->b)); break;
        case TC_OP_CALL: an_call(w, at); break;
        case TC_OP_MAKEFN: makefn(w, at, o); break;
        case TC_OP_RUN: an_run_op(w, at); break;
        case TC_OP_MAKECORO: an_makecoro(w, at); break;
        case TC_OP_RESUME: an_resume(w, at); break;
        case TC_OP_SPAWN: case TC_OP_OWNER: an_spawn(w, at); break;
        case TC_OP_AWAIT: fresh(w, at, o); an_await(w, at); break;
        case TC_OP_AWAITALL: fresh(w, at, o); an_awaitall(w, at); break;
        case TC_OP_ASK: case TC_OP_POST: an_transfer(w, an_value(w, o->b)); an_ask(w, at); an_exact_clear(w); break;
        case TC_OP_PUBLISH: an_publish(w, o); an_exact_clear(w); break;
        case TC_OP_SEND: an_transfer(w, an_value(w, o->b)); an_exact_clear(w); break;
        case TC_OP_GET: get(w, o); break;
        case TC_OP_SET: {
            if (w->b->flags & TC_BODYF_CORO) suspended_slots(w)[o->a] = (an_set){ 0, 0 };
            w->cur[o->a] = an_value(w, o->b);
            break;
        }
        case TC_OP_GLOBAL: give(w, o, global(w, at, o)); break;
        case TC_OP_YIELD: yield(w, o); an_exact_clear(w); an_exact_leave(w); break;
        case TC_OP_RETURN: leave(w, o); an_share_leave(w); an_exact_leave(w); w->dead = 1; break;
        case TC_OP_FAIL: w->dead = 1; break;
        case TC_OP_BREAK: jump(w, o->a, 0, 1); break;
        case TC_OP_BREAKIF: jump(w, o->a, 0, 0); break;
        case TC_OP_CONTINUE: jump(w, o->a, 1, 1); break;
        case TC_OP_LEAVE: jump(w, o->a, 0, 1); break;
        case TC_OP_BRANCH: case TC_OP_ELSE: case TC_OP_LOOP: case TC_OP_STEP: case TC_OP_DO: case TC_OP_END: case TC_OP__COUNT: break;
    }
    if (w->given.n) an_share_settle(w);
    w->sets.n = sets;
}

static void range(an_walk *w, int from, int to) {
    const tc_op *ops = w->b->ops;
    for (int i = from; i < to; i++) {
        if (w->alias_check && w->alias_error) break;
        int kind = ops[i].kind;
        if (kind == TC_OP_BRANCH) i = branch(w, i);
        else if (kind == TC_OP_LOOP) i = loop(w, i);
        else if (kind == TC_OP_DO) i = block(w, i);
        else operation(w, i);
    }
}

void an_walk_body(an_walk *w) {
    const tc_ops_body *b = w->b;
    int exited = 0, loops = 0, previous = -1;
    w->previous_yield.n = 0;
    uint32_t mark = w->tmp2.n;
    AN_ROOM(w->opf, (uint32_t)b->nops + 1);
    for (int i = 0; i < b->nops; i++) {
        const tc_op *o = &b->ops[i];
        for (; w->tmp2.n > mark && (int)(w->tmp2.at[w->tmp2.n - 1] >> 1) < i; w->tmp2.n--) loops -= w->tmp2.at[w->tmp2.n - 1] & 1;
        int nested = w->tmp2.n > mark;
        if (b->flags & TC_BODYF_CORO) {
            AN_PUSH(w->previous_yield, previous);
            if (o->kind == TC_OP_YIELD) previous = i;
        }
        w->opf.at[i] = (uint8_t)((loops ? AN_OP_LOOP : 0) | (!nested && !exited ? AN_OP_SURE : 0));
        if ((nested && o->kind == TC_OP_RETURN) || o->kind == TC_OP_YIELD) exited = 1;
        if (o->kind == TC_OP_BRANCH || o->kind == TC_OP_LOOP || o->kind == TC_OP_DO) {
            AN_PUSH(w->tmp2, (uint32_t)o->b << 1 | (o->kind == TC_OP_LOOP));
            loops += o->kind == TC_OP_LOOP;
        }
    }
    w->tmp2.n = mark;
    for (int i = 0; i < b->nops; i++) {
        const tc_op *o = &b->ops[i];
        int kind = o->kind, many = o->b > 1 && (kind == TC_OP_CALL || kind == TC_OP_RUN || kind == TC_OP_AWAIT || kind == TC_OP_AWAITALL ||
                                                kind == TC_OP_RESUME || kind == TC_OP_YIELD);
        for (int k = 0; o->res >= 0 && k < (many ? o->b : 1); k++) w->def[o->res + k] = i;
    }
    w->an->stats.walks++;
    range(w, 0, b->nops);
    if (!w->dead) { an_share_leave(w); an_exact_leave(w); }
    w->an->stats.objects += w->objs.n;
    w->an->stats.edges += w->edges.n;
}
