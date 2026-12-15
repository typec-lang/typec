#include <stdlib.h>
#include <string.h>

#include "tc_ops.h"

static const char *const op_names[TC_OP__COUNT] = {
    [TC_OP_NEW] = "NEW", [TC_OP_COPY] = "COPY", [TC_OP_READ] = "READ", [TC_OP_WRITE] = "WRITE", [TC_OP_STORE] = "STORE",
    [TC_OP_CALL] = "CALL", [TC_OP_MAKEFN] = "MAKEFN", [TC_OP_RUN] = "RUN", [TC_OP_SPAWN] = "SPAWN", [TC_OP_AWAIT] = "AWAIT",
    [TC_OP_AWAITALL] = "AWAITALL", [TC_OP_MAKECORO] = "MAKECORO", [TC_OP_RESUME] = "RESUME", [TC_OP_PUBLISH] = "PUBLISH",
    [TC_OP_SEND] = "SEND", [TC_OP_OWNER] = "OWNER", [TC_OP_ASK] = "ASK", [TC_OP_POST] = "POST", [TC_OP_GET] = "GET",
    [TC_OP_SET] = "SET", [TC_OP_GLOBAL] = "GLOBAL", [TC_OP_YIELD] = "YIELD", [TC_OP_BRANCH] = "branch {", [TC_OP_ELSE] = "} else {",
    [TC_OP_LOOP] = "loop {", [TC_OP_STEP] = "} step {", [TC_OP_DO] = "do {", [TC_OP_END] = "}", [TC_OP_BREAK] = "break",
    [TC_OP_BREAKIF] = "break-if", [TC_OP_CONTINUE] = "continue", [TC_OP_LEAVE] = "leave", [TC_OP_RETURN] = "RETURN",
    [TC_OP_FAIL] = "FAIL"
};

static const char *const body_kinds[] = {
    [TC_BODY_FN] = "fn", [TC_BODY_METHOD] = "method", [TC_BODY_PROTOTYPE] = "prototype", [TC_BODY_LAMBDA] = "lambda",
    [TC_BODY_NESTED] = "nested", [TC_BODY_GLOBAL] = "global", [TC_BODY_ATTR] = "attribute", [TC_BODY_STATIC_ATTR] = "static-attribute",
    [TC_BODY_STATIC_BLOCK] = "static-block", [TC_BODY_DEFAULT] = "default"
};

static const char *const new_kinds[] = {
    [TC_NEW_STRUCT] = "struct", [TC_NEW_CLASS] = "class", [TC_NEW_ARRAY] = "array", [TC_NEW_VARIANT] = "variant",
    [TC_NEW_HANDLE] = "handle", [TC_NEW_COPY] = "copy"
};

static void value(int v, FILE *out) {
    if (v < 0) fputs("_", out); else fprintf(out, "v%d", v);
}

static void slot(const tc_ops_body *b, int s, FILE *out) {
    const tc_ops_slot *x = &b->slots[s];
    if (!x->name) { fprintf(out, "%%%d", s); return; }
    int twice = 0;
    for (int i = 0; i < b->nslots && !twice; i++)
        twice = i != s && b->slots[i].name && b->slots[i].namelen == x->namelen && !memcmp(b->slots[i].name, x->name, (size_t)x->namelen);
    fprintf(out, "%.*s", x->namelen, x->name);
    if (twice) fprintf(out, "#%d", s);
}

static void name(const tc_ops_body *b, uint32_t ref, FILE *out) {
    if (ref < (uint32_t)b->nnames) fprintf(out, "%.*s", b->names[ref].len, b->names[ref].s);
}

static void list(const tc_ops_body *b, uint32_t at, FILE *out) {
    int n = b->pool[at];
    fputc('(', out);
    for (int i = 0; i < n; i++) { if (i) fputs(", ", out); value(b->pool[at + 1 + i], out); }
    fputc(')', out);
}

static void fields(const tc_ops_body *b, uint32_t at, FILE *out) {
    int n = b->pool[at];
    fputc('(', out);
    for (int i = 0; i + 1 < n; i += 2) {
        if (i) fputs(", ", out);
        if (b->pool[at + 2 + i] < 0) fputs("...", out);
        else { name(b, (uint32_t)b->pool[at + 2 + i], out); fputs(": ", out); }
        value(b->pool[at + 1 + i], out);
    }
    fputc(')', out);
}

static void part(const tc_ops_body *b, const tc_op *o, FILE *out) {
    switch ((tc_ops_part)o->part) {
        case TC_PART_FIELD: fputc('.', out); name(b, o->ref, out); break;
        case TC_PART_ELEMENT: fputs("[]", out); break;
        case TC_PART_UNWRAPPED: fputc('!', out); break;
        case TC_PART_PAYLOAD: fprintf(out, "#%u", o->ref); break;
        case TC_PART_FIELDS: fputs(".*", out); break;
    }
}

