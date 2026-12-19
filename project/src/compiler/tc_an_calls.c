#include "tc_an_in.h"
#include "tc_fresh.h"
#include "tc_chk.h"
#include "tc_subtype.h"

static void alias_handoff(an_walk *w, const an_site *s, an_set recv, uint32_t args, int nargs, an_set more);

static void run_set(an_walk *w, const an_site *s, int32_t origin, an_set fns, uint32_t args, int nargs, uint64_t mask, uint32_t res, int nres);
static void run_record(an_walk *w, const an_site *s, int32_t origin, an_set fns, uint32_t args, int nargs, uint64_t mask, int nres, uint32_t unseen);
static int apply(an_walk *w, const an_site *s, int body, an_set recv, uint32_t args, int nargs, an_ref fn, int has_fn, uint32_t res, int nres);
static uint64_t body_mask(const tc_ops_body *t);

uint32_t an_room(an_walk *w, int n) {
    AN_ROOM(w->sets, n + 1);
    uint32_t at = w->sets.n;
    memset(w->sets.at + at, 0, sizeof(an_set) * (size_t)n);
    w->sets.n += (uint32_t)n;
    return at;
}

static an_set arg(const an_walk *w, uint32_t args, int i) { return w->sets.at[args + (uint32_t)i]; }

static void gain(an_walk *w, uint32_t res, int k, an_set v) {
    an_set all = an_union(w, w->sets.at[res + (uint32_t)k], v);
    w->sets.at[res + (uint32_t)k] = all;
}

static an_via via_of(const an_walk *w, const an_site *s, int role, int arg) {
    an_via v = { s->name, s->namelen, s->o, NULL, role, 0, 0, 0 };
    if (role != AN_ROLE_ARGUMENT || !s->values || arg < 0 || s->values[arg] < 0) return v;
    v.arg = &w->b->ops[w->def[s->values[arg]]];
    v.typed = (v.arg->flags & (TC_OPF_CONST | TC_OPF_ATTR)) == TC_OPF_CONST && arg < 61 && (s->mut & tc_ops_mut_bit(arg));
    return v;
}

static an_set bare(an_walk *w, an_set s) { return an_marked(w, s, 0, AN_MARKS); }

static int32_t made_site(const an_site *s) { return s->keyall ? s->held : s->at; }

static int has_outside(const an_walk *w, an_set v) {
    for (uint32_t i = 0; i < v.n; i++) {
        int kind = w->objs.at[an_obj_of(w->refs.at[v.at + i])].kind;
        if (kind != AN_K_MADE && kind != AN_K_GLOBAL) return 1;
    }
    return 0;
}

static an_set loose(an_walk *w, an_set s) { return an_marked(w, s, AN_LOOSE, AN_DIRECT | AN_KEPT); }

static const tc_sem *parameter_sem(const an_walk *w, const an_site *s, int i);
static int semantic_type(const an_walk *w, const tc_sem *t);

static int input_type(const an_walk *w, const an_site *s, int i) {
    if (s->values && s->o) return tc_ops_type_of(w->b, i < 0 ? s->o->a : s->values[i]);
    return semantic_type(w, parameter_sem(w, s, i));
}

static int call_result_type(const an_walk *w, const an_site *s, int k) {
    if (s->values && s->o && s->o->res >= 0) return tc_ops_type_of(w->b, s->o->res + k);
    if (s->type < 0 || w->p->types[s->type].kind != TC_TYPE_FUNCTION) return TC_OPS_NONE;
    const tc_sem *f = w->p->types[s->type].sem, *t = f ? f->elem : NULL;
    if (t && t->kind == TCS_TUPLE) t = k < t->nmembers ? t->members[k] : NULL;
    else if (k) t = NULL;
    return semantic_type(w, t);
}

static int typed_as(an_walk *w, int rt, int t, int hold) { return hold ? an_type_reaches(w->an, rt, t) : an_type_may_be(w->an, rt, t); }

static int below_one(const an_walk *w, an_set all, uint32_t obj) {
    for (;;) {
        for (uint32_t i = 0; i < all.n; i++) if (an_obj_of(w->refs.at[all.at + i]) == obj) return 1;
        if (w->objs.at[obj].kind != AN_K_PART && w->objs.at[obj].kind != AN_K_REST) return 0;
        obj = (uint32_t)w->objs.at[obj].a;
    }
}

static an_set reach_uncached(an_walk *w, an_set from, int data) {
    an_set all = data ? an_reach_data(w, from) : an_reach_stored(w, from);
    for (;;) {
        uint32_t mark = w->tmp.n;
        for (uint32_t k = 0; k < w->edges.n; k++) {
            an_edge e = w->edges.at[k];
            int kind = w->objs.at[e.obj].kind;
            if ((kind != AN_K_PART && kind != AN_K_REST) || (data && an_part_inner(e.part)) || !below_one(w, all, e.obj)) continue;
            for (uint32_t t = 0; t < e.to.n; t++) AN_PUSH(w->tmp, w->refs.at[e.to.at + t] & ~(uint32_t)(AN_MARKS & ~AN_CONST));
        }
        an_set more = an_seal(w, mark);
        an_set next = an_union(w, all, data ? an_reach_data(w, more) : an_reach_stored(w, more));
        if (next.n == all.n) return all;
        all = next;
    }
}

static an_set reach_from(an_walk *w, an_set from, int data) {
    if (!from.n) return from;
    if (w->reach_grow != w->grow) { w->reach_queries.n = 0; w->reach_grow = w->grow; }
    for (uint32_t i = 0; i < w->reach_queries.n; i++) {
        an_reach_query q = w->reach_queries.at[i];
        if (q.data == data && q.from.n == from.n &&
            !memcmp(w->refs.at + q.from.at, w->refs.at + from.at, from.n * sizeof(an_ref))) return q.result;
    }
    an_set result = reach_uncached(w, from, data);
    if (w->reach_queries.n >= 256) w->reach_queries.n = 0;
    AN_PUSH(w->reach_queries, ((an_reach_query){ from, result, data }));
    return result;
}

static uint32_t hidden_param(const an_walk *w, uint32_t slot) {
    uint32_t receiver = (uint32_t)w->b->receiver + 1;
    return (w->b->flags & TC_BODYF_PURE) && w->b->receiver >= 0 && (slot == receiver || slot == AN_SOME_PARAM) ? receiver : 0;
}

static uint32_t writes_param(an_walk *w, an_set v, int type) {
    an_set reach = reach_from(w, v, 1);
    for (uint32_t i = 0; i < reach.n; i++) {
        an_ref r = w->refs.at[reach.at + i];
        uint32_t slot = r & AN_CONST ? 0 : an_from_param(w, an_obj_of(r));
        if (slot && (slot == AN_SOME_PARAM || an_type_writes(w->an, type, w->b->slots[slot - 1].type))) return slot;
    }
    return 0;
}

static uint32_t hidden_path(an_walk *w, an_set values, const tc_sem *type, unsigned depth) {
    if (type && sem_readonly(type)) return 0;
    while (type && type->kind == TCS_NULLABLE) type = type->elem;
    if (depth >= AN_MAX_NESTED) {
        an_set reach = reach_from(w, values, 1);
        for (uint32_t i = 0; i < reach.n; i++) {
            an_ref r = w->refs.at[reach.at + i];
            uint32_t slot = r & AN_CONST ? 0 : hidden_param(w, an_from_param(w, an_obj_of(r)));
            if (slot) return slot;
        }
        return 0;
    }
    for (uint32_t i = 0; i < values.n; i++) {
        an_ref r = w->refs.at[values.at + i];
        if (r & AN_CONST) continue;
        uint32_t obj = an_obj_of(r), slot = hidden_param(w, an_from_param(w, obj));
        if (slot) return slot;
        for (uint32_t k = w->efirst.at[obj]; k; k = w->edges.at[k - 1].next) {
            an_edge e = w->edges.at[k - 1];
            if (an_part_inner(e.part) || e.part == AN_P_OWNED) continue;
            const tc_sem *part = NULL;
            if (type && type->kind == TCS_ARRAY && e.part == AN_P_ELEMENT) part = type->elem;
            if (type && type->kind == TCS_STRUCT && e.part >= AN_P_FIELD)
                for (int j = 0; j < type->nmembers; j++)
                    if (an_intern(w->an, type->fnames[j], type->fnamelens[j]) == e.part - AN_P_FIELD) { part = type->members[j]; break; }
            slot = hidden_path(w, e.to, part, depth + 1);
            if (slot) return slot;
        }
    }
    return 0;
}

uint32_t an_hidden_grant(an_walk *w, an_set v, int type) {
    if (!(w->b->flags & TC_BODYF_PURE) || w->b->receiver < 0) return 0;
    return hidden_path(w, v, type >= 0 ? w->p->types[type].sem : NULL, 0);
}

static void given_below(an_walk *w, const an_site *s, an_set v, const an_via *via, int type) {
    if (w->in != AN_IN_PARENT || !an_some_param(w)) return;
    for (uint32_t i = 0; i < v.n; i++) if (an_from_param(w, an_obj_of(w->refs.at[v.at + i]))) return;
    uint32_t slot = writes_param(w, v, type);
    if (slot) {
        an_set reach = reach_from(w, v, 1);
        uint32_t mark = w->tmp.n;
        for (uint32_t i = 0; i < reach.n; i++) {
            an_ref r = w->refs.at[reach.at + i];
            if (!(r & AN_CONST) && an_from_param(w, an_obj_of(r)) == slot) AN_PUSH(w->tmp, an_mk(an_obj_of(r), 0));
        }
        an_set writes = an_union(w, w->writes, an_seal(w, mark));
        if (writes.n != w->writes.n) w->grow++;
        w->writes = writes;
        an_say_given(w, s->o, slot, via);
    }
}

static an_set fns_given(an_walk *w, an_set fns) {
    uint32_t mark = w->tmp.n;
    for (uint32_t i = 0; i < fns.n; i++) {
        uint32_t obj = an_obj_of(w->refs.at[fns.at + i]);
        int kind = w->objs.at[obj].kind;
        if ((kind == AN_K_PART || kind == AN_K_REST) && w->objs.at[an_root(w, obj)].kind == AN_K_INPUT) continue;
        AN_PUSH(w->tmp, an_mk(obj, 0));
    }
    return an_seal(w, mark);
}

static const tc_sem *parameter_sem(const an_walk *w, const an_site *s, int i) {
    if (i < 0) return NULL;
    if (s->type >= 0 && w->p->types[s->type].kind == TC_TYPE_FUNCTION) {
        const tc_sem *f = w->p->types[s->type].sem;
        return f && i < f->nmembers ? f->members[i] : NULL;
    }
    if (s->o && s->o->kind == TC_OP_CALL && s->o->part == TC_TARGET_DECLARED) {
        const tc_ops_contract *c = &w->p->contracts[s->o->ref];
        if (c->signature && i < c->signature->nmembers) return c->signature->members[i];
        const tc_param *p = c->method ? c->method->params : c->fn ? c->fn->params : NULL;
        return p && i < c->nparams ? p[i].sem : NULL;
    }
    return NULL;
}

static int semantic_type(const an_walk *w, const tc_sem *t) {
    while (t && t->kind == TCS_NULLABLE) t = t->elem;
    if (t && tc_sem_is_const(t)) t = atomic_load_explicit(&t->uq, memory_order_acquire);
    for (int i = 0; t && i < w->p->ntypes; i++) if (w->p->types[i].sem == t) return i;
    return TC_OPS_NONE;
}

static int const_parameter(const an_walk *w, const an_site *s, int i) {
    if (i < 0) return 0;
    if (s->type >= 0 && w->p->types[s->type].kind == TC_TYPE_FUNCTION) {
        const tc_sem *f = w->p->types[s->type].sem;
        return f && i < f->nmembers && sem_readonly(f->members[i]);
    }
    if (s->o && s->o->kind == TC_OP_CALL && s->o->part == TC_TARGET_DECLARED) {
        const tc_ops_contract *c = &w->p->contracts[s->o->ref];
        const tc_param *p = c->method ? c->method->params : c->fn ? c->fn->params : NULL;
        return p && i < c->nparams && ((p[i].sem && sem_readonly(p[i].sem)) || (p[i].type && p[i].type->kind == TC_T_CONST));
    }
    return 0;
}

static an_set passed_access(an_walk *w, const an_site *s, an_set v, int i) {
    return const_parameter(w, s, i) ? an_marked(w, v, AN_CONST, AN_MARKS & ~(uint32_t)AN_CONST) : an_marked(w, v, 0, AN_MARKS & ~(uint32_t)AN_CONST);
}

static int flow_receiver(const an_walk *w, const an_site *s) {
    if (s->o && s->o->kind == TC_OP_CALL && s->o->part == TC_TARGET_DECLARED) {
        const tc_ops_contract *c = &w->p->contracts[s->o->ref];
        if (c->method) return c->method->flows_self;
    }
    return 1;
}

static int flow_source(const an_walk *w, const an_site *s, int i) {
    if (s->flow_type && s->flow_type->fn_params && i < s->flow_type->nlist)
        return s->flow_type->fn_params[i].flows;
    if (s->type >= 0) {
        const tc_sem *fn = w->p->types[s->type].sem;
        if (fn && fn->kind == TCS_NOMINAL && fn->decl == &tc_b_coroutine && fn->nmembers) fn = fn->members[0];
        if (fn && fn->kind == TCS_FUNCTION) return tc_sem_param_flow(fn,i);
    }
    if (s->o && s->o->kind == TC_OP_CALL && s->o->part == TC_TARGET_DECLARED) {
        const tc_ops_contract *c = &w->p->contracts[s->o->ref];
        if (c->method && i < c->method->nparams) return c->method->params[i].flows;
        if (c->fn && i < c->fn->nparams) return c->fn->params[i].flows;
    }
    return 1;
}

static an_set data_given(an_walk *w, const an_site *s, an_set recv, uint32_t args, int nargs) {
    an_set all = flow_receiver(w,s) ? bare(w, recv) : (an_set){0,0};
    for (int i = 0; i < nargs; i++) {
        int t = input_type(w, s, i);
        if (!flow_source(w,s,i) || const_parameter(w, s, i)) continue;
        all = an_union(w, all, t >= 0 && w->p->types[t].kind == TC_TYPE_FUNCTION ? fns_given(w, arg(w, args, i)) : bare(w, arg(w, args, i)));
    }
    return all;
}

static void param_mark(an_walk *w, const an_site *s, uint32_t obj, an_set from, int k) {
    if (an_param_of(w, obj) || !an_some_param(w)) return;
    int rt = call_result_type(w, s, k);
    an_set reach = reach_from(w, from, 1);
    for (uint32_t i = 0; i < reach.n; i++) {
        uint32_t slot = an_from_param(w, an_obj_of(w->refs.at[reach.at + i]));
        if (slot && (slot == AN_SOME_PARAM || an_type_gives(w->an, w->b->slots[slot - 1].type, rt))) { an_param_mark(w, obj, slot); return; }
    }
}

static uint32_t holds_param(an_walk *w, an_set v) {
    an_set reach = reach_from(w, v, 0);
    for (uint32_t i = 0; i < reach.n; i++) {
        uint32_t slot = an_from_param(w, an_obj_of(w->refs.at[reach.at + i]));
        if (slot) return slot;
    }
    return 0;
}

static uint32_t opaque_param(const an_walk *w, an_set reach) {
    for (uint32_t i = 0; i < reach.n; i++) {
        uint32_t obj = an_obj_of(w->refs.at[reach.at + i]);
        uint32_t slot = w->objs.at[an_root(w, obj)].kind == AN_K_INPUT ? 0 : an_from_param(w, obj);
        if (slot) return slot;
    }
    return 0;
}

static int runs_type(an_walk *w, int type, int open) {
    if (open) return an_type_holds(w->an, type, TC_TYPE_OPEN);
    return an_type_holds(w->an, type, TC_TYPE_FUNCTION) || an_type_holds(w->an, type, TC_TYPE_INTERFACE);
}

static uint32_t opaque_typed(an_walk *w, uint32_t slot, int runs, int open) {
    int generic = w->an->generic[w->body];
    if (!slot || runs || (open && !generic)) return slot;
    if (open) w->flags |= AN_FACT_HANDS;
    return 0;
}

static uint32_t out_param(an_walk *w, an_set v, int type) {
    uint32_t slot = writes_param(w, v, type);
    if (slot || !v.n) return slot;
    return opaque_typed(w, opaque_param(w, reach_from(w, bare(w, v), 1)), runs_type(w, type, 0), runs_type(w, type, 1));
}

static int result_type(const an_walk *w, int fn, int k) {
    const tc_ops_body *t = &w->p->bodies[fn];
    int type = TC_OPS_NONE;
    for (int i = 0; i < t->nops; i++) {
        const tc_op *o = &t->ops[i];
        if (o->kind != TC_OP_RETURN && o->kind != TC_OP_YIELD) continue;
        const int32_t *list = t->pool + o->args;
        int at = tc_ops_type_of(t, o->args ? (k < list[0] ? list[1 + k] : TC_OPS_NONE) : k ? TC_OPS_NONE : o->a);
        if (at < 0 || at == type) continue;
        if (type >= 0) return TC_OPS_NONE;
        type = at;
    }
    return type;
}

static int runs_here(const an_walk *w, uint32_t obj) {
    an_obj o = w->objs.at[obj];
    return o.kind == AN_K_MADE && ((o.flags & AN_F_CORO) || ((o.flags & AN_F_FN) && o.fn >= 0));
}

static int const_output(an_walk *w, an_set values, const tc_sem *type, int depth) {
    if (type && sem_readonly(type)) return 0;
    an_set reachable = an_reach_data(w, values);
    int qualified = 0;
    for (uint32_t i = 0; i < reachable.n; i++) if (w->refs.at[reachable.at + i] & AN_CONST) { qualified = 1; break; }
    if (!qualified) return 0;
    if (depth >= AN_MAX_NESTED) return 1;
    while (type && type->kind == TCS_NULLABLE) type = type->elem;
    for (uint32_t i = 0; i < values.n; i++) {
        an_ref r = w->refs.at[values.at + i];
        uint32_t obj = an_obj_of(r);
        if (w->objs.at[obj].flags & AN_F_FN) continue;
        if (r & AN_CONST) return 1;
        for (uint32_t k = w->efirst.at[obj]; k; k = w->edges.at[k - 1].next) {
            an_edge e = w->edges.at[k - 1];
            if (an_part_inner(e.part) || e.part == AN_P_OWNED) continue;
            const tc_sem *part = NULL;
            if (type && type->kind == TCS_ARRAY && e.part == AN_P_ELEMENT) part = type->elem;
            if (type && type->kind == TCS_STRUCT && e.part >= AN_P_FIELD) {
                uint32_t id = e.part - AN_P_FIELD;
                for (int j = 0; j < type->nmembers; j++)
                    if (an_intern(w->an, type->fnames[j], type->fnamelens[j]) == id) { part = type->members[j]; break; }
            }
            if (!part && !(e.flags & AN_E_OPEN)) continue;
            if (const_output(w, e.to, part, depth + 1)) return 1;
        }
    }
    return 0;
}

static int limited_output(an_walk *w, const tc_sem *type, int replace, int depth) {
    if (type && sem_readonly(type)) return 0;
    int id = semantic_type(w, type);
    if (id < 0) return type == NULL;
    if (depth >= AN_MAX_NESTED) return 1;
    const tc_ops_type *t = &w->p->types[id];
    if (t->kind == TC_TYPE_HANDLE) return 0;
    if (t->kind == TC_TYPE_FUNCTION) {
        const tc_sem *fn = t->sem;
        if (limited_output(w, fn->elem, 1, depth + 1)) return 1;
        for (int i = 0; i < fn->nmembers; i++)
            if (tc_sem_param_mut(fn, i) && limited_output(w, fn->members[i], 0, depth + 1)) return 1;
        return 0;
    }
    if (replace || t->kind == TC_TYPE_OPEN || t->kind == TC_TYPE_INTERFACE) return 1;
    for (uint32_t i = 0; i < t->nparts; i++)
        if (!w->p->tfixed[t->parts + i] && limited_output(w, w->p->types[w->p->tpool[t->parts + i]].sem, 1, depth + 1)) return 1;
    return 0;
}

static int capture_handed(const struct tc_an *an, int body, uint32_t capture);

