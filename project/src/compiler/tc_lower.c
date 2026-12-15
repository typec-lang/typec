/**
 * tc_lower.c - AST type -> interned semantic type. See tc_lower.h.
 */

#include "tc_lower.h"
#include "tc_subtype.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static int strenum_has(const tc_type *t, const char *s, int len) {
    for (int i = 0; i < t->nsenum; i++)
        if (t->senumlens[i] == len && memcmp(t->senum[i], s, (size_t)len) == 0) return 1;
    return 0;
}

/* Do two string-literal types name the same set of strings (in any order, repeats counted once)? */
int tc_same_strenum_set(const tc_type *a, const tc_type *b) {
    for (int i = 0; i < a->nsenum; i++) if (!strenum_has(b, a->senum[i], a->senumlens[i])) return 0;
    for (int j = 0; j < b->nsenum; j++) if (!strenum_has(a, b->senum[j], b->senumlens[j])) return 0;
    return 1;
}

static const tc_type *strenum_body(const tc_sem *t) {
    if (!t || t->kind != TCS_NOMINAL || !t->decl) return NULL;
    const tc_decl *d = t->decl;
    return d->kind == TC_D_TYPE && d->aliased && d->aliased->kind == TC_T_STRENUM ? d->aliased : NULL;
}

/* Spec 3.1.14: a union whose every member is a string union is the string union of their strings,
 * each counted once. NULL when a member is something else. */
static tc_type *merged_strenum(tc_sem_ctx *c, tc_sem **m, int n) {
    size_t total = 0;
    for (int i = 0; i < n; i++) {
        const tc_type *part = strenum_body(m[i]);
        if (!part) return NULL;
        total += (size_t)part->nsenum;
    }
    tc_type *t = tc_arena_alloc(c->arena, sizeof(tc_type));
    memset(t, 0, sizeof(*t));
    t->kind = TC_T_STRENUM;
    t->senum = tc_arena_alloc(c->arena, sizeof(char *) * (total ? total : 1));
    t->senumlens = tc_arena_alloc(c->arena, sizeof(int) * (total ? total : 1));
    for (int i = 0; i < n; i++) {
        const tc_type *part = strenum_body(m[i]);
        for (int j = 0; j < part->nsenum; j++) {
            if (strenum_has(t, part->senum[j], part->senumlens[j])) continue;
            t->senum[t->nsenum] = part->senum[j]; t->senumlens[t->nsenum] = part->senumlens[j]; t->nsenum++;
        }
    }
    return t;
}

/* An inline string-literal type (`"a"`, `"a" | "b"`) is a string enum without a declaration.
 * Give it one, shared by every occurrence of the same set, so it is checked exactly like a
 * named `type E = "a" | "b"`. */
static tc_sem *lower_anon_strenum(tc_sem_ctx *c, const tc_type *t) {
    tc_decl *d = NULL;
    tc_mutex_lock(&c->lock);
    for (size_t k = 0; k < c->nstrenums && !d; k++)
        if (tc_same_strenum_set(((tc_decl *)c->strenums[k])->aliased, t)) d = c->strenums[k];
    if (!d) {
        size_t len = 0;
        for (int i = 0; i < t->nsenum; i++) len += (size_t)t->senumlens[i] + 5;
        char *name = tc_arena_alloc(c->arena, len + 1), *w = name;
        for (int i = 0; i < t->nsenum; i++) {
            if (i) { memcpy(w, " | ", 3); w += 3; }
            int quoted = t->senumlens[i] >= 2 && t->senum[i][0] == '"';   /* the parser keeps the quotes */
            if (!quoted) *w++ = '"';
            memcpy(w, t->senum[i], (size_t)t->senumlens[i]); w += t->senumlens[i];
            if (!quoted) *w++ = '"';
        }
        *w = 0;
        d = tc_arena_alloc(c->arena, sizeof(tc_decl));
        memset(d, 0, sizeof(*d));
        d->kind = TC_D_TYPE;
        d->name = name; d->namelen = (int)(w - name);
        d->aliased = (tc_type *)t;
        if (c->nstrenums == c->strenums_cap) {
            c->strenums_cap = c->strenums_cap ? c->strenums_cap * 2 : 8;
            c->strenums = realloc(c->strenums, sizeof(void *) * c->strenums_cap);
        }
        c->strenums[c->nstrenums++] = d;
    }
    tc_mutex_unlock(&c->lock);
    return tc_sem_nominal(c, d, d->name, d->namelen);
}

static int prim_of(const char *n, int len, tc_sem_kind *out) {
#define M(s, k) if (len == (int)(sizeof(s) - 1) && memcmp(n, s, (size_t)len) == 0) { *out = k; return 1; }
    M("int", TCS_INT) M("uint", TCS_UINT) M("byte", TCS_BYTE)
    M("f32", TCS_F32) M("f64", TCS_F64) M("bool", TCS_BOOL)
    M("string", TCS_STRING) M("void", TCS_VOID) M("never", TCS_NEVER) M("null", TCS_NULL)
#undef M
    return 0;
}

/* lowering context: interner, scope, and the stack of decls currently being
 * structurally expanded (so a self-reference becomes a finite nominal back-edge). */
typedef struct lower_frame {
    tc_decl *decl;
    struct lower_frame *prev;
} lower_frame;

typedef struct {
    tc_sem_ctx *c;
    tc_scope   *scope;
    lower_frame *stack;
    tc_arena home_scratch;
    int home_initialized;
} lctx;

static tc_sem *lower(lctx *L, const tc_type *t);

