/**
 * tc_cg_names.c - Names and declarations: how codegen finds what the checker resolved — declarations by name through
 * the namespace chain and the per-file module scope, program-level (dotted / ordinal / mangled) function
 * names, the monomorphization registry, class / interface / variant / enum lookups, method dispatch keys,
 * and the impl-bundle attribute binding an included bundle's body is lowered under.
 */
#include "tc_cg.h"
#include <limits.h>

const char *type_ir_name(const tc_decl *d, int *len) {
    if (d->ir_name) { *len = d->ir_namelen; return d->ir_name; }
    *len = d->namelen; return d->name;
}

void cg_name_types(tc_arena *a, tc_module *m) {
    for (int i = 0; m && i < m->ndecls; i++) {
        tc_decl *d = m->decls[i];
        if (!d || (d->kind != TC_D_TYPE && d->kind != TC_D_NAMESPACE) || !d->name || d->ir_name) continue;
        int ord = 0, count = 0;
        for (int j = 0; j < m->ndecls; j++) {
            tc_decl *o = m->decls[j];
            if (!o || (o->kind != TC_D_TYPE && o->kind != TC_D_NAMESPACE) || !o->name || o->namelen != d->namelen ||
                memcmp(o->name, d->name, (size_t)d->namelen) != 0) continue;
            count++;
            if (o == d) ord = count;
        }
        if (count < 2) continue;
        char *nm = (char *)tc_arena_alloc(a, (size_t)d->namelen + 16);
        d->ir_namelen = snprintf(nm, (size_t)d->namelen + 16, "%.*s~%d", d->namelen, d->name, ord);
        d->ir_name = nm;
    }
}

static tc_sem *decl_type_in(tc_check *cc, const tc_module *mod, const tc_decl *owner, tc_scope *home, const tc_type *t) {
    if (!owner->src_path) return tc_lower_type_scoped(cc->sem, home, t);
    const char *src = tc_scope_cur_src(); const tc_module *cur = tc_scope_cur_module();
    tc_scope_prefer_src(owner->src_path, mod);
    tc_sem *r = tc_lower_type_scoped(cc->sem, home, t);
    tc_scope_prefer_src(src, cur);
    return r;
}

tc_sem *cg_decl_type_cc(tc_check *cc, const tc_module *mod, const tc_decl *owner, const tc_type *t) {
    if (!t) return NULL;
    if (!owner) return tc_lower_type_scoped(cc->sem, cc->scope, t);
    if (!owner->parent_ns) return decl_type_in(cc, mod, owner, cc->scope, t);
    tc_arena scratch; tc_arena_init(&scratch, 4096);
    tc_sem *r = decl_type_in(cc, mod, owner, tc_scope_decl_home(&scratch, cc->scope, cc->scope, owner), t);
    tc_arena_destroy(&scratch);
    return r;
}

tc_sem *cg_decl_type(cg_ctx *cg, const tc_decl *owner, const tc_type *t) {
    if (!t) return NULL;
    if (!owner) return tc_lower_type_scoped(cg->cc->sem, cg_scope(cg), t);
    return decl_type_in(cg->cc, cg->mod, owner, owner->is_nested ? cg_scope(cg) : cg_ns_scope(cg, owner->parent_ns), t);
}

static const tc_decl *decl_of_body(cg_ctx *cg, const tc_type *body) {
    if (body->nmethods > 0 && body->methods[0].lexical_owner) return body->methods[0].lexical_owner;
    for (int i = 0; cg->mod && i < cg->mod->ndecls; i++)
        if (cg->mod->decls[i] && cg->mod->decls[i]->kind == TC_D_TYPE && cg->mod->decls[i]->aliased == body) return cg->mod->decls[i];
    return NULL;
}

tc_decl *cg_type_seen_from(cg_ctx *cg, const tc_decl *at, const char *name, int len) {
    if (!cg->cc || !cg->cc->scope || !at || !name) return NULL;
    const char *src = tc_scope_cur_src(); const tc_module *mod = tc_scope_cur_module();
    tc_scope_prefer_src(at->src_path, cg->mod);
    tc_scope *home = at->kind == TC_D_PROTOTYPE ? cg->cc->scope : tc_scope_decl_home(cg->arena, cg->cc->scope, cg->cc->scope, at);
    tc_sym *y = tc_scope_lookup(home, name, len);
    tc_scope_prefer_src(src, mod);
    return y && y->kind == TC_SYM_TYPE && y->decl && y->decl->kind == TC_D_TYPE ? y->decl : NULL;
}

/* the class declaration whose body declares the method `me`, or NULL */
tc_decl *class_of_method(tc_module *m, const tc_method *me) {
    for (int i = 0; m && i < m->ndecls; i++) {
        tc_decl *d = m->decls[i];
        if (!d || d->kind != TC_D_TYPE || !d->aliased || d->aliased->kind != TC_T_CLASS) continue;
        for (int k = 0; k < d->aliased->nmethods; k++) if (&d->aliased->methods[k] == me) return d;
    }
    return NULL;
}

/* THE lookup of an unqualified name through the namespace being lowered and its parents (a
 * namespace body sees its own members, then each enclosing namespace's — the checker's rule).
 * Returns the member decl (fn / hoisted type / prototype / nested namespace / the LET decl with
 * *var = the variable) and the namespace that owns it, or NULL for a module-level name. */
tc_decl *cg_ns_lookup(cg_ctx *cg, const char *name, int len, tc_vardecl **var, tc_decl **owner) {
    if (var) *var = NULL;
    for (tc_decl *ns = cg->ns; ns; ns = ns->parent_ns) {
        tc_decl *hit = tc_namespace_child(ns, name, len, var);
        if (hit) { if (owner) *owner = ns; return hit; }
    }
    if (owner) *owner = NULL;
    return NULL;
}

/* the program global that holds a declaration (`let` variable / static attribute), or -1 */
int global_of_decl(cg_ctx *cg, const void *decl) {
    if (!cg->prog || !decl) return -1;
    for (int gi = 0; gi < cg->prog->nglobals; gi++) if (cg->prog->globals[gi].decl == decl) return gi;
    return -1;
}

/* The TYPE declaration a bare name means where we stand: a sibling of the namespace being lowered
 * (by base name), else the checker's resolution for THIS file (the module scope, per-file preference
 * set for the job — two files' `local type P` never conflate). NULL if `name` is not a type. */
tc_decl *cg_type_decl(cg_ctx *cg, const char *name, int len) {
    tc_decl *d = cg_ns_lookup(cg, name, len, NULL, NULL);
    if (d) return d->kind == TC_D_TYPE ? d : NULL;
    tc_sym *y = (cg->cc && cg->cc->scope) ? tc_scope_lookup(cg->cc->scope, name, len) : NULL;
    return (y && y->kind == TC_SYM_TYPE && y->decl && y->decl->kind == TC_D_TYPE) ? y->decl : NULL;
}

/* The TYPE declaration a PATH expression names — `C` (see cg_type_decl) or `Ns.C` / `Outer.Inner.C`
 * — provided it is not a value. NULL otherwise. */
tc_decl *cg_type_decl_of_path(cg_ctx *cg, tc_expr *e) {
    if (!e) return NULL;
    if (e->kind == TC_E_IDENT) {
        if (cg_lookup(cg, e->name, e->namelen) != TC_VREG_NONE) return NULL;   /* a value shadows the type */
        return cg_type_decl(cg, e->name, e->namelen);
    }
    if (e->kind == TC_E_MEMBER && e->op != TC_TOK_QDOT) {
        tc_decl *sd = tc_namespace_child(cg_namespace_of_path(cg, e->a), e->name, e->namelen, NULL);
        return (sd && sd->kind == TC_D_TYPE) ? sd : NULL;
    }
    return NULL;
}

/* The class whose copy of impl `d` is being lowered, or NULL when `d` is not that impl. */
tc_decl *impl_host_of(cg_ctx *cg, tc_decl *d) {
    return d && d->aliased && d->aliased == cg->impl_bundle && cg->this_sem ? class_decl_of(cg->this_sem) : NULL;
}

/* `C.field` / `Ns.C.field` where C is a class TYPE (not a value) and `field` is a static attr:
 * resolves to the program global holding that attribute (by identity). Returns the global index or -1. */
int static_attr_global(cg_ctx *cg, tc_expr *base, const char *nm, int nl) {
    if (!cg->prog) return -1;
    tc_decl *d = cg_type_decl_of_path(cg, base);
    if (!d) return -1;
    tc_sem *host = expr_sem(cg, base);
    if (host && host->kind == TCS_NOMINAL && host->decl) d = (tc_decl *)host->decl;
    tc_decl *impl_host = impl_host_of(cg, d);
    if (impl_host) { impl_remap_field(cg, &nm, &nl); d = impl_host; }
    if (d->kind != TC_D_TYPE || !d->aliased || d->aliased->kind != TC_T_CLASS) return -1;
    for (int k = 0; k < d->aliased->nattrs; k++)
        if (d->aliased->attrs[k].is_static && d->aliased->attrs[k].namelen == nl &&
            memcmp(d->aliased->attrs[k].name, nm, (size_t)nl) == 0) return global_of_decl(cg, &d->aliased->attrs[k]);
    return -1;
}