static uint32_t given_by(an_walk *w, an_ref r, an_set *next, const tc_sem *expected, int const_only, int pure_only) {
    an_obj o = w->objs.at[an_obj_of(r)];
    int fn = o.flags & AN_F_CORO ? TC_OPS_NONE : o.fn, n = fn >= 0 ? w->p->bodies[fn].nparams : 0, nres = 1;
    uint32_t rconst = fn >= 0 ? w->p->bodies[fn].rconst : 0, slot = 0;
    uint64_t mask = fn >= 0 ? body_mask(&w->p->bodies[fn]) : 0;
    const tc_ops_body *body = fn >= 0 ? &w->p->bodies[fn] : NULL;
    const tc_sem *declared = body && body->decl ? body->decl->sem_ret : NULL;
    const tc_sem *ft = body && body->expr ? body->expr->sem : NULL;
    if (!declared && ft && ft->kind == TCS_FUNCTION) declared = ft->elem;
    if (expected && expected->kind == TCS_FUNCTION) declared = expected->elem;
    if (declared && sem_readonly(declared)) rconst = UINT32_MAX;
    if (fn >= 0 && (w->an->facts[fn].flags & AN_FACT_READY)) nres = (int)w->an->facts[fn].nresults;
    uint32_t base = w->sets.n, args = an_room(w, n), res = an_room(w, nres), qmark = w->qruns.n, amark = w->qargs.n;
    for (int i = 0; i < n; i++) {
        an_set own = an_one(w, an_mk(an_made(w, const_only ? AN_SITE_CONST : AN_SITE_HANDED, (int32_t)an_obj_of(r), i, AN_F_BLOB), 0));
        w->sets.at[args + (uint32_t)i] = own;
    }
    an_effects e = const_only ? an_effects_const(w, r, args, n, mask, res, nres) : an_effects_given(w, r, args, n, mask, res, nres);
    int uncertain_const = 0;
    if (const_only && e.limited) {
        an_set held = reach_from(w, an_one(w, r), 0);
        for (uint32_t i = 0; i < held.n; i++) {
            an_ref v = w->refs.at[held.at + i];
            if ((v & AN_CONST) && !(w->objs.at[an_obj_of(v)].flags & (AN_F_FN | AN_F_CORO | AN_F_HANDLE))) { uncertain_const = 1; break; }
        }
    }
    if (!const_only && fn >= 0 && (e.qn || w->an->facts[fn].nretention)) {
        for (int i = 0, capture = 0; i < body->nslots && !slot; i++) {
            if (body->slots[i].kind != TC_SLOT_CAPTURE) continue;
            if (capture_handed(w->an, fn, (uint32_t)capture)) {
                uint32_t candidate = writes_param(w, an_read(w, an_one(w, r), AN_P_CAPTURE + (uint32_t)capture), TC_OPS_NONE);
                if (candidate) slot = e.grant;
                for (uint32_t q = e.qfirst; candidate && q < e.qfirst + e.qn && !slot; q++) {
                    an_qrun call = w->qruns.at[q];
                    const tc_sem *type = call.type >= 0 && w->p->types[call.type].kind == TC_TYPE_FUNCTION ? w->p->types[call.type].sem : NULL;
                    for (uint32_t a = 0; a < call.nargs && !slot; a++) {
                        if (type && a < (uint32_t)type->nmembers && sem_readonly(type->members[a])) continue;
                        slot = an_hidden_grant(w, w->qargs.at[call.args + a], type && a < (uint32_t)type->nmembers ? semantic_type(w, type->members[a]) : TC_OPS_NONE);
                    }
                }
            }
            capture++;
        }
    }
    an_set all = { 0, 0 };
    for (uint32_t i = 0; i < e.writes.n && !slot; i++) {
        slot = const_only ? ((w->refs.at[e.writes.at + i] & AN_CONST) != 0) : an_from_param(w, an_obj_of(w->refs.at[e.writes.at + i]));
        if (pure_only) slot = hidden_param(w, slot);
    }
    for (int i = 0; i < n && !slot; i++) {
        if (!(mask & tc_ops_mut_bit(i))) continue;
        int pt = TC_OPS_NONE, index = 0;
        for (int j = 0; body && j < body->nslots; j++)
            if (body->slots[j].kind == TC_SLOT_PARAM && index++ == i) { pt = body->slots[j].type; break; }
        if (expected && expected->kind == TCS_FUNCTION && i < expected->nmembers) {
            if (sem_readonly(expected->members[i])) continue;
            int accepted = semantic_type(w, expected->members[i]);
            if (accepted >= 0) pt = accepted;
        }
        const tc_sem *output = pt >= 0 ? w->p->types[pt].sem : NULL;
        if (expected && expected->kind == TCS_FUNCTION && i < expected->nmembers) output = expected->members[i];
        else if (ft && ft->kind == TCS_FUNCTION && i < ft->nmembers) output = ft->members[i];
        else if (body && body->decl && i < body->decl->nparams) output = body->decl->params[i].sem;
        slot = uncertain_const ? (uint32_t)limited_output(w, output, 0, 0) : const_only ?
               (uint32_t)const_output(w, w->sets.at[args + (uint32_t)i], output, 0) : pure_only ? an_hidden_grant(w, w->sets.at[args + (uint32_t)i], pt) : out_param(w, w->sets.at[args + (uint32_t)i], pt);
        all = an_union(w, all, w->sets.at[args + (uint32_t)i]);
    }
    for (int k = 0; k < nres && !slot; k++) {
        if (k < 32 && (rconst >> k & 1)) continue;
        const tc_sem *rt = declared && declared->kind == TCS_TUPLE ? (k < declared->nmembers ? declared->members[k] : NULL) : k ? NULL : declared;
        if (rt && sem_readonly(rt)) continue;
        int result = semantic_type(w, rt);
        int result_id = result >= 0 ? result : fn >= 0 ? result_type(w, fn, k) : TC_OPS_NONE;
        slot = uncertain_const ? (uint32_t)limited_output(w, rt, 1, 0) : const_only ? (uint32_t)const_output(w, w->sets.at[res + (uint32_t)k], rt, 0) : pure_only ? an_hidden_grant(w, w->sets.at[res + (uint32_t)k], result_id) : out_param(w, w->sets.at[res + (uint32_t)k], result_id);
        all = an_union(w, all, w->sets.at[res + (uint32_t)k]);
    }
    for (uint32_t q = e.qfirst; q < e.qfirst + e.qn; q++)
        for (uint32_t a = 0; a < w->qruns.at[q].nargs; a++) all = an_union(w, all, w->qargs.at[w->qruns.at[q].args + a]);
    w->qruns.n = qmark; w->qargs.n = amark; w->sets.n = base;
    if (!slot) {
        an_set below = reach_from(w, const_only ? all : bare(w, all), 1);
        *next = an_union(w, *next, below);
    }
    return slot;
}

static int may_hold(an_walk *w, const an_site *s, int i, int open) {
    if (s->values && s->o) return runs_type(w, input_type(w, s, i), open);
    if (s->type < 0 || w->p->types[s->type].kind != TC_TYPE_FUNCTION) return !open;
    const tc_ops_type *t = &w->p->types[s->type];
    for (uint32_t k = 0; k < t->nparts; k++) if (runs_type(w, w->p->tpool[t->parts + k], open)) return 1;
    return 0;
}

static int among(const an_walk *w, an_set v, uint32_t obj) {
    for (uint32_t i = 0; i < v.n; i++) if (an_obj_of(w->refs.at[v.at + i]) == obj) return 1;
    return 0;
}

static void const_handed(an_walk *w, const an_site *s, an_set recv, uint32_t args, int nargs) {
    if (!w->report || !s->o) return;
    for (int a = -1; a < nargs; a++) {
        int type = input_type(w, s, a);
        if (type >= 0 && !(w->p->types[type].flags & TC_TYPEF_FN)) continue;
        an_set todo = reach_from(w, a < 0 ? recv : arg(w, args, a), 1), seen = { 0, 0 };
        const tc_sem *expected = a < 0 ? NULL : parameter_sem(w, s, a);
        for (uint32_t count = 0; todo.n;) {
            while (expected && expected->kind == TCS_NULLABLE) expected = expected->elem;
            an_set next = { 0, 0 };
            for (uint32_t i = 0; i < todo.n; i++) {
                an_ref r = w->refs.at[todo.at + i];
                uint32_t obj = an_obj_of(r);
                if (!runs_here(w, obj)) continue;
                int visited = 0;
                for (uint32_t j = 0; j < seen.n; j++) if (w->refs.at[seen.at + j] == r) { visited = 1; break; }
                if (visited) continue;
                seen = an_union(w, seen, an_one(w, r));
                an_set held = reach_from(w, an_one(w, r), 0);
                int qualified = 0;
                for (uint32_t j = 0; j < held.n; j++) if (w->refs.at[held.at + j] & AN_CONST) { qualified = 1; break; }
                if (!qualified) continue;
                const tc_sem *ft = expected && expected->kind == TCS_FUNCTION ? expected : NULL;
                if (++count > AN_MAX_HANDED || given_by(w, r, &next, ft, 1, 0)) {
                    an_say(w, s->o->line, s->o->col, TC_RULE_MUTABILITY_CONST_ESCAPE,
                           "this function is read through const data but grants writable access to its captures");
                    return;
                }
            }
            todo = next;
            expected = expected && expected->kind == TCS_FUNCTION ? expected->elem : NULL;
        }
    }
}

static void handed(an_walk *w, const an_site *s, an_set recv, uint32_t args, int nargs, an_set more) {
    const_handed(w, s, recv, args, nargs);
    alias_handoff(w, s, recv, args, nargs, more);
    if (!an_some_param(w)) return;
    an_via v = via_of(w, s, AN_ROLE_OTHER, -1);
    an_set first = more.n ? reach_from(w, more, 1) : (an_set){ 0, 0 };
    uint32_t slot = 0;
    for (int i = -1; i < nargs && !slot; i++) {
        an_set from = bare(w, i < 0 ? recv : arg(w, args, i));
        if (!from.n) continue;
        an_set reach = reach_from(w, from, 1);
        slot = opaque_typed(w, opaque_param(w, reach), may_hold(w, s, i, 0), may_hold(w, s, i, 1));
        first = an_union(w, first, reach);
    }
    for (int n = 0; !slot;) {
        uint32_t grown = w->grow;
        an_set todo = first, seen = { 0, 0 };
        while (todo.n && !slot) {
            an_set next = { 0, 0 };
            for (uint32_t i = 0; i < todo.n && !slot; i++) {
                uint32_t obj = an_obj_of(w->refs.at[todo.at + i]);
                if (!runs_here(w, obj) || among(w, seen, obj)) continue;
                an_set one = an_one(w, an_mk(obj, 0));
                seen = an_union(w, seen, one);
                uint32_t held = holds_param(w, one);
                if (!held) continue;
                const tc_sem *expected = NULL;
                int incompatible = 0;
                for (uint32_t a = 0; a < w->retained.n; a++) {
                    an_retained retained = w->retained.at[a];
                    if (retained.obj != obj || retained.type < 0 || w->p->types[retained.type].kind != TC_TYPE_FUNCTION) continue;
                    const tc_sem *pt = w->p->types[retained.type].sem;
                    if (expected && expected != pt) { incompatible = 1; break; }
                    expected = pt;
                }
                for (int a = 0; a < nargs; a++) {
                    an_set av = arg(w, args, a);
                    if (!among(w, av, obj)) continue;
                    const tc_sem *pt = parameter_sem(w, s, a);
                    if (!pt || pt->kind != TCS_FUNCTION || (expected && expected != pt)) { incompatible = 1; break; }
                    expected = pt;
                }
                slot = ++n > AN_MAX_HANDED ? held : given_by(w, an_mk(obj, 0), &next, incompatible ? NULL : expected, 0, 0);
            }
            todo = next;
        }
        if (slot || w->grow == grown) break;
    }
    if (slot) an_say_given(w, s->o, slot, &v);
}

static void hidden_handed(an_walk *w, const an_site *s, an_set roots) {
    if (!(w->b->flags & TC_BODYF_PURE) || w->b->receiver < 0) return;
    an_set todo = reach_from(w, roots, 1), seen = { 0, 0 };
    uint32_t count = 0;
    while (todo.n) {
        an_set next = { 0, 0 };
        for (uint32_t i = 0; i < todo.n; i++) {
            an_ref r = w->refs.at[todo.at + i]; uint32_t obj = an_obj_of(r);
            if (!runs_here(w, obj) || among(w, seen, obj)) continue;
            seen = an_union(w, seen, an_one(w, r));
            const tc_sem *expected = NULL;
            int incompatible = 0;
            for (uint32_t j = 0; j < w->retained.n; j++) {
                an_retained held = w->retained.at[j];
                if (held.obj != obj || held.type < 0 || w->p->types[held.type].kind != TC_TYPE_FUNCTION) continue;
                const tc_sem *type = w->p->types[held.type].sem;
                if (expected && expected != type) incompatible = 1;
                expected = type;
            }
            uint32_t slot = ++count > AN_MAX_HANDED ? (uint32_t)w->b->receiver + 1 : given_by(w, r, &next, incompatible ? NULL : expected, 0, 1);
            if (slot) { an_via via = via_of(w, s, AN_ROLE_OTHER, -1); an_say_given(w, s->o, slot, &via); return; }
        }
        todo = next;
    }
}

static an_set retained_callbacks(an_walk *w) {
    if (!(w->b->flags & TC_BODYF_PURE) || w->b->receiver < 0) return (an_set){ 0, 0 };
    uint32_t mark = w->tmp.n;
    for (uint32_t i = 0; i < w->retained.n; i++)
        if (w->retained.at[i].mode & RETAIN_RUN) AN_PUSH(w->tmp, an_mk(w->retained.at[i].obj, 0));
    return an_seal(w, mark);
}

static an_set kept_roots(an_walk *w, uint32_t mode) {
    uint32_t mark = w->tmp.n;
    for (uint32_t i = 0; i + 1 < w->stash.n; i += 2) if (w->stash.at[i + 1] & mode) AN_PUSH(w->tmp, an_mk(w->stash.at[i], 0));
    return an_seal(w, mark);
}

static void keep(an_walk *w, uint32_t args, int nargs, uint64_t mask) {
    for (int i = 0; i < nargs; i++) {
        an_set v = arg(w, args, i);
        uint32_t mode = mask & tc_ops_mut_bit(i) ? 3 : 1;
        for (uint32_t k = 0; k < v.n; k++) {
            uint32_t obj = an_obj_of(w->refs.at[v.at + k]), at = 0;
            while (at < w->stash.n && w->stash.at[at] != obj) at += 2;
            if (at < w->stash.n && (w->stash.at[at + 1] | mode) == w->stash.at[at + 1]) continue;
            if (at == w->stash.n) { AN_PUSH(w->stash, obj); AN_PUSH(w->stash, 0); }
            w->stash.at[at + 1] |= mode;
            w->grow++;
        }
    }
}

static void kept_written(an_walk *w, const an_site *s) {
    an_set roots = kept_roots(w, 2), reach = reach_from(w, roots, 1);
    an_via v = via_of(w, s, AN_ROLE_OTHER, -1);
    for (uint32_t i = 0; i < reach.n; i++) {
        an_ref r = w->refs.at[reach.at + i];
        uint32_t slot = (r & AN_CONST) || among(w, roots, an_obj_of(r)) ? 0 : an_from_param(w, an_obj_of(r));
        if (slot) { an_say_given(w, s->o, slot, &v); return; }
    }
}

static void held_results(an_walk *w, an_set recv, uint32_t args, int nargs, uint64_t mask, an_set results) {
    for (uint32_t i = 0; results.n && i < recv.n; i++) an_hold(w, an_obj_of(w->refs.at[recv.at + i]), AN_P_HELD, results, 0);
    for (int i = 0; results.n && i < nargs; i++)
        for (uint32_t k = 0; (mask & tc_ops_mut_bit(i)) && k < arg(w, args, i).n; k++)
            an_hold(w, an_obj_of(w->refs.at[arg(w, args, i).at + k]), AN_P_HELD, results, 0);
}



static int retention_same(const an_walk *w, an_set a, an_set b) {
    return a.n == b.n && (!a.n || !memcmp(w->refs.at + a.at, w->refs.at + b.at, sizeof(an_ref) * a.n));
}

static int retention_subset(const an_walk *w, an_set a, an_set b) {
    if (!an_subset(w, a, b)) return 0;
    for (uint32_t i = 1; i < b.n; i++) {
        an_ref x = w->refs.at[b.at + i - 1], y = w->refs.at[b.at + i];
        if (an_obj_of(x) == an_obj_of(y) && ((x ^ y) & AN_CONST)) return 0;
    }
    return 1;
}

static int retention_compatible(const an_retention *a, const an_retention *b) {
    return a->mode == b->mode && a->type == b->type && a->mask == b->mask && a->nargs == b->nargs;
}

static int retention_subsumes(const an_walk *w, const an_retention *b, const an_retention *a) {
    if (!retention_compatible(a, b) ||
        a->access.n > b->access.n || a->objects.n > b->objects.n || a->targets.n > b->targets.n ||
        a->guard.n > b->guard.n || a->protected.n != b->protected.n) return 0;
    if ((a->mode & RETAIN_GUARD) && (!a->guard.n != !b->guard.n)) return 0;
    if ((a->mode & RETAIN_CONTENTS) && !retention_same(w, a->objects, b->objects)) return 0;
    if (!retention_subset(w, a->access, b->access) || !retention_same(w, a->protected, b->protected) || !retention_subset(w, a->objects, b->objects) ||
        !retention_subset(w, a->targets, b->targets) || !retention_subset(w, a->guard, b->guard)) return 0;
    for (uint32_t k = 0; k < a->nargs; k++)
        if (!retention_subset(w, w->retention_args.at[a->args + k], w->retention_args.at[b->args + k])) return 0;
    return 1;
}

typedef struct an_access_cache { an_set from, to; } an_access_cache;
enum { ACCESS_BITS = 7 };

static an_set retention_access(an_walk *w, an_set from) {
    if (from.n < 2) return an_marked(w, from, 0, AN_MARKS & ~AN_CONST);
    if (!w->access_cache) {
        w->access_cache = calloc(1u << ACCESS_BITS, sizeof *w->access_cache);
        if (!w->access_cache) abort();
    }
    an_access_cache *q = &w->access_cache[(from.at * 2654435761u) >> (32 - ACCESS_BITS)];
    if (q->from.at == from.at && q->from.n == from.n) return q->to;
    q->from = from;
    q->to = an_marked(w, from, 0, AN_MARKS & ~AN_CONST);
    return q->to;
}

static uint32_t retention_bucket(const an_retention *e) {
    uint32_t k = e->mode * 31u + (uint32_t)e->type * 17u + e->nargs;
    k ^= (uint32_t)(e->mask ^ (e->mask >> 32));
    return (k * 2654435761u) >> 26;
}

static void retention_link(an_walk *w, uint32_t i) {
    const an_retention *e = &w->retention.at[i];
    uint32_t bucket = retention_bucket(e);
    AN_PUSH(w->retention_next, w->retention_heads[bucket]);
    w->retention_heads[bucket] = i + 1;
    an_index_put(&w->retention_index, w->retention.at, sizeof *e, i + 1, e->key);
}

static int first_retention(an_walk *w, uint32_t obj, uint8_t bit) {
    if (an_more(w, obj) & bit) return 0;
    an_more_set(w, obj, bit);
    return 1;
}

void an_retention_event(an_walk *w, an_retention event) {
    if (w->in != AN_IN_PARENT || (!event.objects.n && !(event.mode & RETAIN_CALL))) return;
    event.objects = retention_access(w, event.objects);
    event.protected = retention_access(w, event.protected);
    event.targets = retention_access(w, event.targets);
    event.guard = retention_access(w, event.guard);
    event.access = retention_access(w, event.access);
    uint64_t key = ((uint64_t)event.mode << 32) ^ (uint32_t)event.type ^ event.mask;
    an_set sets[5] = { event.objects, event.protected, event.targets, event.guard, event.access };
    for (uint32_t i = 0; i < 5 + event.nargs; i++) {
        an_set set = i < 5 ? sets[i] : w->retention_args.at[event.args + i - 5];
        key = (key ^ set.n) * 1099511628211ull;
        for (uint32_t k = 0; k < set.n; k++) key = (key ^ w->refs.at[set.at + k]) * 1099511628211ull;
    }
    for (;;) {
        uint32_t at = an_index_find(&w->retention_index, w->retention.at, sizeof *w->retention.at, w->retention.n, key);
        if (at == UINT32_MAX) break;
        const an_retention e = w->retention.at[at];
        int same = e.mode == event.mode && e.type == event.type && e.mask == event.mask && e.nargs == event.nargs &&
            retention_same(w, e.objects, event.objects) && retention_same(w, e.protected, event.protected) &&
            retention_same(w, e.targets, event.targets) && retention_same(w, e.guard, event.guard) && retention_same(w, e.access, event.access);
        for (uint32_t k = 0; same && k < e.nargs; k++) same = retention_same(w, w->retention_args.at[e.args + k], w->retention_args.at[event.args + k]);
        if (same) return;
        key++;
    }
    uint32_t first = w->retention.n;
    uint32_t head = w->retention_heads[retention_bucket(&event)];
    if ((event.mode & RETAIN_CONTENTS) && event.objects.n &&
        first_retention(w, an_obj_of(w->refs.at[event.objects.at]), AN_M_CONTENTS)) head = 0;
    for (uint32_t k = head; k; k = w->retention_next.at[k - 1]) {
        const an_retention *e = &w->retention.at[k - 1];
        if (retention_subsumes(w, e, &event)) return;
        if (retention_subsumes(w, &event, e)) first = k - 1;
    }
    if (first < w->retention.n) {
        uint32_t kept = first;
        for (uint32_t i = first + 1; i < w->retention.n; i++)
            if (!retention_subsumes(w, &event, &w->retention.at[i])) w->retention.at[kept++] = w->retention.at[i];
        w->retention.n = kept;
        an_index_clear(&w->retention_index);
        memset(w->retention_heads, 0, sizeof w->retention_heads);
        w->retention_next.n = 0;
        for (uint32_t i = 0; i < kept; i++) retention_link(w, i);
    }
    event.key = key;
    AN_PUSH(w->retention, event);
    retention_link(w, w->retention.n - 1);
    if (!(event.mode & (RETAIN_CALL | RETAIN_USE | RETAIN_STORE))) { w->retention_access = 1; w->grow++; }
}

void an_retention_note(an_walk *w, an_set objects, an_set protected, uint32_t mode, int type) {
    an_retention_event(w, (an_retention){ .objects = objects, .protected = protected, .mode = mode, .type = type });
}

static void retention_boundary(an_walk *w, an_set protected, an_set access, int declared, const an_retention *guard) {
    if (w->in != AN_IN_PARENT) return;
    an_retention key = guard ? *guard : (an_retention){ 0 };
    key.mode = (declared ? RETAIN_CALL : 0) | (guard ? RETAIN_GUARD : 0);
    key.protected = protected;
    key.access = access;
    if (w->boundary_grow != w->grow) { w->boundaries.n = 0; w->boundary_grow = w->grow; }
    for (uint32_t i = 0; i < w->boundaries.n; i++) {
        const an_retention *e = &w->boundaries.at[i];
        if (e->mode != key.mode || e->mask != key.mask || e->nargs != key.nargs ||
            !retention_same(w, e->guard, key.guard) || !retention_same(w, e->protected, protected) ||
            !retention_same(w, e->access, access)) continue;
        uint32_t k = 0;
        while (k < key.nargs && retention_same(w, w->retention_args.at[e->args + k], w->retention_args.at[key.args + k])) k++;
        if (k == key.nargs) return;
    }
    if (w->boundaries.n < 64) AN_PUSH(w->boundaries, key);
    uint32_t n = w->retention.n;
    an_retention *prior = n ? malloc(sizeof *prior * n) : NULL;
    if (n && !prior) abort();
    if (n) memcpy(prior, w->retention.at, sizeof *prior * n);
    an_set exempt = reach_from(w, protected, 1);
    for (uint32_t i = 0; i < n; i++) {
        const an_retention e = prior[i];
        if (e.mode & (RETAIN_CALL | RETAIN_USE | RETAIN_STORE)) continue;
        an_retention event = guard ? *guard : (an_retention){ 0 };
        event.objects = e.objects; event.protected = protected; event.type = e.type;
        if (guard) event.access = access;
        if (e.mode & RETAIN_RUN) { event.mode = (guard ? RETAIN_GUARD : 0) | RETAIN_USE | RETAIN_RUN; an_retention_event(w, event); }
        if (!(e.mode & (RETAIN_CONTENTS | RETAIN_WRITE))) continue;
        an_set reach = reach_from(w, e.objects, 1);
        uint32_t mark = w->tmp.n;
        for (uint32_t k = 0; k < reach.n; k++) {
            an_ref r = w->refs.at[reach.at + k];
            if ((r & AN_CONST) || (!(e.mode & RETAIN_WRITE) && among(w, e.objects, an_obj_of(r))) || below_one(w, exempt, an_obj_of(r))) continue;
            AN_PUSH(w->tmp, r);
        }
        an_set used = an_seal(w, mark);
        event.objects = used; event.mode = (guard ? RETAIN_GUARD : 0) | RETAIN_USE | RETAIN_WRITE; an_retention_event(w, event);
    }
    free(prior);
    if (declared || guard) {
        if (declared) an_retention_event(w, (an_retention){ .protected = protected, .access = access, .mode = RETAIN_CALL, .type = TC_OPS_NONE });
        for (uint32_t i = 0; i < w->input_edges.n; i++) {
            an_edge e = w->edges.at[w->input_edges.at[i]];
            if (below_one(w, exempt, e.obj)) continue;
            an_set holder = an_one(w, an_mk(e.obj, 0)), targets = an_reach_data(w, e.to);
            int writable = 0;
            for (uint32_t k = 0; k < targets.n; k++) writable |= !(w->refs.at[targets.at + k] & AN_CONST);
            if (!writable) continue;
            an_retention event = guard ? *guard : (an_retention){ 0 };
            event.objects = holder; event.protected = protected; event.targets = targets; event.access = access;
            event.mode = RETAIN_STORE | (guard ? RETAIN_GUARD : 0); event.type = TC_OPS_NONE;
            an_retention_event(w, event);
        }
    }
}