static tc_scope *lower_decl_home(lctx *L, const tc_decl *decl) {
    tc_scope *global = L->scope;
    while (global && global->parent) global = global->parent;
    if (decl->parent_ns && !L->home_initialized) {
        tc_arena_init(&L->home_scratch, 4096);
        L->home_initialized = 1;
    }
    return tc_scope_decl_home(&L->home_scratch, global, L->scope, decl);
}

static tc_sem *lower_function(lctx *L, const tc_param *params, tc_sem **types, int n,
                              const tc_type *result_ast, tc_sem *result, int is_cfn) {
    if (n < 0 || (n && !types)) return tc_sem_prim(L->c, TCS_ERROR);
    int guard_param = -1;
    tc_sem *guard_type = NULL;
    if (result_ast && result_ast->kind == TC_T_GUARD) {
        if (!params || !result_ast->name || !result_ast->of)
            return tc_sem_prim(L->c, TCS_ERROR);
        for (int i = 0; i < n; i++) {
            if (params[i].name && params[i].namelen == result_ast->namelen &&
                memcmp(params[i].name, result_ast->name, (size_t)result_ast->namelen) == 0) {
                if (guard_param >= 0) return tc_sem_prim(L->c, TCS_ERROR);
                guard_param = i;
            }
        }
        if (guard_param < 0) return tc_sem_prim(L->c, TCS_ERROR);
        guard_type = lower(L, result_ast->of);
        if (!guard_type || guard_type->kind == TCS_ERROR) return tc_sem_prim(L->c, TCS_ERROR);
        result = tc_sem_prim(L->c, TCS_BOOL);
    }
    int any_mut = 0;
    for (int i = 0; params && i < n; i++) any_mut |= params[i].is_mut || params[i].flows;
    uint8_t local_mut[64], *mut = NULL;
    if (any_mut) {
        mut = n <= 64 ? local_mut : malloc((size_t)n);
        if (!mut) abort();
        for (int i = 0; i < n; i++) mut[i] = (uint8_t)((params[i].is_mut != 0) | (params[i].flows ? 2 : 0));
    }
    tc_sem *fn = tc_sem_function_effects(L->c, types, n, result, is_cfn,
                                           mut, guard_param, guard_type, result_ast && result_ast->returns_new);
    if (mut && mut != local_mut) free(mut);
    return fn;
}

static tc_sem *lower_list(lctx *L, const tc_type *t,
                          tc_sem *(*mk)(tc_sem_ctx *, tc_sem **, int)) {
    int n = t->nlist > 256 ? 256 : t->nlist;
    tc_sem **m = malloc(sizeof(*m) * (size_t)(n > 0 ? n : 1));
    if (!m) abort();
    for (int i = 0; i < n; i++) m[i] = lower(L, t->list[i]);
    tc_sem *r = mk(L->c, m, n);
    free(m);
    return r;
}

static int on_stack(lctx *L, tc_decl *d) {
    for (lower_frame *f = L->stack; f; f = f->prev) if (f->decl == d) return 1;
    return 0;
}

