#include <stdlib.h>
#include <string.h>

#include "tc_ops.h"

typedef struct verify {
    const tc_ops *p;
    const tc_ops_body *b;
    FILE *out;
    int at, faults;
    int *part;
    int *open, *opener, *last, nopen, parts;
    char *set;
} verify;

static void fault(verify *v, const char *why) {
    v->faults++;
    if (v->out) fprintf(v->out, "invalid: %.*s operation %d: %s\n", v->b->namelen, v->b->name, v->at, why);
}

static void use(verify *v, int value) {
    if (value == TC_OPS_NONE) return;
    if (value < 0 || value >= v->b->nvalues || v->part[value] < 0) { fault(v, "a value that no operation made"); return; }
    for (int i = v->nopen - 1; i >= 0; i--) if (v->open[i] == v->part[value]) return;
    if (v->part[value]) fault(v, "a value made in a block that has ended");
}

static void make(verify *v, int value) {
    if (value < 0 || value >= v->b->nvalues) { fault(v, "a result id outside the body"); return; }
    if (v->part[value] >= 0) fault(v, "a value made twice");
    v->part[value] = v->nopen ? v->open[v->nopen - 1] : 0;
}

static int list(verify *v, uint32_t at) {
    const tc_ops_body *b = v->b;
    if (at >= (uint32_t)b->npool || b->pool[at] < 0 || at + (uint32_t)b->pool[at] >= (uint32_t)b->npool) { fault(v, "a list outside the pool"); return 0; }
    return b->pool[at];
}

static void uses(verify *v, uint32_t at, int step) {
    int n = list(v, at);
    for (int i = 0; i < n; i += step) use(v, v->b->pool[at + 1 + i]);
    for (int i = 1; step == 2 && i < n; i += 2)
        if (v->b->pool[at + 1 + i] >= v->b->nnames) fault(v, "a field name outside the body");
}

static void target(verify *v, const tc_op *o) {
    const tc_ops *p = v->p;
    const tc_ops_body *b = v->b;
    int n = list(v, o->args), call = o->kind == TC_OP_CALL;
    switch ((tc_ops_target)o->part) {
        case TC_TARGET_BODY: {
            if (o->ref >= (uint32_t)p->nbodies) { fault(v, "a target body outside the table"); return; }
            const tc_ops_body *t = &p->bodies[o->ref];
            int value = t->kind == TC_BODY_LAMBDA || t->kind == TC_BODY_NESTED || (t->kind == TC_BODY_DEFAULT && t->parent >= 0 && !t->method && !t->decl);
            if (o->kind == TC_OP_MAKEFN) {
                if (n != t->ncaptures) fault(v, "captures that do not match the body");
                if (!value && t->kind != TC_BODY_FN) fault(v, "a function value of a body that is no function");
                return;
            }
            if (value) fault(v, "a call by name of a function value body");
            if (!call && t->kind != TC_BODY_FN) fault(v, "a process entry that is no function");
            if (t->receiver < 0 && o->a != TC_OPS_NONE) fault(v, "a receiver for a body that has none");
            if (t->receiver >= 0 && o->a == TC_OPS_NONE) fault(v, "no receiver for a body that has one");
            if (n != t->nparams) fault(v, "arguments that do not match the parameters of the body");
            break;
        }
        case TC_TARGET_DECLARED: {
            if (o->ref >= (uint32_t)p->ncontracts) { fault(v, "a declared target outside the table"); return; }
            const tc_ops_contract *c = &p->contracts[o->ref];
            int params = c->method ? c->method->nparams : c->fn->nparams;
            int receiver = c->method && c->kind != TC_CONTRACT_EXTERN && !c->method->is_static;
            if (o->kind == TC_OP_MAKEFN) break;
            if (n != params) fault(v, "arguments that do not match the parameters of the declared target");
            if (receiver && o->a == TC_OPS_NONE) fault(v, "no receiver for a declared method");
            if (!receiver && o->a != TC_OPS_NONE) fault(v, "a receiver for a declared target that has none");
            break;
        }
        case TC_TARGET_OPERATOR: case TC_TARGET_UNKNOWN:
            if (o->ref >= (uint32_t)b->nnames) fault(v, "a name outside the body");
            if (o->part == TC_TARGET_OPERATOR && n > 1) fault(v, "an operator with more than one operand beside its receiver");
            break;
        case TC_TARGET_VALUE:
            if (o->kind != TC_OP_SPAWN && o->kind != TC_OP_OWNER) fault(v, "a value target on an operation that names its target");
            break;
        default:
            fault(v, "a target of no kind");
            break;
    }
}