static tc_decl *cg_decl_of_kind(cg_ctx *cg, const char *name, int len, tc_decl_kind kind) {
    if (cg->cc && cg->cc->scope) {
        tc_sym *y = tc_scope_lookup_decl_kind(cg->cc->scope, name, len, (int)kind);
        return y ? y->decl : NULL;
    }
    for (int i = 0; cg->mod && i < cg->mod->ndecls; i++) {
        tc_decl *d = cg->mod->decls[i];
        if (d && d->kind == kind && d->name && d->namelen == len && memcmp(d->name, name, (size_t)len) == 0) return d;
    }
    return NULL;
}

tc_decl *cg_fn_decl(cg_ctx *cg, const char *name, int len) { return cg_decl_of_kind(cg, name, len, TC_D_FN); }

/* THE program-level name of a function declaration: its dotted path for a namespace member
 * (`Outer.Inner.f`), plus `$oN` when the same container (module — all files merged — or namespace)
 * declares that name more than once (overloads; two files' `local fn helper`), N = position in
 * declaration order (deterministic across threads). Names must be unique per program: a duplicate
 * IR function name is a silent wrong binary. The ordinal is cached on the decl. Generic fns take
 * this as the base of their instantiation names (mono_get). */
static const char *fn_ir_name_in(tc_arena *a, tc_module *mod, tc_decl *d, int *outlen) {
    if (!d->name) { *outlen = 0; return NULL; }
    /* Relaxed throughout: the memo is idempotent (see tc_ast.h), so a racing pair
     * recomputes the same value and either store is correct. Read once into a
     * local — re-reading the field would let the two later uses see different
     * values if another thread stored between them. */
    int ord_memo = atomic_load_explicit(&d->fn_overload_ord, memory_order_relaxed);
    if (ord_memo == 0) {                               /* not computed yet (0 = unset; -1 = single) */
        int ord = 0, count = 0;
        tc_decl **peers = d->parent_ns ? d->parent_ns->subdecls : (mod ? mod->decls : NULL);
        int npeers = d->parent_ns ? d->parent_ns->nsubdecls : (mod ? mod->ndecls : 0);
        for (int i = 0; i < npeers; i++) {
            tc_decl *o = peers[i];
            if (!o || o->kind != TC_D_FN || !o->name || o->namelen != d->namelen ||
                memcmp(o->name, d->name, (size_t)d->namelen) != 0) continue;
            if (o == d) ord = count + 1;               /* 1-based so 0 stays "unset" */
            count++;
        }
        ord_memo = count > 1 ? ord : -1;
        atomic_store_explicit(&d->fn_overload_ord, ord_memo, memory_order_relaxed);
    }
    int nl = d->namelen; const char *dn = d->kind == TC_D_TYPE ? type_ir_name(d, &nl) : d->name;
    int bl; const char *base = d->parent_ns ? tc_decl_dotted_name(a, d->parent_ns, dn, nl, &bl) : dn;
    if (!d->parent_ns) bl = nl;
    if (ord_memo < 0) { *outlen = bl; return base; }
    char *nm = (char *)tc_arena_alloc(a, (size_t)bl + 8);
    *outlen = snprintf(nm, (size_t)bl + 8, "%.*s$o%d", bl, base, ord_memo);
    return nm;
}

const char *fn_ir_name(cg_ctx *cg, tc_decl *d, int *outlen) { return fn_ir_name_in(cg->arena, cg->mod, d, outlen); }

/* resolve an `impl X(...)` super entry of `cls` to X's decl iff it's a reusable impl bundle */
tc_decl *impl_decl_of(cg_ctx *cg, const tc_decl *cls, const tc_type *sup) {
    if (!sup || sup->kind != TC_T_NAME || !sup->name) return NULL;
    tc_decl *d = cg_type_seen_from(cg, cls, sup->name, sup->namelen);
    return d && d->aliased && d->aliased->kind == TC_T_IMPL ? d : NULL;
}

/* The extern declaration a PATH expression names: `lib` (through an import alias, or a sibling of
 * the namespace being lowered) or `Outer.Inner.lib`, provided the head is not a local variable. */
tc_decl *cg_extern_of_path(cg_ctx *cg, tc_expr *e) {
    if (!e) return NULL;
    if (e->kind == TC_E_IDENT) {
        if (cg_lookup(cg, e->name, e->namelen) != TC_VREG_NONE) return NULL;
        tc_decl *sib = cg_ns_lookup(cg, e->name, e->namelen, NULL, NULL);
        if (sib && sib->kind == TC_D_EXTERN) return sib;
        return cg_decl_of_kind(cg, e->name, e->namelen, TC_D_EXTERN);
    }
    if (e->kind != TC_E_MEMBER || e->op == TC_TOK_QDOT) return NULL;
    tc_decl *sd = tc_namespace_child(cg_namespace_of_path(cg, e->a), e->name, e->namelen, NULL);
    return sd && sd->kind == TC_D_EXTERN ? sd : NULL;
}

/* the program global a plain identifier names, or -1: a namespace const through the enclosing chain,
 * else the checker's resolution for THIS file (module scope, per-file preference; an `import X as
 * Y` alias carries the same variable) → the slot holding that variable */
int global_of_ident(cg_ctx *cg, const char *name, int len) {
    if (!cg->prog) return -1;
    tc_vardecl *nv = NULL;
    if (cg_ns_lookup(cg, name, len, &nv, NULL) && nv) return global_of_decl(cg, nv);
    tc_sym *y = (cg->cc && cg->cc->scope) ? tc_scope_lookup(cg->cc->scope, name, len) : NULL;
    return (y && y->kind == TC_SYM_VAR && y->var) ? global_of_decl(cg, y->var) : -1;
}

/* The namespace declaration a PATH expression names — `Outer` (module-level, through an import
 * alias) or `Outer.Inner` (nested, any depth) — provided the head is not a local variable. NULL
 * for anything else. */
tc_decl *cg_namespace_of_path(cg_ctx *cg, tc_expr *e) {
    if (!e) return NULL;
    if (e->kind == TC_E_IDENT) {
        if (cg_lookup(cg, e->name, e->namelen) != TC_VREG_NONE) return NULL;
        tc_decl *sib = cg_ns_lookup(cg, e->name, e->namelen, NULL, NULL);   /* `Inner` from inside `Outer` */
        if (sib) return sib->kind == TC_D_NAMESPACE ? sib : NULL;
        return cg_decl_of_kind(cg, e->name, e->namelen, TC_D_NAMESPACE);
    }
    if (e->kind == TC_E_MEMBER && e->op != TC_TOK_QDOT) {
        tc_decl *sd = tc_namespace_child(cg_namespace_of_path(cg, e->a), e->name, e->namelen, NULL);
        return (sd && sd->kind == TC_D_NAMESPACE) ? sd : NULL;
    }
    return NULL;
}

/* Deterministic, content-based mangle of a concrete type into `buf` — the same type always
 * produces the same string, independent of interning/thread order (so monomorphized names are
 * reproducible under parallel lowering). Injective enough to distinguish instantiations. */
static void mangle_type(const tc_sem *t, char *buf, int *pos, int cap) {
    if (!t || *pos >= cap - 2) return;
    switch (t->kind) {
        case TCS_INT: buf[(*pos)++] = 'i'; break;
        case TCS_UINT: buf[(*pos)++] = 'u'; break;
        case TCS_BYTE: buf[(*pos)++] = 'b'; break;
        case TCS_F32: buf[(*pos)++] = 'f'; break;
        case TCS_F64: buf[(*pos)++] = 'd'; break;
        case TCS_BOOL: buf[(*pos)++] = 'o'; break;
        case TCS_STRING: buf[(*pos)++] = 's'; break;
        case TCS_VOID: buf[(*pos)++] = 'v'; break;
        case TCS_ARRAY:    buf[(*pos)++] = 'A'; mangle_type(t->elem, buf, pos, cap); break;
        case TCS_NULLABLE: buf[(*pos)++] = 'N'; mangle_type(t->elem, buf, pos, cap); break;
        default:
            if (t->name && t->namelen > 0) {                    /* nominal / named struct → its name + args */
                const tc_decl *td = t->kind == TCS_NOMINAL || t->kind == TCS_STRUCT ? (const tc_decl *)t->decl : NULL;
                int nl = t->namelen; const char *nm = td && td->ir_name ? type_ir_name(td, &nl) : t->name;
                for (int k = 0; k < nl && *pos < cap - 1; k++) buf[(*pos)++] = nm[k];
            }
            else buf[(*pos)++] = 'X';
            for (int m = 0; m < t->nmembers && *pos < cap - 2; m++) mangle_type(t->members[m], buf, pos, cap);
            break;
    }
}

typedef struct {
    char *text; size_t length, capacity;
    char local[256];
} callable_key_buffer;

typedef struct {
    const tc_sem *type;
    const tc_decl *origin;
    size_t height, rank;
    unsigned state;
    char *descriptor;
} callable_key_node;

typedef struct {
    callable_key_node *nodes;
    size_t count, capacity, *slots, slot_count;
    int structural;
    callable_key_node local_nodes[16];
    size_t local_slots[32];
} callable_key_graph;