static tc_sem *lower_name(lctx *L, const tc_type *t) {
    tc_sem_kind pk;
    if (prim_of(t->name, t->namelen, &pk)) return tc_sem_prim(L->c, pk);

    const struct tc_decl *sent = NULL;          /* builtin runtime types: sender<T>, channel<T>, … */
#define BN(s, p) (t->namelen == (int)(sizeof(s) - 1) && memcmp(t->name, s, (size_t)t->namelen) == 0 ? (sent = (p), 1) : 0)
    if (BN("sender", &tc_b_sender) || BN("receiver", &tc_b_receiver) || BN("channel", &tc_b_channel) || BN("inbox", &tc_b_inbox) ||
        BN("process", &tc_b_process)) {
        tc_sem *bga[16]; int bnga = t->ngargs > 16 ? 16 : t->ngargs;
        for (int i = 0; i < bnga; i++) bga[i] = lower(L, t->gargs[i]);
        return tc_sem_nominal_g(L->c, (void *)sent, t->name, t->namelen, bga, bnga);
    }
#undef BN

    int seg = t->namelen;                       /* dotted `A.B`: resolve head `A` */
    for (int i = 0; i < t->namelen; i++) if (t->name[i] == '.') { seg = i; break; }

    /* lower any explicit generic args (`Result<int, string>`) */
    tc_sem *ga[16]; int nga = t->ngargs > 16 ? 16 : t->ngargs;
    for (int i = 0; i < nga; i++) ga[i] = lower(L, t->gargs[i]);

    tc_sym *sym = L->scope ? tc_scope_lookup(L->scope, t->name, seg) : NULL;
    if (sym && sym->kind == TC_SYM_TYPE && !tc_sym_in_reach(sym)) sym = NULL;
    if (sym && sym->kind == TC_SYM_TYPE && !sym->decl && sym->type &&
        seg == t->namelen && t->ngargs == 0) return (tc_sem *)sym->type;
    tc_decl *d = NULL;
    int tail = seg;                              /* offset of the '.' after the resolved TYPE (namelen when none) */
    if (sym && sym->kind == TC_SYM_NAMESPACE && sym->decl && seg < t->namelen) {
        /* `Ns.Type`, `Outer.Inner.Type` — walk the path through namespace subdecls at ANY depth
         * (types hoisted out of a namespace carry a dotted program name; match on the base name).
         * The resolved decl then takes the SAME tail as an undotted spelling — a namespaced struct is
         * still a struct, and `Ns.Variant.Ctor` is still a constructor type. */
        tc_decl *ns = sym->decl; int pos = seg + 1;
        while (ns && pos <= t->namelen) {
            int e = pos; while (e < t->namelen && t->name[e] != '.') e++;
            tc_decl *hit = NULL;
            for (int i = 0; i < ns->nsubdecls && !hit; i++) {
                tc_decl *dd = ns->subdecls[i];
                if (!dd) continue;
                int bl; const char *bn = dd->kind == TC_D_TYPE ? tc_decl_basename(dd, &bl) : dd->name;
                if (dd->kind != TC_D_TYPE) bl = dd->namelen;
                if ((dd->kind == TC_D_TYPE || dd->kind == TC_D_NAMESPACE) && bn && bl == e - pos && memcmp(bn, t->name + pos, (size_t)bl) == 0 &&
                    !tc_ns_member_hidden(ns, dd, NULL)) hit = dd;
            }
            if (!hit) break;
            if (hit->kind == TC_D_TYPE) { d = hit; tail = e; break; }
            ns = hit; pos = e + 1;
        }
        if (!d) return tc_sem_named(L->c, t->name, t->namelen);   /* no such member: unresolved */
    } else {
        if (!sym || sym->kind != TC_SYM_TYPE || !sym->decl || sym->decl->kind != TC_D_TYPE)
            return tc_sem_named(L->c, t->name, t->namelen);   /* generic / unresolved / non-type */
        d = sym->decl;
    }
    if (d->type_cyclic) return tc_sem_prim(L->c, TCS_ERROR);   /* refused by the recursion pre-check: no value of it exists */
    if (tail != t->namelen) {                    /* dotted variant-ctor etc. */
        /* `Result.Ok` is the CONSTRUCTOR type, not the bare variant — same decl and the same
         * generic-argument vector (the args belong to `Result`, which is why `Ok` carries an
         * `E` slot it never uses), distinguished only by the tag. Anything dotted that is not
         * one of the variant's constructors keeps the old head-only behaviour. */
        const char *ct = t->name + tail + 1; int ctlen = t->namelen - tail - 1;
        if (ctlen > 0 && d->aliased && d->aliased->kind == TC_T_VARIANT)
            for (int i = 0; i < d->aliased->nctors; i++)
                if (d->aliased->ctors[i].namelen == ctlen &&
                    memcmp(d->aliased->ctors[i].name, ct, (size_t)ctlen) == 0)
                    return tc_sem_vctor(L->c, d, t->name, tail, ga, nga, ct, ctlen);
        return tc_sem_nominal_g(L->c, d, t->name, tail, ga, nga);
    }
    if (d->ngenerics > 0) {                       /* TODO(generics): carry args now, monomorphize at codegen */
        const tc_type *ab = d->aliased;
        if (ab && nga > 0 && !on_stack(L, d) &&
            (ab->kind == TC_T_NAME || ab->kind == TC_T_ARRAY || ab->kind == TC_T_NULLABLE ||
             ab->kind == TC_T_TUPLE || ab->kind == TC_T_FN || ab->kind == TC_T_CONST || ab->kind == TC_T_JOIN)) {
            /* a generic ALIAS (`type BA<T> = Box<T>`): it is the aliased type with the arguments
             * put in, not a type of its own, so expand it (a nominal over the alias knew no fields) */
            if ((size_t)d->ngenerics > SIZE_MAX / sizeof(tc_sym)) abort();
            tc_sym inline_formals[4];
            tc_sym *formals = d->ngenerics <= 4 ? inline_formals : calloc((size_t)d->ngenerics, sizeof(*formals));
            if (!formals) abort();
            if (formals == inline_formals) memset(formals, 0, sizeof(*formals) * (size_t)d->ngenerics);
            for (int i = 0; i < d->ngenerics; i++) {
                formals[i].kind = TC_SYM_GENERIC;
                formals[i].name = d->generics[i].name;
                formals[i].namelen = d->generics[i].namelen;
            }
            tc_scope *saved_scope = L->scope;
            const char *saved_source = tc_scope_cur_src();
            const tc_module *module = tc_scope_cur_module();
            tc_scope formal_scope = { .parent = lower_decl_home(L, d), .syms = formals,
                                      .nsyms = d->ngenerics, .cap = d->ngenerics };
            tc_scope_prefer_src(d->src_path, module);
            lower_frame frame = { d, L->stack };
            L->stack = &frame;
            L->scope = &formal_scope;
            tc_sem *body = lower(L, ab);
            L->scope = saved_scope;
            L->stack = frame.prev;
            tc_scope_prefer_src(saved_source, module);
            if (formals != inline_formals) free(formals);
            if (ab->kind == TC_T_JOIN && body->kind != TCS_STRUCT)   /* a join of interfaces keeps its name */
                return tc_sem_nominal_g(L->c, d, t->name, t->namelen, ga, nga);
            tc_gbind b[16]; int nb = d->ngenerics < nga ? d->ngenerics : nga;
            if (nb > 16) nb = 16;
            for (int i = 0; i < nb; i++) { b[i].name = d->generics[i].name; b[i].len = d->generics[i].namelen; b[i].type = ga[i]; }
            return tc_subst(L->c, body, b, nb);
        }
        return tc_sem_nominal_g(L->c, d, t->name, t->namelen, ga, nga);
    }

    tc_type *body = d->aliased;
    if (!body) return tc_sem_nominal_g(L->c, d, t->name, t->namelen, ga, nga);

    switch (body->kind) {                         /* nominal kinds: never traverse contents */
        case TC_T_CLASS: case TC_T_OPAQUE: case TC_T_VARIANT:
        case TC_T_ENUM:  case TC_T_INTERFACE: case TC_T_IMPL: case TC_T_STRENUM:
            return tc_sem_nominal_g(L->c, d, t->name, t->namelen, ga, nga);
        default: break;                           /* struct / pure alias: expand structurally */
    }
    if (on_stack(L, d))                           /* recursion → finite nominal back-edge */
        return tc_sem_nominal_g(L->c, d, t->name, t->namelen, ga, nga);

    tc_scope *saved_scope = L->scope;
    const char *saved_source = tc_scope_cur_src();
    const tc_module *module = tc_scope_cur_module();
    L->scope = lower_decl_home(L, d);
    tc_scope_prefer_src(d->src_path, module);
    lower_frame frame = { d, L->stack };
    L->stack = &frame;
    tc_sem *r;
    if (body->kind == TC_T_STRUCT) {              /* a *named* struct alias: keep its identity (decl) */
        const char *fn[256]; int fl[256]; tc_sem *ty[256];
        int nf = body->nfields > 256 ? 256 : body->nfields;
        for (int i = 0; i < nf; i++) { fn[i] = body->fields[i].name; fl[i] = body->fields[i].namelen; ty[i] = lower(L, body->fields[i].type); }
        r = tc_sem_struct_named(L->c, d, d->name, d->namelen, fn, fl, ty, nf);
    } else {
        r = lower(L, body);                        /* a transparent (pure) alias: expand */
        tc_sem *inst = r->kind == TCS_NOMINAL && !tc_sem_is_const(r) ? tc_lower_struct_instance(L->c, r) : NULL;
        if (inst && inst->kind == TCS_STRUCT)               /* `type IntPair = Pair<int>` — the instance's fields under the alias's name */
            r = tc_sem_struct_named(L->c, d, d->name, d->namelen, inst->fnames, inst->fnamelens, inst->members, inst->nmembers);
        else if (r->kind == TCS_STRUCT && !tc_sem_is_const(r))   /* `type Z = Vec2` — Z is its own named struct (its prototype/display) */
            r = tc_sem_struct_named(L->c, d, d->name, d->namelen, r->fnames, r->fnamelens, r->members, r->nmembers);
        else if (body->kind == TC_T_JOIN && r->kind == TCS_JOIN)   /* `type Entity = A & B` — named join */
            r = tc_sem_join_named(L->c, d, d->name, d->namelen, r->members, r->nmembers);
    }
    L->stack = frame.prev;
    L->scope = saved_scope;
    tc_scope_prefer_src(saved_source, module);
    return r;
}