static void results(verify *v, const tc_op *o) {
    int n = o->b > 1 ? o->b : 1;
    for (int i = 0; o->res >= 0 && i < n; i++) make(v, o->res + i);
}

static int slot(verify *v, int s) {
    if (s >= 0 && s < v->b->nslots) return 1;
    fault(v, "a slot outside the body");
    return 0;
}

static void get(verify *v, const tc_op *o) {
    if (!slot(v, o->a)) return;
    int kind = v->b->slots[o->a].kind;
    if ((kind == TC_SLOT_LOCAL || kind == TC_SLOT_TEMP) && !v->set[o->a]) fault(v, "a read of a slot that no path has set");
}

static void set(verify *v, const tc_op *o) {
    if (!slot(v, o->a)) return;
    int kind = v->b->slots[o->a].kind;
    if (kind == TC_SLOT_CAPTURE || kind == TC_SLOT_SELF) fault(v, "a set of a capture");
    v->set[o->a] = 1;
}

static void opened(verify *v, int at, tc_op_kind kind) {
    const tc_ops_body *b = v->b;
    if (at < 0 || at >= v->at || b->ops[at].kind != kind || b->ops[at].b < v->at) fault(v, "a jump to a block that is not open");
}

static char *state(verify *v, int depth, int which) { return v->set + (size_t)(1 + 2 * depth + which) * (size_t)v->b->nslots; }

static void block(verify *v, const tc_op *o) {
    const tc_ops_body *b = v->b;
    int n = b->nslots, d = v->nopen - 1;
    if (o->kind == TC_OP_BRANCH || o->kind == TC_OP_LOOP || o->kind == TC_OP_DO) {
        if (o->b <= v->at || o->b >= b->nops || b->ops[o->b].kind != TC_OP_END) fault(v, "a block with no end");
        v->opener[v->nopen] = v->last[v->nopen] = v->at;
        v->open[v->nopen++] = ++v->parts;
        memcpy(state(v, d + 1, 0), v->set, (size_t)n);
        memset(state(v, d + 1, 1), 0, (size_t)n);
        return;
    }
    if (!v->nopen) { fault(v, "a part or an end of no block"); return; }
    const tc_op *first = &b->ops[v->opener[d]];
    if (b->ops[v->last[d]].a != v->at) fault(v, "a block part that the part before does not link to");
    if (o->kind == TC_OP_ELSE && first->kind != TC_OP_BRANCH) fault(v, "an else of a block that is no branch");
    if (o->kind == TC_OP_STEP && (first->kind != TC_OP_LOOP || v->last[d] != v->opener[d])) fault(v, "a step that is not the one step of a loop");
    if (o->kind == TC_OP_END && first->b != v->at) fault(v, "an end that its opener does not name");
    if (first->kind == TC_OP_BRANCH) {
        char *seen = state(v, d, 1);
        for (int i = 0; i < n; i++) seen[i] |= v->set[i];
        memcpy(v->set, o->kind == TC_OP_END ? seen : state(v, d, 0), (size_t)n);
    }
    v->last[d] = v->at;
    if (o->kind == TC_OP_END) v->nopen--; else v->open[d] = ++v->parts;
}