static void retention_export(an_walk *w, an_set v, uint32_t mode, int type) {
    for (uint32_t k = 0; k < v.n; k++) {
        an_ref r = w->refs.at[v.at + k];
        uint32_t access = r & AN_CONST ? mode & RETAIN_RUN : mode;
        if (access) an_retention_note(w, an_one(w, r), (an_set){ 0, 0 }, access, type);
    }
}

static void retained_add(an_walk *w, an_set v, uint32_t mode, int type) {
    if (w->in != AN_IN_PARENT) return;
    if (!an_some_param(w)) {
        mode &= RETAIN_RUN;
        if (!runs_type(w, type, 0)) return;
    }
    for (uint32_t k = 0; k < v.n; k++) {
        an_ref r = w->refs.at[v.at + k];
        uint32_t access = r & AN_CONST ? mode & RETAIN_RUN : mode;
        if (!access) continue;
        uint32_t obj = an_obj_of(r);
        uint32_t at = first_retention(w, obj, AN_M_RETAINED) ? w->retained.n : 0;
        while (at < w->retained.n && (w->retained.at[at].obj != obj || w->retained.at[at].type != type)) at++;
        if (at == w->retained.n) { AN_PUSH(w->retained, ((an_retained){ obj, access, type })); w->grow++; }
        else if ((w->retained.at[at].mode | access) != w->retained.at[at].mode) { w->retained.at[at].mode |= access; w->grow++; }
    }
}

static void retained_written(an_walk *w, const an_site *s, an_set protected_receiver) {
    if (w->in != AN_IN_PARENT || !an_some_param(w)) return;
    if (!s->resume && !hidden_param(w, AN_SOME_PARAM)) return;
    an_set protected = reach_from(w, protected_receiver, 1);
    an_set resumed = s->resume ? kept_roots(w, 1) : (an_set){ 0, 0 };
    for (uint32_t i = 0; i < w->retained.n; i++) {
        an_retained held = w->retained.at[i];
        if (!(held.mode & (RETAIN_WRITE | RETAIN_CONTENTS))) continue;
        an_set reach = reach_from(w, an_one(w, an_mk(held.obj, 0)), 1);
        for (uint32_t k = 0; k < reach.n; k++) {
            an_ref r = w->refs.at[reach.at + k];
            uint32_t obj = an_obj_of(r);
            if ((r & AN_CONST) || (!(held.mode & RETAIN_WRITE) && obj == held.obj) || below_one(w, protected, obj)) continue;
            uint32_t slot = an_from_param(w, obj);
            if (!among(w, resumed, held.obj)) slot = hidden_param(w, slot);
            if (!slot || (slot != AN_SOME_PARAM && !an_type_writes(w->an, held.type, w->b->slots[slot - 1].type))) continue;
            an_via v = via_of(w, s, AN_ROLE_OTHER, -1);
            an_say_given(w, s->o, slot, &v);
            return;
        }
    }
}

static void retained_given(an_walk *w, const an_site *s, an_set recv, int recv_writable,
                           uint32_t args, int nargs, an_set results, int export) {
    if (w->in != AN_IN_PARENT) return;
    retained_add(w, recv, RETAIN_RUN | RETAIN_WRITE, input_type(w, s, -1));
    if (export) retention_export(w, recv, RETAIN_RUN | RETAIN_WRITE, input_type(w, s, -1));
    (void)recv_writable;
    for (int i = 0; i < nargs; i++) {
        if (!flow_source(w, s, i)) continue;
        int accepted = semantic_type(w, parameter_sem(w, s, i));
        retained_add(w, passed_access(w, s, arg(w, args, i), i), RETAIN_RUN | RETAIN_WRITE, accepted >= 0 ? accepted : input_type(w, s, i));
        if (export) retention_export(w, passed_access(w, s, arg(w, args, i), i), RETAIN_RUN | RETAIN_WRITE, accepted >= 0 ? accepted : input_type(w, s, i));
    }
    if (!(s->o && (s->o->flags & TC_OPF_CONST)))
        for (uint32_t k = 0; k < results.n; k++) {
            an_ref r = w->refs.at[results.at + k];
            retained_add(w, an_one(w, r), RETAIN_RUN | RETAIN_CONTENTS, call_result_type(w, s, w->objs.at[an_obj_of(r)].idx));
            if (export) retention_export(w, an_one(w, r), RETAIN_RUN | RETAIN_CONTENTS, call_result_type(w, s, w->objs.at[an_obj_of(r)].idx));
        }
}

static int fresh_result(const an_walk *w, const an_site *s) {
    if (s->resume) return 0;
    if (s->type >= 0) return tc_sem_returns_new(w->p->types[s->type].sem);
    return tc_fresh_call(w->p, w->b, s->o);
}

static uint32_t opaque_result(an_walk *w, const an_site *s, int32_t origin, int k, int limit) {
    if (limit || !fresh_result(w, s)) return an_made(w, made_site(s), origin, k, AN_F_BLOB);
    uint32_t root = an_made(w, made_site(s), origin, k, 0);
    uint32_t contents = an_made(w, made_site(s), origin, UINT8_MAX, AN_F_BLOB);
    an_hold(w, root, AN_P_ANY, an_one(w, an_mk(contents, 0)), 0);
    return root;
}

static an_set may_give(an_walk *w, const an_site *s, an_set recv, uint32_t args, int nargs, int k, int limit, int hold) {
    if (!hold && !limit && fresh_result(w, s)) return (an_set){ 0, 0 };
    if (limit) {
        an_set all = recv;
        for (int i = 0; i < nargs; i++) all = an_union(w, all, arg(w, args, i));
        return an_reach(w, all);
    }
    int rt = call_result_type(w, s, k);
    an_set may = flow_receiver(w,s) && typed_as(w, rt, input_type(w, s, -1), hold) ? loose(w, recv) : (an_set){ 0, 0 };
    for (int i = 0; i < nargs; i++)
        if (flow_source(w,s,i) && !const_parameter(w, s, i) && typed_as(w, rt, input_type(w, s, i), hold)) may = an_union(w, may, loose(w, arg(w, args, i)));
    return may;
}

static an_set current_access(an_walk *w, an_set recv, uint32_t args, int nargs, uint64_t mask) {
    an_set access = recv;
    for (int i = 0; i < nargs; i++) if (mask & tc_ops_mut_bit(i)) access = an_union(w, access, arg(w, args, i));
    return access;
}

static uint32_t possible_store(const an_walk *w, const an_site *s, int i, an_set all) {
    if (!all.n) return 0;
    int type = input_type(w, s, i);
    if (type < 0) return AN_E_STORED;
    const tc_ops_type *t = &w->p->types[type];
    return t->nparts || t->kind == TC_TYPE_INTERFACE || t->kind == TC_TYPE_OPEN ? AN_E_STORED : 0;
}

static void unknown_target(an_walk *w, const an_site *s, an_set recv, int recv_writable, uint32_t args, int nargs, uint64_t mask,
                           uint32_t res, int nres, int native, int limit, int closed) {
    an_set all = flow_receiver(w,s) ? bare(w, recv) : (an_set){0,0};
    an_via v = via_of(w, s, AN_ROLE_RECEIVER, -1);
    w->unsure++;
    if (recv_writable) an_write(w, s->o, recv, &v);
    for (int i = 0; i < nargs; i++) {
        if (limit || flow_source(w,s,i)) all = an_union(w, all, passed_access(w, s, arg(w, args, i), i));
        if (!(mask & tc_ops_mut_bit(i))) continue;
        v = via_of(w, s, AN_ROLE_ARGUMENT, i);
        an_write(w, s->o, arg(w, args, i), &v);
    }
    w->unsure--;
    if (!closed && (limit || !s->o || s->o->kind != TC_OP_CALL || s->o->part != TC_TARGET_OPERATOR)) an_transfer(w, all);
    if (native != 1) retention_boundary(w, recv_writable ? (an_set){ 0, 0 } : recv,
        current_access(w, recv_writable ? recv : (an_set){ 0, 0 }, args, nargs, mask), 1, NULL);
    if (native != 1) retained_written(w, s, recv_writable ? (an_set){ 0, 0 } : recv);
    if (native != 1) hidden_handed(w, s, retained_callbacks(w));
    if (native != 1) handed(w, s, recv, args, nargs, (an_set){ 0, 0 });
    v = via_of(w, s, AN_ROLE_RECEIVER, -1);
    if (recv_writable) given_below(w, s, recv, &v, input_type(w, s, -1));
    for (int i = 0; i < nargs; i++) {
        if (!(mask & tc_ops_mut_bit(i))) continue;
        v = via_of(w, s, AN_ROLE_ARGUMENT, i);
        given_below(w, s, arg(w, args, i), &v, input_type(w, s, i));
    }
    if (native == 1) an_exact_drop_reach(w, all); else an_exact_clear(w);
    an_named_reach(w, all);
    for (uint32_t i = 0; recv_writable && i < recv.n; i++) an_hold(w, an_obj_of(w->refs.at[recv.at + i]), AN_P_HELD, all, possible_store(w, s, -1, all));
    for (int i = 0; i < nargs; i++)
        for (uint32_t k = 0; (mask & tc_ops_mut_bit(i)) && k < arg(w, args, i).n; k++)
            an_hold(w, an_obj_of(w->refs.at[arg(w, args, i).at + k]), AN_P_HELD, all, possible_store(w, s, i, all));
    an_set from = nres ? data_given(w, s, recv, args, nargs) : (an_set){ 0, 0 }, results = { 0, 0 };
    for (int k = 0; k < nres; k++) {
        uint32_t obj = opaque_result(w, s, (int32_t)an_origin(w, s->at), k, limit);
        an_hold(w, obj, AN_P_HELD, all, 0);
        param_mark(w, s, obj, from, k);
        an_hold(w, obj, AN_P_ANY, may_give(w, s, recv, args, nargs, k, limit, 1), 0);
        gain(w, res, k, an_one(w, an_mk(obj, 0)));
        gain(w, res, k, may_give(w, s, recv, args, nargs, k, limit, 0));
        results = an_union(w, results, an_one(w, an_mk(obj, 0)));
    }
    if (!limit && results.n && fresh_result(w, s)) results.n = 0;
    if (native != 1) held_results(w, recv_writable ? recv : (an_set){ 0, 0 }, args, nargs, mask, results);
    if (native != 1) retained_given(w, s, recv, recv_writable, args, nargs, results, 1);
    else if (!(s->o && (s->o->flags & TC_OPF_CONST))) for (uint32_t k = 0; k < results.n; k++) {
            an_ref r = w->refs.at[results.at + k];
            retained_add(w, an_one(w, r), RETAIN_RUN | RETAIN_CONTENTS, call_result_type(w, s, w->objs.at[an_obj_of(r)].idx));
            retention_export(w, an_one(w, r), RETAIN_RUN | RETAIN_CONTENTS, call_result_type(w, s, w->objs.at[an_obj_of(r)].idx));
        }
    if (native != 1) w->flags |= AN_FACT_UNKNOWN;
    if (native || w->in != AN_IN_PARENT) return;
    an_set reach = an_reach(w, all);
    uint32_t mark = w->tmp.n;
    for (uint32_t i = 0; i < reach.n; i++) {
        int kind = w->objs.at[an_obj_of(w->refs.at[reach.at + i])].kind;
        if (kind != AN_K_MADE && kind != AN_K_GLOBAL && kind != AN_K_UNKNOWN) AN_PUSH(w->tmp, w->refs.at[reach.at + i] & ~(uint32_t)AN_MARKS);
    }
    an_set outs = an_seal(w, mark);
    if (outs.n) run_record(w, s, INT32_MIN + 6, outs, 0, 0, 0, 0, 1);
}

static an_set mapped(an_walk *w, uint32_t map, an_set s) {
    const struct tc_an *an = w->an;
    if (!s.n) return (an_set){ 0, 0 };
    if (s.n == 1) {
        an_ref r = an->frefs.at[s.at];
        an_set v = w->sets.at[map + an_obj_of(r)];
        if (!(r & (AN_CONST | AN_LOOSE))) return v;
        return an_marked(w, v, r & (AN_CONST | AN_LOOSE), r & AN_LOOSE ? AN_DIRECT | AN_KEPT : 0);
    }
    uint32_t mark = w->tmp.n;
    for (uint32_t i = 0; i < s.n; i++) {
        an_ref r = an->frefs.at[s.at + i];
        uint32_t add = r & (AN_CONST | AN_LOOSE), drop = r & AN_LOOSE ? AN_DIRECT | AN_KEPT : 0;
        an_set v = w->sets.at[map + an_obj_of(r)];
        AN_ROOM(w->tmp, v.n);
        for (uint32_t k = 0; k < v.n; k++) w->tmp.at[w->tmp.n++] = (w->refs.at[v.at + k] | add) & ~drop;
    }
    return an_seal(w, mark);
}

static int role_of(const tc_ops_body *t, const an_obj *nodes, uint32_t node, int *arg) {
    const an_obj *n = &nodes[node];
    while (n->kind == AN_K_PART || n->kind == AN_K_REST) n = &nodes[n->a];
    *arg = -1;
    if (n->kind != AN_K_INPUT) return AN_ROLE_OTHER;
    if (t->slots[n->a].kind == TC_SLOT_RECEIVER) return AN_ROLE_RECEIVER;
    if (t->slots[n->a].kind == TC_SLOT_CAPTURE) return AN_ROLE_CAPTURE;
    *arg = n->a - (t->receiver >= 0 ? 1 : 0);
    return AN_ROLE_ARGUMENT;
}

static an_set input_of(an_walk *w, const tc_ops_body *t, int slot, an_set recv, uint32_t args, int nargs, an_ref fn, int has_fn) {
    int kind = t->slots[slot].kind, k = 0;
    if (kind == TC_SLOT_RECEIVER) return recv;
    if (kind == TC_SLOT_PARAM) {
        int i = slot - (t->receiver >= 0 ? 1 : 0);
        return i < nargs ? arg(w, args, i) : (an_set){ 0, 0 };
    }
    if (kind != TC_SLOT_CAPTURE || !has_fn) return (an_set){ 0, 0 };
    for (int i = 0; i < slot; i++) if (t->slots[i].kind == TC_SLOT_CAPTURE) k++;
    return an_read(w, an_one(w, fn), AN_P_CAPTURE + (uint32_t)k);
}

/* Two runs are two places: the objects one makes are not the objects the other makes. */
uint32_t an_run_salt(const an_run *run) {
    return ((uint32_t)run->origin * 2654435761u ^ (uint32_t)run->site * 40503u) | 1u;
}

uint32_t an_salted(int32_t origin, uint32_t salt) { return 0x40000000u | ((uint32_t)origin * 2246822519u ^ salt) >> 2; }

static an_set kept_by(an_walk *w, uint32_t inst, int32_t origin, int idx) {
    const an_edge *e = an_edge_of(w, inst, AN_P_KEPT);
    uint32_t mark = w->tmp.n;
    for (uint32_t i = 0; e && i < e->to.n; i++) {
        uint32_t o = an_obj_of(w->refs.at[e->to.at + i]);
        if (w->objs.at[o].kind == AN_K_MADE && w->objs.at[o].b == origin && w->objs.at[o].idx == idx) AN_PUSH(w->tmp, an_mk(o, 0));
    }
    return an_seal(w, mark);
}

static an_set below(an_walk *w, an_set v) {
    uint32_t mark = w->tmp.n;
    for (uint32_t i = 0; i < v.n; i++) {
        an_ref r = w->refs.at[v.at + i];
        uint32_t o = an_obj_of(r);
        an_obj ob = w->objs.at[o];
        if (ob.flags & AN_F_BLOB) AN_PUSH(w->tmp, r);
        else if (ob.kind != AN_K_MADE) AN_PUSH(w->tmp, an_mk(an_rest(w, an_root(w, o), -1, AN_P_ANY), r & AN_MARKS));
        for (uint32_t k = w->efirst.at[o]; k; k = w->edges.at[k - 1].next) {
            an_set to = w->edges.at[k - 1].to;
            for (uint32_t t = 0; t < to.n; t++) AN_PUSH(w->tmp, an_mk(an_obj_of(w->refs.at[to.at + t]), (r & AN_MARKS) | (w->refs.at[to.at + t] & AN_CONST)));
        }
    }
    return an_reach(w, an_seal(w, mark));
}

void an_map_node(an_walk *w, const an_site *s, int body, const an_facts *f, uint32_t map, uint32_t i, an_set recv, uint32_t args, int nargs,
                 an_ref fn, int has_fn) {
    const an_obj *n = an_fact_node(w->an, f, i);
    an_set out = { 0, 0 };
    switch ((an_kind)n->kind) {
        case AN_K_UNKNOWN: out = an_one(w, an_mk(0, 0)); break;
        case AN_K_INPUT: out = input_of(w, &w->p->bodies[body], n->a, recv, args, nargs, fn, has_fn); break;
        case AN_K_PART: out = an_read_value(w, w->sets.at[map + (uint32_t)n->a], (uint32_t)n->b); break;
        case AN_K_REST:
            if (n->b == AN_P_ANY) { out = below(w, w->sets.at[map + (uint32_t)n->a]); break; }
            if (w->far_map != w->maps || w->far_root != map + (uint32_t)n->a || w->far_first != n->fn) {
                w->far_sets = an_far_of(w, w->sets.at[map + (uint32_t)n->a], n->fn);
                w->far_map = w->maps; w->far_root = map + (uint32_t)n->a; w->far_first = n->fn;
            }
            out = an_beyond(w, w->far_sets, n->fn, (uint32_t)n->b);
            break;
        case AN_K_GLOBAL: out = an_one(w, an_mk(an_object(w, AN_K_GLOBAL, n->a, 0, 0), AN_CONST)); break;
        case AN_K_GIVEN: out = w->sets.at[map + i]; break;
        case AN_K_MADE:
            if (n->a < 0 && (n->flags & AN_F_FN) && n->fn == body && has_fn) { out = an_one(w, fn); break; }
            {
                int kept = (n->flags & AN_F_HELD) != 0;
                int32_t held = kept || s->keyall ? s->held : 0;
                int merged = !kept && !held && w->an->group[body] == w->an->group[w->body] && !(n->flags & (AN_F_FN | AN_F_CORO | AN_F_NONE | AN_F_HANDLE));
                int32_t origin = merged ? AN_ORIGIN_GROUP : s->salt && !kept && !held ? (int32_t)an_salted(n->b, s->salt) : n->b;
                uint32_t obj = an_made(w, held ? held : s->at, origin, merged ? 0 : n->idx,
                                       n->flags & (AN_F_BLOB | AN_F_FN | AN_F_CORO | AN_F_COPY | AN_F_NONE | AN_F_HELD | AN_F_HANDLE));
                w->objs.at[obj].fn = n->fn;
                if (!merged) an_made_by(w, obj, i);
                if ((n->flags & AN_F_MANY) || n->b == AN_ORIGIN_GROUP || (s->several && s->salt && !held) || (s->instances && held) || (s->salt && held)) an_more_set(w, obj, AN_M_SEVERAL);
                out = an_one(w, an_mk(obj, 0));
                if (kept && held) out = an_union(w, out, kept_by(w, an_held_inst(held), n->b, n->idx));
            }
            break;
    }
    w->sets.at[map + i] = out;
}

int an_given_rooted(const an_obj *nodes, uint32_t i) {
    const an_obj *n = &nodes[i];
    while (n->kind == AN_K_PART || n->kind == AN_K_REST) n = &nodes[n->a];
    return n->kind == AN_K_GIVEN;
}

int an_held_run(const an_facts *f, const an_obj *nodes, const an_run *run) {
    for (uint32_t i = 0; i < f->nnodes; i++)
        if (nodes[i].kind == AN_K_GIVEN && nodes[i].a == run->site && nodes[i].b == run->origin && (nodes[i].flags & AN_F_HELD)) return 1;
    return 0;
}

/* The facts run the function value of node `p`, or one it holds. */
static int runs_node(const struct tc_an *an, const an_facts *f, uint32_t p) {
    const an_obj *nodes = an->fnodes.at + f->nodes;
    for (uint32_t r = 0; r < f->nruns; r++) {
        an_set fns = an->fruns.at[f->runs + r].fn;
        for (uint32_t i = 0; i < fns.n; i++)
            for (uint32_t n = an_obj_of(an->frefs.at[fns.at + i]);; n = (uint32_t)nodes[n].a) {
                if (n == p) return 1;
                if (nodes[n].kind != AN_K_PART && nodes[n].kind != AN_K_REST) break;
            }
    }
    return 0;
}

/* A node of a callee's facts whose object the caller cannot name: the result of a call made in the
 * callee, or what a collection holds. */
static int vague_node(const an_obj *nodes, uint32_t i) {
    for (;; i = (uint32_t)nodes[i].a) {
        if (nodes[i].kind == AN_K_GIVEN || nodes[i].kind == AN_K_REST) return 1;
        if (nodes[i].kind != AN_K_PART) return 0;
        if (nodes[i].b == AN_P_ELEMENT || nodes[i].b == AN_P_ANY) return 1;
    }
}

typedef struct an_mapped { uint32_t at, n; an_set to; } an_mapped;

static an_set mapped_once(an_walk *w, uint32_t map, an_set s, an_mapped *memo) {
    an_mapped *m = &memo[(s.at * 2654435761u) >> 27];
    if (m->n && m->at == s.at && m->n == s.n) return m->to;
    *m = (an_mapped){ s.at, s.n, mapped(w, map, s) };
    return m->to;
}