/* The text of an inline interface or variant type: `canon` spells its free generic parameters by
 * position and sorts methods and constructors, so one text means one structural type. */
typedef struct { char *text; size_t len, cap; } anon_buf;
typedef struct { const char *name; int len; } anon_formal;
typedef struct {
    tc_scope *scope;
    anon_formal formals[16];
    int nformals, canon;
} anon_text;

static void anon_put(anon_buf *b, const char *s, size_t n) {
    if (b->len + n + 1 > b->cap) {
        b->cap = (b->len + n + 1) * 2;
        b->text = realloc(b->text, b->cap);
        if (!b->text) abort();
    }
    memcpy(b->text + b->len, s, n);
    b->len += n;
    b->text[b->len] = 0;
}
static void anon_puts(anon_buf *b, const char *s) { anon_put(b, s, strlen(s)); }

static int anon_cmp(const void *a, const void *b) { return strcmp(*(char *const *)a, *(char *const *)b); }

/* `parts` joined: sorted when canonical, each freed */
static void anon_join(anon_text *x, anon_buf *b, char **parts, int n, const char *sep) {
    if (x->canon) qsort(parts, (size_t)n, sizeof(*parts), anon_cmp);
    for (int i = 0; i < n; i++) {
        if (i) anon_puts(b, sep);
        anon_puts(b, parts[i]);
        free(parts[i]);
    }
    free(parts);
}

static int anon_formal_of(anon_text *x, const tc_type *t) {
    for (int i = 0; i < t->namelen; i++) if (t->name[i] == '.') return -1;
    tc_sem_kind prim;
    if (!x->scope || prim_of(t->name, t->namelen, &prim) || tc_is_builtin_type(t->name, t->namelen)) return -1;
    tc_sym *sym = tc_scope_lookup(x->scope, t->name, t->namelen);
    if (sym && sym->kind != TC_SYM_GENERIC && !(sym->kind == TC_SYM_TYPE && !sym->decl && sym->type)) return -1;
    for (int i = 0; i < x->nformals; i++)
        if (x->formals[i].len == t->namelen && memcmp(x->formals[i].name, t->name, (size_t)t->namelen) == 0) return i;
    if (x->nformals == 16) return -1;
    x->formals[x->nformals].name = t->name; x->formals[x->nformals].len = t->namelen;
    return x->nformals++;
}

static void anon_type(anon_text *x, anon_buf *b, const tc_type *t);

static void anon_list(anon_text *x, anon_buf *b, tc_type **list, int n, const char *sep) {
    for (int i = 0; i < n; i++) {
        if (i) anon_puts(b, sep);
        anon_type(x, b, list[i]);
    }
}

static void anon_fields(anon_text *x, anon_buf *b, const tc_field *f, int n) {
    for (int i = 0; i < n; i++) {
        if (i) anon_puts(b, ", ");
        anon_put(b, f[i].name, (size_t)f[i].namelen);
        anon_puts(b, ": ");
        anon_type(x, b, f[i].type);
    }
}