static void target(const tc_ops *p, const tc_ops_body *b, const tc_op *o, FILE *out) {
    switch ((tc_ops_target)o->part) {
        case TC_TARGET_BODY:
            fprintf(out, "%.*s", p->bodies[o->ref].namelen, p->bodies[o->ref].name);
            break;
        case TC_TARGET_DECLARED: {
            const tc_ops_contract *c = &p->contracts[o->ref];
            static const char *const kinds[] = { "interface", "declared", "extern", "declared" };
            fprintf(out, "%s ", kinds[c->kind]);
            const tc_decl *owner = c->owner ? c->owner : c->method ? c->method->lexical_owner : NULL;
            if (owner && owner->name) fprintf(out, "%.*s.", owner->namelen, owner->name);
            if (c->method) fprintf(out, "%.*s", c->method->namelen, c->method->name);
            else fprintf(out, "%.*s", c->fn->namelen, c->fn->name);
            break;
        }
        case TC_TARGET_OPERATOR: fputs("operator ", out); name(b, o->ref, out); break;
        case TC_TARGET_UNKNOWN: fputs("unknown ", out); name(b, o->ref, out); break;
        case TC_TARGET_VALUE: fputs("value ", out); value(o->a, out); break;
    }
}

static void results(const tc_op *o, FILE *out) {
    if (o->res < 0) return;
    int many = o->b > 1 && (o->kind == TC_OP_CALL || o->kind == TC_OP_RUN || o->kind == TC_OP_AWAIT || o->kind == TC_OP_AWAITALL ||
                            o->kind == TC_OP_RESUME || o->kind == TC_OP_YIELD);
    if (!many) { fprintf(out, "v%d = ", o->res); return; }
    fputc('(', out);
    for (int i = 0; i < o->b; i++) fprintf(out, i ? ", v%d" : "v%d", o->res + i);
    fputs(") = ", out);
}

static void op(const tc_ops *p, const tc_ops_body *b, const tc_op *o, FILE *out) {
    results(o, out);
    fputs(op_names[o->kind], out);
    switch ((tc_op_kind)o->kind) {
        case TC_OP_NEW:
            fprintf(out, " %s", new_kinds[o->part]);
            if (o->ref != (uint32_t)TC_OPS_NONE) { fputc(' ', out); name(b, o->ref, out); }
            if (o->part == TC_NEW_STRUCT) { fputc(' ', out); fields(b, o->args, out); }
            else if (o->part == TC_NEW_ARRAY || o->part == TC_NEW_VARIANT) { fputc(' ', out); list(b, o->args, out); }
            break;
        case TC_OP_COPY: case TC_OP_WRITE: case TC_OP_MAKECORO: case TC_OP_AWAIT: case TC_OP_AWAITALL: case TC_OP_FAIL:
            fputc(' ', out); value(o->a, out);
            break;
        case TC_OP_READ:
            fputc(' ', out); value(o->a, out); fputc(' ', out); part(b, o, out);
            break;
        case TC_OP_STORE:
            fputc(' ', out); value(o->a, out); fputc(' ', out); part(b, o, out); fputc(' ', out); value(o->b, out);
            break;
        case TC_OP_CALL: case TC_OP_SPAWN: case TC_OP_OWNER:
            fputc(' ', out); target(p, b, o, out);
            if (o->part != TC_TARGET_VALUE && o->a >= 0) { fputs(" recv=", out); value(o->a, out); }
            fputs(" args=", out); list(b, o->args, out);
            break;
        case TC_OP_MAKEFN:
            fputc(' ', out); target(p, b, o, out);
            if (b->pool[o->args]) { fputs(" captures=", out); list(b, o->args, out); }
            break;
        case TC_OP_RUN: case TC_OP_RESUME: {
            uint64_t mask = o->ref < (uint32_t)b->nmasks ? b->masks[o->ref] : 0;
            fputc(' ', out); value(o->a, out); fputs(" args=", out); list(b, o->args, out);
            for (int i = 0, n = 0; i < 64; i++)
                if (mask >> i & 1) fprintf(out, "%s%d", n++ ? "," : " mut=", i);
            break;
        }
        case TC_OP_PUBLISH:
            fprintf(out, " %.*s ", p->globals[o->ref].namelen, p->globals[o->ref].name); value(o->a, out);
            break;
        case TC_OP_SEND: case TC_OP_ASK: case TC_OP_POST:
            fputc(' ', out); value(o->a, out); fputc(' ', out); value(o->b, out);
            break;
        case TC_OP_GET:
            fputc(' ', out); slot(b, o->a, out);
            break;
        case TC_OP_SET:
            fputc(' ', out); slot(b, o->a, out); fputc(' ', out); value(o->b, out);
            break;
        case TC_OP_GLOBAL:
            fprintf(out, " %.*s", p->globals[o->ref].namelen, p->globals[o->ref].name);
            break;
        case TC_OP_YIELD: case TC_OP_RETURN:
            fputc(' ', out);
            if (o->args) list(b, o->args, out); else value(o->a, out);
            break;
        case TC_OP_BRANCH: case TC_OP_ELSE: case TC_OP_LOOP: case TC_OP_STEP: case TC_OP_DO: case TC_OP_END: case TC_OP_BREAK:
        case TC_OP_BREAKIF: case TC_OP_CONTINUE: case TC_OP_LEAVE: case TC_OP__COUNT:
            break;
    }
    if (o->flags & TC_OPF_CONST) fputs(o->flags & TC_OPF_ATTR ? " const attribute" : " const", out);
    if (o->flags & TC_OPF_TRY) fputs(" try", out);
    if (o->flags & TC_OPF_OWNER) fputs(" owner", out);
    if (o->flags & TC_OPF_DETACHED) fputs(" detached", out);
    if (o->flags & TC_OPF_GENERIC) fputs(" generic-body", out);
    if (o->flags & TC_OPF_COPIED) fputs(" copied", out);
    if (o->flags & TC_OPF_PUSH) fputs(" push", out);
    if (o->flags & TC_OPF_ITEM) { fputs(" item of ", out); value(o->b, out); }
    fputc('\n', out);
}