static void replay_stores(an_walk *w, const an_run *source, uint32_t map, an_run *pending, an_mapped *memo) {
    for (uint32_t j = 0; j < source->nstores; j++) {
        an_edge e = w->an->fedges.at[source->stores + j];
        an_set holders = w->sets.at[map + e.obj];
        if (!holders.n) continue;
        e.to = mapped_once(w, map, e.to, memo);
        for (uint32_t k = 0; e.to.n && k < holders.n; k++) {
            e.obj = an_obj_of(w->refs.at[holders.at + k]);
            if (pending) {
                if (an_alias_input(w->b, w->objs.at, e.obj)) an_run_store(w, pending, e);
            } else if (w->in != AN_IN_CHILD || w->objs.at[e.obj].kind == AN_K_MADE)
                an_hold(w, e.obj, e.part, e.to, e.flags & (AN_E_OPEN | AN_E_STORED));
        }
    }
}

static an_set forwarding_field(an_walk *w, int body, const an_facts *f) {
    const tc_ops_body *t = &w->p->bodies[body];
    an_set none = { 0, 0 };
    if (w->in != AN_IN_PARENT || f->nruns < 2 || !f->nedges ||
        (t->flags & (TC_BODYF_GENERIC | TC_BODYF_INSTANCE | TC_BODYF_CORO))) return none;
    for (uint32_t i = 0; i < f->nedges; i++)
        if (w->an->fedges.at[f->edges + i].part != AN_P_HELD) return none;
    an_set first = w->an->fruns.at[f->runs].fn;
    if (first.n != 1) return none;
    const an_obj *field = an_fact_node(w->an, f, an_obj_of(w->an->frefs.at[first.at]));
    if (field->kind != AN_K_PART) return none;
    const an_obj *root = an_fact_node(w->an, f, (uint32_t)field->a);
    if (root->kind != AN_K_INPUT || t->slots[root->a].kind != TC_SLOT_PARAM) return none;
    uint32_t runs = 0;
    int read = -1;
    for (int i = 0; i < t->nops; i++) {
        const tc_op *o = &t->ops[i];
        if (o->kind == TC_OP_GET || o->kind == TC_OP_RETURN || (o->kind == TC_OP_SET && o->a != root->a)) continue;
        if (o->kind == TC_OP_READ && i && o->part == TC_PART_FIELD) {
            const tc_op *get = o - 1;
            int type = tc_ops_type_of(t, o->a);
            if (get->kind != TC_OP_GET || get->res != o->a || get->a != root->a ||
                type < 0 || w->p->types[type].kind != TC_TYPE_STRUCT ||
                AN_P_FIELD + w->an->partids[body][o->ref] != field->b) return none;
            read = o->res;
        } else if (o->kind == TC_OP_RUN && read >= 0 && o->a == read && runs < f->nruns &&
                   w->an->fruns.at[f->runs + runs].site == i) {
            read = -1;
            runs++;
        } else return none;
    }
    return runs == f->nruns ? first : none;
}

static int resolved_field(an_walk *w, uint32_t map, an_set field) {
    if (!field.n) return 0;
    an_set fns = w->sets.at[map + an_obj_of(w->an->frefs.at[field.at])];
    if (fns.n != 1) return 0;
    const an_obj *fn = &w->objs.at[an_obj_of(w->refs.at[fns.at])];
    return fn->kind == AN_K_MADE && (fn->flags & AN_F_FN) && fn->fn >= 0;
}

static int apply_runs(an_walk *w, const an_site *s, int body, const an_facts *f, uint32_t map, an_set field) {
    const struct tc_an *an = w->an;
    an_mapped memo[32] = { 0 };
    int grew = 0;
    uint32_t seen = w->grow;
    for (uint32_t r = 0; r < f->nruns; r++) {
        const an_obj *nodes = an->fnodes.at + f->nodes;
        const an_run copy = an->fruns.at[f->runs + r];
        const an_run *run = &copy;
        uint32_t args = an_room(w, (int)run->nargs), res = an_room(w, (int)run->nres);
        for (uint32_t i = 0; i < run->nargs; i++) {
            an_set got = mapped_once(w, map, an->fsets.at[run->args + i], memo);
            w->sets.at[args + i] = got;
        }
        an_set fns = mapped_once(w, map, resolved_field(w, map, field) ? field : run->fn, memo);
        an_site inner = { s->o, s->at, NULL, "this function", 13, run->mask, 0, (int)run->type, an_run_salt(run), s->held,
                          s->keyall || (s->held && an_held_run(f, nodes, run)), s->several || run->several || s->salt != 0 };
        int in = w->in;
        const tc_op *in_at = w->in_at;
        if (run->nstores) {
            int resolved = 0;
            for (uint32_t k = 0; k < fns.n; k++) resolved |= runs_here(w, an_obj_of(w->refs.at[fns.at + k]));
            if (resolved || run->mask) replay_stores(w, run, map, NULL, memo);
            else { inner.pending = run; inner.pending_map = map; inner.pending_memo = memo; }
        }
        inner.resume = (int)run->resume;
        inner.repeated = s->repeated || run->repeated;
        if (run->owner) { w->in = AN_IN_OWNER; w->in_at = in == AN_IN_OWNER ? in_at : s->o; }
        int vague = 0;
        for (uint32_t i = 0; i < run->nargs && !vague; i++) {
            an_set got = an->fsets.at[run->args + i];
            for (uint32_t k = 0; k < got.n && !vague; k++) vague = vague_node(nodes, an_obj_of(an->frefs.at[got.at + k]));
        }
        w->maybe++; w->unsure += (int)run->unseen; w->vague += vague;
        uint32_t before = w->grow;
        run_set(w, &inner, run->origin, fns, args, (int)run->nargs, run->mask, res, (int)run->nres);
        if (run->repeated && w->retained.n && before != w->grow) {
            inner.salt ^= 0x80000000u;
            uint32_t replay = an_room(w, (int)run->nres);
            for (unsigned round = 0;; round++) {
                before = w->grow;
                run_set(w, &inner, run->origin, fns, args, (int)run->nargs, run->mask, replay, (int)run->nres);
                for (uint32_t k = 0; k < run->nres; k++) w->sets.at[res + k] = an_union(w, w->sets.at[res + k], w->sets.at[replay + k]);
                if (before == w->grow) break;
                if (round + 1 == AN_MAX_ROUNDS) {
                    w->flags |= AN_FACT_STRICT;
                    unknown_target(w, &inner, fns, 0, args, (int)run->nargs, run->mask, res, (int)run->nres, 0, 1, 0);
                    break;
                }
            }
        }
        w->maybe--; w->unsure -= (int)run->unseen; w->vague -= vague;
        w->in = in; w->in_at = in_at;
        int filled = an_fill_given(w, f, map, run, res);
        w->sets.n = args;
        if (filled || seen != w->grow) {
            if (filled | an_remap(w, s, body, f, map)) {
                grew = 1;
                memset(memo, 0, sizeof memo);
            }
            seen = w->grow;
        }
    }
    return grew;
}

int an_fill_given(an_walk *w, const an_facts *f, uint32_t map, const an_run *run, uint32_t res) {
    const an_obj *nodes = w->an->fnodes.at + f->nodes;
    int grew = 0;
    for (uint32_t i = 0; i < f->nnodes; i++) {
        if (nodes[i].kind != AN_K_GIVEN || nodes[i].a != run->site || nodes[i].b != run->origin || nodes[i].idx >= run->nres) continue;
        an_set all = an_union(w, w->sets.at[map + i], w->sets.at[res + nodes[i].idx]);
        if (all.n != w->sets.at[map + i].n) grew = 1;
        w->sets.at[map + i] = all;
    }
    return grew;
}

int an_remap(an_walk *w, const an_site *s, int body, const an_facts *f, uint32_t map) {
    int grew = 0;
    w->maps++;
    for (uint32_t i = 0; i < f->nnodes; i++) {
        int kind = an_fact_node(w->an, f, i)->kind;
        if (kind != AN_K_PART && kind != AN_K_REST) continue;
        an_set old = w->sets.at[map + i];
        an_map_node(w, s, body, f, map, i, (an_set){ 0, 0 }, 0, 0, 0, 0);
        an_set all = an_union(w, old, w->sets.at[map + i]);
        if (all.n != old.n) grew = 1;
        w->sets.at[map + i] = all;
    }
    return grew;
}

void an_remap_unknown(an_walk *w, const an_facts *f, uint32_t map) {
    for (uint32_t i = 0; i < f->nnodes; i++) {
        int kind = an_fact_node(w->an, f, i)->kind;
        if (kind != AN_K_GIVEN && kind != AN_K_PART && kind != AN_K_REST) continue;
        an_set all = an_union(w, w->sets.at[map + i], an_one(w, an_mk(0, 0)));
        w->sets.at[map + i] = all;
    }
}

an_set an_map_edges(an_walk *w, const an_site *s, const tc_ops_body *t, const an_facts *f, uint32_t map, int made, int check) {
    const struct tc_an *an = w->an;
    if (!f->nedges) return (an_set){ 0, 0 };
    const an_obj *nodes = an->fnodes.at + f->nodes;
    an_mapped memo[32] = { { 0, 0, { 0, 0 } } };
    an_set kept = { 0, 0 };
    int sure = (w->in == AN_IN_PARENT || made) && !w->maybe && !w->unsure && w->nested == 1 && s->o && s->at >= 0 && s->at < w->b->nops && (w->opf.at[s->at] & AN_OP_SURE);
    uint8_t *checked = calloc((size_t)f->nnodes * 2 + 2, 1), *stored = checked + f->nnodes + 1;
    if (!checked) abort();
    for (uint32_t i = 0; i < f->nnodes; i++) stored[i] = nodes[i].kind != AN_K_MADE;
    for (int grew = 1; grew;) {
        grew = 0;
        for (uint32_t i = 0; i < f->nedges; i++) {
            const an_edge *e = &an->fedges.at[f->edges + i];
            for (uint32_t k = 0; stored[e->obj] && (e->flags & AN_E_OPEN) && k < e->to.n; k++) {
                uint32_t t = an_obj_of(an->frefs.at[e->to.at + k]);
                if (!stored[t]) stored[t] = 1, grew = 1;
            }
        }
    }
    for (uint32_t i = 0; i < f->nedges; i++) {
        const an_edge copy = an->fedges.at[f->edges + i];
        const an_edge *e = &copy;
        nodes = an->fnodes.at + f->nodes;
        if ((nodes[e->obj].kind == AN_K_MADE) != made) continue;
        if (e->flags & AN_E_NONE) {                  /* the callee gave this field no object */
            an_set hs = w->sets.at[map + e->obj];
            for (uint32_t k = 0; k < hs.n; k++) { an_exact_drop(w, an_obj_of(w->refs.at[hs.at + k]), e->part); an_none(w, an_obj_of(w->refs.at[hs.at + k]), e->part); }
            continue;
        }
        an_set to = mapped_once(w, map, e->to, memo), holders = w->sets.at[map + e->obj];
        int outside = stored[e->obj];
        if (w->in != AN_IN_PARENT) outside = 0;
        for (uint32_t k = 0; check && outside && (e->flags & AN_E_OPEN) && k < e->to.n; k++) {
            an_ref r = an->frefs.at[e->to.at + k];
            int arg, role = role_of(t, an->fnodes.at + f->nodes, an_obj_of(r), &arg);
            if ((r & AN_CONST) || checked[an_obj_of(r)]) continue;
            checked[an_obj_of(r)] = 1;
            an_via v = via_of(w, s, role, arg);
            an_escape(w, w->sets.at[map + an_obj_of(r)], &v, v.arg ? v.arg : s->o);
        }
        if (outside && (e->flags & AN_E_OPEN)) to = an_without(w, to, AN_CONST);
        int one = sure && (e->flags & AN_E_SURE) && an_sure_of(w, holders).n;
        for (uint32_t k = 0; one && k < e->to.n; k++) one = an_sure_of(w, w->sets.at[map + an_obj_of(an->frefs.at[e->to.at + k])]).n;
        for (uint32_t k = 0; k < holders.n; k++) {
            uint32_t h = an_obj_of(w->refs.at[holders.at + k]);
            if (w->in != AN_IN_CHILD || w->objs.at[h].kind == AN_K_MADE) an_hold(w, h, e->part, to, one ? e->flags : e->flags & ~(uint32_t)AN_E_SURE);
        }
        if (!made && w->in == AN_IN_OWNER) kept = an_union(w, kept, an_map_sure(w, map, e->to, 2));
    }
    free(checked);
    return kept;
}

static uint64_t mixed(const an_walk *w, uint64_t h, an_set s) {
    h = (h ^ s.n) * 1099511628211ull;
    for (uint32_t i = 0; i < s.n; i++) h = (h ^ w->refs.at[s.at + i]) * 1099511628211ull;
    return h;
}

static uint64_t applied_key(const an_walk *w, const an_site *s, int body, an_set recv, uint32_t args, int nargs, an_ref fn, int has_fn) {
    uint64_t h = (1469598103934665603ull ^ (uint64_t)body) * 1099511628211ull;
    h = (h ^ (uint64_t)s->at ^ (uint64_t)s->constrained << 52 ^ (uint64_t)has_fn << 53 ^ (uint64_t)s->repeated << 54) * 1099511628211ull;
    h = (h ^ s->mut ^ (uint64_t)(((w->an->facts[body].flags & AN_FACT_MAKES) || w->an->facts[body].nruns || w->an->facts[body].nretention) ? s->salt : 0) << 32) * 1099511628211ull;
    h = (h ^ fn) * 1099511628211ull;
    h = mixed(w, h, recv);
    for (int i = 0; i < nargs; i++) h = mixed(w, h, arg(w, args, i));
    h = mixed(w, (h ^ (uint64_t)w->in ^ (uint64_t)(uint32_t)w->rec << 8 ^ (uint64_t)s->held << 40 ^ (uint64_t)s->keyall << 7) * 1099511628211ull, an_records(w));
    return h;
}

void an_memo_clear(an_walk *w) {
    w->memo.n = 0;
    an_index_clear(&w->mindex);
}

int an_covered(const an_walk *w, int body, uint32_t fn, an_set recv, uint32_t args, int nargs, int query) {
    for (int i = 0; i < w->nested; i++) {
        const an_level *l = &w->applying[i];
        if (l->body != body || l->query != query || (fn != UINT32_MAX && l->fn != fn) || nargs > l->nargs || !an_subset(w, recv, l->recv)) continue;
        int k = 0;
        while (k < nargs && an_subset(w, arg(w, args, k), arg(w, l->args, k))) k++;
        if (k == nargs) return 1;
    }
    return 0;
}

void an_enter(an_walk *w, int body, uint32_t fn, an_set recv, uint32_t args, int nargs, int query) {
    w->applying[w->nested++] = (an_level){ body, nargs, query, fn, args, recv };
}

static int breaks_contract(an_walk *w, int body) {
    int ready = an_ready(w, body);
    if (ready <= 0) return ready < 0;
    const an_facts *f = &w->an->facts[body];
    return (f->flags & (AN_FACT_STRICT | AN_FACT_UNKNOWN | AN_FACT_GIVES | AN_FACT_BREAKS)) || f->writes.n || f->swrites.n || f->owrites.n || f->okeeps.n ||
           f->nruns || f->nlefts || f->gives.n;
}

static int chosen_breaks(an_walk *w, const an_site *s, int body) {
    struct tc_an *an = w->an;
    const tc_op *o = s->o;
    uint32_t nn, at = an_op_names(an, body, &nn);
    if (!nn) return 0;
    int nargs = s->values[-1], nres = o->res >= 0 ? (o->b > 1 ? o->b : 1) : 0, n = 0, nd = 0, proto = 0;
    int *types = malloc(sizeof *types * ((size_t)nargs + (size_t)nres + 1));
    const void *decls[32];
    if (!types) abort();
    if (o->kind == TC_OP_CALL && o->a >= 0) types[n++] = tc_ops_type_of(w->b, o->a);
    for (int i = 0; i < nargs; i++) if (s->values[i] >= 0) types[n++] = tc_ops_type_of(w->b, s->values[i]);
    for (int k = 0; k < nres; k++) if (tc_ops_type_of(w->b, o->res + k) >= 0) types[n++] = tc_ops_type_of(w->b, o->res + k);
    int open = an_type_owners(an, types, n, decls, &nd, 32, &proto), bad = 0;
    free(types);
    for (uint32_t i = 0; i < nn && !bad; i++) {
        uint32_t id = an->onames.at[at + i];
        for (uint32_t k = id < an->mcount ? an->mfirst[id] : 0; id < an->mcount && k < an->mfirst[id + 1] && !bad; k++) {
            const tc_ops_body *m = &w->p->bodies[an->mbodies[k]];
            int fits = open || (proto && m->kind == TC_BODY_PROTOTYPE);
            for (int d = 0; d < nd && !fits; d++) fits = decls[d] == (const void *)m->owner;
            bad = fits && breaks_contract(w, (int)an->mbodies[k]);
        }
    }
    return bad;
}

static void contract(an_walk *w, const an_site *s, int body) {
    struct tc_an *an = w->an;
    if (!s->values || !s->o || w->nested) return;
    if (!(an->facts[body].flags & AN_FACT_BREAKS) && !(an->generic[body] && !an->generic[w->body] && chosen_breaks(w, s, body))) return;
    if (w->b->flags & TC_BODYF_INSTANCE) { w->flags |= AN_FACT_BREAKS; return; }
    const tc_ops_body *t = &w->p->bodies[body];
    an_say(w, s->o->line, s->o->col, TC_RULE_MUTABILITY_CONST_WRITE,
           "'%.*s' is used with a type whose operator writes its receiver or its operand, runs a function value or gives data to a process: an operator "
           "constraint allows none of these", t->mname ? t->mnamelen : t->namelen, t->mname ? t->mname : t->name);
}

/* The parts the callee certainly replaced, when this call certainly ran here, once, with nothing
 * beside it: one holder and one value on this side too. A body of the same group is still being solved. */
/* The callee stores into an object it did not make, or runs a function value: its facts tell which
 * parts, not in which order, and they were found with every parameter another object. An entry of the
 * caller is true before the call only. */
int an_stores_outside(const struct tc_an *an, const an_facts *f) {
    if (f->nruns || (f->flags & AN_FACT_UNKNOWN)) return 1;
    for (uint32_t i = 0; i < f->nedges; i++)
        if (an_fact_node(an, f, an->fedges.at[f->edges + i].obj)->kind != AN_K_MADE) return 1;
    return 0;
}

/* Another edge of the callee stores into the same part of the same object on this side: two
 * parameters are one object here, and which store came last is not known. */
static int exact_crossed(an_walk *w, const an_facts *f, uint32_t map, uint32_t node, uint32_t part, uint32_t holder) {
    const struct tc_an *an = w->an;
    for (uint32_t i = 0; i < f->nedges; i++) {
        const an_edge *e = &an->fedges.at[f->edges + i];
        if (e->obj == node || (e->part != part && e->part != AN_P_ANY && e->part != AN_P_HELD && e->part != AN_P_FIELDS)) continue;
        an_set hs = w->sets.at[map + e->obj];
        for (uint32_t k = 0; k < hs.n; k++) if (an_obj_of(w->refs.at[hs.at + k]) == holder) return 1;
    }
    return 0;
}

static void exacts(an_walk *w, const an_site *s, int body, const an_facts *f, uint32_t map) {
    const struct tc_an *an = w->an;
    if (w->in != AN_IN_PARENT || w->maybe || w->unsure || w->nested != 1 || an->group[body] == an->group[w->body]) return;
    if (s->o && s->o->kind == TC_OP_CALL && s->o->part == TC_TARGET_DECLARED) return;   /* through an interface: which class answers is not known */
    for (uint32_t i = 0; i < f->nexacts; i++) {
        const uint32_t *x = an->fexacts.at + f->exacts + 3 * i;
        an_set holders = w->sets.at[map + x[0]];
        if (holders.n != 1 || exact_crossed(w, f, map, x[0], x[1], an_obj_of(w->refs.at[holders.at]))) continue;
        if (x[2] == AN_EMPTY_REF) { an_exact_put(w, w->refs.at[holders.at], x[1], AN_EMPTY_REF); continue; }
        an_set to = w->sets.at[map + an_obj_of(x[2])];
        if (to.n != 1) continue;
        an_exact_put(w, w->refs.at[holders.at], x[1], w->refs.at[to.at] | (x[2] & AN_CONST));
    }
}

static int fn_inside(an_walk *w, int type) {
    if (type < 0) return 0;
    const tc_ops_type *t = &w->p->types[type];
    if (t->kind != TC_TYPE_FUNCTION) return runs_type(w, type, 0) || runs_type(w, type, 1);
    for (uint32_t k = 0; k < t->nparts; k++) if (runs_type(w, w->p->tpool[t->parts + k], 0) || runs_type(w, w->p->tpool[t->parts + k], 1)) return 1;
    return 0;
}

static void hands(an_walk *w, const an_site *s, int body) {
    struct tc_an *an = w->an;
    if (!(an->facts[body].flags & AN_FACT_HANDS)) return;
    if (an->generic[w->body]) { w->flags |= AN_FACT_HANDS; return; }
    const tc_op *o = s->o;
    int hit = !s->values || !o;
    for (int i = 0; !hit && i < s->values[-1]; i++) hit = fn_inside(w, tc_ops_type_of(w->b, s->values[i]));
    if (!hit && o->kind == TC_OP_CALL && o->a >= 0) hit = fn_inside(w, tc_ops_type_of(w->b, o->a));
    for (int k = 0; !hit && o->res >= 0 && k < (o->b > 1 ? o->b : 1); k++) hit = fn_inside(w, tc_ops_type_of(w->b, o->res + k));
    if (!hit || !o) return;
    const tc_ops_body *t = &w->p->bodies[body];
    an_say(w, o->line, o->col, TC_RULE_MUTABILITY_CONST_WRITE,
           "'%.*s' is used with a type that can hold a function value: it may hand what a parameter that is not marked 'mut' gave to code that is not known",
           t->mname ? t->mnamelen : t->namelen, t->mname ? t->mname : t->name);
}

int an_alias_input(const tc_ops_body *b, const an_obj *nodes, uint32_t n) {
    while (nodes[n].kind == AN_K_PART || nodes[n].kind == AN_K_REST) {
        uint32_t part = (uint32_t)nodes[n].b;
        if (!(nodes[n].kind == AN_K_REST || part == AN_P_ELEMENT || part >= AN_P_FIELD || (part >= AN_P_PAYLOAD && part < AN_P_ARG))) return 0;
        n = (uint32_t)nodes[n].a;
    }
    if (nodes[n].kind != AN_K_INPUT) return 0;
    const tc_ops_slot *slot = &b->slots[nodes[n].a];
    return (slot->kind == TC_SLOT_PARAM && (slot->flags & TC_SLOTF_MUT)) ||
           (slot->kind == TC_SLOT_RECEIVER && !(b->flags & TC_BODYF_PURE));
}