static void anon_method(anon_text *x, anon_buf *b, const tc_method *m) {
    if (!m->is_pure && !m->is_static) anon_puts(b, "mut ");
    anon_puts(b, m->flows_self ? "fn *" : "fn ");
    anon_put(b, m->name, (size_t)m->namelen);
    if (m->nalts) {
        char **alts = malloc(sizeof(*alts) * (size_t)m->nalts);
        if (!alts) abort();
        for (int i = 0; i < m->nalts; i++) {
            alts[i] = malloc((size_t)m->alts[i].namelen + 1);
            if (!alts[i]) abort();
            memcpy(alts[i], m->alts[i].name, (size_t)m->alts[i].namelen);
            alts[i][m->alts[i].namelen] = 0;
        }
        anon_puts(b, "|");
        anon_join(x, b, alts, m->nalts, "|");
    }
    anon_puts(b, "(");
    for (int i = 0; i < m->nparams; i++) {
        if (i) anon_puts(b, ", ");
        if (m->params[i].is_mut) anon_puts(b, "mut ");
        if (m->params[i].flows) anon_puts(b, "*");
        anon_type(x, b, m->params[i].type);
    }
    anon_puts(b, ") -> ");
    if (m->ret) anon_type(x, b, m->ret); else anon_puts(b, "void");
}

static void anon_type(anon_text *x, anon_buf *b, const tc_type *t) {
    if (!t) return;
    if (t->returns_new) anon_puts(b, "new ");
    switch (t->kind) {
        case TC_T_NAME: {
            int formal = t->ngargs ? -1 : anon_formal_of(x, t);
            if (formal >= 0 && x->canon) {
                char pos[16];
                snprintf(pos, sizeof pos, "$%d", formal);
                anon_puts(b, pos);
                return;
            }
            anon_put(b, t->name, (size_t)t->namelen);
            if (t->ngargs) { anon_puts(b, "<"); anon_list(x, b, t->gargs, t->ngargs, ", "); anon_puts(b, ">"); }
            return;
        }
        case TC_T_ARRAY:    anon_type(x, b, t->of); anon_puts(b, "[]"); return;
        case TC_T_NULLABLE: anon_type(x, b, t->of); anon_puts(b, "?"); return;
        case TC_T_TUPLE:    anon_puts(b, "("); anon_list(x, b, t->list, t->nlist, ", "); anon_puts(b, ")"); return;
        case TC_T_UNION:    anon_list(x, b, t->list, t->nlist, " | "); return;
        case TC_T_JOIN:     anon_list(x, b, t->list, t->nlist, " & "); return;
        case TC_T_FN:
            anon_puts(b, t->is_coro ? "coro(" : t->is_cfn ? "cfn(" : "fn(");
            for (int i = 0; i < t->nlist; i++) {
                if (i) anon_puts(b, ", ");
                if (t->fn_params && t->fn_params[i].is_mut) anon_puts(b, "mut ");
                if (t->fn_params && t->fn_params[i].flows) anon_puts(b, "*");
                anon_type(x, b, t->list[i]);
            }
            anon_puts(b, ") -> ");
            if (t->ret) anon_type(x, b, t->ret); else anon_puts(b, "void");
            return;
        case TC_T_GUARD:
            anon_put(b, t->name, (size_t)t->namelen);
            anon_puts(b, " is ");
            anon_type(x, b, t->of);
            return;
        case TC_T_STRUCT:   anon_puts(b, "{ "); anon_fields(x, b, t->fields, t->nfields); anon_puts(b, " }"); return;
        case TC_T_STRENUM:
            for (int i = 0; i < t->nsenum; i++) {
                if (i) anon_puts(b, " | ");
                anon_puts(b, "\"");
                anon_put(b, t->senum[i], (size_t)t->senumlens[i]);
                anon_puts(b, "\"");
            }
            return;
        case TC_T_VARIANT: {
            char **parts = malloc(sizeof(*parts) * (size_t)(t->nctors + 1));
            if (!parts) abort();
            for (int i = 0; i < t->nctors; i++) {
                anon_buf part = {0};
                anon_put(&part, t->ctors[i].name, (size_t)t->ctors[i].namelen);
                if (t->ctors[i].nparams) {
                    anon_puts(&part, "(");
                    anon_fields(x, &part, t->ctors[i].params, t->ctors[i].nparams);
                    anon_puts(&part, ")");
                }
                parts[i] = part.text;
            }
            anon_puts(b, "variant { ");
            anon_join(x, b, parts, t->nctors, ", ");
            anon_puts(b, " }");
            return;
        }
        case TC_T_ENUM: {                               /* its backing type and its cases with their values */
            tc_enum_value *values = malloc(sizeof(*values) * (size_t)(t->necases + 1));
            if (!values) abort();
            tc_enum_values(t, values);
            anon_puts(b, "enum ");
            if (t->enum_as) { anon_puts(b, "as "); anon_type(x, b, t->enum_as); anon_puts(b, " "); }
            else if (t->enc) { char enc[24]; snprintf(enc, sizeof enc, "as #%d ", (int)t->enc); anon_puts(b, enc); }
            anon_puts(b, "{ ");
            for (int i = 0; i < t->necases; i++) {
                char v[48];
                snprintf(v, sizeof v, " = %s%llu", values[i].negative ? "-" : "", (unsigned long long)values[i].magnitude);
                if (i) anon_puts(b, ", ");
                anon_put(b, t->ecases[i].name, (size_t)t->ecases[i].namelen);
                anon_puts(b, v);
            }
            anon_puts(b, " }");
            free(values);
            return;
        }
        case TC_T_INTERFACE: {
            char **parts = malloc(sizeof(*parts) * (size_t)(t->nmethods + 1));
            if (!parts) abort();
            for (int i = 0; i < t->nmethods; i++) {
                anon_buf part = {0};
                anon_method(x, &part, &t->methods[i]);
                parts[i] = part.text;
            }
            anon_puts(b, "interface ");
            if (t->nsupers) { anon_list(x, b, t->supers, t->nsupers, ", "); anon_puts(b, " "); }
            anon_puts(b, "{ ");
            anon_join(x, b, parts, t->nmethods, "; ");
            anon_puts(b, " }");
            return;
        }
        default: {
            char at[48];
            snprintf(at, sizeof at, "#%d:%u:%u", (int)t->kind, t->line, t->col);
            anon_puts(b, at);
            return;
        }
    }
}