static void key_append(callable_key_buffer *b, const char *text, size_t length) {
    if (length > (size_t)INT_MAX - b->length - 1) abort();
    size_t need = b->length + length + 1;
    if (need > b->capacity) {
        size_t capacity = b->capacity;
        while (capacity < need) capacity = capacity > (size_t)INT_MAX / 2 ? (size_t)INT_MAX : capacity * 2;
        char *grown = malloc(capacity);
        if (!grown) abort();
        memcpy(grown, b->text, b->length);
        if (b->text != b->local) free(b->text);
        b->text = grown; b->capacity = capacity;
    }
    memcpy(b->text + b->length, text, length);
    b->length += length; b->text[b->length] = 0;
}

static void key_number(callable_key_buffer *b, size_t value) {
    char text[32]; int length = snprintf(text, sizeof text, "%zu_", value);
    key_append(b, text, (size_t)length);
}

static void key_text(callable_key_buffer *b, const char *text, size_t length) {
    static const char hex[] = "0123456789abcdef";
    key_number(b, length);
    for (size_t i = 0; i < length; i++) {
        unsigned char c = (unsigned char)text[i];
        char pair[] = { hex[c >> 4], hex[c & 15] };
        key_append(b, pair, 2);
    }
}

static size_t key_pointer_hash(const void *pointer) {
    uintptr_t bits = (uintptr_t)pointer >> 4;
    return (size_t)(bits ^ (bits >> 17));
}

static size_t key_entry(callable_key_graph *g, const tc_sem *type, const tc_decl *origin, int add) {
    if (!type && !origin) return 0;
    if (add && (g->count + 1) * 2 >= g->slot_count) {
        size_t count = g->slot_count * 2;
        if (count < g->slot_count || count > SIZE_MAX / sizeof(size_t)) abort();
        size_t *slots = calloc(count, sizeof(*slots));
        if (!slots) abort();
        for (size_t i = 0; i < g->count; i++) {
            const callable_key_node *node = &g->nodes[i];
            const void *pointer = node->type ? (const void *)node->type : (const void *)node->origin;
            size_t slot = (key_pointer_hash(pointer) ^ (node->origin != NULL)) & (count - 1);
            while (slots[slot]) slot = (slot + 1) & (count - 1);
            slots[slot] = i + 1;
        }
        if (g->slots != g->local_slots) free(g->slots);
        g->slots = slots; g->slot_count = count;
    }
    const void *pointer = type ? (const void *)type : (const void *)origin;
    size_t slot = (key_pointer_hash(pointer) ^ (origin != NULL)) & (g->slot_count - 1);
    while (g->slots[slot]) {
        size_t index = g->slots[slot];
        if (g->nodes[index - 1].type == type && g->nodes[index - 1].origin == origin) return index;
        slot = (slot + 1) & (g->slot_count - 1);
    }
    if (!add) abort();
    if (g->count == g->capacity) {
        size_t capacity = g->capacity * 2;
        if (capacity < g->capacity || capacity > SIZE_MAX / sizeof(callable_key_node)) abort();
        callable_key_node *nodes = malloc(capacity * sizeof(*nodes));
        if (!nodes) abort();
        memcpy(nodes, g->nodes, g->count * sizeof(*nodes));
        if (g->nodes != g->local_nodes) free(g->nodes);
        g->nodes = nodes; g->capacity = capacity;
    }
    g->nodes[g->count] = (callable_key_node){ .type = type, .origin = origin };
    return g->slots[slot] = ++g->count;
}

static size_t key_node(callable_key_graph *g, const tc_sem *type, int add) {
    return key_entry(g, type, NULL, add);
}

static size_t key_edges(const callable_key_node *node) {
    return node->origin ? (node->origin->common_origin ? 2 : 0) : (size_t)node->type->nmembers + 3;
}

static size_t key_edge(callable_key_graph *g, const callable_key_node *node, size_t edge, int add) {
    if (node->origin) {
        const tc_sem_iface *pair = node->origin->common_origin;
        return key_entry(g, NULL, edge ? pair->b : pair->a, add);
    }
    const tc_sem *type = node->type;
    if (!edge) return key_node(g, type->elem, add);
    if (edge <= (size_t)type->nmembers) return key_node(g, type->members[edge - 1], add);
    if (edge == (size_t)type->nmembers + 1) return key_node(g, tc_sem_guard_type(type), add);
    const tc_decl *decl = g->structural && type->kind == TCS_STRUCT ? NULL : type->decl;
    return key_entry(g, NULL, decl, add);
}

static int key_heights(callable_key_graph *g) {
    typedef struct { size_t node, edge, height; } frame;
    if (g->count > SIZE_MAX / sizeof(frame)) abort();
    frame *stack = malloc(g->count * sizeof(*stack));
    if (!stack) abort();
    for (size_t root = 0; root < g->count; root++) {
        if (g->nodes[root].state) continue;
        size_t depth = 1;
        stack[0] = (frame){ .node = root }; g->nodes[root].state = 1;
        while (depth) {
            frame *f = &stack[depth - 1];
            callable_key_node *node = &g->nodes[f->node];
            if (f->edge == key_edges(node)) {
                node->height = f->height; node->state = 2; depth--;
                continue;
            }
            size_t index = key_edge(g, node, f->edge, 0);
            if (!index) { f->edge++; continue; }
            index--;
            callable_key_node *next = &g->nodes[index];
            if (next->state == 1) { free(stack); return 0; }
            if (!next->state) {
                next->state = 1; stack[depth++] = (frame){ .node = index };
                continue;
            }
            if (next->height + 1 > f->height) f->height = next->height + 1;
            f->edge++;
        }
    }
    free(stack);
    return 1;
}

static int key_height_compare(const void *left, const void *right) {
    const callable_key_node *a = *(callable_key_node *const *)left;
    const callable_key_node *b = *(callable_key_node *const *)right;
    return (a->height > b->height) - (a->height < b->height);
}

static int key_descriptor_compare(const void *left, const void *right) {
    const callable_key_node *a = *(callable_key_node *const *)left;
    const callable_key_node *b = *(callable_key_node *const *)right;
    return strcmp(a->descriptor, b->descriptor);
}

static int key_rank_compare(const void *left, const void *right) {
    size_t a = *(const size_t *)left, b = *(const size_t *)right;
    return (a > b) - (a < b);
}

typedef struct { const char *text; int length; } key_literal;
static int key_literal_compare(const void *left, const void *right) {
    const key_literal *a = left, *b = right;
    int n = a->length < b->length ? a->length : b->length;
    int result = memcmp(a->text, b->text, (size_t)n);
    return result ? result : (a->length > b->length) - (a->length < b->length);
}

static void key_declaration(callable_key_buffer *b, tc_arena *arena, const tc_sem *type, int structural) {
    const tc_decl *d = structural && type->kind == TCS_STRUCT ? NULL : type->decl;
    int anonymous_enum = d && d->kind == TC_D_TYPE && d->aliased && d->aliased->kind == TC_T_STRENUM &&
                         d->namelen > 0 && d->name[0] == '"' && !d->src_path;
    if (anonymous_enum) {
        key_number(b, 2);
        const tc_type *set = d->aliased;
        key_literal *literals = malloc((size_t)set->nsenum * sizeof(*literals));
        if (set->nsenum && !literals) abort();
        for (int i = 0; i < set->nsenum; i++) literals[i] = (key_literal){ set->senum[i], set->senumlens[i] };
        qsort(literals, (size_t)set->nsenum, sizeof(*literals), key_literal_compare);
        key_number(b, (size_t)set->nsenum);
        for (int i = 0; i < set->nsenum; i++) key_text(b, literals[i].text, (size_t)literals[i].length);
        free(literals);
    } else if (d) {
        key_number(b, 1);
        key_number(b, (size_t)d->kind);
        key_number(b, d->aliased ? (size_t)d->aliased->kind + 1 : 0);
        key_text(b, d->src_path, d->src_path ? strlen(d->src_path) : 0);
        int length = d->namelen;
        const char *name = d->name ? d->name : type->name;
        if (!d->name) length = type->namelen;
        if (d->parent_ns) name = tc_decl_dotted_name(arena, d->parent_ns, name, length, &length);
        key_text(b, name, (size_t)length);
        key_number(b, d->line); key_number(b, d->col);
    } else {
        key_number(b, 0);
        key_text(b, type->kind == TCS_NAMED ? type->name : NULL,
                    type->kind == TCS_NAMED ? (size_t)type->namelen : 0);
    }
}

static size_t key_child_rank(callable_key_graph *g, const tc_sem *type) {
    size_t index = key_node(g, type, 0);
    return index ? g->nodes[index - 1].rank : 0;
}