alias_fact_mark an_alias_mark(const struct tc_an *an) {
    return (alias_fact_mark){ an->fnodes.n, an->fedges.n, an->frefs.n, an->fsets.n,
                             an->fruns.n, an->fneeds.n, an->flefts.n, an->fexacts.n, an->fretention.n };
}
void an_alias_reset(struct tc_an *an, alias_fact_mark m) {
    an->fnodes.n = m.nodes; an->fedges.n = m.edges; an->frefs.n = m.refs; an->fsets.n = m.sets;
    an->fruns.n = m.runs; an->fneeds.n = m.needs; an->flefts.n = m.lefts; an->fexacts.n = m.exacts; an->fretention.n = m.retention;
}

typedef struct alias_pair { uint32_t a, b; } alias_pair;

typedef struct alias_walk {
    const struct alias_walk *parent;
    an_walk *caller, *scratch;
    const an_facts *facts;
    int body;
    uint32_t count, *groups, *budget;
    uint8_t *separate;
    alias_pair *pairs;
    uint32_t npairs, variants;
    int error, limited;
    an_facts result;
} alias_walk;

static uint32_t alias_root(const uint32_t *groups, uint32_t n) {
    while (groups[n] != n) n = groups[n];
    return n;
}

static int alias_merge(alias_walk *a, uint32_t x, uint32_t y) {
    x = alias_root(a->groups, x); y = alias_root(a->groups, y);
    if (x == y) return 1;
    for (uint32_t i = 0; i < a->count; i++) if (alias_root(a->groups, i) == x)
        for (uint32_t j = 0; j < a->count; j++) if (alias_root(a->groups, j) == y && a->separate[i * a->count + j]) return 0;
    if (x < y) a->groups[y] = x; else a->groups[x] = y;
    return 1;
}

static int alias_apart(an_walk *w, an_set x, an_set y) {
    if (!x.n || !y.n) return 1;
    for (uint32_t i = 0; i < x.n; i++) for (uint32_t j = 0; j < y.n; j++) {
        an_ref a = w->refs.at[x.at + i], b = w->refs.at[y.at + j];
        uint32_t ai = an_obj_of(a), bi = an_obj_of(b);
        if (ai == bi || (a & (AN_LOOSE | AN_KEPT)) || (b & (AN_LOOSE | AN_KEPT))) return 0;
        int established = 0;
        for (uint32_t k = 0; k + 1 < w->alias_separate.n; k += 2)
            if ((w->alias_separate.at[k] == ai && w->alias_separate.at[k + 1] == bi) ||
                (w->alias_separate.at[k] == bi && w->alias_separate.at[k + 1] == ai)) { established = 1; break; }
        if (established) continue;
        if (w->objs.at[ai].kind != AN_K_MADE || w->objs.at[bi].kind != AN_K_MADE ||
            !an_one_object(w, ai) || !an_one_object(w, bi)) return 0;
    }
    return 1;
}

enum { ALIAS_PLAIN = -2 };
enum { ALIAS_PROTECTED_PARAM = 1, ALIAS_PROTECTED_PURE = 2, ALIAS_MAPPED_PURE = 4 };

static int alias_type(an_walk *w, const an_site *s, const tc_ops_body *b, const an_obj *nodes, uint32_t n) {
    const struct tc_an *an = w->an;
    if (nodes[n].kind == AN_K_INPUT) {
        int slot = nodes[n].a, declared = b->slots[slot].type, found = TC_OPS_NONE;
        int arg = slot - (b->receiver >= 0 ? 1 : 0);
        if (s->values && (b->slots[slot].kind == TC_SLOT_RECEIVER || (arg >= 0 && arg < s->values[-1]))) {
            int value = b->slots[slot].kind == TC_SLOT_RECEIVER ? s->o->a : s->values[arg];
            if (value < 0 && b->slots[slot].kind != TC_SLOT_RECEIVER) return ALIAS_PLAIN;
            int actual = input_type(w, s, b->slots[slot].kind == TC_SLOT_RECEIVER ? -1 : arg);
            if (actual >= 0) return actual;
        }
        if (declared >= 0 && b->slots[slot].kind != TC_SLOT_RECEIVER && !(b->flags & TC_BODYF_INSTANCE)) return declared;
        for (int i = 0; i < b->nops; i++) if (b->ops[i].kind == TC_OP_GET && b->ops[i].a == slot) {
            int type = tc_ops_type_of(b, b->ops[i].res);
            if (found >= 0 && found != type) return declared;
            found = type;
        }
        return found >= 0 ? found : declared >= 0 ? declared : ALIAS_PLAIN;
    }
    if (nodes[n].kind != AN_K_PART) return TC_OPS_NONE;
    int parent = alias_type(w, s, b, nodes, (uint32_t)nodes[n].a);
    if (parent < 0) return parent;
    const tc_ops_type *t = &an->p->types[parent];
    uint32_t part = (uint32_t)nodes[n].b;
    if (part == AN_P_ELEMENT && t->kind == TC_TYPE_ARRAY) return t->nparts ? an->p->tpool[t->parts] : ALIAS_PLAIN;
    if (part < AN_P_FIELD || part - AN_P_FIELD >= an->nnames) return TC_OPS_NONE;
    an_name name = an->names[part - AN_P_FIELD];
    const tc_decl *d = t->decl;
    for (uint32_t i = 0, index = 0;; i++, index++) {
        const char *field = NULL; int len = 0;
        if (t->kind == TC_TYPE_STRUCT && t->sem->kind == TCS_STRUCT) {
            if (i >= (uint32_t)t->sem->nmembers) break;
            field = t->sem->fnames[i]; len = t->sem->fnamelens[i];
        } else if (t->kind == TC_TYPE_STRUCT && d && d->aliased) {
            if (i >= (uint32_t)d->aliased->nfields) break;
            field = d->aliased->fields[i].name; len = d->aliased->fields[i].namelen;
        } else if (t->kind == TC_TYPE_CLASS && d && d->aliased) {
            while (i < (uint32_t)d->aliased->nattrs && d->aliased->attrs[i].is_static) i++;
            if (i >= (uint32_t)d->aliased->nattrs) break;
            field = d->aliased->attrs[i].name; len = d->aliased->attrs[i].namelen;
        } else break;
        if (name.len == len && !memcmp(name.s, field, (size_t)len)) {
            for (uint32_t k = 0; k < t->nparts; k++) if (an->p->tindex[t->parts + k] == (int32_t)index) return an->p->tpool[t->parts + k];
            return ALIAS_PLAIN;
        }
    }
    return TC_OPS_NONE;
}

static void alias_variant(alias_walk *a) {
    an_walk *w = a->caller;
    const tc_ops_body *b = &w->p->bodies[a->body];
    if (w->alias_depth >= AN_MAX_NESTED || (uint32_t)b->nops > *a->budget || a->variants >= 64) { a->limited = 1; return; }
    for (const alias_walk *p = a->parent; p; p = p->parent) {
        if (p->body != a->body || p->count != a->count || p->facts->nodes != a->facts->nodes) continue;
        int same = !memcmp(p->separate, a->separate, (size_t)a->count * a->count);
        for (uint32_t i = 0; same && i < a->count; i++) same = alias_root(p->groups, i) == alias_root(a->groups, i);
        if (same) { a->limited = 1; return; }
    }
    *a->budget -= (uint32_t)b->nops;
    if (!a->scratch) {
        a->scratch = calloc(1, sizeof *a->scratch);
        if (!a->scratch) abort();
    }
    an_walk *child = a->scratch;
    an_walk_begin(child, w->an, a->body, 0);
    child->alias_context = a; child->alias_check = 1; child->alias_depth = w->alias_depth + 1; child->alias_budget = a->budget;
    uint32_t *local = malloc(sizeof *local * (a->count + 1));
    if (!local) abort();
    for (uint32_t i = 0; i < a->count; i++) {
        const an_obj n = w->an->fnodes.at[a->facts->nodes + i];
        local[i] = UINT32_MAX;
        if (n.kind == AN_K_INPUT) local[i] = an_obj_of(child->refs.at[child->init[n.a].at]);
        else if (n.kind == AN_K_PART && local[n.a] != UINT32_MAX) local[i] = an_part(child, local[n.a], (uint32_t)n.b);
        uint32_t same = alias_root(a->groups, i);
        if (same == i || local[i] == UINT32_MAX || local[same] == UINT32_MAX) continue;
        uint32_t to = local[same];
        if (local[i] != to) { AN_PUSH(child->aliases, local[i]); AN_PUSH(child->aliases, to); }
        local[i] = to;
        if (n.kind == AN_K_INPUT) {
            an_set old = child->init[n.a];
            child->init[n.a] = child->cur[n.a] = an_one(child, an_mk(to, child->refs.at[old.at] & AN_MARKS));
        }
    }
    for (uint32_t i = 0; i < a->count; i++) if (local[i] != UINT32_MAX)
        for (uint32_t j = 0; j < i; j++) if (local[j] != UINT32_MAX && a->separate[i * a->count + j]) {
            AN_PUSH(child->alias_separate, local[i]); AN_PUSH(child->alias_separate, local[j]);
        }
    free(local);
    an_walk_body(child);
    a->error |= child->alias_error;
    if (child->alias_error) return;
    if (child->flags & AN_FACT_STRICT) { a->limited = 1; return; }
    if (a->variants) { child->xout = (an_set){ 0, 0 }; an_facts_join(child, &a->result); }
    an_facts_take(child, &a->result);
    a->variants++;
}

static void alias_choices(alias_walk *a, uint32_t at) {
    if (a->limited || a->error) return;
    if (at == a->npairs) { alias_variant(a); return; }
    uint32_t x = alias_root(a->groups, a->pairs[at].a), y = alias_root(a->groups, a->pairs[at].b);
    if (x == y) { alias_choices(a, at + 1); return; }
    alias_choices(a, at + 1);
    if (a->limited || a->error) return;
    uint32_t changed = x < y ? y : x;
    if (alias_merge(a, x, y)) { alias_choices(a, at + 1); a->groups[changed] = changed; }
}

static void alias_diagnostic(an_walk *w, const an_site *s, const char *message) {
    an_say(w, s->o ? s->o->line : w->b->line, s->o ? s->o->col : w->b->col, TC_RULE_MUTABILITY_CONST_WRITE,
           message, s->name ? s->namelen : 9, s->name ? s->name : "this call");
}

typedef struct alias_deferred {
    int body, limited;
    uint32_t count, npairs;
    unsigned char data[];
} alias_deferred;

static void alias_search(alias_walk *a, int defer) {
    an_walk *w = a->caller;
    if (w->alias_depth || w->alias_budget || a->count > 64 || a->npairs > 128 ||
        a->facts != &w->an->facts[a->body]) {
        alias_choices(a, 0);
        return;
    }
    uint32_t slot = (uint32_t)a->body % AN_DEFERRED_SLOTS;
    alias_deferred *old = w->deferred[slot];
    size_t g = sizeof *a->groups * a->count, p = sizeof *a->pairs * a->npairs, s = a->count * a->count;
    if (old && (defer || old->limited) && old->body == a->body && old->count == a->count && old->npairs == a->npairs &&
        !memcmp(old->data, a->groups, g) && !memcmp(old->data + g, a->pairs, p) &&
        !memcmp(old->data + g + p, a->separate, s)) {
        a->limited = old->limited;
        return;
    }
    alias_choices(a, 0);
    if (!defer && !a->limited) return;
    alias_deferred *f = realloc(old, sizeof *f + g + p + s);
    if (!f) abort();
    w->deferred[slot] = f;
    f->body = a->body;
    f->count = a->count; f->npairs = a->npairs;
    memcpy(f->data, a->groups, g);
    memcpy(f->data + g, a->pairs, p);
    memcpy(f->data + g + p, a->separate, s);
    f->limited = a->limited;
}

static int alias_stable_writes(const struct tc_an *an, const an_facts *f) {
    if (f->nretention || f->nedges != 1 || (f->flags & ~(AN_FACT_READY | AN_FACT_MAKES)) || f->nruns || f->nlefts || f->swrites.n || f->owrites.n || f->okeeps.n || f->gives.n || f->transfers.n) return 0;
    uint32_t part = an->fedges.at[f->edges].part;
    if (part != AN_P_ELEMENT && part < AN_P_FIELD) return 0;
    for (uint32_t i = 0; i < f->nresults; i++) if (an->fsets.at[f->results + i].n) return 0;
    for (uint32_t i = 0; i < f->writes.n; i++)
        if (an->fnodes.at[f->nodes + an_obj_of(an->frefs.at[f->writes.at + i])].kind != AN_K_INPUT) return 0;
    for (uint32_t i = 0; i < f->nedges; i++)
        if (an->fnodes.at[f->nodes + an->fedges.at[f->edges + i].obj].kind != AN_K_INPUT) return 0;
    return 1;
}

static int capture_granted(const struct tc_an *an, int body, uint32_t capture, unsigned depth, int outputs) {
    if (depth >= AN_MAX_NESTED || body < 0 || !(an->facts[body].flags & AN_FACT_READY) || (an->facts[body].flags & (AN_FACT_STRICT | (outputs ? AN_FACT_UNKNOWN : 0)))) return 1;
    const an_facts *f = &an->facts[body];
    const tc_ops_body *b = &an->p->bodies[body];
    const an_obj *nodes = an->fnodes.at + f->nodes;
    uint8_t *out = calloc((size_t)f->nnodes + 1, 1);
    if (!out) abort();
    for (uint32_t i = 0; outputs && i < f->nresults; i++) {
        if (i < 32 && (b->rconst >> i & 1)) continue;
        an_set result = an->fsets.at[f->results + i];
        for (uint32_t k = 0; k < result.n; k++) {
            an_ref r = an->frefs.at[result.at + k];
            if (!(r & AN_CONST)) out[an_obj_of(r)] = 1;
        }
    }
    for (uint32_t i = 0; outputs && i < f->nedges; i++) {
        an_edge e = an->fedges.at[f->edges + i]; uint32_t root = e.obj;
        while (nodes[root].kind == AN_K_PART || nodes[root].kind == AN_K_REST) root = (uint32_t)nodes[root].a;
        if (nodes[root].kind != AN_K_INPUT || b->slots[nodes[root].a].kind == TC_SLOT_CAPTURE) continue;
        for (uint32_t k = 0; k < e.to.n; k++) {
            an_ref r = an->frefs.at[e.to.at + k];
            if (!(r & AN_CONST)) out[an_obj_of(r)] = 1;
        }
    }
    for (uint32_t i = 0; i < f->nruns; i++) {
        an_run run = an->fruns.at[f->runs + i];
        const tc_sem *type = (int)run.type >= 0 && an->p->types[run.type].kind == TC_TYPE_FUNCTION ? an->p->types[run.type].sem : NULL;
        for (uint32_t k = 0; k < run.nargs; k++) {
            if (type && k < (uint32_t)type->nmembers && sem_readonly(type->members[k])) continue;
            an_set args = an->fsets.at[run.args + k];
            for (uint32_t j = 0; j < args.n; j++) {
                an_ref r = an->frefs.at[args.at + j];
                if (!(r & AN_CONST)) out[an_obj_of(r)] = 1;
            }
        }
    }
    for (uint32_t i = 0; i < f->nretention; i++) {
        an_retention r = an->fretention.at[f->retention + i];
        if (!(r.mode & (RETAIN_RUN | RETAIN_CONTENTS | RETAIN_WRITE)) || (r.mode & (RETAIN_CALL | RETAIN_USE | RETAIN_STORE))) continue;
        for (uint32_t k = 0; k < r.objects.n; k++) {
            an_ref ref = an->frefs.at[r.objects.at + k];
            if (!(ref & AN_CONST)) out[an_obj_of(ref)] = 1;
        }
    }
    for (int changed = 1; changed;) {
        changed = 0;
        for (uint32_t i = 0; i < f->nnodes; i++) if (out[i] && (nodes[i].kind == AN_K_PART || nodes[i].kind == AN_K_REST) && !out[nodes[i].a]) {
            out[nodes[i].a] = 1; changed = 1;
        }
        for (uint32_t i = 0; i < f->nedges; i++) {
            an_edge e = an->fedges.at[f->edges + i];
            if (!out[e.obj]) continue;
            if ((nodes[e.obj].flags & AN_F_FN) && e.part >= AN_P_CAPTURE && e.part < AN_P_FIELD &&
                !an_capture_granted(an, nodes[e.obj].fn, e.part - AN_P_CAPTURE, depth + 1)) continue;
            for (uint32_t k = 0; k < e.to.n; k++) {
                an_ref r = an->frefs.at[e.to.at + k]; uint32_t obj = an_obj_of(r);
                if (!(r & AN_CONST) && !out[obj]) { out[obj] = 1; changed = 1; }
            }
        }
    }
    int granted = 0, slot = -1;
    for (int i = 0, n = 0; i < b->nslots; i++) if (b->slots[i].kind == TC_SLOT_CAPTURE && (uint32_t)n++ == capture) { slot = i; break; }
    for (uint32_t i = 0; i < f->nnodes; i++) granted |= out[i] && nodes[i].kind == AN_K_INPUT && nodes[i].a == slot;
    free(out);
    return granted;
}

int an_capture_granted(const struct tc_an *an, int body, uint32_t capture, unsigned depth) {
    return capture_granted(an, body, capture, depth, 1);
}

static int capture_handed(const struct tc_an *an, int body, uint32_t capture) {
    return capture_granted(an, body, capture, 0, 0);
}

static uint8_t *alias_retained(an_walk *w, const an_facts *f, int hidden) {
    const struct tc_an *an = w->an;
    uint8_t *read = calloc((size_t)f->nnodes + 1, 1);
    if (!read) abort();
    const an_obj *nodes = an->fnodes.at + f->nodes;
    if (!hidden) for (uint32_t i = 0; i < f->nretention; i++) {
        an_retention r = an->fretention.at[f->retention + i];
        if (!(r.mode & RETAIN_STORE)) continue;
        for (uint32_t k = 0; k < r.access.n; k++) {
            an_ref ref = an->frefs.at[r.access.at + k];
            if (!(ref & AN_CONST)) read[an_obj_of(ref)] = (nodes[an_obj_of(ref)].flags & AN_F_FN) ? 2 : 1;
        }
    }
    if (hidden) for (uint32_t i = 0; i < f->nretention; i++) {
        an_retention r = an->fretention.at[f->retention + i];
        if (r.mode & (RETAIN_CALL | RETAIN_USE | RETAIN_STORE)) continue;
        for (uint32_t k = 0; k < r.objects.n; k++) {
            an_ref ref = an->frefs.at[r.objects.at + k];
            uint32_t obj = an_obj_of(ref);
            if (!(ref & AN_CONST) && (r.mode & (RETAIN_WRITE | RETAIN_CONTENTS))) read[obj] = (nodes[obj].flags & AN_F_FN) ? 2 : 1;
            if ((r.mode & RETAIN_RUN) && (nodes[obj].flags & AN_F_FN)) read[obj] = 2;
        }
    }
    if (hidden) for (uint32_t i = 0; i < f->nruns; i++) {
        an_run run = an->fruns.at[f->runs + i];
        an_site site = { .type = (int)run.type };
        for (uint32_t k = 0; k < run.nargs; k++) {
            if (const_parameter(w, &site, (int)k)) continue;
            an_set args = an->fsets.at[run.args + k];
            for (uint32_t j = 0; j < args.n; j++) {
                an_ref r = an->frefs.at[args.at + j];
                if (!(r & AN_CONST)) read[an_obj_of(r)] = (nodes[an_obj_of(r)].flags & AN_F_FN) ? 2 : 1;
            }
        }
    }
    for (int changed = 1; changed;) {
        changed = 0;
        for (uint32_t i = 0; i < f->nedges; i++) {
            an_edge e = an->fedges.at[f->edges + i];
            if (!read[e.obj]) continue;
            if (read[e.obj] == 2 && e.part >= AN_P_CAPTURE && e.part < AN_P_FIELD &&
                !an_capture_granted(an, nodes[e.obj].fn, e.part - AN_P_CAPTURE, 0)) continue;
            for (uint32_t k = 0; k < e.to.n; k++) {
                an_ref r = an->frefs.at[e.to.at + k]; uint32_t obj = an_obj_of(r);
                if (!(r & AN_CONST) && !read[obj]) { read[obj] = (nodes[obj].flags & AN_F_FN) ? 2 : 1; changed = 1; }
            }
        }
    }
    return read;
}

static int alias_reads_holder(an_walk *w, int from, int holder, int hidden) {
    if (from < 0 || holder < 0) return 1;
    uint8_t *seen = calloc((size_t)w->p->ntypes + 1, 1);
    uint32_t *todo = malloc(((size_t)w->p->ntypes + 1) * sizeof *todo), n = 0;
    if (!seen || !todo) abort();
    seen[from] = 1; todo[n++] = (uint32_t)from;
    int hit = 0;
    while (n && !hit) {
        uint32_t id = todo[--n]; const tc_ops_type *t = &w->p->types[id];
        if (t->kind == TC_TYPE_FUNCTION) continue;
        hit = t->kind == TC_TYPE_OPEN || (hidden && t->kind == TC_TYPE_INTERFACE) || an_type_may_be(w->an, (int)id, holder);
        for (uint32_t i = 0; i < t->nparts; i++) {
            uint32_t part = (uint32_t)w->p->tpool[t->parts + i];
            if (!w->p->tfixed[t->parts + i] && !seen[part]) { seen[part] = 1; todo[n++] = part; }
        }
    }
    free(seen); free(todo); return hit;
}

static int alias_retained_apart(an_walk *w, an_set holders, an_set graph) {
    for (uint32_t i = 0; i < holders.n; i++) for (uint32_t j = 0; j < graph.n; j++) {
        an_ref h = w->refs.at[holders.at + i], r = w->refs.at[graph.at + j];
        uint32_t hi = an_obj_of(h), ri = an_obj_of(r);
        if (hi != ri && !(h & (AN_LOOSE | AN_KEPT)) && !(r & (AN_LOOSE | AN_KEPT)) &&
            w->objs.at[hi].kind == AN_K_MADE && an_one_object(w, hi) &&
            w->objs.at[an_root(w, ri)].kind == AN_K_INPUT) continue;
        if (!alias_apart(w, an_one(w, h), an_one(w, r))) return 0;
    }
    return 1;
}

static int alias_add_pair(alias_walk *a, uint32_t x, uint32_t y) {
    if (x == y || a->separate[x * a->count + y]) return 0;
    if (x > y) { uint32_t swap = x; x = y; y = swap; }
    for (uint32_t k = 0; k < a->npairs; k++) if (a->pairs[k].a == x && a->pairs[k].b == y) return 1;
    a->pairs[a->npairs++] = (alias_pair){ x, y };
    return 1;
}