/* An inline interface or variant type is a generic declaration over the type parameters it
 * mentions, shared by every occurrence of one structure in one home, so it is checked exactly like
 * a named type. The declaration keeps the first occurrence's spelling of those parameters. */
static tc_sem *lower_anon_decl(lctx *L, const tc_type *t) {
    tc_sem_ctx *c = L->c;
    anon_text x = { .scope = L->scope, .canon = 1 };
    anon_buf key = {0}, shown = {0};
    anon_type(&x, &key, t);
    x.canon = 0;
    anon_type(&x, &shown, t);
    const tc_decl *ns = NULL;
    for (tc_scope *s = L->scope; s && !ns; s = s->parent) ns = s->namespace_decl;
    const char *src = tc_scope_cur_src();
    tc_decl *d = NULL;
    tc_mutex_lock(&c->lock);
    for (size_t i = 0; i < c->nanons && !d; i++) {
        tc_sem_anon *e = c->anons[i];
        if (e->src == src && e->ns == ns && strcmp(e->key, key.text) == 0) d = e->decl;
    }
    if (!d) {
        tc_type *copy = tc_arena_alloc(c->arena, sizeof(tc_type));
        *copy = *t;
        d = tc_arena_alloc(c->arena, sizeof(tc_decl));
        memset(d, 0, sizeof(*d));
        if (t->nmethods) {
            copy->methods = tc_arena_alloc(c->arena, sizeof(tc_method) * (size_t)t->nmethods);
            memcpy(copy->methods, t->methods, sizeof(tc_method) * (size_t)t->nmethods);
            for (int i = 0; i < t->nmethods; i++) copy->methods[i].lexical_owner = d;
        }
        d->kind = TC_D_TYPE; d->aliased = copy; d->line = t->line; d->col = t->col;
        d->src_path = src; d->parent_ns = (tc_decl *)ns;
        d->name = tc_arena_alloc(c->arena, shown.len + 1);
        memcpy((char *)d->name, shown.text, shown.len + 1);
        d->namelen = (int)shown.len;
        if (x.nformals) {
            d->generics = tc_arena_alloc(c->arena, sizeof(tc_generic) * (size_t)x.nformals);
            memset(d->generics, 0, sizeof(tc_generic) * (size_t)x.nformals);
            for (int i = 0; i < x.nformals; i++) { d->generics[i].name = x.formals[i].name; d->generics[i].namelen = x.formals[i].len; }
            d->ngenerics = x.nformals;
        }
        tc_sem_anon *e = tc_arena_alloc(c->arena, sizeof(tc_sem_anon));
        e->key = tc_arena_alloc(c->arena, key.len + 1);
        memcpy((char *)e->key, key.text, key.len + 1);
        e->src = src; e->ns = ns; e->decl = d;
        if (c->nanons == c->anons_cap) {
            c->anons_cap = c->anons_cap ? c->anons_cap * 2 : 8;
            c->anons = realloc(c->anons, sizeof(void *) * c->anons_cap);
            if (!c->anons) abort();
        }
        c->anons[c->nanons++] = e;
    }
    tc_mutex_unlock(&c->lock);
    free(key.text); free(shown.text);
    tc_sem *ga[16];
    for (int i = 0; i < x.nformals; i++) {
        tc_type formal; memset(&formal, 0, sizeof(formal));
        formal.kind = TC_T_NAME; formal.name = x.formals[i].name; formal.namelen = x.formals[i].len;
        ga[i] = lower(L, &formal);
    }
    return tc_sem_nominal_g(c, d, d->name, d->namelen, ga, x.nformals);
}

static tc_sem *lower_union(lctx *L, const tc_type *t) {
    int n = t->nlist > 256 ? 256 : t->nlist;
    tc_sem **m = malloc(sizeof(*m) * (size_t)(n > 0 ? n : 1));
    if (!m) abort();
    for (int i = 0; i < n; i++) m[i] = lower(L, t->list[i]);
    tc_type *strings = merged_strenum(L->c, m, n);
    tc_sem *r = strings ? lower_anon_strenum(L->c, strings) : tc_sem_union(L->c, m, n);
    free(m);
    return r;
}

/* `A & B & {…}` of structs merges into one struct (field union); any
 * non-struct member (interface) falls back to a plain join. */