static char *key_descriptor(callable_key_graph *g, callable_key_node *node, tc_arena *arena, int structural) {
    const tc_sem *type = node->type;
    callable_key_buffer b = {0}; b.text = b.local; b.capacity = sizeof b.local;
    key_number(&b, node->origin != NULL);
    if (node->origin) {
        const tc_decl *decl = node->origin;
        key_number(&b, decl->common_origin != NULL);
        if (decl->common_origin) {
            size_t left = g->nodes[key_edge(g, node, 0, 0) - 1].rank;
            size_t right = g->nodes[key_edge(g, node, 1, 0) - 1].rank;
            key_number(&b, left < right ? left : right);
            key_number(&b, left < right ? right : left);
        } else {
            tc_sem leaf = { .kind = TCS_NOMINAL, .decl = (void *)decl,
                            .name = decl->name, .namelen = decl->namelen };
            key_declaration(&b, arena, &leaf, 0);
        }
        goto finish_descriptor;
    }
    key_number(&b, (size_t)type->kind); key_number(&b, type->qualifiers); key_number(&b, (size_t)type->flag);
    size_t origin = key_edge(g, node, (size_t)type->nmembers + 2, 0);
    key_number(&b, origin ? g->nodes[origin - 1].rank : 0);
    if (!origin) key_declaration(&b, arena, type, structural);
    key_text(&b, type->ctor, (size_t)type->ctorlen);
    key_number(&b, key_child_rank(g, type->elem));
    size_t local_members[16], *members = local_members;
    size_t count = (size_t)type->nmembers;
    if (count > 16) {
        if (count > SIZE_MAX / sizeof(*members)) abort();
        members = malloc(count * sizeof(*members));
        if (!members) abort();
    }
    for (size_t i = 0; i < count; i++) members[i] = key_child_rank(g, type->members[i]);
    if (type->kind == TCS_UNION || type->kind == TCS_JOIN) {
        qsort(members, count, sizeof(*members), key_rank_compare);
        size_t unique = 0;
        for (size_t i = 0; i < count; i++)
            if (!i || members[i] != members[i - 1]) members[unique++] = members[i];
        count = unique;
    }
    key_number(&b, count);
    for (size_t i = 0; i < count; i++) {
        key_number(&b, members[i]);
        if (type->kind == TCS_STRUCT) key_text(&b, type->fnames[i], (size_t)type->fnamelens[i]);
        if (type->kind == TCS_FUNCTION) key_number(&b, (size_t)tc_sem_permissions(type, (int)i));
    }
    if (members != local_members) free(members);
    if (type->kind == TCS_FUNCTION) {
        key_number(&b, (size_t)(tc_sem_guard_param(type) + 1));
        key_number(&b, (size_t)tc_sem_returns_new(type));
        key_number(&b, key_child_rank(g, tc_sem_guard_type(type)));
    }
finish_descriptor:;
    char *result = malloc(b.length + 1);
    if (!result) abort();
    memcpy(result, b.text, b.length + 1);
    if (b.text != b.local) free(b.text);
    return result;
}

/* Canonical child ranks encode shared DAGs once; pointer hashes are lookup-only.
 * The existing spelling is retained when no binding contains a callable. */
static char *callable_binding_name(cg_ctx *cg, tc_arena *arena, const char *base, int base_length,
                                   const tc_method *method, tc_gbind *binds, int count,
                                   int structural, int force, int *length, int *invalid) {
    int callable = 0;
    for (int i = 0; i < count; i++) callable |= binds[i].type && binds[i].type->contains_function;
    if (!callable && !force) return NULL;
    callable_key_graph g = { .structural = structural };
    g.nodes = g.local_nodes; g.capacity = 16; g.slots = g.local_slots; g.slot_count = 32;
    for (int i = 0; i < count; i++) key_node(&g, binds[i].type, 1);
    for (size_t i = 0; i < g.count; i++) {
        callable_key_node node = g.nodes[i];
        for (size_t edge = 0; edge < key_edges(&node); edge++) key_edge(&g, &node, edge, 1);
    }
    char *result = NULL;
    callable_key_node **ordered = NULL;
    if (!key_heights(&g)) {
        tc_diag_print(TC_RULE_TCE900, "internal: cyclic semantic child graph in callable instantiation name\n");
        if (cg->fn) cg->fn->errors++;
        else if (cg->prog && cg->prog->nfuncs) cg->prog->funcs[0]->errors++;
        else if (cg->cc) cg->cc->errors++;
        *invalid = 1;
        goto done;
    }
    ordered = malloc(g.count * sizeof(*ordered));
    if (!ordered) abort();
    for (size_t i = 0; i < g.count; i++) ordered[i] = &g.nodes[i];
    qsort(ordered, g.count, sizeof(*ordered), key_height_compare);
    size_t ranks = 0;
    for (size_t begin = 0; begin < g.count;) {
        size_t end = begin + 1;
        while (end < g.count && ordered[end]->height == ordered[begin]->height) end++;
        for (size_t i = begin; i < end; i++) ordered[i]->descriptor = key_descriptor(&g, ordered[i], arena, structural);
        qsort(ordered + begin, end - begin, sizeof(*ordered), key_descriptor_compare);
        for (size_t i = begin; i < end; i++) {
            if (i == begin || strcmp(ordered[i - 1]->descriptor, ordered[i]->descriptor)) ranks++;
            ordered[i]->rank = ranks;
        }
        begin = end;
    }
    callable_key_buffer b = {0}; b.text = b.local; b.capacity = sizeof b.local;
    key_append(&b, base, (size_t)base_length);
    if (method) { key_append(&b, ".", 1); key_append(&b, method->name, (size_t)method->namelen); }
    key_append(&b, structural ? "@$F" : "$F", structural ? 3 : 2); key_number(&b, (size_t)count);
    for (int i = 0; i < count; i++) key_number(&b, key_child_rank(&g, binds[i].type));
    key_number(&b, ranks);
    size_t previous = 0;
    for (size_t i = 0; i < g.count; i++) {
        if (ordered[i]->rank == previous) continue;
        previous = ordered[i]->rank;
        key_text(&b, ordered[i]->descriptor, strlen(ordered[i]->descriptor));
    }
    result = tc_arena_strndup(arena, b.text, b.length);
    *length = (int)b.length;
    if (b.text != b.local) free(b.text);
done:
    free(ordered);
    for (size_t i = 0; i < g.count; i++) free(g.nodes[i].descriptor);
    if (g.nodes != g.local_nodes) free(g.nodes);
    if (g.slots != g.local_slots) free(g.slots);
    return result;
}

/* Is `needle` a strict sub-term of `hay`? Types are hash-consed, so a doubling type (`P<T, T>`)
 * is a shared graph whose tree has 2^depth nodes: each node is visited once; a graph past the
 * visit budget answers yes, which only ever counts toward refusing a chain. */
typedef struct { const tc_sem *seen[1024]; int n; } term_visit;
static int sem_contains_m(const tc_sem *hay, const tc_sem *needle, term_visit *v) {
    if (!hay) return 0;
    for (int i = 0; i < v->n; i++) if (v->seen[i] == hay) return 0;
    if (v->n == 1024) return 1;
    v->seen[v->n++] = hay;
    if (hay->elem && (hay->elem == needle || sem_contains_m(hay->elem, needle, v))) return 1;
    for (int i = 0; i < hay->nmembers; i++)
        if (hay->members[i] == needle || sem_contains_m(hay->members[i], needle, v)) return 1;
    return 0;
}
static int sem_contains(const tc_sem *hay, const tc_sem *needle) {
    term_visit v; v.n = 0;
    return hay != needle && sem_contains_m(hay, needle, &v);
}

/* An instantiation whose type arguments strictly contain, position by position, the arguments
 * of this many instances of the same declaration among those that asked for it — the instance
 * being lowered, the one whose body asked for that, and so on — is an expanding chain (spec
 * 2.6.3): a generic calling itself, through any route, with arguments that grow at each call.
 * Instances asked for by unrelated bodies (`mk(mk(mk(1)))` in `main`) are not a chain. The
 * checker reports chains through free functions at their definition; this is the net under
 * generic methods and classes and across modules, and what keeps the worklist from running
 * forever, early enough that the growing types stay small. Called under the registry lock;
 * `mbinds` are a method's own arguments, compared with the method instances' own, or NULL. */
#define MONO_CHAIN_LIMIT 16
static int mono_expanding(cg_ctx *cg, const void *decl, const char *what, int wl,
                          tc_gbind *binds, int nbinds, tc_gbind *mbinds, int nmb) {
    mono_reg *r = cg->mono;
    int chain = 0, which = 0; const tc_sem *grown = NULL;
    for (int i = r->lowering, steps = 0; i >= 0 && i < r->n && steps <= r->n && chain < MONO_CHAIN_LIMIT; i = r->insts[i].parent, steps++) {
        mono_inst *x = &r->insts[i];
        if (x->decl != decl) continue;
        int held = 0;
        for (int j = 0; j < nbinds && j < x->nbinds && !held; j++)
            if (x->binds[j].type && binds[j].type && sem_contains(binds[j].type, x->binds[j].type)) { held = 1; which = j; grown = binds[j].type; }
        for (int j = 0; mbinds && j < nmb && j < x->nmbinds && !held; j++)
            if (x->mbinds[j].type && mbinds[j].type && sem_contains(mbinds[j].type, x->mbinds[j].type)) { held = 1; which = j; grown = mbinds[j].type; }
        if (held) chain++;
    }
    if (chain < MONO_CHAIN_LIMIT) return 0;
    if (!r->expanding_reported) {
        char tb[256]; tc_sem_to_string(grown, tb, sizeof tb);
        tc_diag_print(TC_RULE_GENERIC_EXPANDING_INSTANTIATION, "the instances of '%.*s' never end: the newest holds the type arguments of %d earlier ones (argument %d: '%s'); a generic may not call itself with type arguments that grow at each call\n",
                wl, what, chain, which + 1, tb);
        r->expanding_reported = 1;
    }
    if (cg->fn) cg->fn->errors++;
    else if (cg->prog && cg->prog->nfuncs > 0) cg->prog->funcs[0]->errors++;   /* the drain lowers outside any function */
    return 1;
}