int an_alias_facts(an_walk *w, const an_site *s, int body, const an_facts *f, an_set recv,
                       uint32_t args, int nargs, an_ref fn, int has_fn, an_facts *out) {
    if (!(f->flags & AN_FACT_ALIAS) && (!f->writes.n || !an_stores_outside(w->an, f))) return 0;
    const tc_ops_body *b = &w->p->bodies[body];
    int stable = alias_stable_writes(w->an, f);
    if (stable && (w->alias_depth >= AN_MAX_NESTED || (w->alias_budget && (uint32_t)b->nops > *w->alias_budget))) return 0;
    int coroutine = (b->flags & TC_BODYF_CORO) != 0;
    uint32_t count = f->nnodes;
    int possible = (f->flags & AN_FACT_ALIAS) != 0, coarse = 0;
    for (uint32_t i = 0; i < count; i++)
        coarse |= w->an->fnodes.at[f->nodes + i].kind == AN_K_REST && an_alias_input(b, w->an->fnodes.at + f->nodes, i);
    possible |= coarse || coroutine || f->nretention || f->nruns;
    for (uint32_t e = 0; e < f->nedges && !possible; e++) {
        an_edge edge = w->an->fedges.at[f->edges + e];
        const an_obj *nodes = w->an->fnodes.at + f->nodes;
        if (!an_alias_input(b, nodes, edge.obj)) continue;
        for (uint32_t i = 0; i < count && !possible; i++) {
            an_obj node = nodes[i];
            possible = node.kind == AN_K_PART && edge.obj != (uint32_t)node.a && an_alias_input(b, nodes, (uint32_t)node.a) &&
                       (edge.part == (uint32_t)node.b || edge.part == AN_P_ANY || edge.part == AN_P_FIELDS);
        }
    }
    if (!possible) return 0;
    if (count > 512) {
        alias_diagnostic(w, s, "cannot establish separation for '%.*s': alias analysis limit reached");
        return -1;
    }
    uint32_t map = an_room(w, (int)count), budget = 8192;
    alias_walk a = { .parent = w->alias_context, .caller = w, .facts = f, .body = body, .count = count,
                     .budget = w->alias_budget ? w->alias_budget : &budget };
    a.groups = malloc(sizeof *a.groups * (count + 1));
    a.separate = calloc((size_t)count * count + 1, 1);
    a.pairs = malloc(sizeof *a.pairs * ((size_t)count * count + 1));
    uint8_t *used = calloc((size_t)count + 1, 1);
    if (!a.groups || !a.separate || !a.pairs || !used) abort();
    uint8_t *protected = calloc((size_t)count + 1, 1);
    if (!protected) abort();
    {
        for (uint32_t i = 0; i < count; i++) {
            const an_obj *nodes = w->an->fnodes.at + f->nodes;
            uint32_t root = i;
            while (nodes[root].kind == AN_K_PART || nodes[root].kind == AN_K_REST) root = (uint32_t)nodes[root].a;
            if (nodes[root].kind != AN_K_INPUT) continue;
            const tc_ops_slot *slot = &b->slots[nodes[root].a];
            int type = alias_type(w, s, b, nodes, i);
            int data = type != ALIAS_PLAIN && (type < 0 || w->p->types[type].kind != TC_TYPE_FUNCTION);
            protected[i] = data ? ((slot->kind == TC_SLOT_PARAM && !(slot->flags & TC_SLOTF_MUT)) ? ALIAS_PROTECTED_PARAM :
                                   (slot->kind == TC_SLOT_RECEIVER && (b->flags & TC_BODYF_PURE)) ? ALIAS_PROTECTED_PURE : 0) : 0;
        }
        for (int changed = 1; changed;) {
            changed = 0;
            for (uint32_t e = 0; e < f->nedges; e++) {
                an_edge edge = w->an->fedges.at[f->edges + e];
                for (uint32_t k = 0; k < edge.to.n; k++) {
                    uint8_t origins = protected[an_obj_of(w->an->frefs.at[edge.to.at + k])];
                    if ((protected[edge.obj] | origins) != protected[edge.obj]) { protected[edge.obj] |= origins; changed = 1; }
                }
            }
        }
    }
    int caller_pure = (w->b->flags & TC_BODYF_PURE) && w->b->receiver >= 0;
    uint8_t *implicit = alias_retained(w, f, 0);
    uint8_t *hidden = alias_retained(w, f, 1);
    uint8_t *needed = calloc((size_t)count + 1, 1);
    if (!needed) abort();
    const an_obj *nodes = w->an->fnodes.at + f->nodes;
    int coarse_gives = 0;
    for (uint32_t e = 0; e < f->nedges; e++) {
        an_edge edge = w->an->fedges.at[f->edges + e];
        if (!an_alias_input(b, nodes, edge.obj)) continue;
        for (uint32_t i = 0; i < count; i++)
            if ((implicit[i] || (((b->flags & TC_BODYF_PURE) || caller_pure) && hidden[i])) && i != edge.obj && an_alias_input(b, nodes, i)) needed[edge.obj] = needed[i] = 1;
        if (coarse || coroutine) for (uint32_t k = 0; k < edge.to.n; k++)
            if (protected[an_obj_of(w->an->frefs.at[edge.to.at + k])]) needed[edge.obj] = coarse_gives = 1;
        for (uint32_t i = 0; i < count; i++) {
            an_obj n = nodes[i];
            if (n.kind != AN_K_PART || edge.obj == (uint32_t)n.a || !an_alias_input(b, nodes, (uint32_t)n.a)) continue;
            if (edge.part == (uint32_t)n.b || edge.part == AN_P_ANY || edge.part == AN_P_FIELDS)
                needed[edge.obj] = needed[n.a] = 1;
        }
    }
    if (coarse_gives) for (uint32_t i = 0; i < f->writes.n; i++) {
        uint32_t root = an_obj_of(w->an->frefs.at[f->writes.at + i]);
        while (nodes[root].kind == AN_K_PART || nodes[root].kind == AN_K_REST) root = (uint32_t)nodes[root].a;
        if (an_alias_input(b, nodes, root)) needed[root] = 1;
    }
    for (uint32_t i = 0; i < count; i++) if (needed[i]) {
        uint32_t root = i;
        while (nodes[root].kind == AN_K_PART || nodes[root].kind == AN_K_REST) {
            root = (uint32_t)nodes[root].a; needed[root] = 1;
        }
    }
    w->maps++;
    for (uint32_t i = 0; i < count; i++) {
        a.groups[i] = i;
        if (!needed[i]) continue;
        used[i] = w->an->fnodes.at[f->nodes + i].kind == AN_K_REST ? 2 : 1;
        an_map_node(w, s, body, f, map, i, recv, args, nargs, fn, has_fn);
    }
    free(needed);
    uint8_t *stores = calloc((size_t)count + 1, 1);
    if (!stores) abort();
    for (uint32_t k = 0; k < f->nretention; k++) {
        an_retention event = w->an->fretention.at[f->retention + k];
        if (!(event.mode & RETAIN_STORE)) continue;
        int gives = 0;
        for (uint32_t j = 0; j < event.targets.n; j++) {
            an_ref r = w->an->frefs.at[event.targets.at + j];
            if (!(r & AN_CONST)) gives |= protected[an_obj_of(r)];
        }
        if (!gives && !caller_pure) continue;
        for (uint32_t j = 0; j < count; j++)
            an_map_node(w, s, body, f, map, j, recv, args, nargs, fn, has_fn);
        an_map_edges(w, s, b, f, map, 1, 0);
        int mapped_pure = 0;
        for (uint32_t j = 0; caller_pure && j < event.targets.n; j++) {
            an_ref r = w->an->frefs.at[event.targets.at + j];
            if (r & AN_CONST) continue;
            uint32_t node = an_obj_of(r);
            int type = alias_type(w, s, b, w->an->fnodes.at + f->nodes, node);
            if (type != ALIAS_PLAIN && an_hidden_grant(w, w->sets.at[map + node], type)) mapped_pure = 1;
        }
        if (mapped_pure && !(gives & ALIAS_PROTECTED_PURE)) gives |= ALIAS_PROTECTED_PURE | ALIAS_MAPPED_PURE;
        if (!gives) continue;
        uint32_t saved = w->retention_args.n;
        an_retention mapped_event = an_retention_mapped(w, map, event);
        int active = an_retention_active(w, &mapped_event);
        w->retention_args.n = saved;
        if (!active) continue;
        an_set exempt = reach_from(w, mapped_event.protected, 1);
        int outside = !mapped_event.targets.n;
        for (uint32_t j = 0; j < mapped_event.targets.n; j++) {
            an_ref r = w->refs.at[mapped_event.targets.at + j];
            outside |= !(r & AN_CONST) && !below_one(w, exempt, an_obj_of(r));
        }
        if (!outside) continue;
        for (uint32_t j = 0; j < event.objects.n; j++) {
            an_ref r = w->an->frefs.at[event.objects.at + j];
            if (!(r & AN_CONST)) stores[an_obj_of(r)] |= (uint8_t)gives;
        }
    }
    int coarse_bad = 0, coarse_defer = 1, coarse_tested = 0;
    if (coarse || coroutine) for (uint32_t e = 0; e < f->nedges; e++) {
        an_edge edge = w->an->fedges.at[f->edges + e];
        if (!used[edge.obj]) continue;
        int gives = 0;
        for (uint32_t k = 0; k < edge.to.n; k++) gives |= protected[an_obj_of(w->an->frefs.at[edge.to.at + k])];
        if (!gives) continue;
        for (uint32_t k = 0; k < f->writes.n; k++) {
            uint32_t node = an_obj_of(w->an->frefs.at[f->writes.at + k]), root = node;
            const an_obj *nodes = w->an->fnodes.at + f->nodes;
            int collapsed = nodes[edge.obj].kind == AN_K_REST, reads = 0;
            while (nodes[root].kind == AN_K_PART || nodes[root].kind == AN_K_REST) {
                collapsed |= nodes[root].kind == AN_K_REST;
                reads |= edge.part == (uint32_t)nodes[root].b || edge.part == AN_P_ANY || edge.part == AN_P_FIELDS || nodes[root].b == AN_P_ANY;
                root = (uint32_t)nodes[root].a;
            }
            if ((!collapsed && !(coroutine && reads)) || !used[root]) continue;
            coarse_tested = 1;
            an_set holder = w->sets.at[map + edge.obj], writer = w->sets.at[map + root];
            an_set graph = an_reach(w, writer);
            if (alias_apart(w, holder, graph)) continue;
            coarse_bad = 1;
            for (uint32_t x = 0; x < holder.n; x++) for (uint32_t y = 0; y < writer.n; y++) {
                uint32_t h = an_root(w, an_obj_of(w->refs.at[holder.at + x]));
                uint32_t r = an_root(w, an_obj_of(w->refs.at[writer.at + y]));
                if (h == r || w->objs.at[h].kind != AN_K_INPUT || w->objs.at[r].kind != AN_K_INPUT) coarse_defer = 0;
            }
        }
    }
    int retained_bad = 0;
    for (uint32_t h = 0; h < count; h++) if (stores[h] && used[h]) {
        for (uint32_t r = 0; r < count; r++) if ((((stores[h] & ALIAS_PROTECTED_PARAM) && implicit[r] == 1) || ((stores[h] & ALIAS_PROTECTED_PURE) && hidden[r] == 1)) && used[r] && h != r) {
            const an_obj *nodes = w->an->fnodes.at + f->nodes;
            int ht = alias_type(w, s, b, nodes, h), rt = alias_type(w, s, b, nodes, r);
            if (ht == ALIAS_PLAIN || rt == ALIAS_PLAIN) continue;
            an_set holder = w->sets.at[map + h], reader = w->sets.at[map + r];
            an_set hs = an_sure_of(w, holder), rs = an_sure_of(w, reader);
            if (!(stores[h] & ALIAS_MAPPED_PURE) && hs.n && rs.n &&
                an_obj_of(w->refs.at[hs.at]) == an_obj_of(w->refs.at[rs.at])) continue;
            an_set reach = reach_from(w, reader, 1);
            uint32_t mark = w->tmp.n;
            for (uint32_t j = 0; j < reach.n; j++) {
                an_ref v = w->refs.at[reach.at + j];
                if (!(v & AN_CONST)) AN_PUSH(w->tmp, v);
            }
            an_set graph = an_seal(w, mark);
            int declared = alias_reads_holder(w, rt, ht, (stores[h] & ALIAS_PROTECTED_PURE) && hidden[r]);
            int established = 0;
            if (!declared && rt >= 0 && w->p->types[rt].kind == TC_TYPE_INTERFACE) {
                for (uint32_t j = 0; j < w->retained.n && !established; j++) {
                    an_retained access = w->retained.at[j];
                    if (!(access.mode & (RETAIN_WRITE | RETAIN_CONTENTS)) || !among(w, graph, access.obj) ||
                        !alias_reads_holder(w, access.type, ht, 0)) continue;
                    an_set reach = reach_from(w, an_one(w, an_mk(access.obj, 0)), 1);
                    for (uint32_t k = 0; k < holder.n; k++) established |= among(w, reach, an_obj_of(w->refs.at[holder.at + k]));
                }
            }
            if (!declared && !established) continue;
            if (alias_retained_apart(w, holder, graph)) continue;
            coarse_tested = 1; coarse_bad = retained_bad = 1;
            for (uint32_t x = 0; x < holder.n; x++) for (uint32_t y = 0; y < reader.n; y++) {
                uint32_t hi = an_root(w, an_obj_of(w->refs.at[holder.at + x]));
                uint32_t ri = an_root(w, an_obj_of(w->refs.at[reader.at + y]));
                if (hi == ri || w->objs.at[hi].kind != AN_K_INPUT || w->objs.at[ri].kind != AN_K_INPUT) coarse_defer = 0;
            }
        }
    }
    int obligation = (f->flags & AN_FACT_ALIAS) != 0;
    for (uint32_t e = 0; e < f->nedges; e++) {
        an_edge edge = w->an->fedges.at[f->edges + e];
        if (!used[edge.obj]) continue;
        for (uint32_t k = 0; k < edge.to.n; k++) obligation |= protected[an_obj_of(w->an->frefs.at[edge.to.at + k])];
    }
    free(protected);
    if (coarse_bad) {
        if ((coarse_defer || w->an->generic[w->body]) && !w->alias_check) w->flags |= AN_FACT_ALIAS;
        else alias_diagnostic(w, s, retained_bad ? "cannot establish separation in '%.*s' between retained access and stored parameter data" :
                                   coroutine ? "cannot establish separation in '%.*s' across coroutine resumes" :
                                               "cannot establish separation in '%.*s' beyond the field analysis depth");
        w->sets.n = map;
        free(stores); free(hidden); free(implicit); free(used); free(a.groups); free(a.separate); free(a.pairs);
        return 0;
    }
    if (coroutine) {
        if (!coarse_tested && (f->flags & AN_FACT_ALIAS)) alias_diagnostic(w, s, "cannot establish the separation required by '%.*s'");
        w->sets.n = map;
        free(stores); free(hidden); free(implicit); free(used); free(a.groups); free(a.separate); free(a.pairs);
        return 0;
    }
    for (uint32_t i = 0; i < count; i++) for (uint32_t j = 0; j < i; j++) {
        if (used[i] != 1 || used[j] != 1) continue;
        const an_obj *nodes = w->an->fnodes.at + f->nodes;
        int ti = alias_type(w, s, b, nodes, i), tj = alias_type(w, s, b, nodes, j);
        int apart = ti == ALIAS_PLAIN || tj == ALIAS_PLAIN || !an_type_may_be(w->an, ti, tj) ||
                    alias_apart(w, w->sets.at[map + i], w->sets.at[map + j]);
        a.separate[i * count + j] = a.separate[j * count + i] = (uint8_t)apart;
    }
    int relevant = 0, candidates = coarse_tested;
    for (uint32_t e = 0; e < f->nedges; e++) {
        an_edge edge = w->an->fedges.at[f->edges + e];
        if (used[edge.obj] != 1) continue;
        for (uint32_t i = 0; i < count; i++) if ((((stores[edge.obj] & ALIAS_PROTECTED_PARAM) && implicit[i]) || ((stores[edge.obj] & ALIAS_PROTECTED_PURE) && hidden[i])) && used[i] == 1 && i != edge.obj) {
            candidates = 1;
            relevant |= alias_add_pair(&a, edge.obj, i);
        }
        for (uint32_t i = 0; i < count; i++) {
            const an_obj n = w->an->fnodes.at[f->nodes + i];
            if (n.kind != AN_K_PART || used[n.a] != 1 || (edge.part != (uint32_t)n.b && edge.part != AN_P_ANY && edge.part != AN_P_FIELDS)) continue;
            uint32_t x = edge.obj, y = (uint32_t)n.a;
            if (x == y) continue;
            candidates = 1;
            if (a.separate[x * count + y]) continue;
            if (x > y) { uint32_t swap = x; x = y; y = swap; }
            int duplicate = 0;
            for (uint32_t k = 0; k < a.npairs; k++) if (a.pairs[k].a == x && a.pairs[k].b == y) duplicate = 1;
            if (duplicate) continue;
            a.pairs[a.npairs++] = (alias_pair){ x, y };
            relevant = 1;
        }
    }
    if (relevant) {
        for (uint32_t i = 0; i < count; i++) if (used[i] == 1) {
            an_set x = an_sure_of(w, w->sets.at[map + i]);
            if (!x.n) continue;
            for (uint32_t j = 0; j < i; j++) if (used[j] == 1) {
                an_set y = an_sure_of(w, w->sets.at[map + j]);
                if (y.n && an_obj_of(w->refs.at[x.at]) == an_obj_of(w->refs.at[y.at])) alias_merge(&a, i, j);
            }
        }
        int uncertain = 0, inputs = 1;
        for (uint32_t k = 0; k < a.npairs; k++) {
            uint32_t x = a.pairs[k].a, y = a.pairs[k].b;
            if (alias_root(a.groups, x) == alias_root(a.groups, y)) continue;
            uncertain = 1;
            an_set sets[2] = { w->sets.at[map + x], w->sets.at[map + y] };
            for (int j = 0; j < 2; j++) for (uint32_t i = 0; i < sets[j].n; i++)
                if (w->objs.at[an_root(w, an_obj_of(w->refs.at[sets[j].at + i]))].kind != AN_K_INPUT) inputs = 0;
        }
        alias_search(&a, uncertain && w->an->generic[w->body] && !w->alias_check);
        if (a.scratch) { an_walk_free(a.scratch); free(a.scratch); }
        if (a.limited && stable) { a.limited = 0; a.variants = 0; a.error = 0; }
        if (uncertain && ((a.error && inputs) || w->an->generic[w->body]) && !w->alias_check) {
            w->flags |= AN_FACT_ALIAS;
            a.variants = 0; a.error = 0;
        }
        if (a.error || (a.limited && obligation))
            alias_diagnostic(w, s, a.limited ? "cannot establish nonmutation in '%.*s' with possibly aliased arguments: analysis limit reached" :
                                               "'%.*s' may write data of an unmarked parameter when these arguments alias");
        if (a.variants) *out = a.result;
    }
    if (!relevant && !candidates && (f->flags & AN_FACT_ALIAS)) {
        int inputs = 1;
        for (int i = 0; i < nargs; i++) for (uint32_t k = 0; k < arg(w, args, i).n; k++)
            if (w->objs.at[an_root(w, an_obj_of(w->refs.at[arg(w, args, i).at + k]))].kind != AN_K_INPUT) inputs = 0;
        if (inputs && !w->alias_check) w->flags |= AN_FACT_ALIAS;
        else alias_diagnostic(w, s, "cannot establish the separation required by '%.*s'");
    }
    w->sets.n = map;
    free(stores); free(hidden); free(implicit); free(used); free(a.groups); free(a.separate); free(a.pairs);
    if (a.limited && w->alias_check && w->alias_depth) w->flags |= AN_FACT_STRICT;
    return a.limited ? -1 : relevant && a.variants ? 1 : 0;
}

static void alias_methods(an_walk *w, int type, uint32_t *todo, uint32_t *n, uint8_t *seen) {
    if (type < 0) return;
    const void *owners[32]; int count = 0, proto = 0;
    an_type_owners(w->an, &type, 1, owners, &count, 32, &proto);
    int callable = count == 32;
    for (int i = 0; i < count; i++) {
        const tc_decl *d = owners[i];
        callable |= d->aliased && (d->aliased->kind == TC_T_CLASS || d->aliased->kind == TC_T_INTERFACE || d->aliased->kind == TC_T_IMPL);
    }
    if (!callable) return;
    for (int body = 0; body < w->p->nbodies; body++) {
        const tc_ops_body *b = &w->p->bodies[body];
        if (seen[body] || !b->mname || !b->owner) continue;
        int fits = count == 32;
        for (int i = 0; i < count && !fits; i++) {
            const tc_decl *d = owners[i];
            fits = d == b->owner;
            if (!fits && d->aliased && d->aliased->kind == TC_T_INTERFACE) {
                fits = d->aliased->nsupers != 0;
                for (int j = 0; j < d->aliased->nmethods && !fits; j++) {
                    const tc_method *m = &d->aliased->methods[j];
                    fits = b->method ? tc_method_names_overlap(m, b->method) :
                           (m->namelen == b->mnamelen && !memcmp(m->name, b->mname, (size_t)m->namelen));
                }
            }
        }
        if (fits) { seen[body] = 1; todo[(*n)++] = (uint32_t)body; }
    }
}