static tc_sem *lower_join(lctx *L, const tc_type *t) {
    int n = t->nlist > 256 ? 256 : t->nlist, allstruct = n > 0;
    tc_sem **m = malloc(sizeof(*m) * (size_t)(n > 0 ? n : 1));
    const char **fn = malloc(sizeof(*fn) * 256); int *fl = malloc(sizeof(*fl) * 256); tc_sem **ty = malloc(sizeof(*ty) * 256);
    if (!m || !fn || !fl || !ty) abort();
    for (int i = 0; i < n; i++) {
        m[i] = lower(L, t->list[i]);
        tc_sem *fields = tc_lower_struct_instance(L->c, m[i]);   /* `Box<int>`: its fields with the arguments put in */
        if (fields) m[i] = fields;
        if (m[i]->kind != TCS_STRUCT) allstruct = 0;
    }
    tc_sem *r;
    if (!allstruct) r = tc_sem_join(L->c, m, n);
    else {
        int fc = 0;
        for (int i = 0; i < n; i++)
            for (int j = 0; j < m[i]->nmembers && fc < 256; j++) {
                int found = -1;
                for (int k = 0; k < fc; k++) if (fl[k] == m[i]->fnamelens[j] && memcmp(fn[k], m[i]->fnames[j], (size_t)fl[k]) == 0) { found = k; break; }
                int override = t->list[i]->kind == TC_T_STRUCT && j < t->list[i]->nfields && t->list[i]->fields[j].is_override;
                if (found >= 0 && override) ty[found] = m[i]->members[j];
                else if (found < 0) { fn[fc] = m[i]->fnames[j]; fl[fc] = m[i]->fnamelens[j]; ty[fc] = m[i]->members[j]; fc++; }
            }
        r = tc_sem_struct(L->c, fn, fl, ty, fc);
    }
    free(m); free(fn); free(fl); free(ty);
    return r;
}

static tc_sem *lower_struct(lctx *L, const tc_type *t) {
    int n = t->nfields > 256 ? 256 : t->nfields;
    size_t cap = (size_t)(n > 0 ? n : 1);
    const char **fn = malloc(sizeof(*fn) * cap); int *fl = malloc(sizeof(*fl) * cap); tc_sem **ty = malloc(sizeof(*ty) * cap);
    if (!fn || !fl || !ty) abort();
    for (int i = 0; i < n; i++) {
        fn[i] = t->fields[i].name; fl[i] = t->fields[i].namelen;
        ty[i] = lower(L, t->fields[i].type);
    }
    tc_sem *r = tc_sem_struct(L->c, fn, fl, ty, n);
    free(fn); free(fl); free(ty);
    return r;
}

static tc_sem *lower(lctx *L, const tc_type *t) {
    if (!t) return tc_sem_prim(L->c, TCS_ERROR);
    switch (t->kind) {
        case TC_T_NAME:     return lower_name(L, t);
        case TC_T_ARRAY:    return tc_sem_array(L->c, lower(L, t->of));
        case TC_T_NULLABLE: return tc_sem_nullable(L->c, lower(L, t->of));
        case TC_T_TUPLE:    return lower_list(L, t, tc_sem_tuple);
        case TC_T_UNION: return lower_union(L, t);
        case TC_T_JOIN:  return lower_join(L, t);
        case TC_T_FN: {
            int n = t->nlist;
            if (n < 0 || (n && !t->list)) return tc_sem_prim(L->c, TCS_ERROR);
            tc_sem *local_pr[64], **pr = n <= 64 ? local_pr : malloc(sizeof(*pr) * (size_t)n);
            if (!pr) abort();
            for (int i = 0; i < n; i++) pr[i] = lower(L, t->list[i]);
            tc_sem *ret = t->ret ? lower(L, t->ret) : tc_sem_prim(L->c, TCS_VOID);
            tc_sem *fn = lower_function(L, t->fn_params, pr, n, t->ret, ret, t->is_cfn);
            if (pr != local_pr) free(pr);
            if (t->is_coro) return tc_sem_nominal_g(L->c, (void *)&tc_b_coroutine, "coro", 4, &fn, 1);
            return fn;
        }
        case TC_T_GUARD: return tc_sem_prim(L->c, TCS_BOOL);
        case TC_T_CONST: return tc_sem_const(L->c, lower(L, t->of));
        case TC_T_STRUCT: return lower_struct(L, t);
        case TC_T_STRENUM:  return lower_anon_strenum(L->c, t);
        case TC_T_INTERFACE: case TC_T_VARIANT: case TC_T_ENUM: return lower_anon_decl(L, t);
        default: return tc_sem_prim(L->c, TCS_ANY);
    }
}

tc_sem *tc_lower_type_scoped(tc_sem_ctx *c, tc_scope *scope, const tc_type *ast) {
    lctx L = { .c = c, .scope = scope };
    tc_sem *result = lower(&L, ast);
    if (L.home_initialized) tc_arena_destroy(&L.home_scratch);
    return result;
}

/* Lowering as the declaration behind the instance `t` sees its own body: its home scope, its type
 * parameters as formals, and the instance's arguments to put in afterwards (`instance_subst`). */
typedef struct {
    lctx L;
    tc_decl *d;
    tc_sym formals[16];
    tc_gbind binds[16];
    tc_scope formal_scope;
    lower_frame frame;
    const char *saved_source;
    const tc_module *module;
} instance_lower;