/* Register (or find) a monomorphic instantiation of `d` at the given binds; returns its
 * (content-mangled) name. Dedup is by decl + hash-consed gbind type pointers. Thread-safe.
 * An expanding chain is refused unregistered, so the worklist ends (mono_expanding). */
const char *mono_get(cg_ctx *cg, tc_decl *d, tc_gbind *binds, int nbinds, int *out_len) {
    mono_reg *r = cg->mono;
    tc_gbind all[TC_MAX_GENERICS];
    if (d->is_nested && cg->ngbinds > 0) {                /* its body reads the enclosing type arguments too */
        int n = 0;
        for (int i = 0; i < nbinds && n < TC_MAX_GENERICS; i++) all[n++] = binds[i];
        for (int i = 0; i < cg->ngbinds && n < TC_MAX_GENERICS; i++) all[n++] = cg->gbinds[i];
        binds = all; nbinds = n;
    }
    tc_mutex_lock(&r->lock);
    const char *res = NULL; int reslen = 0;
    for (int i = 0; i < r->n; i++) {
        if (r->insts[i].decl != d || r->insts[i].nbinds != nbinds || r->insts[i].method) continue;
        int same = 1;
        for (int j = 0; j < nbinds; j++) if (r->insts[i].binds[j].type != binds[j].type) { same = 0; break; }
        if (same) { reslen = r->insts[i].namelen; res = r->insts[i].name; break; }
    }
    if (!res && mono_expanding(cg, d, d->name, d->namelen, binds, nbinds, NULL, 0)) { tc_mutex_unlock(&r->lock); *out_len = d->namelen; return d->name; }
    if (!res) {
        if (r->n == r->cap) { r->cap = r->cap ? r->cap * 2 : 8; r->insts = (mono_inst *)realloc(r->insts, sizeof(mono_inst) * (size_t)r->cap); }
        mono_inst *m = &r->insts[r->n];
        m->decl = d; m->nbinds = nbinds > TC_MAX_GENERICS ? TC_MAX_GENERICS : nbinds; m->lowered = 0; m->method = NULL; m->nmbinds = 0; m->parent = r->lowering;
        m->ns = d->is_nested ? cg->ns : NULL;
        for (int j = 0; j < m->nbinds; j++) m->binds[j] = binds[j];
        int bl; const char *base = fn_ir_name_in(r->arena, cg->mod, d, &bl);   /* dotted / per-file base */
        if (d->is_nested) {                                /* one name in two bodies is two functions */
            unsigned h = 5381u;
            for (const char *c = d->src_path; c && *c; c++) h = h * 33u + (unsigned char)*c;
            char *q = (char *)tc_arena_alloc(r->arena, (size_t)bl + 48);
            bl = snprintf(q, (size_t)bl + 48, "%.*s@%u_%u_%x", bl, base, d->line, d->col, h);
            base = q;
        }
        int pos = 0, invalid = 0;
        char *nm = callable_binding_name(cg, r->arena, base, bl, NULL, m->binds, m->nbinds, 0, 0, &pos, &invalid);
        if (invalid) { tc_mutex_unlock(&r->lock); *out_len = bl; return base; }
        if (!nm) {
            int cap = bl + 128;
            nm = (char *)tc_arena_alloc(r->arena, (size_t)cap);
            pos = snprintf(nm, (size_t)cap, "%.*s$", bl, base);
            for (int j = 0; j < m->nbinds; j++) { if (j && pos < cap - 1) nm[pos++] = '_'; mangle_type(m->binds[j].type, nm, &pos, cap); }
            if (pos < cap) nm[pos] = '\0';
        }
        m->name = nm; m->namelen = pos;
        r->n++;
        res = m->name; reslen = m->namelen;
    }
    tc_mutex_unlock(&r->lock);
    *out_len = reslen;
    return res;
}

/* Register (or find) an instantiation of a METHOD-level generic method: class `cls` at class
 * arguments `cbinds` (the receiver's — empty for a non-generic class), method `me` at its own
 * arguments `mbinds`. Returns the full function name "<cname>.<method>$<margs>", where `cname`
 * is the class's (mono) name the caller already resolved; a generic struct's prototype method
 * also comes here, with no `mbinds` when it has no type parameters of its own. Dedup by (cls, method, class-bind
 * pointers, method-bind pointers) — types are hash-consed. Thread-safe; drained with the rest of
 * the worklist. The `$` suffix cannot collide with a dispatch key: keys use `@` (method_key), and a
 * generic method cannot be overloaded (TCE05005). */
const char *mono_method_get(cg_ctx *cg, tc_decl *cls, const char *cname, int clen, tc_method *me,
                                   tc_gbind *cbinds, int ncb, tc_gbind *mbinds, int nmb, int *out_len) {
    mono_reg *r = cg->mono;
    tc_mutex_lock(&r->lock);
    const char *res = NULL; int reslen = 0;
    for (int i = 0; i < r->n; i++) {
        mono_inst *x = &r->insts[i];
        if (x->decl != cls || x->method != me || x->nbinds != ncb || x->nmbinds != nmb) continue;
        int same = 1;
        for (int j = 0; j < ncb && same; j++) if (x->binds[j].type != cbinds[j].type) same = 0;
        for (int j = 0; j < nmb && same; j++) if (x->mbinds[j].type != mbinds[j].type) same = 0;
        if (same) { reslen = x->namelen; res = x->name; break; }
    }
    if (!res && mono_expanding(cg, cls, me->name, me->namelen, cbinds, ncb, mbinds, nmb)) { tc_mutex_unlock(&r->lock); *out_len = me->namelen; return me->name; }
    if (!res) {
        if (r->n == r->cap) { r->cap = r->cap ? r->cap * 2 : 8; r->insts = (mono_inst *)realloc(r->insts, sizeof(mono_inst) * (size_t)r->cap); }
        mono_inst *m = &r->insts[r->n];
        m->decl = cls; m->method = me; m->lowered = 0; m->parent = r->lowering;
        m->nbinds = ncb > TC_MAX_GENERICS ? TC_MAX_GENERICS : ncb;  for (int j = 0; j < m->nbinds; j++)  m->binds[j] = cbinds[j];
        m->nmbinds = nmb > TC_MAX_GENERICS ? TC_MAX_GENERICS : nmb; for (int j = 0; j < m->nmbinds; j++) m->mbinds[j] = mbinds[j];
        int pos = 0, invalid = 0;
        char *nm = callable_binding_name(cg, r->arena, cname, clen, me, m->mbinds, m->nmbinds, 0, 0, &pos, &invalid);
        if (invalid) { tc_mutex_unlock(&r->lock); *out_len = me->namelen; return me->name; }
        if (!nm && m->nmbinds == 0) {                             /* a prototype method of a generic struct: "<cname>.<dispatch key>" */
            int kl; const char *key = method_key_r(cg->prog, r->arena, cg->cc, me, &kl);
            nm = (char *)tc_arena_alloc(r->arena, (size_t)clen + 1 + (size_t)kl + 1);
            pos = snprintf(nm, (size_t)clen + 1 + (size_t)kl + 1, "%.*s.%.*s", clen, cname, kl, key);
        }
        if (!nm) {
            int cap = clen + 1 + me->namelen + 160;
            nm = (char *)tc_arena_alloc(r->arena, (size_t)cap);
            pos = snprintf(nm, (size_t)cap, "%.*s.%.*s$", clen, cname, me->namelen, me->name);
            for (int j = 0; j < m->nmbinds; j++) { if (j && pos < cap - 1) nm[pos++] = '_'; mangle_type(m->mbinds[j].type, nm, &pos, cap); }
            if (pos < cap) nm[pos] = '\0';
        }
        m->name = nm; m->namelen = pos;
        r->n++;
        res = m->name; reslen = m->namelen;
    }
    tc_mutex_unlock(&r->lock);
    *out_len = reslen;
    return res;
}

/* The program name of a generic struct at `binds`, the "<cname>" of its prototype methods' instances. */
const char *struct_mono_name(cg_ctx *cg, tc_decl *d, tc_gbind *binds, int nbinds, int *out_len) {
    int bl, pos = 0, invalid = 0;
    const char *base = fn_ir_name_in(cg->arena, cg->mod, d, &bl);
    char *nm = callable_binding_name(cg, cg->arena, base, bl, NULL, binds, nbinds, 0, 0, &pos, &invalid);
    if (invalid) { *out_len = bl; return base; }
    if (!nm) {
        int cap = bl + 128;
        nm = (char *)tc_arena_alloc(cg->arena, (size_t)cap);
        pos = snprintf(nm, (size_t)cap, "%.*s$", bl, base);
        for (int j = 0; j < nbinds; j++) { if (j && pos < cap - 1) nm[pos++] = '_'; mangle_type(binds[j].type, nm, &pos, cap); }
        if (pos < cap) nm[pos] = '\0';
    }
    *out_len = pos;
    return nm;
}