static const char *base_name(const char *path) {
    const char *b = path;
    for (const char *q = path; q && *q; q++) if (*q == '/' || *q == '\\') b = q + 1;
    return b ? b : "";
}

void tc_ops_print_body(const tc_ops *p, int id, FILE *out) {
    const tc_ops_body *b = &p->bodies[id];
    static const char *const slot_kinds[] = { "local", "param", "receiver", "capture", "self", "temp" };
    fprintf(out, "%s %.*s", body_kinds[b->kind], b->namelen, b->name);
    if (b->flags & TC_BODYF_CORO) fputs(" coroutine", out);
    if (b->receiver >= 0 && !(b->flags & TC_BODYF_PURE)) fputs(" mut", out);
    if (b->flags & TC_BODYF_STATIC) fputs(" static", out);
    if (b->flags & TC_BODYF_GENERIC) fputs(" generic", out);
    if (b->flags & TC_BODYF_INSTANCE) fputs(" instance", out);
    if (b->flags & TC_BODYF_WHEN) fputs(" when", out);
    if (b->flags & TC_BODYF_BUILDER) fputs(" builder", out);
    if (b->kind == TC_BODY_GLOBAL || b->kind == TC_BODY_STATIC_ATTR) fprintf(out, " order=%d", b->rank);
    fprintf(out, " (%s:%u)\n", base_name(b->path), b->line);
    for (int i = 0; i < b->nslots; i++) {
        const tc_ops_slot *s = &b->slots[i];
        if (s->kind == TC_SLOT_TEMP || (s->kind == TC_SLOT_LOCAL && !(s->flags & ~TC_SLOTF_PLAIN))) continue;
        fprintf(out, "  %s ", slot_kinds[s->kind]);
        if (s->name) slot(b, i, out); else fputc('_', out);
        if (s->flags & TC_SLOTF_MUT) fputs(" mut", out);
        if (s->flags & TC_SLOTF_CONST) fputs(" const", out);
        if (s->flags & TC_SLOTF_CONST_TYPE) fputs(" const-type", out);
        fputc('\n', out);
    }
    int depth = 1;
    for (int i = 0; i < b->nops; i++) {
        const tc_op *o = &b->ops[i];
        if (o->kind == TC_OP_ELSE || o->kind == TC_OP_STEP || o->kind == TC_OP_END) depth--;
        for (int k = 0; k < depth; k++) fputs("  ", out);
        op(p, b, o, out);
        if (o->kind == TC_OP_BRANCH || o->kind == TC_OP_ELSE || o->kind == TC_OP_LOOP || o->kind == TC_OP_STEP || o->kind == TC_OP_DO) depth++;
    }
}

void tc_ops_print(const tc_ops *p, const char *skip_prefix, FILE *out) {
    size_t n = skip_prefix ? strlen(skip_prefix) : 0;
    for (int i = 0; i < p->nbodies; i++) {
        const char *path = p->bodies[i].path;
        if (n && path && !strncmp(path, skip_prefix, n)) continue;
        tc_ops_print_body(p, i, out);
    }
}