static void operation(verify *v, const tc_op *o) {
    const tc_ops *p = v->p;
    const tc_ops_body *b = v->b;
    switch ((tc_op_kind)o->kind) {
        case TC_OP_NEW:
            if (o->part > TC_NEW_COPY) { fault(v, "a new object of no kind"); break; }
            if (o->ref != (uint32_t)TC_OPS_NONE && o->ref >= (uint32_t)b->nnames) fault(v, "a type name outside the body");
            uses(v, o->args, o->part == TC_NEW_STRUCT ? 2 : 1);
            make(v, o->res);
            break;
        case TC_OP_COPY: case TC_OP_MAKECORO:
            use(v, o->a); make(v, o->res);
            if (o->kind == TC_OP_COPY) use(v, o->b);
            if (o->kind == TC_OP_COPY && (o->flags & TC_OPF_ITEM) && o->b < 0) fault(v, "an item of no value");
            break;
        case TC_OP_READ: case TC_OP_STORE:
            use(v, o->a);
            if (o->kind == TC_OP_READ) make(v, o->res); else use(v, o->b);
            if (o->part > TC_PART_FIELDS) fault(v, "a part of no kind");
            if (o->part == TC_PART_FIELD && o->ref >= (uint32_t)b->nnames) fault(v, "a field name outside the body");
            break;
        case TC_OP_WRITE: case TC_OP_FAIL: use(v, o->a); break;
        case TC_OP_SEND: case TC_OP_POST: use(v, o->a); use(v, o->b); break;
        case TC_OP_ASK: use(v, o->a); use(v, o->b); if (o->res >= 0) make(v, o->res); break;
        case TC_OP_CALL: case TC_OP_SPAWN: case TC_OP_OWNER:
            use(v, o->a); uses(v, o->args, 1); target(v, o);
            if (o->kind == TC_OP_CALL) results(v, o); else make(v, o->res);
            break;
        case TC_OP_MAKEFN: uses(v, o->args, 1); target(v, o); make(v, o->res); break;
        case TC_OP_RUN: case TC_OP_RESUME:
            use(v, o->a); uses(v, o->args, 1); results(v, o);
            if (o->ref && o->ref >= (uint32_t)b->nmasks) fault(v, "a mask outside the body");
            break;
        case TC_OP_AWAIT: case TC_OP_AWAITALL: use(v, o->a); results(v, o); break;
        case TC_OP_YIELD: use(v, o->a); uses(v, o->args, 1); results(v, o); break;
        case TC_OP_RETURN: use(v, o->a); uses(v, o->args, 1); break;
        case TC_OP_PUBLISH:
            use(v, o->a);
            if (o->ref >= (uint32_t)p->nglobals) fault(v, "a global outside the table");
            break;
        case TC_OP_GLOBAL:
            make(v, o->res);
            if (o->ref >= (uint32_t)p->nglobals) fault(v, "a global outside the table");
            break;
        case TC_OP_GET: get(v, o); make(v, o->res); break;
        case TC_OP_SET: set(v, o); use(v, o->b); break;
        case TC_OP_BREAK: case TC_OP_BREAKIF: case TC_OP_CONTINUE: opened(v, o->a, TC_OP_LOOP); break;
        case TC_OP_LEAVE: opened(v, o->a, TC_OP_DO); break;
        case TC_OP_BRANCH: case TC_OP_ELSE: case TC_OP_LOOP: case TC_OP_STEP: case TC_OP_DO: case TC_OP_END:
            block(v, o);
            break;
        case TC_OP__COUNT:
            fault(v, "an operation of no kind");
            break;
    }
}

static void captures(verify *v) {
    const tc_ops_body *b = v->b;
    for (int i = 0; i < b->nslots; i++) {
        const tc_ops_slot *s = &b->slots[i];
        if (s->kind != TC_SLOT_CAPTURE && s->kind != TC_SLOT_SELF) continue;
        if (b->parent < 0 || s->outer < 0 || s->outer >= v->p->bodies[b->parent].nslots) fault(v, "a capture of no slot of the body around");
    }
}

int tc_ops_verify(const tc_ops *p, FILE *out) {
    verify v = { .p = p, .out = out };
    for (int i = 0; i < p->nbodies; i++) {
        const tc_ops_body *b = &p->bodies[i];
        int depth = 0, deepest = 0;
        for (int k = 0; k < b->nops; k++) {
            int kind = b->ops[k].kind;
            if (kind == TC_OP_BRANCH || kind == TC_OP_LOOP || kind == TC_OP_DO) { if (++depth > deepest) deepest = depth; }
            else if (kind == TC_OP_END && depth) depth--;
        }
        v.b = b; v.nopen = 0; v.parts = 0; v.at = 0;
        v.part = malloc(sizeof *v.part * (size_t)(b->nvalues + 1));
        v.open = malloc(sizeof *v.open * (size_t)(deepest + 1) * 3);
        v.set = calloc((size_t)(2 * deepest + 3), (size_t)b->nslots + 1);
        if (!v.part || !v.open || !v.set) abort();
        v.opener = v.open + deepest + 1; v.last = v.opener + deepest + 1;
        for (int k = 0; k < b->nvalues; k++) v.part[k] = -1;
        captures(&v);
        for (int k = 0; k < b->nvalues; k++)
            if (tc_ops_type_of(b, k) >= p->ntypes) fault(&v, "a value type outside the table");
        if (b->origin != TC_OPS_NONE && (!(b->flags & TC_BODYF_INSTANCE) || b->origin < 0 || b->origin >= p->nbodies || !(p->bodies[b->origin].flags & TC_BODYF_GENERIC)))
            fault(&v, "an origin that is no generic body");
        for (v.at = 0; v.at < b->nops; v.at++) {
            const tc_op *o = &b->ops[v.at];
            int opens = o->kind == TC_OP_BRANCH || o->kind == TC_OP_LOOP || o->kind == TC_OP_DO;
            if (o->kind >= TC_OP__COUNT) { fault(&v, "an operation of no kind"); continue; }
            if (opens && v.nopen > deepest) { fault(&v, "blocks that do not nest"); break; }
            operation(&v, o);
        }
        if (v.nopen) fault(&v, "a block left open at the end of the body");
        free(v.part); free(v.open); free(v.set);
    }
    return v.faults;
}