int impl_adoption_binds(cg_ctx *cg, const tc_decl *host, const tc_decl *impl, tc_gbind *cb, int ncb, tc_gbind *out, int cap) {
    if (!host || !impl || impl->ngenerics <= 0 || host->kind != TC_D_TYPE || !host->aliased) return 0;
    const tc_type *hb = host->aliased;
    for (int s = 0; s < hb->nsupers; s++) {
        const tc_type *sup = hb->supers[s];
        if (impl_decl_of(cg, host, sup) != impl) continue;
        int n = 0;
        for (int g = 0; g < impl->ngenerics && g < sup->ngargs && n < cap; g++) {
            tc_sem *t = cg_decl_type(cg, host, sup->gargs[g]);
            if (t && ncb > 0) t = tc_subst(cg->cc->sem, t, cb, ncb);
            if (!t) return 0;
            out[n].name = impl->generics[g].name; out[n].len = impl->generics[g].namelen; out[n].type = t; n++;
        }
        return n;
    }
    return 0;
}

/* Inside an impl-bundle method lowered for a host class, `this.<bundleAttr>` names an
 * attribute the BUNDLE declared; the class bound it POSITIONALLY via `impl X(hostField, …)`.
 * Rewrite the bundle's name to the host's field name before any by-name field lookup —
 * otherwise the lookup misses and emits the 255 sentinel index, which the VM rejects
 * ("CLASS_GET_I field index 255 out of bounds"). */
void impl_remap_field(cg_ctx *cg, const char **name, int *len) {
    if (!cg->impl_bundle || !cg->implb || !*name) return;
    for (int i = 0; i < cg->impl_bundle->nattrs && i < cg->nimplb; i++) {
        const tc_attr *at = &cg->impl_bundle->attrs[i];
        if (at->namelen == *len && memcmp(at->name, *name, (size_t)*len) == 0) {
            if (cg->implb[i]) { *name = cg->implb[i]; *len = cg->implblens[i]; }
            return;
        }
    }
}

/* Activate the `impl X(hostA, hostB)` binding of `cls` for the bundle declared by `impl`
 * (so impl_remap_field can translate the bundle's attr names). Clears it when there is no
 * such entry (a bundle composed without an explicit binding list needs no remap). */
void set_impl_binding(cg_ctx *cg, tc_decl *cls, tc_decl *impl) {
    cg->impl_bundle = NULL; cg->implb = NULL; cg->implblens = NULL; cg->nimplb = 0;
    if (!cls || !impl || cls->kind != TC_D_TYPE || !cls->aliased || !impl->aliased) return;
    const tc_type *cb = cls->aliased;
    for (int sidx = cb->nsupers - cb->n_impl_supers; sidx >= 0 && sidx < cb->nsupers; sidx++) {
        const tc_type *sup = cb->supers[sidx];
        if (impl_decl_of(cg, cls, sup) != impl) continue;
        cg->impl_bundle = impl->aliased;
        if (sup->nimplb <= 0) return;                    /* composed without a binding list */
        cg->implb = sup->implb; cg->implblens = sup->implblens; cg->nimplb = sup->nimplb;
        return;
    }
}

/* THE "nominal of kind K behind a sem" rule: through a nullable wrapper, a NOMINAL whose decl aliases a
 * body of kind `k` (class / interface / variant / …) — its DECL. Every "is this a class/interface/
 * variant?" question in codegen asks this one function; `nullable_out` (may be NULL) reports whether a
 * `T?` wrapper was stripped, for the sites where null-ness changes the answer (a static `is`). */
tc_decl *nominal_decl_of(tc_sem *t, tc_type_kind_ast k, int *nullable_out) {
    if (nullable_out) *nullable_out = 0;
    if (!t) return NULL;
    if (t->kind == TCS_NULLABLE) { if (nullable_out) *nullable_out = 1; t = t->elem; }
    tc_decl *d = (t && t->kind == TCS_NOMINAL) ? (tc_decl *)t->decl : NULL;
    return (d && d->kind == TC_D_TYPE && d->aliased && d->aliased->kind == k) ? d : NULL;
}

const tc_type *class_type_of(tc_sem *t)   { tc_decl *d = nominal_decl_of(t, TC_T_CLASS, NULL);     return d ? d->aliased : NULL; }

tc_decl       *class_decl_of(tc_sem *t)   { return nominal_decl_of(t, TC_T_CLASS, NULL); }

const tc_type *iface_type_of(tc_sem *t)   { tc_decl *d = nominal_decl_of(t, TC_T_INTERFACE, NULL); return d ? d->aliased : NULL; }

const tc_type *variant_type_of(tc_sem *t) { return variant_type_of_n(t, NULL); }

/* …and whether a `T?` wrapper was stripped. Every CONSTRUCTOR test reads the tag out of the
 * object's field 0, so a nullable scrutinee must have that load guarded — see emit_ctor_tag_eq. */
const tc_type *variant_type_of_n(tc_sem *t, int *nullable) { tc_decl *d = nominal_decl_of(t, TC_T_VARIANT, nullable); return d ? d->aliased : NULL; }

/* class declaration name of a nominal sem (NULL if not a class) */
static const char *class_name_of(tc_sem *t, int *len) {
    tc_decl *d = class_decl_of(t);
    if (!d || !d->name) return NULL;
    return type_ir_name(d, len);
}

/* does the class have a method of this name? (decides whether `new` calls a constructor) */
int class_has_method(const tc_type *ct, const char *name, int len) {
    if (!ct) return 0;
    for (int i = 0; i < ct->nmethods; i++)
        if (tc_method_answers_to(&ct->methods[i], name, len)) return 1;
    return 0;
}

/* every method DISPATCH NAME the interface type `isem` requires, supers included (n = capacity; returns the count) */
int iface_method_names(cg_ctx *cg, tc_sem *isem, const char **names, int *lens, int cap, int n) {
    if (isem && isem->kind == TCS_NULLABLE) isem = isem->elem;
    if (isem && cg->ngbinds > 0) isem = tc_subst(cg->cc->sem, isem, cg->gbinds, cg->ngbinds);
    const tc_type *it = iface_type_of(isem);
    if (!it || n < 0) return n;
    const tc_decl *d = (const tc_decl *)isem->decl;
    for (int i = 0; i < it->nmethods; i++) {
        int kl; const char *key = dispatch_key(cg, isem, &it->methods[i], &kl);
        int dup = 0;
        for (int k = 0; k < n; k++) if (lens[k] == kl && memcmp(names[k], key, (size_t)kl) == 0) { dup = 1; break; }
        if (dup) continue;
        if (n == cap) return -1;                                  /* over capacity: the caller reports, never a truncated (unsound) test */
        names[n] = key; lens[n] = kl; n++;
    }
    tc_gbind b[TC_MAX_GENERICS]; int nb = d->ngenerics > TC_MAX_GENERICS ? TC_MAX_GENERICS : d->ngenerics;
    if (nb > isem->nmembers) nb = 0;
    for (int g = 0; g < nb; g++) { b[g].name = d->generics[g].name; b[g].len = d->generics[g].namelen; b[g].type = isem->members[g]; }
    for (int s2 = 0; s2 < it->nsupers && n >= 0; s2++) {
        tc_sem *ss = cg_decl_type(cg, d, it->supers[s2]);
        if (ss && nb > 0) ss = tc_subst(cg->cc->sem, ss, b, nb);
        n = iface_method_names(cg, ss, names, lens, cap, n);
    }
    return n;
}

/* the enum type a PATH names: `Kind` (module-level, or a sibling of the namespace being lowered) or
 * `Season.Kind` (namespaced, any depth). NULL otherwise. */
const tc_type *enum_type_of_path(cg_ctx *cg, tc_expr *e) {
    if (!e) return NULL;
    if (e->kind == TC_E_IDENT) {
        if (cg->fn && cg_lookup(cg, e->name, e->namelen) != TC_VREG_NONE) return NULL;
        tc_decl *sd = cg_ns_lookup(cg, e->name, e->namelen, NULL, NULL);   /* a sibling type of the enclosing namespace(s) */
        if (sd) return (sd->kind == TC_D_TYPE && sd->aliased && sd->aliased->kind == TC_T_ENUM) ? sd->aliased : NULL;
        sd = cg_decl_of_kind(cg, e->name, e->namelen, TC_D_TYPE);
        return sd && sd->aliased && sd->aliased->kind == TC_T_ENUM ? sd->aliased : NULL;
    }
    if (e->kind == TC_E_MEMBER) {
        tc_decl *sd = tc_namespace_child(cg_namespace_of_path(cg, e->a), e->name, e->namelen, NULL);
        if (sd) return (sd->kind == TC_D_TYPE && sd->aliased && sd->aliased->kind == TC_T_ENUM) ? sd->aliased : NULL;
    }
    return NULL;
}

/* the integer value of an enum case (explicit `= N`, else sequential from 0); INT64_MIN if not found */
int64_t enum_case_value(const tc_type *et, const char *name, int len) {
    tc_enum_value local[64], *values = et->necases <= 64 ? local : malloc(sizeof(*values) * (size_t)et->necases);
    if (!values) abort();
    tc_enum_values(et, values);
    int64_t found = INT64_MIN;
    for (int i = 0; i < et->necases && found == INT64_MIN; i++)
        if (et->ecases[i].namelen == len && memcmp(et->ecases[i].name, name, (size_t)len) == 0)
            found = values[i].negative ? -(int64_t)(values[i].magnitude - 1) - 1 : (int64_t)values[i].magnitude;
    if (values != local) free(values);
    return found;
}