static int instance_begin(instance_lower *il, tc_sem_ctx *c, tc_sem *t) {
    if (!t || t->kind != TCS_NOMINAL || !c->global_scope) return 0;
    tc_decl *d = (tc_decl *)t->decl;
    if (!d || d->kind != TC_D_TYPE || !d->aliased || d->ngenerics != t->nmembers || d->ngenerics > 16) return 0;
    memset(il, 0, sizeof *il);
    il->L.c = c; il->L.scope = (tc_scope *)c->global_scope; il->d = d;
    for (int i = 0; i < d->ngenerics; i++) {
        il->formals[i].kind = TC_SYM_GENERIC;
        il->formals[i].name = d->generics[i].name;
        il->formals[i].namelen = d->generics[i].namelen;
        il->binds[i].name = d->generics[i].name;
        il->binds[i].len = d->generics[i].namelen;
        il->binds[i].type = t->members[i];
    }
    il->saved_source = tc_scope_cur_src();
    il->module = tc_scope_cur_module();
    il->formal_scope.parent = lower_decl_home(&il->L, d);
    il->formal_scope.syms = il->formals; il->formal_scope.nsyms = d->ngenerics; il->formal_scope.cap = d->ngenerics;
    tc_scope_prefer_src(d->src_path, il->module);
    il->frame.decl = d; il->frame.prev = NULL;
    il->L.stack = &il->frame;
    il->L.scope = &il->formal_scope;
    return 1;
}

static tc_sem *instance_subst(instance_lower *il, tc_sem *s) {
    return s ? tc_subst(il->L.c, s, il->binds, il->d->ngenerics) : NULL;
}

static void instance_end(instance_lower *il) {
    tc_scope_prefer_src(il->saved_source, il->module);
    if (il->L.home_initialized) tc_arena_destroy(&il->L.home_scratch);
}

static void lower_instance_fields(tc_sem_ctx *c, tc_sem *t, const tc_field *fields, int n, tc_sem **out) {
    instance_lower il;
    if (!instance_begin(&il, c, t)) { for (int i = 0; i < n; i++) out[i] = NULL; return; }
    for (int i = 0; i < n; i++)
        out[i] = fields[i].type ? instance_subst(&il, lower(&il.L, fields[i].type)) : NULL;
    instance_end(&il);
}

tc_sem *tc_lower_method_signature(tc_sem_ctx *c, tc_sem *t, const tc_method *m) {
    return tc_lower_method_signature_as(c, t, m, t);
}

tc_sem *tc_lower_method_signature_as(tc_sem_ctx *c, tc_sem *t, const tc_method *m, tc_sem *as) {
    instance_lower il;
    if (!m || !instance_begin(&il, c, t)) return NULL;
    int n = m->nparams;
    tc_sem *local[64], **types = n <= 64 ? local : malloc(sizeof(*types) * (size_t)n);
    if (!types) abort();
    for (int i = 0; i < n; i++) types[i] = m->params[i].type ? lower(&il.L, m->params[i].type) : tc_sem_prim(c, TCS_ANY);
    tc_sem *ret = m->ret ? lower(&il.L, m->ret) : tc_sem_prim(c, TCS_VOID);
    tc_sem *sig = instance_subst(&il, lower_function(&il.L, m->params, types, n, m->ret, ret, m->is_cfn));
    tc_gbind self = { "Self", 4, as };
    sig = tc_subst(c, sig, &self, 1);
    if (types != local) free(types);
    instance_end(&il);
    return sig;
}

tc_sem *tc_lower_super_instance(tc_sem_ctx *c, tc_sem *t, int i) {
    instance_lower il;
    if (!instance_begin(&il, c, t)) return NULL;
    tc_sem *s = i >= 0 && i < il.d->aliased->nsupers ? instance_subst(&il, lower(&il.L, il.d->aliased->supers[i])) : NULL;
    instance_end(&il);
    return s;
}

tc_sem *tc_lower_struct_instance(tc_sem_ctx *c, tc_sem *t) {
    if (!t || t->kind != TCS_NOMINAL || t->ctor || !c->global_scope) return NULL;
    tc_decl *d = (tc_decl *)t->decl;
    if (!d || d->kind != TC_D_TYPE || !d->aliased || d->aliased->kind != TC_T_STRUCT) return NULL;
    if (d->ngenerics != t->nmembers || d->ngenerics > 16) return NULL;
    /* instance_begin repeats these checks; a struct keeps its own answer for a body it cannot read */
    const tc_type *body = d->aliased;
    const char *fn[256]; int fl[256]; tc_sem *ty[256];
    int n = body->nfields > 256 ? 256 : body->nfields;
    for (int i = 0; i < n; i++) { fn[i] = body->fields[i].name; fl[i] = body->fields[i].namelen; }
    lower_instance_fields(c, t, body->fields, n, ty);
    tc_sem *r = tc_sem_struct(c, fn, fl, ty, n);
    return tc_sem_is_const(t) ? tc_sem_const(c, r) : r;
}

tc_sem *tc_lower_variant_payload(tc_sem_ctx *c, tc_sem *t, const tc_field *field) {
    tc_sem *payload = NULL;
    lower_instance_fields(c, t, field, 1, &payload);
    return payload;
}

tc_sem *tc_lower_type(tc_sem_ctx *c, const tc_type *ast) {
    return tc_lower_type_scoped(c, NULL, ast);
}

tc_sem *tc_lower_function_scoped(tc_sem_ctx *c, tc_scope *scope,
                               const tc_param *params, tc_sem **param_types, int nparams,
                               const tc_type *result_ast, tc_sem *result, int is_cfn) {
    lctx L = { .c = c, .scope = scope };
    tc_sem *signature = lower_function(&L, params, param_types, nparams, result_ast, result, is_cfn);
    if (L.home_initialized) tc_arena_destroy(&L.home_scratch);
    return signature;
}