static const char *const type_kinds[] = {
    [TC_TYPE_OTHER] = "other", [TC_TYPE_CLASS] = "class", [TC_TYPE_STRUCT] = "struct", [TC_TYPE_ARRAY] = "array",
    [TC_TYPE_VARIANT] = "variant", [TC_TYPE_FUNCTION] = "function", [TC_TYPE_HANDLE] = "handle", [TC_TYPE_INTERFACE] = "interface",
    [TC_TYPE_OPEN] = "open"
};

static void type_name(const tc_ops *p, int t, FILE *out) {
    char buf[256];
    tc_sem_to_string((tc_sem *)p->types[t].sem, buf, sizeof buf);
    fputs(buf, out);
}

static int shown(const tc_ops *p, int body, size_t n, const char *skip_prefix) {
    const char *path = p->bodies[body].path;
    return !(n && path && !strncmp(path, skip_prefix, n));
}

static void type_line(const tc_ops *p, int t, FILE *out) {
    const tc_ops_type *ty = &p->types[t];
    fputs("  ", out); type_name(p, t, out);
    fprintf(out, ": %s", type_kinds[ty->kind]);
    if (ty->kind == TC_TYPE_FUNCTION) fprintf(out, " of %u parameter%s", ty->nparams, ty->nparams == 1 ? "" : "s");
    for (uint32_t k = 0; k < ty->nparts; k++) { fputs(k ? ", " : ", parts ", out); type_name(p, p->tpool[ty->parts + k], out); }
    if (ty->flags & TC_TYPEF_FN) fputs(", can hold a function value", out);
    for (uint32_t k = 0; k < ty->nfits; k++) { fputs(k ? ", " : ", fit by ", out); type_name(p, p->tpool[ty->fits + k], out); }
    fputc('\n', out);
}

void tc_ops_print_types(const tc_ops *p, const char *skip_prefix, FILE *out) {
    size_t n = skip_prefix ? strlen(skip_prefix) : 0;
    char *used = calloc((size_t)p->ntypes + 1, 1), *called = calloc((size_t)p->ncontracts + 1, 1);
    if (!used || !called) abort();
    fputs("values\n", out);
    for (int i = 0; i < p->nbodies; i++) {
        const tc_ops_body *b = &p->bodies[i];
        if (!shown(p, i, n, skip_prefix)) continue;
        int any = 0;
        for (int v = 0; v < b->nvalues; v++) {
            int t = tc_ops_type_of(b, v);
            if (t < 0) continue;
            if (!any) fprintf(out, "  %.*s:", b->namelen, b->name);
            fprintf(out, any++ ? ", v%d " : " v%d ", v);
            type_name(p, t, out);
            used[t] = 1;
        }
        if (any) fputc('\n', out);
        for (int k = 0; k < b->nops; k++)
            if (b->ops[k].kind == TC_OP_CALL && b->ops[k].part == TC_TARGET_DECLARED) called[b->ops[k].ref] = 1;
    }
    fputs("types\n", out);
    for (int t = 0; t < p->ntypes; t++) if (used[t]) type_line(p, t, out);
    fputs("interface calls\n", out);
    for (int c = 0; c < p->ncontracts; c++) {
        const tc_ops_contract *k = &p->contracts[c];
        if (!called[c] || k->kind != TC_CONTRACT_INTERFACE) continue;
        fprintf(out, "  %.*s through ", k->namelen, k->name);
        if (k->iface) { char buf[256]; tc_sem_to_string((tc_sem *)k->iface, buf, sizeof buf); fputs(buf, out); } else fputs("?", out);
        fputs(":", out);
        for (int i = 0; i < k->nfits; i++) fprintf(out, "%s%.*s", i ? ", " : " ", p->bodies[k->fits[i]].namelen, p->bodies[k->fits[i]].name);
        fputc('\n', out);
    }
    fputs("globals holding a function\n", out);
    for (int g = 0; g < p->nglobals; g++) {
        const tc_ops_global *x = &p->globals[g];
        if (!x->nfns || (x->body >= 0 && !shown(p, x->body, n, skip_prefix))) continue;
        fprintf(out, "  %.*s:", x->namelen, x->name);
        for (int i = x->fns; i < x->fns + x->nfns; i++) {
            const tc_ops_global_fn *f = &p->gfns[i];
            fprintf(out, "%s%s%.*s%s%.*s", i > x->fns ? ", " : " ", f->fieldlen ? "." : "", f->fieldlen, f->fieldlen ? f->field : "", f->fieldlen ? " " : "",
                    p->bodies[f->body].namelen, p->bodies[f->body].name);
        }
        fputs(x->open ? ", and values that are not known\n" : "\n", out);
    }
    free(used); free(called);
}