/* The tag a value of constructor `ci` of `vt` carries: its program-wide identity number
 * (tc_codegen.c cg_number_ctors), the same for a corresponding constructor of another variant.
 * Every program lowered through tc_codegen_module has the table; the position is the answer
 * only for a context without one. */
int cg_ctor_tag(cg_ctx *cg, const tc_type *vt, int ci) {
    if (!cg || !cg->prog || !cg->prog->ctor_keys || !vt || ci < 0 || ci >= vt->nctors) return ci;
    char buf[512];
    int l = tc_cg_ctor_key(&vt->ctors[ci], buf, sizeof buf);
    tc_ir_program *p = cg->prog;
    for (int i = 0; i < p->nctor_keys; i++)
        if (p->ctor_keylens[i] == l && memcmp(p->ctor_keys[i], buf, (size_t)l) == 0) return i;
    tc_diag_print(TC_RULE_TCE900, "internal: constructor '%s' has no identity tag\n", buf);   /* a position would collide with another tag */
    if (cg->fn) cg->fn->errors++;
    return -1;
}

/* a variant constructor's position in its declaration, and field count; -1 if not found */
int variant_ctor_index(const tc_type *vt, const char *name, int len, int *nparams) {
    if (!vt || !name) return -1;
    for (int i = 0; i < vt->nctors; i++)
        if (vt->ctors[i].namelen == len && memcmp(vt->ctors[i].name, name, (size_t)len) == 0) {
            if (nparams) *nparams = vt->ctors[i].nparams;
            return i;
        }
    return -1;
}

/* The lowering name for a class instance: the bare class name, or — for a generic
 * class instantiation — its monomorphized name (registering the instantiation so the
 * fixpoint lowers every method as "<mono>.<m>"). Outputs the instantiation binds so
 * callers can substitute field/param types. */
const char *class_mono_name(cg_ctx *cg, tc_sem *nt, int *outlen, tc_gbind *gb_out, int *ngb_out) {
    *ngb_out = 0;
    if (nt && nt->kind == TCS_NULLABLE) nt = nt->elem;
    if (nt && cg->ngbinds > 0) nt = tc_subst(cg->cc->sem, nt, cg->gbinds, cg->ngbinds);   /* inside a mono'd generic body */
    int clen = 0; const char *cname = class_name_of(nt, &clen);
    *outlen = clen;
    if (!cname || !nt || nt->kind != TCS_NOMINAL) return cname;
    tc_decl *cd = (tc_decl *)nt->decl;
    if (!cd || cd->kind != TC_D_TYPE || cd->ngenerics <= 0 || nt->nmembers <= 0) return cname;
    int nb = cd->ngenerics > TC_MAX_GENERICS ? TC_MAX_GENERICS : cd->ngenerics;
    for (int j = 0; j < nb; j++) {
        gb_out[j].name = cd->generics[j].name; gb_out[j].len = cd->generics[j].namelen;
        gb_out[j].type = j < nt->nmembers ? nt->members[j] : NULL;
        if (!gb_out[j].type) return cname;                       /* unbound arg → fall back to the bare name */
    }
    *ngb_out = nb;
    return mono_get(cg, cd, gb_out, nb, outlen);
}

/* Does a call with `arity` arguments reach this method: its parameters without a default, up to all of them? */
int method_takes_count(const tc_method *me, int arity) {
    int req = 0;
    for (int p = 0; p < me->nparams; p++) if (!me->params[p].def) req++;
    return arity >= req && arity <= me->nparams;
}


tc_decl *proto_target(cg_ctx *cg, const tc_decl *pd) {
    return pd && pd->kind == TC_D_PROTOTYPE && pd->name ? cg_type_seen_from(cg, pd, pd->name, pd->namelen) : NULL;
}

static int proto_extends(cg_ctx *cg, const tc_decl *pd, const tc_decl *td) {
    return pd && pd->kind == TC_D_PROTOTYPE && pd->name && pd->namelen == td->namelen &&
           memcmp(pd->name, td->name, (size_t)td->namelen) == 0 && proto_target(cg, pd) == td;
}

/* the prototype method of type `td` (by name, then arity when several) */
const tc_method *proto_method_by_arity(cg_ctx *cg, const tc_decl *td, const char *m, int mlen, int arity) {
    const tc_method *first = NULL;
    for (int i = 0; td && td->name && cg->mod && i < cg->mod->ndecls; i++) {
        tc_decl *d = cg->mod->decls[i];
        if (!proto_extends(cg, d, td)) continue;
        for (int k = 0; k < d->nmethods; k++)
            if (tc_method_answers_to(&d->methods[k], m, mlen)) {
                if (arity < 0 || method_takes_count(&d->methods[k], arity)) return &d->methods[k];
                if (!first) first = &d->methods[k];
            }
    }
    return first;
}

int proto_has_method(cg_ctx *cg, const tc_decl *td, const char *m, int mlen) {
    return proto_method_by_arity(cg, td, m, mlen, -1) != NULL;
}

const tc_decl *proto_decl_of(const tc_sem *t) {
    if (t && t->kind == TCS_NULLABLE) t = t->elem;
    const tc_decl *d = t && (t->kind == TCS_STRUCT || t->kind == TCS_NOMINAL) && t->name ? (const tc_decl *)t->decl : NULL;
    return d && d->kind == TC_D_TYPE && d->name ? d : NULL;
}

/* build the "Class.<dispatch key>" function name in the arena */
static const char *mangle_method_n(cg_ctx *cg, const char *cls, int clen, const char *m, int mlen, int *outlen) {
    char *nm = (char *)tc_arena_alloc(cg->arena, (size_t)(clen + 1 + mlen + 1));
    memcpy(nm, cls, (size_t)clen); nm[clen] = '.'; memcpy(nm + clen + 1, m, (size_t)mlen);
    nm[clen + 1 + mlen] = 0;
    *outlen = clen + 1 + mlen;
    return nm;
}

static void key_shared_names(const tc_sem *t, char *buf, int *pos, int cap, int depth) {
    if (!t || depth > 32) return;
    const tc_decl *d = t->kind == TCS_NOMINAL || t->kind == TCS_STRUCT ? (const tc_decl *)t->decl : NULL;
    if (d && d->ir_name) {
        const char *tail = memchr(d->ir_name, '~', (size_t)d->ir_namelen);
        for (const char *c = tail; c && c < d->ir_name + d->ir_namelen && *pos < cap - 1; c++) buf[(*pos)++] = *c;
    }
    key_shared_names(t->elem, buf, pos, cap, depth + 1);
    for (int m = 0; m < t->nmembers; m++) key_shared_names(t->members[m], buf, pos, cap, depth + 1);
}

/* A method's DISPATCH name. Names some type declares more than once (`fn [](k: string)` and
 * `fn [](i: int)` on one class; `fn *(o: Mat2)` and `fn *(s: int)`) carry the parameter
 * signature — `name@<mangled param types>` — so each overload has its own static function, vtable
 * slot and method-name id; every other method keeps its bare name (spec: Overload Resolution;
 * layered interfaces_operator_overload_dispatch, clo_matrix_scalar_mul). Registration (class
 * shapes), static calls, virtual dispatch and `is` presence tests all go through this one rule.
 * A function is named by the DECLARED parameter types (a type variable prints as its name). A call
 * through an interface and a class's method table use the types with every type parameter bound
 * (dispatch_key, cg_bind_dispatch). */
static const char *method_key_spell(tc_ir_program *prog, tc_arena *a, tc_check *cc, const tc_method *me, tc_gbind *parameters, int np, int *outlen) {
    cg_ctx naming = { .arena = a, .cc = cc, .prog = prog };
    int invalid = 0;
    const char *key = callable_binding_name(&naming, a, me->name, me->namelen, NULL,
                                            parameters, np, 1, np > 64, outlen, &invalid);
    if (key || invalid) {
        if (!key) { *outlen = me->namelen; key = me->name; }
        return key;
    }
    char pbuf[64][512]; int plen[64], clipped = 0;
    size_t total = (size_t)me->namelen + 1;
    for (int i = 0; i < np; i++) {
        if (parameters[i].type) tc_sem_to_string(parameters[i].type, pbuf[i], sizeof pbuf[i]);
        else { pbuf[i][0] = '?'; pbuf[i][1] = 0; }
        plen[i] = (int)strlen(pbuf[i]);
        key_shared_names(parameters[i].type, pbuf[i], &plen[i], (int)sizeof pbuf[i], 0);
        pbuf[i][plen[i]] = 0;
        clipped |= plen[i] >= (int)sizeof pbuf[i] - 1;
        total += (size_t)plen[i] + 1;
    }
    if (clipped) {
        key = callable_binding_name(&naming, a, me->name, me->namelen, NULL,
                                     parameters, np, 1, 1, outlen, &invalid);
        if (!key) { *outlen = me->namelen; key = me->name; }
        return key;
    }
    if (total > INT_MAX) abort();
    char *nm = (char *)tc_arena_alloc(a, total + 1);
    memcpy(nm, me->name, (size_t)me->namelen);
    int pos = me->namelen; nm[pos++] = '@';
    for (int i = 0; i < np; i++) { if (i) nm[pos++] = ','; memcpy(nm + pos, pbuf[i], (size_t)plen[i]); pos += plen[i]; }
    nm[pos] = 0; *outlen = pos;
    return nm;
}

