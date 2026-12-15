#include "tc_fresh.h"
#define STAR_SELF (UINT64_C(1) << 62)
enum { STAR_WIDTH = 62 };

static uint64_t star_bit(int index, int first) {
    return index >= first && index - first < STAR_WIDTH ? UINT64_C(1) << (index - first) : 0;
}

static uint64_t star_set(tc_an *an, const uint64_t *sources, an_set set) {
    uint64_t bits = 0;
    for (uint32_t j = 0; j < set.n; j++)
        bits |= sources[an_obj_of(an->frefs.at[set.at + j])];
    return bits;
}

static uint64_t star_summary(tc_an *an, const tc_ops_body *b, const an_facts *f, int first, uint64_t *hidden) {
    if (!f->nnodes || (!f->nedges && !f->nresults && !f->transfers.n && !f->local_flow.n)) return 0;
    uint64_t small_src[16] = { 0 };
    uint32_t small_root[16];
    uint64_t *src = f->nnodes <= 16 ? small_src : calloc(f->nnodes, sizeof *src);
    uint32_t *root = f->nnodes <= 16 ? small_root : malloc(f->nnodes * sizeof *root);
    if (!src || !root) abort();
    const an_obj *nodes = an->fnodes.at + f->nodes;
    int offset = b->receiver >= 0, closed = -1;
    for (uint32_t i = 0; i < f->nnodes; i++) {
        uint32_t r = i;
        while (nodes[r].kind == AN_K_PART || nodes[r].kind == AN_K_REST) r = (uint32_t)nodes[r].a;
        root[i] = r;
        if (nodes[r].kind != AN_K_INPUT) continue;
        int j = nodes[r].a;
        if (b->slots[j].kind == TC_SLOT_RECEIVER) src[i] = first ? 0 : STAR_SELF;
        if (b->slots[j].kind == TC_SLOT_PARAM && j >= offset) src[i] = star_bit(j - offset, first);
    }
    int changed;
    do {
        changed = 0;
        for (uint32_t j = 0; j < f->nedges; j++) {
            const an_edge *e = &an->fedges.at[f->edges + j];
            if (e->part == AN_P_HELD) continue;
            uint64_t add = star_set(an, src, e->to);
            if (add & ~src[e->obj]) { src[e->obj] |= add; changed = 1; }
        }
        for (uint32_t i = 0; i < f->nnodes; i++) {
            const an_obj *r = &nodes[root[i]];
            if (root[i] != i) {
                uint32_t parent = (uint32_t)nodes[i].a;
                if (src[i] & ~src[parent]) { src[parent] |= src[i]; changed = 1; }
            }
            if (r->kind != AN_K_GIVEN) continue;
            for (uint32_t j = 0; j < f->nruns; j++) {
                const an_run *run = &an->fruns.at[f->runs + j];
                if (r->a != run->site || r->b != run->origin) continue;
                const tc_sem *fn = run->type < (uint32_t)an->p->ntypes ? an->p->types[run->type].sem : NULL;
                if (fn && fn->kind == TCS_NOMINAL && fn->decl == &tc_b_coroutine && fn->nmembers) fn = fn->members[0];
                for (uint32_t a = 0; a < run->nargs; a++) {
                    if (fn && fn->kind == TCS_FUNCTION && !tc_sem_param_flow(fn, (int)a)) continue;
                    uint64_t add = star_set(an, src, an->fsets.at[run->args + a]);
                    if (add & ~src[i]) { src[i] |= add; changed = 1; }
                }
            }
        }
    } while (changed);
    uint64_t out = star_set(an, src, f->transfers) | star_set(an, src, f->local_flow);
    for (uint32_t j = 0; j < f->nresults; j++)
        out |= star_set(an, src, an->fsets.at[f->results + j]);
    for (uint32_t j = 0; j < f->nedges; j++) {
        const an_edge *e = &an->fedges.at[f->edges + j];
        const an_obj *r = &nodes[root[e->obj]];
        if (e->part == AN_P_HELD && (!(e->flags & AN_E_STORED) || r->kind == AN_K_INPUT)) continue;
        uint64_t add = star_set(an, src, e->to);
        if (!add) continue;
        if (r->kind == AN_K_INPUT) {
            int k = r->a;
            const tc_ops_slot *q = &b->slots[k];
            if (q->kind == TC_SLOT_PARAM && k >= offset) add &= ~star_bit(k - offset, first);
            if (q->kind == TC_SLOT_RECEIVER) add &= ~STAR_SELF;
            if (q->kind == TC_SLOT_CAPTURE) *hidden |= add;
            else out |= add;
        } else if ((r->kind == AN_K_GIVEN && (e->part != AN_P_ANY || (e->flags & AN_E_STORED))) ||
                   r->kind == AN_K_GLOBAL ||
                   (r->kind == AN_K_MADE && ((e->flags & AN_E_STORED) || tc_fresh_published_init(b, r)))) {
            if (r->kind != AN_K_GLOBAL && tc_fresh_destination(an, b, f, e->obj)) continue;
            if (r->kind == AN_K_MADE && !tc_fresh_published_init(b, r)) {
                if (closed < 0) closed = tc_fresh_closed(an->p, b);
                if (closed) continue;
            }
            *hidden |= add;
        }
    }
    if (src != small_src) { free(src); free(root); }
    return out;
}

static void star_error(tc_an *an, const tc_ops_body *b, int first, const char *why, uint64_t bits) {
    tc_an_diag d = { .path = b->src ? b->src : "", .line = b->line, .col = b->col, .rule = TC_RULE_MUTABILITY_FLOW };
    if (bits & STAR_SELF) snprintf(d.msg, sizeof d.msg, "%s (receiver)", why);
    else {
        while (!(bits & 1)) { bits >>= 1; first++; }
        snprintf(d.msg, sizeof d.msg, "%s (parameter %d)", why, first + 1);
    }
    AN_PUSH(an->diags, d);
}

static void star_finish(tc_an *an) {
    const tc_ops *p = an->p;
    tc_fresh_check(an);
    for (int i = 0; i < p->nbodies; i++) {
        const tc_ops_body *b = &p->bodies[i];
        if (!an->judged[i] || b->kind > TC_BODY_NESTED) continue;
        int first = 0;
        do {
            uint64_t hidden = 0;
            uint64_t out = star_summary(an, b, &an->facts[i], first, &hidden);
            if (b->method && b->method->flows_self) out &= ~STAR_SELF;
            for (int j = first; b->params && j < b->nparams && j < first + STAR_WIDTH; j++)
                if (b->params[j].flows) out &= ~star_bit(j, first);
            if (hidden) star_error(an, b, first, "input reaches hidden or potentially shared storage", hidden);
            if (out && !(b->flags & TC_BODYF_WHEN))
                star_error(an, b, first, "add * to the input that may flow out of the call", out);
            first += STAR_WIDTH;
        } while (first < b->nparams);
    }
}
