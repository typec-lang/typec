#include "tc_fresh.h"

int tc_fresh_closed(const tc_ops *p, const tc_ops_body *b) {
    const tc_ops_body *seen[64] = { b };
    int count = 1;
    for (int i = 0; i < count; i++) {
        const tc_ops_body *body = seen[i];
        if (body->ncaptures || (body->flags & TC_BODYF_CORO)) return 0;
        for (int j = 0; j < body->nops; j++) {
            const tc_op *o = &body->ops[j];
            switch (o->kind) {
                case TC_OP_NEW:
                    if ((o->flags & TC_OPF_PUBLISH) || o->part == TC_NEW_COPY) return 0;
                    break;
                case TC_OP_CALL: {
                    if (o->part != TC_TARGET_BODY) return 0;
                    const tc_ops_body *target = &p->bodies[o->ref];
                    int k = 0;
                    while (k < count && seen[k] != target) k++;
                    if (k < count) break;
                    if (count == (int)(sizeof seen / sizeof *seen)) return 0;
                    seen[count++] = target;
                    break;
                }
                case TC_OP_MAKEFN: case TC_OP_RUN: case TC_OP_SPAWN: case TC_OP_AWAIT:
                case TC_OP_AWAITALL: case TC_OP_MAKECORO: case TC_OP_RESUME: case TC_OP_PUBLISH:
                case TC_OP_SEND: case TC_OP_OWNER: case TC_OP_ASK: case TC_OP_POST:
                case TC_OP_GLOBAL: case TC_OP_YIELD: return 0;
                default: break;
            }
        }
    }
    return 1;
}

static int body_promises_new(const tc_ops_body *b) {
    const tc_type *t = b->kind == TC_BODY_LAMBDA ? (b->expr ? b->expr->type : NULL) :
                       b->method ? b->method->ret : b->decl ? b->decl->ret : NULL;
    return t && t->returns_new;
}

int tc_fresh_call(const tc_ops *p, const tc_ops_body *b, const tc_op *o) {
    if (!o) return 0;
    if (o->kind == TC_OP_RUN) {
        int type = tc_ops_type_of(b, o->a);
        return type >= 0 && tc_sem_returns_new(p->types[type].sem);
    }
    if (o->kind != TC_OP_CALL) return 0;
    if (o->part == TC_TARGET_BODY) return body_promises_new(&p->bodies[o->ref]);
    if (o->part != TC_TARGET_DECLARED) return 0;
    const tc_ops_contract *c = &p->contracts[o->ref];
    const tc_type *ret = c->method ? c->method->ret : c->fn ? c->fn->ret : NULL;
    return (ret && ret->returns_new) || tc_sem_returns_new(c->signature);
}

int tc_fresh_published_init(const tc_ops_body *b, const an_obj *v) {
    return v->kind == AN_K_MADE && v->a >= 0 && v->a < b->nops &&
           b->ops[v->a].kind == TC_OP_NEW && (b->ops[v->a].flags & TC_OPF_PUBLISH);
}

int tc_fresh_root(const an_walk *w, uint32_t obj) {
    const an_obj *v = &w->objs.at[obj];
    if ((v->kind != AN_K_MADE && v->kind != AN_K_GIVEN) || v->a < 0 || v->a >= w->b->nops) return 0;
    const tc_op *op = &w->b->ops[v->a];
    if (op->res < 0 || !tc_fresh_call(w->p, w->b, op)) return 0;
    an_set roots = w->val[op->res];
    for (uint32_t j = 0; j < roots.n; j++)
        if (an_obj_of(w->refs.at[roots.at + j]) == obj) return 1;
    return 0;
}

int tc_fresh_destination(tc_an *an, const tc_ops_body *b, const an_facts *f, uint32_t obj) {
    const an_obj *v = an_fact_node(an, f, obj);
    if (v->kind == AN_K_MADE && v->a >= 0 && v->a < b->nops) {
        const tc_op *op = &b->ops[v->a];
        if (op->kind == TC_OP_NEW) return !(op->flags & TC_OPF_PUBLISH) && op->part != TC_NEW_COPY;
    }
    uint32_t lo = f->fresh.at, hi = lo + f->fresh.n;
    while (lo < hi) {
        uint32_t mid = lo + (hi - lo) / 2;
        uint32_t candidate = an_obj_of(an->frefs.at[mid]);
        if (candidate == obj) return 1;
        if (obj < candidate) hi = mid;
        else lo = mid + 1;
    }
    return 0;
}

static int publish(const tc_an *an, uint8_t *shared, an_set set) {
    int changed = 0;
    for (uint32_t k = 0; k < set.n; k++) {
        uint32_t obj = an_obj_of(an->frefs.at[set.at + k]);
        if (!shared[obj]) { shared[obj] = 1; changed = 1; }
    }
    return changed;
}

static int check_result(tc_an *an, const tc_ops_body *b, const an_facts *f) {
    if (f->flags & AN_FACT_STRICT) return 0;
    if (!f->nresults) return 1;
    uint8_t *shared = calloc(f->nnodes + 1, sizeof *shared);
    if (!shared) abort();
    for (uint32_t i = 0; i < f->nnodes; i++) {
        const an_obj *n = an_fact_node(an, f, i);
        if (n->kind == AN_K_MADE && !(n->flags & AN_F_BLOB) && !tc_fresh_published_init(b, n)) continue;
        shared[i] = !tc_fresh_destination(an, b, f, i);
    }
    publish(an, shared, f->transfers);
    publish(an, shared, f->local_flow);
    int changed;
    do {
        changed = 0;
        for (uint32_t j = 0; j < f->nedges; j++) {
            const an_edge *e = &an->fedges.at[f->edges + j];
            if (shared[e->obj]) changed |= publish(an, shared, e->to);
        }
    } while (changed);
    int valid = 1;
    for (uint32_t j = 0; j < f->nresults; j++) {
        an_set result = an->fsets.at[f->results + j];
        if (!result.n) valid = 0;
        for (uint32_t k = 0; k < result.n; k++) {
            uint32_t obj = an_obj_of(an->frefs.at[result.at + k]);
            if (shared[obj] || !tc_fresh_destination(an, b, f, obj)) valid = 0;
        }
    }
    free(shared);
    return valid;
}

void tc_fresh_check(tc_an *an) {
    for (int i = 0; i < an->p->nbodies; i++) {
        const tc_ops_body *b = &an->p->bodies[i];
        if (!an->judged[i] || b->kind > TC_BODY_NESTED || !body_promises_new(b)) continue;
        if (check_result(an, b, &an->facts[i])) continue;
        tc_an_diag d = { .path = b->src ? b->src : "", .line = b->line, .col = b->col,
                         .rule = TC_RULE_MUTABILITY_FRESH };
        snprintf(d.msg, sizeof d.msg, "'-> new' requires a newly allocated result that has not been published");
        AN_PUSH(an->diags, d);
    }
}