/* The dispatch key of `me` with `binds` put in, then `more`. `types_out` (may be NULL) receives the
 * parameter types the key spells, allocated in `a`. */
static const char *method_key_at(tc_ir_program *prog, tc_arena *a, tc_check *cc, const tc_method *me, tc_gbind *binds, int nbinds,
                                 tc_gbind *more, int nmore, tc_sem ***types_out, int *outlen) {
    if (types_out) *types_out = NULL;
    if (!prog || !me || !tc_ir_method_overloaded(prog, me->name, me->namelen)) { *outlen = me ? me->namelen : 0; return me ? me->name : NULL; }
    int np = me->nparams;
    tc_gbind local[64] = {0}, *parameters = local;
    if (np > 64) {
        parameters = calloc((size_t)np, sizeof(*parameters));
        if (!parameters) abort();
    }
    for (int i = 0; i < np; i++)
        parameters[i].type = me->params[i].type ? cg_decl_type_cc(cc, cc->module, me->lexical_owner, me->params[i].type) : NULL;
    for (int i = 0; i < np && nbinds > 0; i++)
        if (parameters[i].type) parameters[i].type = tc_subst(cc->sem, parameters[i].type, binds, nbinds);
    for (int i = 0; i < np && nmore > 0; i++)
        if (parameters[i].type) parameters[i].type = tc_subst(cc->sem, parameters[i].type, more, nmore);
    const char *key = method_key_spell(prog, a, cc, me, parameters, np, outlen);
    if (types_out) {
        *types_out = (tc_sem **)tc_arena_alloc(a, sizeof(tc_sem *) * (size_t)(np > 0 ? np : 1));
        for (int i = 0; i < np; i++) (*types_out)[i] = parameters[i].type;
    }
    if (parameters != local) free(parameters);
    return key;
}

const char *method_key_bound(tc_ir_program *prog, tc_arena *a, tc_check *cc, const tc_method *me, tc_gbind *binds, int nbinds, int *outlen) {
    return method_key_at(prog, a, cc, me, binds, nbinds, NULL, 0, NULL, outlen);
}

const char *method_key_types(tc_ir_program *prog, tc_arena *a, tc_check *cc, const tc_method *me, tc_gbind *binds, int nbinds, tc_sem ***types_out, int *outlen) {
    return method_key_at(prog, a, cc, me, binds, nbinds, NULL, 0, types_out, outlen);
}

static int iface_binds_for(cg_ctx *cg, tc_sem *isem, const tc_method *me, tc_gbind *out, int cap, int *nout, int depth) {
    if (isem && isem->kind == TCS_NULLABLE) isem = isem->elem;
    if (!isem || depth > 16) return 0;
    if (isem->kind == TCS_JOIN) {
        for (int i = 0; i < isem->nmembers; i++)
            if (iface_binds_for(cg, isem->members[i], me, out, cap, nout, depth + 1)) return 1;
        return 0;
    }
    const tc_decl *d = isem->kind == TCS_NOMINAL ? (const tc_decl *)isem->decl : NULL;
    if (!d || d->kind != TC_D_TYPE || !d->aliased || d->aliased->kind != TC_T_INTERFACE) return 0;
    const tc_type *it = d->aliased;
    tc_gbind b[TC_MAX_GENERICS]; int nb = d->ngenerics > TC_MAX_GENERICS ? TC_MAX_GENERICS : d->ngenerics;
    if (nb > isem->nmembers) nb = 0;
    for (int g = 0; g < nb; g++) { b[g].name = d->generics[g].name; b[g].len = d->generics[g].namelen; b[g].type = isem->members[g]; }
    if (it->nmethods > 0 && me >= it->methods && me < it->methods + it->nmethods) {
        *nout = nb < cap ? nb : cap;
        for (int g = 0; g < *nout; g++) out[g] = b[g];
        return 1;
    }
    for (int s = 0; s < it->nsupers; s++) {
        tc_sem *ss = cg_decl_type(cg, d, it->supers[s]);
        if (ss && nb > 0) ss = tc_subst(cg->cc->sem, ss, b, nb);
        if (iface_binds_for(cg, ss, me, out, cap, nout, depth + 1)) return 1;
    }
    return 0;
}

static const char *dispatch_sig_note(cg_ctx *cg, const tc_method *me, const char *key, int kl, tc_sem **types) {
    mono_reg *r = cg->mono;
    if (!r || !types) return key;
    tc_mutex_lock(&r->lock);
    int found = 0;
    for (int i = 0; i < r->ndsigs && !found; i++)
        found = r->dsigs[i].keylen == kl && memcmp(r->dsigs[i].key, key, (size_t)kl) == 0;
    if (!found) {
        if (r->ndsigs == r->dsigcap) { r->dsigcap = r->dsigcap ? r->dsigcap * 2 : 16; r->dsigs = (cg_dsig *)realloc(r->dsigs, sizeof(cg_dsig) * (size_t)r->dsigcap); }
        cg_dsig *x = &r->dsigs[r->ndsigs++];
        x->key = tc_arena_strndup(r->arena, key, (size_t)kl); x->keylen = kl;
        x->name = me->name; x->namelen = me->namelen; x->ntypes = me->nparams;
        x->types = (tc_sem **)tc_arena_alloc(r->arena, sizeof(tc_sem *) * (size_t)(me->nparams > 0 ? me->nparams : 1));
        for (int i = 0; i < me->nparams; i++) x->types[i] = types[i];
    }
    tc_mutex_unlock(&r->lock);
    return key;
}

/* The dispatch key of interface method `me` at a use through the interface type `rsem`: its
 * parameter types with the type arguments of `rsem` put in, then those of the body being lowered. */
const char *dispatch_key(cg_ctx *cg, tc_sem *rsem, const tc_method *me, int *outlen) {
    if (!cg->prog || !me || !tc_ir_method_overloaded(cg->prog, me->name, me->namelen)) return method_key(cg, me, outlen);
    if (rsem && cg->ngbinds > 0) rsem = tc_subst(cg->cc->sem, rsem, cg->gbinds, cg->ngbinds);
    tc_gbind ib[TC_MAX_GENERICS]; int nib = 0;
    iface_binds_for(cg, rsem, me, ib, TC_MAX_GENERICS, &nib, 0);
    tc_sem **types = NULL;
    const char *key = method_key_at(cg->prog, cg->arena, cg->cc, me, ib, nib, cg->gbinds, cg->ngbinds, &types, outlen);
    return dispatch_sig_note(cg, me, key, *outlen, types);
}

/* Is `key` the bound key of a use lowered so far? Its slot is settled after the last instance (cg_bind_dispatch). */
int dispatch_key_noted(cg_ctx *cg, const char *key, int kl) {
    mono_reg *r = cg->mono;
    if (!r) return 0;
    tc_mutex_lock(&r->lock);
    int found = 0;
    for (int i = 0; i < r->ndsigs && !found; i++)
        found = r->dsigs[i].keylen == kl && memcmp(r->dsigs[i].key, key, (size_t)kl) == 0;
    tc_mutex_unlock(&r->lock);
    return found;
}

const char *method_key_r(tc_ir_program *prog, tc_arena *a, tc_check *cc, const tc_method *me, int *outlen) {
    return method_key_bound(prog, a, cc, me, NULL, 0, outlen);
}

const char *method_key(cg_ctx *cg, const tc_method *me, int *outlen) { return method_key_r(cg->prog, cg->arena, cg->cc, me, outlen); }

/* "Class.<dispatch name>" — the static function a method lowers to */
const char *mangle_method(cg_ctx *cg, const char *cls, int clen, const tc_method *me, int *outlen) {
    int kl; const char *key = method_key(cg, me, &kl);
    return mangle_method_n(cg, cls, clen, key, kl, outlen);
}

/* the first same-name method of the type body with the given arity (-1 = any); the callers try the
 * checker's overload stamp first (see resolved_method / op_dispatch) */
const tc_method *type_method_by_arity(const tc_type *ct, const char *nm, int nl, int arity) {
    for (int i = 0; ct && i < ct->nmethods; i++) {
        const tc_method *me = &ct->methods[i];
        if (tc_method_answers_to(me, nm, nl) && (arity < 0 || method_takes_count(me, arity))) return me;   /* incl. `fn a | b` aliases */
    }
    return NULL;
}

/* does the interface (or one of its supers) declare method `m`? */
int iface_has_method(cg_ctx *cg, const tc_type *it, const char *m, int mlen) {
    if (!it) return 0;
    if (class_has_method(it, m, mlen)) return 1;
    for (int i = 0; i < it->nsupers; i++)
        if (iface_has_method(cg, iface_type_of(cg_decl_type(cg, decl_of_body(cg, it), it->supers[i])), m, mlen)) return 1;
    return 0;
}