static void alias_handoff(an_walk *w, const an_site *s, an_set recv, uint32_t args, int nargs, an_set more) {
    an_set roots = an_union(w, recv, more);
    for (int i = 0; i < nargs; i++) roots = an_union(w, roots, arg(w, args, i));
    an_set reach = reach_from(w, roots, 1);
    uint32_t *todo = malloc(sizeof *todo * ((size_t)w->p->nbodies + 1));
    uint8_t *seen = calloc((size_t)w->p->nbodies + 1, 1);
    if (!todo || !seen) abort();
    uint32_t n = 0, done = 0;
    if (s->values) for (int i = 0; i < nargs; i++)
        alias_methods(w, tc_ops_type_of(w->b, s->values[i]), todo, &n, seen);
    for (uint32_t i = 0; i < reach.n; i++) {
        an_obj o = w->objs.at[an_obj_of(w->refs.at[reach.at + i])];
        if ((o.flags & AN_F_FN) && o.fn >= 0 && !seen[o.fn]) { seen[o.fn] = 1; todo[n++] = (uint32_t)o.fn; }
    }
    while (done < n) {
        int body = (int)todo[done++];
        if (w->an->live && !w->an->live[w->an->group[body]]) { w->an->restart = 1; break; }
        const an_facts original = w->an->facts[body];
        if (!(original.flags & AN_FACT_READY)) continue;
        const tc_ops_body *b = &w->p->bodies[body];
        for (int i = 0; i < b->nops; i++) if (b->ops[i].kind == TC_OP_RETURN) {
            const tc_op *o = &b->ops[i];
            if (o->args) {
                const int32_t *values = b->pool + o->args;
                for (int j = 0; j < values[0]; j++) alias_methods(w, tc_ops_type_of(b, values[j + 1]), todo, &n, seen);
            } else alias_methods(w, tc_ops_type_of(b, o->a), todo, &n, seen);
        }
        uint32_t base = w->sets.n, given = an_room(w, b->nparams);
        for (int i = 0; i < b->nparams; i++) w->sets.at[given + (uint32_t)i] = an_one(w, an_mk(0, 0));
        an_facts checked;
        alias_fact_mark temporary = an_alias_mark(w->an);
        int was = w->alias_check;
        w->alias_check = 1;
        an_site universal = *s;
        universal.values = NULL;
        an_alias_facts(w, &universal, body, &original, b->receiver >= 0 ? an_one(w, an_mk(0, 0)) : (an_set){ 0, 0 },
                    given, b->nparams, 0, 0, &checked);
        w->alias_check = was;
        an_alias_reset(w->an, temporary);
        w->sets.n = base;
        uint8_t *out = calloc((size_t)original.nnodes + 1, 1);
        if (!out) abort();
        for (uint32_t k = 0; k < original.nresults; k++) {
            an_set v = w->an->fsets.at[original.results + k];
            for (uint32_t i = 0; i < v.n; i++) out[an_obj_of(w->an->frefs.at[v.at + i])] = 1;
        }
        for (uint32_t k = 0; k < original.nnodes; k++)
            if (w->an->fnodes.at[original.nodes + k].kind != AN_K_MADE) out[k] = 1;
        for (int changed = 1; changed;) {
            changed = 0;
            for (uint32_t k = 0; k < original.nedges; k++) {
                an_edge e = w->an->fedges.at[original.edges + k];
                if (!out[e.obj]) continue;
                for (uint32_t i = 0; i < e.to.n; i++) {
                    uint32_t target = an_obj_of(w->an->frefs.at[e.to.at + i]);
                    if (!out[target]) { out[target] = 1; changed = 1; }
                }
            }
        }
        for (uint32_t k = 0; k < original.nnodes; k++) {
            an_obj o = w->an->fnodes.at[original.nodes + k];
            if (out[k] && (o.flags & AN_F_FN) && o.fn >= 0 && !seen[o.fn]) { seen[o.fn] = 1; todo[n++] = (uint32_t)o.fn; }
        }
        free(out);
    }
    free(todo); free(seen);
}

static an_retention retention_map(an_walk *w, uint32_t map, an_retention e, an_mapped *memo) {
    e.objects = mapped_once(w, map, e.objects, memo); e.protected = mapped_once(w, map, e.protected, memo);
    e.targets = mapped_once(w, map, e.targets, memo); e.guard = mapped_once(w, map, e.guard, memo); e.access = mapped_once(w, map, e.access, memo);
    uint32_t args = e.args; e.args = w->retention_args.n;
    for (uint32_t k = 0; k < e.nargs; k++) {
        an_set v = mapped_once(w, map, w->an->fsets.at[args + k], memo); AN_PUSH(w->retention_args, v);
    }
    return e;
}

an_retention an_retention_mapped(an_walk *w, uint32_t map, an_retention e) {
    an_mapped memo[32] = { 0 };
    return retention_map(w, map, e, memo);
}

int an_retention_active(an_walk *w, const an_retention *e) {
    if (!(e->mode & RETAIN_GUARD)) return 1;
    if (!e->guard.n) return 1;
    uint32_t args = an_room(w, (int)e->nargs);
    for (uint32_t k = 0; k < e->nargs; k++) w->sets.at[args + k] = w->retention_args.at[e->args + k];
    int active = 0;
    for (uint32_t k = 0; k < e->guard.n && !active; k++) {
        an_ref r = w->refs.at[e->guard.at + k];
        an_obj o = w->objs.at[an_obj_of(r)];
        if (o.flags & AN_F_NONE) continue;
        if (o.kind != AN_K_MADE || !(o.flags & AN_F_FN) || o.fn < 0 || an_ready(w, o.fn) <= 0 ||
            (w->an->facts[o.fn].flags & (AN_FACT_UNKNOWN | AN_FACT_STRICT))) { active = 1; continue; }
        an_effects effects = an_effects_of(w, r, args, (int)e->nargs, e->mask);
        active = effects.qn || effects.limited;
    }
    w->sets.n = args;
    return active;
}

typedef struct retention_prior { an_retained access; an_set reach; } retention_prior;

static void retention_apply(an_walk *w, const an_site *s, const an_facts *f, uint32_t map, int before, const retention_prior *prior, uint32_t nprior) {
    if (w->in != AN_IN_PARENT || !f->nretention) return;
    int pure = (w->b->flags & TC_BODYF_PURE) && w->b->receiver >= 0;
    an_mapped memo[32] = { 0 };
    for (uint32_t i = 0; i < f->nretention; i++) {
        an_retention e = w->an->fretention.at[f->retention + i];
        int phase = e.mode & (RETAIN_CALL | RETAIN_STORE) ? (e.mode & RETAIN_GUARD ? 2 : 1) : 0;
        if (phase != before || (e.mode & RETAIN_USE)) continue;
        e = retention_map(w, map, e, memo);
        if (!an_retention_active(w, &e)) continue;
        an_set objects = e.objects, protected = e.protected;
        if (e.mode & RETAIN_STORE) {
            an_retention_event(w, e);
            if (!pure) continue;
            an_set targets = e.targets, exempt = reach_from(w, protected, 1);
            uint32_t nheld = before == 2 ? nprior : w->retained.n;
            for (uint32_t j = 0; j < nheld; j++) {
                an_retained held = before == 2 ? prior[j].access : w->retained.at[j];
                if (!(held.mode & (RETAIN_WRITE | RETAIN_CONTENTS))) continue;
                an_set reach = before == 2 ? prior[j].reach : reach_from(w, an_one(w, an_mk(held.obj, 0)), 1);
                uint32_t mark = w->tmp.n;
                for (uint32_t k = 0; k < reach.n; k++)
                    if (!(w->refs.at[reach.at + k] & AN_CONST)) AN_PUSH(w->tmp, w->refs.at[reach.at + k]);
                an_set writable = an_seal(w, mark);
                int reaches = 0;
                for (uint32_t k = 0; k < objects.n; k++) {
                    an_ref object = w->refs.at[objects.at + k];
                    if (!(object & AN_CONST) && below_one(w, writable, an_obj_of(object))) reaches = 1;
                }
                if (!reaches) continue;
                for (uint32_t k = 0; k < targets.n; k++) {
                    an_ref r = w->refs.at[targets.at + k];
                    uint32_t slot = hidden_param(w, an_from_param(w, an_obj_of(r)));
                    if ((r & AN_CONST) || !slot || below_one(w, exempt, an_obj_of(r))) continue;
                    if (slot != AN_SOME_PARAM && !an_type_writes(w->an, held.type, w->b->slots[slot - 1].type)) continue;
                    an_via v = via_of(w, s, AN_ROLE_OTHER, -1);
                    an_say_given(w, s->o, slot, &v);
                    break;
                }
            }
        } else if (before) {
            retention_boundary(w, protected, e.access, 1, NULL);
            an_via current = via_of(w, s, AN_ROLE_OTHER, -1);
            given_below(w, s, e.access, &current, TC_OPS_NONE);
            handed(w, s, (an_set){ 0, 0 }, 0, 0, e.access);
            retained_written(w, s, protected);
            hidden_handed(w, s, retained_callbacks(w));
            handed(w, s, (an_set){ 0, 0 }, 0, 0, (an_set){ 0, 0 });
        } else if (!(e.mode & RETAIN_USE)) {
            retained_add(w, objects, e.mode, e.type);
            an_retention_note(w, objects, protected, e.mode, e.type);
        }
    }
    if (before) return;
    for (uint32_t i = 0; i < f->nretention; i++) {
        an_retention e = w->an->fretention.at[f->retention + i];
        if (!(e.mode & RETAIN_USE)) continue;
        e = retention_map(w, map, e, memo);
        if (!an_retention_active(w, &e)) continue;
        an_set objects = e.objects, protected = e.protected;
        an_retention_event(w, e);
        if (e.mode & RETAIN_RUN) hidden_handed(w, s, objects);
        if (!pure || !(e.mode & RETAIN_WRITE)) continue;
        an_set exempt = reach_from(w, protected, 1);
        for (uint32_t k = 0; k < objects.n; k++) {
            an_ref r = w->refs.at[objects.at + k];
            uint32_t slot = hidden_param(w, an_from_param(w, an_obj_of(r)));
            if ((r & AN_CONST) || !slot || below_one(w, exempt, an_obj_of(r))) continue;
            if (slot != AN_SOME_PARAM && !an_type_writes(w->an, e.type, w->b->slots[slot - 1].type)) continue;
            an_via v = via_of(w, s, AN_ROLE_OTHER, -1);
            an_say_given(w, s->o, slot, &v);
            break;
        }
    }
}

static int apply(an_walk *w, const an_site *s, int body, an_set recv, uint32_t args, int nargs, an_ref fn, int has_fn, uint32_t res, int nres) {
    struct tc_an *an = w->an;
    const an_facts *f = &an->facts[body];
    const tc_ops_body *t = &w->p->bodies[body];
    contract(w, s, body);
    hands(w, s, body);
    int ready = an_ready(w, body);
    if (ready <= 0) return ready ? -2 : 0;
    if (f->flags & AN_FACT_STRICT) return -2;
    if (an_covered(w, body, has_fn ? an_obj_of(fn) : UINT32_MAX, recv, args, nargs, 0)) { an->stats.nested++; return -1; }
    if (w->nested >= AN_MAX_NESTED) { an->stats.nested++; return -2; }
    if (f->flags == AN_FACT_READY && !f->nnodes && !f->nruns && !f->nretention && !f->nlefts && !f->nneeds) return 1;
    uint64_t key = applied_key(w, s, body, recv, args, nargs, fn, has_fn);
    uint32_t at = an_index_find(&w->mindex, w->memo.at, sizeof *w->memo.at, w->memo.n, key);
    const an_memo *m = at != UINT32_MAX ? &w->memo.at[at] : NULL;
    if (m && m->body == body && m->grow == an_stamp(w) && m->nres >= (uint32_t)nres) {
        for (int k = 0; k < nres; k++) gain(w, res, k, w->kept.at[m->res + (uint32_t)k]);
        return 1;
    }
    an_facts specialized;
    alias_fact_mark temporary = an_alias_mark(an);
    int aliases = an_alias_facts(w, s, body, f, recv, args, nargs, fn, has_fn, &specialized);
    if (aliases < 0) { an_alias_reset(an, temporary); return -2; }
    if (aliases) f = &specialized;
    if (f->flags & AN_FACT_STRICT) { an_alias_reset(an, temporary); return -2; }
    uint32_t map = an_room(w, (int)f->nnodes), first = w->kept.n;
    w->maps++;
    for (int k = 0; k < nres; k++) AN_PUSH(w->kept, ((an_set){ 0, 0 }));
    an_enter(w, body, has_fn ? an_obj_of(fn) : UINT32_MAX, recv, args, nargs, 0);
    an->stats.applied++;
    w->apps++;
    if (an_stores_outside(an, f)) an_exact_clear(w);
    /* a resume and a run happen at a time this place does not know: their facts join every time, so
     * what they read is not what the map holds here */
    int blind = s->held != 0 || s->salt != 0;
    w->blind += blind;
    for (uint32_t i = 0; i < f->nnodes; i++) an_map_node(w, s, body, f, map, i, recv, args, nargs, fn, has_fn);
    uint32_t nprior = 0;
    for (uint32_t i = 0; w->retained.n && hidden_param(w, AN_SOME_PARAM) && i < f->nretention; i++)
        if ((an->fretention.at[f->retention + i].mode & (RETAIN_GUARD | RETAIN_STORE)) == (RETAIN_GUARD | RETAIN_STORE)) nprior = w->retained.n;
    retention_prior *prior = nprior ? malloc(sizeof *prior * nprior) : NULL;
    if (nprior && !prior) abort();
    for (uint32_t i = 0; i < nprior; i++) {
        an_retained held = w->retained.at[i];
        prior[i] = (retention_prior){ held, reach_from(w, an_one(w, an_mk(held.obj, 0)), 1) };
    }
    retention_apply(w, s, f, map, 1, NULL, 0);
    an_map_edges(w, s, t, f, map, 1, 1);
    an_set field = aliases ? (an_set){ 0, 0 } : forwarding_field(w, body, f);
    for (int round = 0; f->nruns && apply_runs(w, s, body, f, map, field); round++) {
        if (round < 2) continue;
        an_remap_unknown(w, f, map);
        an->stats.nested++;
        break;
    }
    retention_apply(w, s, f, map, 2, prior, nprior);
    free(prior);
    if (f->nruns) an_map_edges(w, s, t, f, map, 1, 1);
    for (uint32_t i = 0; w->in == AN_IN_PARENT && i < f->nneeds; i++) {
        const an_need copy = an->fneeds.at[f->needs + i];
        const an_need *need = &copy;
        an_via v = via_of(w, s, AN_ROLE_OTHER, -1);
        if (need->kind >= AN_NEED_SHARED_WRITE) continue;
        w->ran = runs_node(an, f, need->p);
        an_need_check(w, &v, need, w->sets.at[map + need->p], w->sets.at[map + need->w], 0);
        w->ran = 0;
    }
    for (uint32_t i = 0; i < f->writes.n; i++) {
        an_ref r = an->frefs.at[f->writes.at + i];
        int arg, role = role_of(t, an->fnodes.at + f->nodes, an_obj_of(r), &arg);
        int stored = role == AN_ROLE_CAPTURE || (r & AN_LOOSE) || an_given_rooted(an->fnodes.at + f->nodes, an_obj_of(r));
        if (role == AN_ROLE_RECEIVER || (role == AN_ROLE_ARGUMENT && (s->mut & tc_ops_mut_bit(arg)))) stored = 0;
        if (s->constrained && (role == AN_ROLE_RECEIVER || role == AN_ROLE_ARGUMENT)) { w->flags |= AN_FACT_BREAKS; continue; }
        an_via v = via_of(w, s, role, arg);
        if (role == AN_ROLE_CAPTURE && !(r & AN_LOOSE)) {
            const an_obj *n = an_fact_node(an, f, an_obj_of(r));
            int inside = body;
            while (n->kind == AN_K_PART || n->kind == AN_K_REST) n = an_fact_node(an, f, (uint32_t)n->a);
            while (inside >= 0 && inside != w->body) inside = w->p->bodies[inside].parent;
            const uint32_t *at = &an->wrote[2 * (an->opbase[body] + (uint32_t)t->nops + (uint32_t)n->a)];
            if (inside >= 0 && at[0]) { v.line = at[0]; v.col = at[1]; }
            stored = 0;
        }
        w->unsure += !(r & AN_SURE);
        an_write(w, s->o, an_marked(w, w->sets.at[map + an_obj_of(r)], r & AN_LOOSE, stored ? AN_DIRECT | AN_KEPT : 0), &v);
        w->unsure -= !(r & AN_SURE);
    }
    for (uint32_t i = 0; i < f->swrites.n; i++) {
        an_ref r = an->frefs.at[f->swrites.at + i];
        an_via v = via_of(w, s, AN_ROLE_OTHER, -1);
        w->unsure += !(r & AN_SURE);
        an_swrite(w, s->o, w->sets.at[map + an_obj_of(r)], &v);
        w->unsure -= !(r & AN_SURE);
    }
    for (uint32_t i = 0; i < f->owrites.n; i++) {
        an_ref r = an->frefs.at[f->owrites.at + i];
        int in = w->in;
        const tc_op *in_at = w->in_at;
        an_via v = via_of(w, s, AN_ROLE_OTHER, -1);
        w->in = AN_IN_OWNER; w->in_at = in == AN_IN_OWNER ? in_at : s->o;
        w->unsure += !(r & AN_SURE);
        an_share_write(w, s->o, w->sets.at[map + an_obj_of(r)], &v);
        w->unsure -= !(r & AN_SURE);
        w->in = in; w->in_at = in_at;
    }
    an_set kept = resolved_field(w, map, field) ? (an_set){ 0, 0 } : an_map_edges(w, s, t, f, map, 0, 1);
    retention_apply(w, s, f, map, 0, NULL, 0);
    for (uint32_t i = 0; i < f->nneeds; i++) {
        const an_need copy = an->fneeds.at[f->needs + i];
        const an_need *need = &copy;
        if (need->kind < AN_NEED_SHARED_WRITE) continue;
        an_via v = via_of(w, s, AN_ROLE_OTHER, -1);
        uint32_t args = an_room(w, (int)need->nargs);
        for (uint32_t k = 0; k < need->nargs; k++) { an_set got = mapped(w, map, an->fsets.at[need->args + k]); w->sets.at[args + k] = got; }
        an_need_check(w, &v, need, w->sets.at[map + need->p], w->sets.at[map + need->w], args);
        w->sets.n = args;
    }
    for (uint32_t i = 0; i < 2 * f->nlefts; i++) {
        const an_left copy = an->flefts.at[f->lefts + i % f->nlefts];
        const an_left *l = &copy;
        if (!(l->flags & AN_SH_FROZEN) != i >= f->nlefts) continue;
        w->maybe += !(l->flags & AN_SH_SURE);
        uint32_t r = an_share_start(w, s->at, l->origin, an_map_sure(w, map, l->roots, 1), s->o->line, s->o->col, l->flags & AN_SH_FROZEN);
        w->maybe -= !(l->flags & AN_SH_SURE);
        an_share_holder(w, r, l->handle != UINT32_MAX ? w->sets.at[map + l->handle] : (an_set){ 0, 0 });
    }
    if (kept.n) an_share_inbound(w, kept);
    if (f->okeeps.n) {
        int in = w->in;
        const tc_op *in_at = w->in_at;
        w->in = AN_IN_OWNER; w->in_at = in == AN_IN_OWNER ? in_at : s->o;
        an_share_inbound(w, an_map_sure(w, map, f->okeeps, 1));
        w->in = in; w->in_at = in_at;
    }
    if (f->transfers.n) an_transfer(w, mapped(w, map, f->transfers));
    if (f->gives.n) an_share_gave(w, an_map_sure(w, map, f->gives, 1));
    an_share_gives(w, f->flags);
    for (int k = 0; k < nres && (uint32_t)k < f->nresults; k++) {
        an_set got = mapped(w, map, an->fsets.at[f->results + (uint32_t)k]);
        gain(w, res, k, got);
        int result_type_id = result_type(w, body, k);
        if (w->report && s->o && (result_type_id < 0 || (w->p->types[result_type_id].flags & TC_TYPEF_FN))) {
            an_set held = an_reach_stored(w, got);
            for (uint32_t i = 0; i < held.n; i++) {
                uint32_t obj = an_obj_of(w->refs.at[held.at + i]);
                if (w->objs.at[obj].flags & AN_F_FN) an_closure_check(w, s->o, obj);
            }
        }
        w->kept.at[first + (uint32_t)k] = got;
    }
    w->blind -= blind;
    exacts(w, s, body, f, map);
    an_memo done = { key, an_stamp(w), first, (uint32_t)nres, body };
    AN_PUSH(w->memo, done);
    an_index_put(&w->mindex, w->memo.at, sizeof *w->memo.at, w->memo.n, key);
    if (f->flags & AN_FACT_UNKNOWN) w->flags |= AN_FACT_UNKNOWN;
    w->nested--;
    w->sets.n = map;
    an_alias_reset(an, temporary);
    return 1;
}

static uint64_t body_mask(const tc_ops_body *t) {
    uint64_t mask = 0;
    for (int i = 0, param = 0; i < t->nslots; i++)
        if (t->slots[i].kind == TC_SLOT_PARAM) { if (t->slots[i].flags & TC_SLOTF_MUT) mask |= tc_ops_mut_bit(param); param++; }
    return mask;
}

static void handles(an_walk *w, const an_site *s, uint32_t args, int nargs, uint64_t mask) {
    for (int i = 0; s->values && i < nargs; i++) {
        int t = (mask & tc_ops_mut_bit(i)) && s->values[i] >= 0 ? tc_ops_type_of(w->b, s->values[i]) : TC_OPS_NONE;
        if (t < 0 || w->p->types[t].kind != TC_TYPE_HANDLE) continue;
        an_set v = arg(w, args, i);
        for (uint32_t k = 0; k < v.n; k++) {
            if (!(w->refs.at[v.at + k] & AN_CONST)) continue;
            const tc_op *at = &w->b->ops[w->def[s->values[i]]];
            an_say(w, at->line, at->col, TC_RULE_MUTABILITY_CONST_WRITE,
                   "this handle is read-only, through a 'let const' binding or const data, and '%.*s' takes it as 'mut'", s->namelen, s->name);
            break;
        }
    }
}

static void call_body(an_walk *w, const an_site *from, int body, an_set recv, uint32_t args, int nargs, an_ref fn, int has_fn, uint32_t res, int nres) {
    const tc_ops_body *t = &w->p->bodies[body];
    an_site site = *from, *s = &site;
    s->mut = body_mask(t);
    handles(w, s, args, nargs, s->mut);
    if (apply(w, s, body, recv, args, nargs, fn, has_fn, res, nres) < 0)
        unknown_target(w, s, recv, t->receiver >= 0 && !(t->flags & TC_BODYF_PURE), args, nargs, s->mut, res, nres, 0, 1, tc_fresh_closed(w->p, t));
}

int an_covering(const tc_ops_contract *c, int k) { return k < c->nfits ? c->fits[k] : TC_OPS_NONE; }

static void declared(an_walk *w, const an_site *from, const tc_ops_contract *c, an_set recv, uint32_t args, int nargs, uint32_t res, int nres) {
    int writable = (c->flags & TC_CONTRACTF_RECEIVER) && !(c->flags & TC_CONTRACTF_PURE), covered = 0;
    an_site site = *from, *s = &site;
    s->name = c->name; s->namelen = c->namelen; s->mut = c->mut;
    handles(w, s, args, nargs, s->mut);
    if (c->kind != TC_CONTRACT_INTERFACE) {
        unknown_target(w, s, recv, writable, args, nargs, c->mut, res, nres, c->kind == TC_CONTRACT_EXTERN, 0, 0);
        return;
    }
    an_via v = via_of(w, s, AN_ROLE_RECEIVER, -1);
    w->unsure++;
    if (writable) an_write(w, s->o, recv, &v);
    for (int i = 0; i < nargs; i++) {
        if (!(c->mut & tc_ops_mut_bit(i))) continue;
        v = via_of(w, s, AN_ROLE_ARGUMENT, i);
        an_write(w, s->o, arg(w, args, i), &v);
    }
    w->unsure--;
    int limit = 0, several = c->nfits > 1;
    w->maybe += several;
    for (int k = 0, body; (body = an_covering(c, k)) >= 0; k++) {
        if (apply(w, s, body, recv, args, nargs, 0, 0, res, nres) >= 0) covered++; else limit = 1;
    }
    w->maybe -= several;
    if (!covered || limit) unknown_target(w, s, recv, writable, args, nargs, c->mut, res, nres, c->nfits ? 0 : 2, limit, 0);
}

static int constrained(const an_walk *w, const tc_op *o) {
    const tc_ops_body *from = w->b->origin >= 0 ? &w->p->bodies[w->b->origin] : NULL, *t = &w->p->bodies[o->ref];
    if (!from || !w->an->constrained[w->b->origin] || !t->mname) return 0;
    for (int i = 0; i < from->nops; i++) {
        const tc_op *g = &from->ops[i];
        if (g->kind != TC_OP_CALL || g->part != TC_TARGET_OPERATOR || g->line != o->line || g->col != o->col) continue;
        if (from->names[g->ref].len == t->mnamelen && !memcmp(from->names[g->ref].s, t->mname, (size_t)t->mnamelen)) return 1;
    }
    return 0;
}

static int results(const tc_op *o) { return o->b > 1 ? o->b : o->res >= 0; }

static void take(an_walk *w, const tc_op *o, uint32_t res, int nres) {
    for (int k = 0; o->res >= 0 && k < nres; k++)
        w->val[o->res + k] = o->flags & TC_OPF_CONST ? an_marked(w, arg(w, res, k), AN_CONST, 0) : arg(w, res, k);
}

void an_call(an_walk *w, int at) {
    const tc_op *o = &w->b->ops[at];
    int nargs, nres = results(o);
    uint32_t args = an_args(w, o, &nargs), res = an_room(w, nres);
    an_set recv = an_value(w, o->a);
    an_site s = { o, at, w->b->pool + o->args + 1, NULL, 0, 0, 0, TC_OPS_NONE };
    an_share_given(w, recv);
    switch ((tc_ops_target)o->part) {
        case TC_TARGET_BODY:
            s.name = w->p->bodies[o->ref].mname ? w->p->bodies[o->ref].mname : w->p->bodies[o->ref].name;
            s.namelen = w->p->bodies[o->ref].mname ? w->p->bodies[o->ref].mnamelen : w->p->bodies[o->ref].namelen;
            s.constrained = constrained(w, o);
            if (s.constrained && breaks_contract(w, (int)o->ref)) w->flags |= AN_FACT_BREAKS;
            call_body(w, &s, (int)o->ref, recv, args, nargs, 0, 0, res, nres);
            break;
        case TC_TARGET_DECLARED: declared(w, &s, &w->p->contracts[o->ref], recv, args, nargs, res, nres); break;
        case TC_TARGET_OPERATOR: case TC_TARGET_UNKNOWN: case TC_TARGET_VALUE:
            s.name = w->b->names[o->ref].s; s.namelen = w->b->names[o->ref].len;
            unknown_target(w, &s, recv, o->part == TC_TARGET_UNKNOWN, args, nargs, 0, res, nres, o->part == TC_TARGET_OPERATOR, 0, 0);
            break;
    }
    take(w, o, res, nres);
}

static void protect_output(an_walk *w, an_set output, an_set fns) {
    if (!an_some_param(w)) return;
    an_set exposed = an_reach_all(w, output);
    uint32_t previous;
    do {
        previous = exposed.n;
        an_set current = exposed;
        for (uint32_t k = 0; k < current.n; k++) {
            uint32_t obj = an_obj_of(w->refs.at[current.at + k]);
            uint32_t root = an_root(w, obj);
            if (w->objs.at[root].kind != AN_K_GIVEN) continue;
            for (uint32_t i = 0; i < w->result_sources.n; i++) {
                an_source source = w->result_sources.at[i];
                if (source.obj == root) exposed = an_union(w, exposed, an_reach_all(w, source.from));
            }
        }
    } while (exposed.n != previous);
    for (uint32_t k = 0; k < exposed.n; k++) {
        uint32_t obj = an_obj_of(w->refs.at[exposed.at + k]);
        uint32_t root = an_root(w, obj);
        if (w->objs.at[root].kind != AN_K_INPUT || !an_from_param(w, obj)) continue;
        for (uint32_t t = 0; t < fns.n; t++)
            an_need_add(w, AN_NEED_CALLED, obj, an_obj_of(w->refs.at[fns.at + t]), 0, 0, 0);
    }
}

static void run_record(an_walk *w, const an_site *s, int32_t origin, an_set fns, uint32_t args, int nargs, uint64_t mask, int nres, uint32_t unseen) {
    an_run *run = NULL;
    int site = made_site(s);
    uint32_t owner = w->in == AN_IN_OWNER, several = w->loops > 0 || s->several;
    uint32_t repeated = w->loops > 0 || s->repeated;
    for (uint32_t i = 0; i < w->runs.n && !run; i++)
        if (w->runs.at[i].site == site && w->runs.at[i].origin == origin && w->runs.at[i].nargs == (uint32_t)nargs && w->runs.at[i].owner == owner) run = &w->runs.at[i];
    if (!run) {
        an_run fresh = { site, origin, { 0, 0 }, w->runargs.n, (uint32_t)nargs, (uint32_t)nres, (uint32_t)s->type, mask, owner, several, unseen, s->salt, (uint32_t)s->resume, repeated, 0, 0 };
        for (int i = 0; i < nargs; i++) AN_PUSH(w->runargs, ((an_set){ 0, 0 }));
        AN_PUSH(w->runs, fresh);
        run = &w->runs.at[w->runs.n - 1];
        w->grow++;
    }
    for (uint32_t i = 0; i < w->writable_edges.n; i++)
        an_run_store(w, run, w->edges.at[w->writable_edges.at[i]]);
    if (s->pending) replay_stores(w, s->pending, s->pending_map, run, s->pending_memo);
    for (uint32_t j = run->stores; j; j = w->runstores.at[j - 1].edge.next)
        protect_output(w, w->runstores.at[j - 1].edge.to, fns);
    for (uint32_t j = 0; j < w->input_edges.n; j++) {
        an_edge edge = w->edges.at[w->input_edges.at[j]];
        if (edge.part == AN_P_HELD && (edge.flags & AN_E_STORED) && an_alias_input(w->b, w->objs.at, edge.obj))
            protect_output(w, edge.to, fns);
    }
    if (run->path != s->salt) several = 1;       /* two runs of a callee arrive at this one place */
    if (run->path != s->salt) repeated = 1;
    if (repeated && !run->repeated) { run->repeated = 1; w->grow++; }
    if (several && !run->several) { run->several = 1; w->grow++; }
    if (run->unseen && !unseen) { run->unseen = 0; w->grow++; }
    an_set all = an_union(w, run->fn, fns);
    if (all.n != run->fn.n) w->grow++;
    run->fn = all; run->mask |= mask;
    for (int i = 0; i < nargs; i++) {
        all = an_union(w, w->runargs.at[run->args + (uint32_t)i], arg(w, args, i));
        if (all.n != w->runargs.at[run->args + (uint32_t)i].n) w->grow++;
        w->runargs.at[run->args + (uint32_t)i] = all;
    }
}

static int retention_has_snapshot(const an_walk *w) {
    return w->input_edges.n || w->retention_access;
}

static void unknown_run(an_walk *w, const an_site *s, int32_t origin, an_set fns, uint32_t args, int nargs, uint64_t mask, uint32_t res, int nres, int limit) {
    an_site actual;
    if (!limit && !s->resume && fns.n == 1) {
        const an_obj *obj = &w->objs.at[an_obj_of(w->refs.at[fns.at])];
        if (obj->kind == AN_K_INPUT && w->b->slots[obj->a].kind == TC_SLOT_PARAM) {
            int index = obj->a - (w->b->receiver >= 0);
            const tc_type *ty = w->b->params && index >= 0 && index < w->b->nparams ? w->b->params[index].type : NULL;
            if (ty && ty->kind == TC_T_NAME) {
                const tc_method *m = w->b->method;
                const tc_decl *d = w->b->decl;
                const tc_generic *g = m ? m->generics : d ? d->generics : NULL;
                int count = m ? m->ngenerics : d ? d->ngenerics : 0;
                for (int j = 0; j < count; j++)
                    if (g[j].namelen == ty->namelen && !memcmp(g[j].name, ty->name, (size_t)ty->namelen)) {
                        ty = g[j].constraint;
                        break;
                    }
            }
            if (ty && ty->kind == TC_T_FN) {
                actual = *s;
                actual.flow_type = ty;
                s = &actual;
            }
        }
    }
    int here = 0, held = 0, said = 0, parent = w->in == AN_IN_PARENT, pure = parent && (w->b->flags & TC_BODYF_PURE) && w->b->receiver >= 0;
    an_set all = { 0, 0 };
    uint32_t mark = w->tmp.n;
    an_exact_clear(w);
    for (uint32_t i = 0; i < fns.n; i++) {
        an_ref r = w->refs.at[fns.at + i];
        int kind = w->objs.at[an_root(w, an_obj_of(r))].kind, known = kind == AN_K_INPUT || kind == AN_K_GIVEN;
        int kept = (r & (AN_CONST | AN_DIRECT)) || an_of_global(w, an_obj_of(r));
        if (known) AN_PUSH(w->tmp, r); else here = 1;
        if (!kept && !known) held = 1;
        if (pure && known) an_need_add(w, AN_NEED_CALLED, an_obj_of(w->refs.at[w->init[w->b->receiver].at]), an_obj_of(r), 0, 0, 0);
        /* a resume is no write of the instance for the `mut` rule (rules 2.11): only a call counts as its own run */
        if (known && parent) an_indirect_needs(w, AN_NEED_INDIRECT_RUN, an_obj_of(r), !(s->o && s->o->kind == TC_OP_RESUME));
        else if (pure && !kept && an_writers(w->an, s->type))
            an_say(w, s->o->line, s->o->col, TC_RULE_MUTABILITY_CONST_WRITE, "'%.*s' may reach what parameter 'this' reaches: no proof that they are separate", s->namelen, s->name);
        if (parent && (r & AN_CONST) && !known && kind != AN_K_GLOBAL && !said && an_writers(w->an, s->type)) {
            an_say(w, s->o->line, s->o->col, TC_RULE_MUTABILITY_CONST_WRITE,
                   "this function is read through const data, and a function value of its type writes what it captures");
            said = 1;
        }
    }
    an_set later = an_seal(w, mark);
    int child = w->in == AN_IN_CHILD;
    an_share_run(w, later, args, nargs, mask);
    w->quiet = !here && parent;
    w->unsure++;
    for (int i = 0; i < nargs; i++) {
        if (limit || flow_source(w,s,i)) all = an_union(w, all, passed_access(w, s, arg(w, args, i), i));
        if (!(mask & tc_ops_mut_bit(i))) continue;
        an_via v = via_of(w, s, AN_ROLE_ARGUMENT, i);
        an_write(w, s->o, arg(w, args, i), &v);
    }
    w->unsure--;
    w->quiet = 0;
    if (retention_has_snapshot(w)) {
        an_retention boundary = { .guard = fns, .args = w->retention_args.n, .nargs = (uint32_t)nargs, .mask = mask };
        for (int i = 0; i < nargs; i++) AN_PUSH(w->retention_args, arg(w, args, i));
        retention_boundary(w, (an_set){ 0, 0 }, current_access(w, s->resume ? fns : (an_set){ 0, 0 }, args, nargs, mask), 0, &boundary);
    }
    retained_written(w, s, (an_set){ 0, 0 });
    hidden_handed(w, s, retained_callbacks(w));
    handed(w, s, (an_set){ 0, 0 }, args, nargs, an_union(w, (an_set){ 0, 0 }, s->resume ? kept_roots(w, 1) : (an_set){ 0, 0 }));
    for (int i = 0; i < nargs; i++) {
        if (!(mask & tc_ops_mut_bit(i))) continue;
        an_via v = via_of(w, s, AN_ROLE_ARGUMENT, i);
        given_below(w, s, arg(w, args, i), &v, input_type(w, s, i));
    }
    if (s->resume && parent && an_some_param(w)) kept_written(w, s);
    if (s->resume) keep(w, args, nargs, mask);
    an_set kept = an_union(w, all, bare(w, fns)), from = an_union(w, data_given(w, s, (an_set){ 0, 0 }, args, nargs), fns_given(w, fns));
    an_named_reach(w, kept);
    for (int i = 0; i < nargs; i++)
        for (uint32_t k = 0; (mask & tc_ops_mut_bit(i)) && k < arg(w, args, i).n; k++) {
            uint32_t obj = an_obj_of(w->refs.at[arg(w, args, i).at + k]);
            an_hold(w, obj, AN_P_HELD, !here && !child && has_outside(w, an_one(w, an_mk(obj, 0))) ? all : kept, possible_store(w, s, i, all));
        }
    if (held) w->flags |= AN_FACT_UNKNOWN;
    if (child && later.n) { here = 1; later = (an_set){ 0, 0 }; }
    if (here || limit) an_transfer(w, all);
    else w->local_flow = an_union(w, w->local_flow, all);
    if (later.n) run_record(w, s, origin, later, args, nargs, mask, nres, w->unsure > 0);
    an_set results = { 0, 0 };
    for (int k = 0; k < nres; k++) {
        if (later.n) {
            uint32_t given = an_object(w, AN_K_GIVEN, made_site(s), origin, k);
            if (limit) {
                an_hold(w, given, AN_P_ANY, may_give(w, s, (an_set){ 0, 0 }, args, nargs, k, limit, 1), 0);
                gain(w, res, k, may_give(w, s, (an_set){ 0, 0 }, args, nargs, k, limit, 0));
            }
            gain(w, res, k, an_one(w, an_mk(given, 0)));
            if (all.n) AN_PUSH(w->result_sources, ((an_source){ given, all }));
            param_mark(w, s, given, from, k);
            results = an_union(w, results, an_one(w, an_mk(given, 0)));
        }
        if (!here) continue;
        uint32_t obj = opaque_result(w, s, origin, k, limit);
        an_hold(w, obj, AN_P_HELD, kept, 0);
        param_mark(w, s, obj, from, k);
        an_hold(w, obj, AN_P_ANY, may_give(w, s, (an_set){ 0, 0 }, args, nargs, k, limit, 1), 0);
        gain(w, res, k, may_give(w, s, (an_set){ 0, 0 }, args, nargs, k, limit, 0));
        gain(w, res, k, an_one(w, an_mk(obj, 0)));
        results = an_union(w, results, an_one(w, an_mk(obj, 0)));
    }
    if (!limit && results.n && fresh_result(w, s)) results.n = 0;
    held_results(w, (an_set){ 0, 0 }, args, nargs, mask, results);
    retained_given(w, s, (an_set){ 0, 0 }, 0, args, nargs, results, 0);
}

static void resume_made(an_walk *w, const an_site *s, int32_t origin, an_ref r, uint32_t args, int nargs, uint64_t mask, uint32_t res, int nres) {
    uint32_t obj = an_obj_of(r), all = an_room(w, nargs);
    an_swrite(w, s->o, an_one(w, r), NULL);
    for (int k = 0; k < nargs; k++) {
        an_hold(w, obj, AN_P_ARG + (uint32_t)k, arg(w, args, k), 0);
        const an_edge *e = an_edge_of(w, obj, AN_P_ARG + (uint32_t)k);
        if (e) gain(w, all, k, e->to);
    }
    for (int k = 0; w->in == AN_IN_OWNER && k < nargs; k++) an_share_inbound(w, an_sure_of(w, arg(w, args, k)));
    an_set fns = an_read(w, an_one(w, r), AN_P_COROFN);
    an_site kept = *s;
    kept.held = an_held_key(obj); kept.keyall = 0; kept.salt = 0;
    {   /* an instance made in a loop is another instance each round: what it keeps is not one object */
        an_obj inst = w->objs.at[obj];
        if ((an_more(w, obj) & AN_M_SEVERAL) || (inst.kind == AN_K_MADE && (inst.a < 0 || inst.a >= w->b->nops || (w->opf.at[inst.a] & AN_OP_LOOP)))) kept.instances = 1;
    }
    if (fns.n) run_set(w, &kept, origin, fns, all, nargs, mask, res, nres);
    uint32_t mark = w->tmp.n;
    for (uint32_t i = 0; i < w->objs.n; i++) if (w->objs.at[i].kind == AN_K_MADE && w->objs.at[i].a == kept.held) AN_PUSH(w->tmp, an_mk(i, 0));
    an_hold(w, obj, AN_P_KEPT, an_seal(w, mark), 0);
    w->sets.n = all;
}

static void run_set(an_walk *w, const an_site *s, int32_t origin, an_set fns, uint32_t args, int nargs, uint64_t mask, uint32_t res, int nres) {
    uint32_t mark = w->tmp.n;
    int limit = 0, several = fns.n > 1;
    w->maybe += several;
    for (uint32_t i = 0; i < fns.n; i++) {
        an_ref r = w->refs.at[fns.at + i];
        an_obj ob = w->objs.at[an_obj_of(r)];
        if (ob.kind == AN_K_MADE && (ob.flags & AN_F_CORO) && w->nested >= AN_MAX_NESTED) {
            w->an->stats.nested++;
            AN_PUSH(w->tmp, r); limit = 1;
            continue;
        }
        if (ob.kind == AN_K_MADE && (ob.flags & AN_F_CORO)) {
            uint32_t at = w->tmp.n - mark;
            resume_made(w, s, origin, r, args, nargs, mask, res, nres);
            w->tmp.n = mark + at;
            continue;
        }
        if ((ob.flags & AN_F_NONE) || (ob.kind == AN_K_MADE && !(ob.flags & (AN_F_FN | AN_F_BLOB)))) continue;
        if (ob.kind != AN_K_MADE || !(ob.flags & AN_F_FN)) { AN_PUSH(w->tmp, r); continue; }
        if (ob.fn >= 0) {
            if (apply(w, s, ob.fn, (an_set){ 0, 0 }, args, nargs, r, 1, res, nres) < 0) { AN_PUSH(w->tmp, r); limit = 1; }
        } else declared(w, s, &w->p->contracts[-2 - ob.fn], (an_set){ 0, 0 }, args, nargs, res, nres);
    }
    an_set rest = an_seal(w, mark);
    w->unsure += limit;
    if (rest.n) unknown_run(w, s, origin, rest, args, nargs, mask, res, nres, limit);
    w->unsure -= limit;
    w->maybe -= several;
}

void an_run_op(an_walk *w, int at) {
    const tc_op *o = &w->b->ops[at];
    int nargs, nres = results(o);
    uint32_t args = an_args(w, o, &nargs), res = an_room(w, nres);
    an_site s = { o, at, w->b->pool + o->args + 1, "this function", 13, an_mask(w->b, o->ref), 0, tc_ops_type_of(w->b, o->a) };
    handles(w, &s, args, nargs, s.mut);
    run_set(w, &s, (int32_t)an_origin(w, at), an_value(w, o->a), args, nargs, s.mut, res, nres);
    take(w, o, res, nres);
}

void an_makecoro(an_walk *w, int at) {
    const tc_op *o = &w->b->ops[at];
    uint32_t obj = an_made(w, at, (int32_t)an_origin(w, at), 0, AN_F_CORO);
    an_hold(w, obj, AN_P_COROFN, an_value(w, o->a), 0);
    if (o->res >= 0) w->val[o->res] = an_one(w, an_mk(obj, 0));
}

void an_resume(an_walk *w, int at) {
    const tc_op *o = &w->b->ops[at];
    int nargs, nres = results(o);
    uint32_t args = an_args(w, o, &nargs), res = an_room(w, nres), mark = w->tmp.n;
    an_set inst = an_value(w, o->a);
    an_site s = { o, at, w->b->pool + o->args + 1, "this coroutine", 14, an_mask(w->b, o->ref), 0, tc_ops_type_of(w->b, o->a) };
    s.resume = 1;
    handles(w, &s, args, nargs, s.mut);
    for (uint32_t i = 0; i < inst.n; i++) {
        an_ref r = w->refs.at[inst.at + i];
        uint32_t obj = an_obj_of(r), at2 = w->tmp.n - mark;
        if (w->objs.at[obj].kind != AN_K_MADE || !(w->objs.at[obj].flags & AN_F_CORO)) { an_swrite(w, o, an_one(w, r), NULL); AN_PUSH(w->tmp, r); continue; }
        resume_made(w, &s, (int32_t)an_origin(w, at), r, args, nargs, s.mut, res, nres);
        w->tmp.n = mark + at2;
    }
    an_set rest = an_seal(w, mark);
    if (rest.n) unknown_run(w, &s, (int32_t)an_origin(w, at), rest, args, nargs, s.mut, res, nres, 0);
    take(w, o, res, nres);
}

void an_gain(an_walk *w, uint32_t res, int k, an_set v) { gain(w, res, k, v); }

an_set an_map_set(an_walk *w, uint32_t map, an_set s) { return mapped(w, map, s); }

an_set an_map_sure(an_walk *w, uint32_t map, an_set s, int mode) {
    const struct tc_an *an = w->an;
    uint32_t mark = w->tmp.n;
    for (uint32_t i = 0; i < s.n; i++) {
        an_ref r = an->frefs.at[s.at + i];
        an_set v = w->sets.at[map + an_obj_of(r)];
        int one = v.n && (mode == 2 || (r & AN_SURE));
        for (uint32_t k = 1; one && k < v.n; k++) one = an_obj_of(w->refs.at[v.at + k]) == an_obj_of(w->refs.at[v.at]);
        if (one && mode && !an_one_object(w, an_obj_of(w->refs.at[v.at]))) one = 0;
        AN_ROOM(w->tmp, v.n);
        for (uint32_t k = 0; k < v.n; k++) w->tmp.at[w->tmp.n++] = an_mk(an_obj_of(w->refs.at[v.at + k]), one ? AN_SURE : 0);
    }
    return an_seal(w, mark);
}

int an_apply(an_walk *w, const an_site *s, int body, an_set recv, uint32_t args, int nargs, an_ref fn, int has_fn, uint32_t res, int nres) {
    return apply(w, s, body, recv, args, nargs, fn, has_fn, res, nres);
}

void an_run_set(an_walk *w, const an_site *s, int32_t origin, an_set fns, uint32_t args, int nargs, uint64_t mask, uint32_t res, int nres) {
    run_set(w, s, origin, fns, args, nargs, mask, res, nres);
}
