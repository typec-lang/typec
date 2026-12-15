/**
 * tc_subtype.c - Structural subtyping + generic unification. See tc_subtype.h.
 */

#include "tc_subtype.h"
#include "tc_lower.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static int name_eq(const char *a, int al, const char *b, int bl) {
    return al == bl && memcmp(a, b, (size_t)al) == 0;
}

/* ---- generic call-site inference -------------------------------------- */

static tc_gbind *find_bind(tc_gbind *b, int n, const char *nm, int nl) {
    for (int i = 0; i < n; i++) if (name_eq(b[i].name, b[i].len, nm, nl)) return &b[i];
    return NULL;
}

typedef struct { tc_sem *param, *arg; } unify_pair;
typedef struct {
    unify_pair local[16], *entries;
    size_t cap, used;
} unify_memo;

static int unify_seen(unify_memo *memo, tc_sem *param, tc_sem *arg) {
    if (!memo->entries) {
        memset(memo->local, 0, sizeof memo->local);
        memo->entries = memo->local; memo->cap = 16; memo->used = 0;
    }
    if ((memo->used + 1) * 2 >= memo->cap) {
        if (memo->cap > SIZE_MAX / 2 / sizeof(*memo->entries)) abort();
        size_t cap = memo->cap * 2;
        unify_pair *entries = calloc(cap, sizeof(*entries));
        if (!entries) abort();
        for (size_t i = 0; i < memo->cap; i++) if (memo->entries[i].param) {
            unify_pair pair = memo->entries[i];
            size_t j = (((uintptr_t)pair.param >> 3) ^ ((uintptr_t)pair.arg >> 5)) & (cap - 1);
            while (entries[j].param) j = (j + 1) & (cap - 1);
            entries[j] = pair;
        }
        if (memo->entries != memo->local) free(memo->entries);
        memo->entries = entries; memo->cap = cap;
    }
    size_t i = (((uintptr_t)param >> 3) ^ ((uintptr_t)arg >> 5)) & (memo->cap - 1);
    while (memo->entries[i].param) {
        if (memo->entries[i].param == param && memo->entries[i].arg == arg) return 1;
        i = (i + 1) & (memo->cap - 1);
    }
    memo->entries[i] = (unify_pair){ param, arg }; memo->used++;
    return 0;
}

static void unify_r(tc_sem *param, tc_sem *arg, tc_gbind *b, int n, int symbolic, unify_memo *memo) {
    if (!param || !arg) return;
    if (param->kind == TCS_NAMED) {
        tc_gbind *g = find_bind(b, n, param->name, param->namelen);
        if (g && !g->type && (symbolic || arg->kind != TCS_NAMED)) g->type = arg;
        return;
    }
    if (param->kind >= TCS_NULLABLE && (memo->entries ||
        (param->kind == TCS_STRUCT && arg->kind == TCS_STRUCT)) && unify_seen(memo, param, arg)) return;
    if (param->kind == TCS_STRUCT && arg->kind == TCS_STRUCT) {
        for (int i = 0; i < param->nmembers; i++) {
            if (!param->fnames || !param->fnames[i] || !arg->fnames) continue;
            for (int j = 0; j < arg->nmembers; j++)
                if (arg->fnames[j] && name_eq(param->fnames[i], param->fnamelens[i],
                                            arg->fnames[j], arg->fnamelens[j])) {
                    unify_r(param->members[i], arg->members[j], b, n, symbolic, memo);
                    break;
                }
        }
        return;
    }
    if (param->kind == TCS_ARRAY && arg->kind == TCS_ARRAY) { unify_r(param->elem, arg->elem, b, n, symbolic, memo); return; }
    if (param->kind == TCS_NULLABLE && arg->kind == TCS_NULLABLE) { unify_r(param->elem, arg->elem, b, n, symbolic, memo); return; }
    if (param->kind == TCS_NULLABLE) { unify_r(param->elem, arg, b, n, symbolic, memo); return; }
    if (param->kind == TCS_NOMINAL && arg->kind == TCS_NOMINAL && param->decl == arg->decl) {
        for (int i = 0; i < param->nmembers && i < arg->nmembers; i++) unify_r(param->members[i], arg->members[i], b, n, symbolic, memo);
        return;
    }
    if (param->kind == arg->kind && (param->kind == TCS_TUPLE || param->kind == TCS_FUNCTION)) {
        for (int i = 0; i < param->nmembers && i < arg->nmembers; i++) unify_r(param->members[i], arg->members[i], b, n, symbolic, memo);
        if (param->kind == TCS_FUNCTION) {
            unify_r(param->elem, arg->elem, b, n, symbolic, memo);
            if (param->flag == arg->flag && param->nmembers == arg->nmembers &&
                tc_sem_guard_type(param) && tc_sem_guard_type(arg) &&
                tc_sem_guard_param(param) == tc_sem_guard_param(arg))
                unify_r(tc_sem_guard_type(param), tc_sem_guard_type(arg), b, n, symbolic, memo);
        }
    }
}
static void unify_start(tc_sem *param, tc_sem *arg, tc_gbind *b, int n, int symbolic) {
    unify_memo memo;
    memo.entries = NULL; memo.cap = memo.used = 0;
    unify_r(param, arg, b, n, symbolic, &memo);
    if (memo.entries && memo.entries != memo.local) free(memo.entries);
}

void tc_unify(tc_sem *param, tc_sem *arg, tc_gbind *b, int n)          { unify_start(param, arg, b, n, 0); }
void tc_unify_symbolic(tc_sem *param, tc_sem *arg, tc_gbind *b, int n) { unify_start(param, arg, b, n, 1); }

/* Substitute every member, reporting whether ANY of them actually changed. Members go
 * into a heap block only when the count exceeds the inline buffer — the previous code
 * clamped at 16/64/256 and silently dropped the rest. */
typedef struct { tc_sem *inl[32]; tc_sem **p; int n; int heap; } mvec;

static int subst_members(tc_sem_ctx *c, tc_sem *t, tc_gbind *b, int n, mvec *v) {
    v->n = t->nmembers;
    v->heap = v->n > (int)(sizeof v->inl / sizeof v->inl[0]);
    v->p = v->heap ? (tc_sem **)malloc(sizeof *v->p * (size_t)v->n) : v->inl;
    if (!v->p) { v->p = v->inl; v->n = (int)(sizeof v->inl / sizeof v->inl[0]); v->heap = 0; }
    int changed = 0;
    for (int i = 0; i < v->n; i++) {
        v->p[i] = tc_subst(c, t->members[i], b, n);
        if (v->p[i] != t->members[i]) changed = 1;
    }
    return changed;
}

static void mvec_free(mvec *v) { if (v->heap) free(v->p); }

/* IDENTITY-PRESERVING: when a substitution changes nothing, return the ORIGINAL pointer.
 *
 * Types are hash-consed, so rebuilding an unchanged type already lands on the same
 * pointer — but getting there re-interns every subtree, and `intern_d` takes ONE GLOBAL
 * MUTEX. Instantiating a generic whose body mentions the parameter only in one place used
 * to lock the intern table once per node of the whole type. Returning early keeps
 * interning entirely undisturbed, which is the point typescript-go's
 * `instantiateType`-returns-`type` fast path makes. */
tc_sem *tc_subst(tc_sem_ctx *c, tc_sem *t, tc_gbind *b, int n) {
    if (!t) return t;
    if (tc_sem_is_const(t)) {
        /* Substitute the shape, then restore and normalize its const view.
         * Copied kinds and readonly array elements normalize after substitution. */
        tc_sem *base = tc_sem_unqual(c, t);
        tc_sem *r = tc_subst(c, base, b, n);
        return r == base ? t : tc_sem_const(c, r);
    }
    switch (t->kind) {
        case TCS_NAMED: { tc_gbind *g = find_bind(b, n, t->name, t->namelen); return (g && g->type) ? g->type : t; }
        case TCS_ARRAY: {
            tc_sem *e = tc_subst(c, t->elem, b, n);
            return e == t->elem ? t : tc_sem_array(c, e);
        }
        case TCS_NULLABLE: {
            tc_sem *e = tc_subst(c, t->elem, b, n);
            return e == t->elem ? t : tc_sem_nullable(c, e);
        }
        case TCS_TUPLE: {
            mvec v; int ch = subst_members(c, t, b, n, &v);
            tc_sem *r = ch ? tc_sem_tuple(c, v.p, v.n) : t;
            mvec_free(&v); return r;
        }
        case TCS_UNION: case TCS_JOIN: {
            mvec v; int ch = subst_members(c, t, b, n, &v);
            tc_sem *r = t;
            if (ch) {
                if (t->kind == TCS_UNION) r = tc_sem_union(c, v.p, v.n);
                else if (t->name) r = tc_sem_join_named(c, t->decl, t->name, t->namelen, v.p, v.n);
                else r = tc_sem_join(c, v.p, v.n);
            }
            mvec_free(&v); return r;
        }
        case TCS_NOMINAL: {
            if (t->nmembers == 0) return t;
            mvec v; int ch = subst_members(c, t, b, n, &v);
            tc_sem *r = ch ? tc_sem_vctor(c, t->decl, t->name, t->namelen, v.p, v.n, t->ctor, t->ctorlen) : t;
            mvec_free(&v); return r;
        }
        case TCS_FUNCTION: {
            mvec v; int ch = subst_members(c, t, b, n, &v);
            tc_sem *ret = tc_subst(c, t->elem, b, n);
            tc_sem *claim = tc_sem_guard_type(t);
            tc_sem *substituted_claim = claim ? tc_subst(c, claim, b, n) : NULL;
            tc_sem *r = t;
            if (ch || ret != t->elem || substituted_claim != claim)
                r = tc_sem_function_effects(c, v.p, v.n, ret, t->flag,
                                              t->contract ? t->contract->param_mut : NULL,
                                              tc_sem_guard_param(t), substituted_claim, tc_sem_returns_new(t));
            mvec_free(&v); return r;
        }
        case TCS_STRUCT: {                          /* substitute into field types, preserving any name */
            mvec v; int ch = subst_members(c, t, b, n, &v);
            tc_sem *r = t;
            if (ch)
                r = t->name ? tc_sem_struct_named(c, t->decl, t->name, t->namelen, t->fnames, t->fnamelens, v.p, v.n)
                            : tc_sem_struct(c, t->fnames, t->fnamelens, v.p, v.n);
            mvec_free(&v); return r;
        }
        default: return t;
    }
}

/* ---- declaration-level structural subtyping --------------------------- */

static int nominal_implements_rec(tc_sem_ctx *c, tc_scope *scope, tc_decl *from, tc_sem *to, int depth) {
    if (!from || depth > 16 || from->kind != TC_D_TYPE || !from->aliased) return 0;
    tc_type *b = from->aliased;
    if (b->kind != TC_T_CLASS && b->kind != TC_T_INTERFACE && b->kind != TC_T_IMPL) return 0;
    const char *prev = tc_scope_cur_src();
    if (from->src_path) tc_scope_prefer_src(from->src_path, tc_scope_cur_module());
    int found = 0;
    for (int i = 0; i < b->nsupers && !found; i++) {
        tc_sem *s = tc_lower_type_scoped(c, scope, b->supers[i]);
        found = s == to || (s->kind == TCS_NOMINAL && nominal_implements_rec(c, scope, (tc_decl *)s->decl, to, depth + 1));
    }
    tc_scope_prefer_src(prev, tc_scope_cur_module());
    return found;
}

int tc_nominal_implements(tc_sem_ctx *c, tc_scope *scope, tc_decl *from, tc_sem *to) {
    return nominal_implements_rec(c, scope, from, to, 0);
}

/* Does method `m` answer to `name`? Its primary name, or any `fn a | b` alias. */
int tc_method_answers_to(const tc_method *m, const char *name, int len) {
    if (name_eq(m->name, m->namelen, name, len)) return 1;
    for (int i = 0; i < m->nalts; i++)
        if (name_eq(m->alts[i].name, m->alts[i].namelen, name, len)) return 1;
    return 0;
}

/* Do these two declarations share ANY name? `fn get | []` on the class satisfies an interface's
 * `fn []`, and vice versa — one method under several names is still one method. */
int tc_method_names_overlap(const tc_method *a, const tc_method *b) {
    if (tc_method_answers_to(a, b->name, b->namelen)) return 1;
    for (int i = 0; i < b->nalts; i++)
        if (tc_method_answers_to(a, b->alts[i].name, b->alts[i].namelen)) return 1;
    return 0;
}

int tc_method_names_cover(const tc_method *cm, const tc_method *im) {
    if (!tc_method_answers_to(cm, im->name, im->namelen)) return 0;
    for (int i = 0; i < im->nalts; i++)
        if (!tc_method_answers_to(cm, im->alts[i].name, im->alts[i].namelen)) return 0;
    return 1;
}

/* The two sides' generic ARGUMENTS, threaded down to the signature comparison.
 *
 * Interface satisfaction is asked about DECLARATIONS (`I`), but a value has a TYPE (`I<Animal>`),
 * and `I<Dog>` / `I<Animal>` share one declaration. Without these bindings `method_matches` lowers
 * the class's `T` and the interface's `T` in their own declaring scopes, `sig_compatible` sees a
 * TCS_NAMED on one side and matches ANYTHING — so every instantiation satisfied every other, and
 * `Reader<int>` was accepted as a `Reader<string>` (then segfaulted reading an int as a string).
 *
 * An empty ctx substitutes nothing and reproduces the uninstantiated behaviour exactly, which is
 * what the declaration-site and codegen callers still want. */
typedef struct { tc_gbind *cb; int ncb; tc_gbind *ib; int nib; tc_sem *implementing; } inst_ctx;

/* Bindings for `d`'s generic parameters taken from a nominal instantiation's argument vector. */
int tc_binds_of(tc_decl *d, tc_sem *inst, tc_gbind *out, int max) {
    int n = 0;
    if (!d || d->kind != TC_D_TYPE || !inst) return 0;
    for (int i = 0; i < d->ngenerics && i < inst->nmembers && n < max; i++) {
        out[n].name = d->generics[i].name;
        out[n].len  = d->generics[i].namelen;
        out[n].type = inst->members[i];
        n++;
    }
    return n;
}

void tc_binds_of_v(tc_binds *b, tc_decl *d, tc_sem *inst) {
    b->p = b->inl; b->n = 0;
    if (!d || d->kind != TC_D_TYPE || !inst) return;
    int want = d->ngenerics < inst->nmembers ? d->ngenerics : inst->nmembers;
    int cap  = (int)(sizeof b->inl / sizeof b->inl[0]);
    if (want > cap) {
        tc_gbind *h = (tc_gbind *)malloc(sizeof *h * (size_t)want);
        if (h) b->p = h;
        else   want = cap;      /* out of memory: the compiler is already failing; stay bounded */
    }
    for (int i = 0; i < want; i++) {
        b->p[i].name = d->generics[i].name;
        b->p[i].len  = d->generics[i].namelen;
        b->p[i].type = inst->members[i];
    }
    b->n = want;
}

void tc_binds_free(tc_binds *b) { if (b && b->p != b->inl) free(b->p); }

typedef struct {
    tc_sem *from, *to, *receiver;
    int strict, state, result, method_depth;
} iface_entry;

typedef struct iface_frame {
    tc_sem *from, *to;
    int strict;
    struct iface_frame *parent;
} iface_frame;

typedef struct { tc_sem *hole, *anchor; size_t slot; } receiver_capture;
typedef struct { receiver_capture *items; size_t count; } receiver_bindings;
typedef struct iface_certificate {
    tc_decl *from, *to;
    tc_sem *symbolic_from, *symbolic_to, *symbolic_receiver;
    size_t *receiver_pattern, *partition;
    receiver_bindings *pattern_bindings;
    int hidden_source;
    size_t hash, ordinal;
    tc_sem **fixed;
    int nfrom, nto, strict, state, result, method_depth;
    unsigned from_qualifiers, to_qualifiers;
    struct iface_certificate *next;
} iface_certificate;

typedef struct {
    tc_sem_ctx *sem;
    tc_scope *scope;
    const tc_subtype_source *source;
    iface_entry local[16], *entries;
    size_t cap, used, assumptions, next_origin;
    int method_depth, certificate_depth;
    iface_frame *active;
    iface_certificate **certificates;
    size_t certificate_cap, certificate_count;
    tc_sem *root_from, *root_to;
    tc_type *root_body;
    tc_sem **anchors;
    size_t anchor_cap, anchor_count;
    int anchors_ready;
    tc_sem **receiver_patterns;
    size_t receiver_pattern_count, receiver_pattern_cap;
    tc_arena temporary;
    int temporary_ready;
    tc_scope *fallback_parent, *fallback_scope;
} iface_proof;

static size_t iface_hash(tc_sem *from, tc_sem *to, int strict) {
    return ((size_t)(uintptr_t)from >> 3) ^ ((size_t)(uintptr_t)to >> 5) ^ (size_t)strict;
}

static iface_entry *iface_slot(iface_proof *p, tc_sem *from, tc_sem *to, int strict) {
    if ((p->used + 1) * 2 >= p->cap) {
        if (p->cap > SIZE_MAX / 2 / sizeof(*p->entries)) return NULL;
        size_t cap = p->cap * 2;
        iface_entry *entries = calloc(cap, sizeof(*entries));
        if (!entries) return NULL;
        for (size_t i = 0; i < p->cap; i++) if (p->entries[i].from) {
            iface_entry old = p->entries[i];
            size_t j = iface_hash(old.from, old.to, old.strict) & (cap - 1);
            while (entries[j].from) j = (j + 1) & (cap - 1);
            entries[j] = old;
        }
        if (p->entries != p->local) free(p->entries);
        p->entries = entries; p->cap = cap;
    }
    size_t i = iface_hash(from, to, strict) & (p->cap - 1);
    while (p->entries[i].from && (p->entries[i].from != from ||
           p->entries[i].to != to || p->entries[i].strict != strict)) i = (i + 1) & (p->cap - 1);
    if (!p->entries[i].from) {
        p->entries[i].from = from; p->entries[i].to = to;
        p->entries[i].strict = strict; p->used++;
    }
    return &p->entries[i];
}

static void iface_proof_init(iface_proof *p, tc_sem_ctx *c, tc_scope *scope,
                             const tc_subtype_source *source) {
    memset(p, 0, sizeof(*p));
    p->sem = c; p->scope = scope; p->source = source;
    p->entries = p->local; p->cap = sizeof(p->local) / sizeof(p->local[0]);
}

static void iface_proof_dispose(iface_proof *p) {
    if (p->entries != p->local) free(p->entries);
    for (size_t i = 0; i < p->certificate_cap; i++) {
        iface_certificate *e = p->certificates[i];
        while (e) {
            iface_certificate *next = e->next;
            for (int j = 0; j < e->nto; j++) free(e->pattern_bindings[j].items);
            free(e->pattern_bindings); free(e->fixed); free(e->receiver_pattern);
            free(e->partition); free(e); e = next;
        }
    }
    free(p->certificates);
    free(p->anchors); free(p->receiver_patterns);
    if (p->temporary_ready) tc_arena_destroy(&p->temporary);
}

static tc_arena *proof_arena(iface_proof *p) {
    if (!p->temporary_ready) {
        tc_arena_init(&p->temporary, 4096); p->temporary_ready = 1;
    }
    return &p->temporary;
}

static tc_scope *fallback_scope(iface_proof *p) {
    if (!p->fallback_scope || p->fallback_parent != p->scope) {
        p->fallback_parent = p->scope;
        p->fallback_scope = tc_scope_new(proof_arena(p), p->scope);
        tc_scope_add(p->fallback_scope, TC_SYM_GENERIC, "Self", 4, NULL);
    }
    return p->fallback_scope;
}

static tc_sem *proof_named(iface_proof *p, const char *name, int len) {
    tc_sem *found = NULL;
    tc_mutex_lock(&p->sem->lock);
    for (size_t i = 0; i < p->sem->nnamed; i++)
        if (name_eq(p->sem->named[i]->name, p->sem->named[i]->namelen, name, len)) {
            found = p->sem->named[i]; break;
        }
    tc_mutex_unlock(&p->sem->lock);
    if (found) return found;
    return tc_sem_named(p->sem, tc_arena_strndup(p->sem->arena, name, (size_t)len), len);
}


/* Receiver identities are private proof terms, never user classes or runtime objects. */
static tc_type receiver_body = { .kind = TC_T_CLASS };
static tc_decl receiver_decl = { .kind = TC_D_TYPE, .name = "$receiver", .namelen = 9, .aliased = &receiver_body };

static void *proof_array(size_t count, size_t size) {
    if (size && count > SIZE_MAX / size) abort();
    void *items = count ? calloc(count, size) : NULL;
    if (count && !items) abort();
    return items;
}

static size_t certificate_arity(tc_sem *from, tc_sem *to) {
    if (from->nmembers < 0 || to->nmembers < 0 || (size_t)from->nmembers > SIZE_MAX - (size_t)to->nmembers) abort();
    return (size_t)from->nmembers + (size_t)to->nmembers;
}

static int is_receiver(tc_sem *type) {
    return type && type->kind == TCS_NOMINAL && type->decl == &receiver_decl && type->nmembers == 2;
}

static tc_sem *receiver_bound(tc_sem *type) { return is_receiver(type) ? type->members[0] : type; }

static tc_sem *receiver_make(iface_proof *p, tc_sem *bound, const char *name, int len) {
    tc_sem *args[] = { tc_sem_unqual(p->sem, bound), proof_named(p, name, len) };
    tc_sem *receiver = tc_sem_nominal_g(p->sem, &receiver_decl, receiver_decl.name, receiver_decl.namelen, args, 2);
    return tc_sem_is_const(bound) ? tc_sem_const(p->sem, receiver) : receiver;
}

static tc_sem *receiver_for_entry(iface_proof *p, tc_sem *from, tc_sem *to, int strict) {
    if (is_receiver(from)) return from;
    tc_decl *decl = (tc_decl *)from->decl;
    if (!decl || !decl->aliased || decl->aliased->kind != TC_T_INTERFACE) return from;
    iface_entry *entry = iface_slot(p, from, to, strict);
    if (!entry) abort();
    if (!entry->receiver) {
        if (p->next_origin == SIZE_MAX) abort();
        char name[80];
        int len = snprintf(name, sizeof name, "$subtype$receiver$%zu", p->next_origin++);
        if (len < 0 || (size_t)len >= sizeof name) abort();
        tc_sem *receiver = receiver_make(p, from, name, len);
        entry = iface_slot(p, from, to, strict);
        if (!entry) abort();
        entry->receiver = receiver;
    }
    return entry->receiver;
}

static tc_sem *owner_type(iface_proof *p, tc_decl *owner, tc_sem *implementing, tc_type *type) {
    if (p->source && p->source->type)
        return p->source->type(p->source->user, owner, implementing, type);
    tc_scope *scope = fallback_scope(p);
    tc_sem *result = tc_lower_type_scoped(p->sem, scope, type);
    tc_gbind self = { "Self", 4, implementing };
    return implementing ? tc_subst(p->sem, result, &self, 1) : result;
}

static tc_sem *owner_signature(iface_proof *p, tc_decl *owner, tc_sem *implementing, tc_method *method) {
    if (p->source && p->source->method)
        return p->source->method(p->source->user, owner, implementing, method);
    int n = method->nparams;
    tc_sem *local[64], **params = n <= 64 ? local : malloc((size_t)n * sizeof(*params));
    if (!params) return NULL;
    for (int i = 0; i < n; i++) params[i] = method->params[i].type
        ? owner_type(p, owner, implementing, method->params[i].type) : tc_sem_prim(p->sem, TCS_ANY);
    int interface_result = owner
        ? owner->kind == TC_D_TYPE && owner->aliased && owner->aliased->kind == TC_T_INTERFACE
        : !method->body_expr && !method->body_block;
    int synthetic_result = owner && owner->common_origin && !method->ret;
    tc_sem *ret = method->ret ? owner_type(p, owner, implementing, method->ret)
        : synthetic_result ? (tc_sem *)method->sem_ret
        : tc_sem_prim(p->sem, interface_result ? TCS_VOID : TCS_ANY);
    if (synthetic_result && (!ret || ret->kind == TCS_ANY || ret->kind == TCS_ERROR)) {
        if (params != local) free(params);
        return NULL;
    }
    tc_scope *scope = fallback_scope(p);
    tc_sem *sig = tc_lower_function_scoped(p->sem, scope, method->params, params, n,
                                          method->ret, ret, method->is_cfn);
    tc_gbind self = { "Self", 4, implementing };
    if (implementing) sig = tc_subst(p->sem, sig, &self, 1);
    if (params != local) free(params);
    return sig;
}

static tc_sem *bound_nominal(iface_proof *p, tc_decl *decl, tc_gbind *binds, int nbinds) {
    if (!decl || decl->kind != TC_D_TYPE) return NULL;
    int n = decl->ngenerics;
    tc_sem *local[16], **args = n <= 16 ? local : malloc((size_t)n * sizeof(*args));
    if (!args) return NULL;
    for (int i = 0; i < n; i++) {
        tc_gbind *b = find_bind(binds, nbinds, decl->generics[i].name, decl->generics[i].namelen);
        args[i] = b && b->type ? b->type : tc_sem_named(p->sem, decl->generics[i].name, decl->generics[i].namelen);
    }
    tc_sem *result = tc_sem_nominal_g(p->sem, decl, decl->name, decl->namelen, args, n);
    if (args != local) free(args);
    return result;
}

static tc_sem *protected_self(iface_proof *p) {
    return tc_sem_named(p->sem, "$subtype$self", 13);
}

static tc_sem *owner_subst(iface_proof *p, tc_sem *type, tc_gbind *binds, int nbinds,
                           tc_sem *implementing) {
    if (!type || nbinds < 0) return NULL;
    tc_gbind local[17], *all = nbinds < 17 ? local : malloc(((size_t)nbinds + 1) * sizeof(*all));
    if (!all) return NULL;
    for (int i = 0; i < nbinds; i++) all[i] = binds[i];
    all[nbinds] = (tc_gbind){ "$subtype$self", 13, implementing };
    tc_sem *result = tc_subst(p->sem, type, all, nbinds + 1);
    if (all != local) free(all);
    return result;
}

static int prove_nominal(iface_proof *p, tc_sem *from, tc_sem *to, int strict);
static int method_nominal_fit(void *user, tc_sem *from, tc_sem *to) {
    return prove_nominal(user, from, to, 1);
}

static int method_symbolic_fit(void *user, tc_sem *from, tc_sem *to, tc_relation_proof_kind kind) {
    iface_proof *p = user;
    if (p->certificate_depth || !p->source || !p->source->proof) return 0;
    tc_subtype_proof_bridge bridge = {
        .relation = { method_nominal_fit, method_symbolic_fit, p },
        .method_depth = p->method_depth
    };
    return p->source->proof(p->source->user, from, to, kind, &bridge);
}

static int parameter_matches(iface_proof *p, tc_sem *cp, tc_sem *ip, int iface_bound) {
    if (iface_bound && ip->kind == TCS_NAMED && cp->kind != TCS_NAMED && cp->kind != TCS_ANY) return 0;
    if (cp->qualifiers != ip->qualifiers) return 0;
    tc_relation_proof proof = { .symbolic = method_symbolic_fit, .user = p };
    return tc_sem_prove(p->sem, cp, ip, TC_REL_IDENTITY, &proof);
}

int tc_method_permissions_fit(const tc_method *cm, const tc_method *im) {
    if (cm->nparams != im->nparams || (im->is_pure && !cm->is_pure) || (cm->flows_self && !im->flows_self)) return 0;
    if (im->ret && im->ret->returns_new && (!cm->ret || !cm->ret->returns_new)) return 0;
    for (int i = 0; i < cm->nparams; i++)
        if (cm->params[i].is_mut && !im->params[i].is_mut) return 0;
    return 1;
}

static int method_matches(iface_proof *p, tc_decl *owner, tc_method *cm, tc_method *im,
                          tc_decl *iface, const inst_ctx *ix) {
    if (!tc_method_permissions_fit(cm, im)) return 0;
    for (int i = 0; i < cm->nparams; i++)                 /* a rest component is not an array parameter (spec 2.5.2.1) */
        if (cm->params[i].rest != im->params[i].rest) return 0;
    tc_sem *self = protected_self(p);
    tc_sem *cs = owner_subst(p, owner_signature(p, owner, self, cm), ix->cb, ix->ncb, ix->implementing);
    tc_sem *is = owner_subst(p, owner_signature(p, iface, self, im), ix->ib, ix->nib, ix->implementing);
    if (!cs || !is || cs->kind != TCS_FUNCTION || is->kind != TCS_FUNCTION ||
        cs->nmembers != cm->nparams || is->nmembers != im->nparams) return 0;
    for (int i = 0; i < cs->nmembers; i++)
        if (!parameter_matches(p, cs->members[i], is->members[i], ix->nib > 0)) return 0;
    if (ix->nib > 0 && is->elem->kind == TCS_NAMED &&
        cs->elem->kind != TCS_NAMED && cs->elem->kind != TCS_ANY) return 0;
    /* Parameter type identity was checked; the callable rule handles permissions and results. */
    cs = tc_sem_function_rebuild(p->sem, cs, is->members, cs->elem, cs->flag);
    p->method_depth++;
    tc_relation_proof proof = { method_nominal_fit, method_symbolic_fit, p };
    int result = tc_sem_prove(p->sem, cs, is, TC_REL_CONVERSION_FREE, &proof);
    p->method_depth--;
    return result;
}

static int decl_has_matching_method(iface_proof *p, tc_decl *d, tc_method *im,
                                    tc_decl *iface, int depth,
                                    const inst_ctx *ix) {
    if (!d || depth > 16 || d->kind != TC_D_TYPE || !d->aliased) return 0;
    tc_type *b = d->aliased;
    for (int i = 0; i < b->nmethods; i++)
        if (!b->methods[i].is_local && !b->methods[i].is_static &&
            !name_eq(b->methods[i].name, b->methods[i].namelen, "init", 4) &&
            tc_method_names_cover(&b->methods[i], im) &&
            method_matches(p, d, &b->methods[i], im, iface, ix)) return 1;
    for (int i = 0; i < b->nsupers; i++) {
        tc_sem *s = owner_subst(p, owner_type(p, d, protected_self(p), b->supers[i]),
                                ix->cb, ix->ncb, ix->implementing);
        if (!s || s->kind != TCS_NOMINAL) continue;
        tc_decl *sd = (tc_decl *)s->decl;
        if (b->kind != TC_T_INTERFACE && sd && sd->kind == TC_D_TYPE && sd->aliased &&
            sd->aliased->kind == TC_T_INTERFACE) continue;
        tc_binds sb; tc_binds_of_v(&sb, sd, s);
        int want = sd && sd->ngenerics < s->nmembers ? sd->ngenerics : s->nmembers;
        inst_ctx sx = { sb.p, sb.n, ix->ib, ix->nib, ix->implementing };
        int ok = sb.n == want && decl_has_matching_method(p, sd, im, iface, depth + 1, &sx);
        tc_binds_free(&sb);
        if (ok) return 1;
    }
    return 0;
}

static int satisfies_body(iface_proof *p, tc_sem *from, tc_type *body, tc_decl *iface,
                           int strict, const inst_ctx *ix) {
    if (!from || !body || body->kind != TC_T_INTERFACE) return 0;
    if (body->nmethods == 0 && body->nsupers == 0) return 0;
    tc_decl *cls = (tc_decl *)from->decl;
    for (int i = 0; i < body->nmethods; i++)
        if (!decl_has_matching_method(p, cls, &body->methods[i], iface, 0, ix)) return 0;
    for (int i = 0; i < body->nsupers; i++) {
        tc_sem *super = owner_subst(p, owner_type(p, iface, protected_self(p), body->supers[i]),
                                    ix->ib, ix->nib, ix->implementing);
        if (!super || super->kind != TCS_NOMINAL || !prove_nominal(p, is_receiver(ix->implementing) ? ix->implementing : from, super, strict)) return 0;
    }
    return 1;
}

/* Embedding only detects expanding states; it never proves compatibility. */
static int term_embeds(iface_proof *memo, tc_sem *small, tc_sem *large) {
    if (small == large) return 1;
    if (!small || !large) return 0;
    /* Detection only: alpha-renamed existential origins still signal recurrence. */
    if (is_receiver(small) && is_receiver(large)) return term_embeds(memo, receiver_bound(small), receiver_bound(large));
    iface_entry *e = iface_slot(memo, small, large, 0);
    if (!e) abort();
    if (e->state) return e->state == 2 && e->result;
    e->state = 1;
    int result = 0;
    if (large->elem && term_embeds(memo, small, large->elem)) result = 1;
    for (int i = 0; !result && i < large->nmembers; i++)
        result = term_embeds(memo, small, large->members[i]);
    if (!result && tc_sem_guard_type(large))
        result = term_embeds(memo, small, tc_sem_guard_type(large));
    if (!result && large->qualifiers)
        result = term_embeds(memo, small, tc_sem_unqual(memo->sem, large));
    if (!result && small->kind == large->kind && small->decl == large->decl &&
        small->qualifiers == large->qualifiers && small->flag == large->flag &&
        small->nmembers == large->nmembers &&
        (small->elem || small->nmembers || tc_sem_guard_type(small))) {
        result = (!!small->elem == !!large->elem) &&
            (!!tc_sem_guard_type(small) == !!tc_sem_guard_type(large));
        if (result && small->elem) result = term_embeds(memo, small->elem, large->elem);
        for (int i = 0; result && i < small->nmembers; i++)
            result = term_embeds(memo, small->members[i], large->members[i]);
        if (result && tc_sem_guard_type(small))
            result = term_embeds(memo, tc_sem_guard_type(small), tc_sem_guard_type(large));
    }
    e = iface_slot(memo, small, large, 0);
    if (!e) abort();
    e->state = 2; e->result = result;
    return result;
}

static int expanding_state(iface_proof *p, tc_sem *from, tc_sem *to, int strict) {
    iface_proof memo; iface_proof_init(&memo, p->sem, p->scope, NULL);
    int grows = 0;
    for (iface_frame *f = p->active; f && !grows; f = f->parent) {
        if (f->strict != strict || f->from->decl != from->decl || f->to->decl != to->decl ||
            f->from->qualifiers != from->qualifiers || f->to->qualifiers != to->qualifiers) continue;
        tc_sem *old[2] = { f->from, f->to }, *now[2] = { from, to };
        for (int side = 0; side < 2 && !grows; side++)
            for (int i = 0; i < old[side]->nmembers && !grows; i++)
                for (int j = 0; j < now[side]->nmembers && !grows; j++)
                    if (old[side]->members[i] != now[side]->members[j] &&
                        term_embeds(&memo, old[side]->members[i], now[side]->members[j])) grows = 1;
    }
    iface_proof_dispose(&memo);
    return grows;
}

typedef struct {
    iface_proof visited;
    tc_decl **decls;
    size_t count, capacity;
} anchor_walk;

static void anchor_add(iface_proof *p, tc_sem *type) {
    if (!p->anchor_cap || (p->anchor_count + 1) * 2 >= p->anchor_cap) {
        size_t cap = p->anchor_cap ? p->anchor_cap * 2 : 64;
        if (cap < p->anchor_cap || cap > SIZE_MAX / sizeof(*p->anchors)) abort();
        tc_sem **table = calloc(cap, sizeof(*table));
        if (!table) abort();
        for (size_t i = 0; i < p->anchor_cap; i++) if (p->anchors[i]) {
            size_t j = ((uintptr_t)p->anchors[i] >> 3) & (cap - 1);
            while (table[j]) j = (j + 1) & (cap - 1);
            table[j] = p->anchors[i];
        }
        free(p->anchors); p->anchors = table; p->anchor_cap = cap;
    }
    size_t i = ((uintptr_t)type >> 3) & (p->anchor_cap - 1);
    while (p->anchors[i] && p->anchors[i] != type) i = (i + 1) & (p->anchor_cap - 1);
    if (!p->anchors[i]) { p->anchors[i] = type; p->anchor_count++; }
}

static int anchor_contains(iface_proof *p, tc_sem *type) {
    if (!p->anchor_cap) return 0;
    size_t i = ((uintptr_t)type >> 3) & (p->anchor_cap - 1);
    while (p->anchors[i] && p->anchors[i] != type) i = (i + 1) & (p->anchor_cap - 1);
    return p->anchors[i] != NULL;
}

static void anchor_declaration(anchor_walk *walk, tc_decl *decl) {
    if (!decl || decl->kind != TC_D_TYPE || !decl->aliased) return;
    /* The tagged pointer key is visited without dereferencing it as a semantic node. */
    iface_entry *e = iface_slot(&walk->visited, (tc_sem *)decl, (tc_sem *)decl, 2);
    if (!e) abort();
    if (e->state) return;
    e->state = 2;
    if (walk->count == walk->capacity) {
        size_t cap = walk->capacity ? walk->capacity * 2 : 16;
        if (cap < walk->capacity || cap > SIZE_MAX / sizeof(*walk->decls)) abort();
        tc_decl **decls = realloc(walk->decls, cap * sizeof(*decls));
        if (!decls) abort();
        walk->decls = decls; walk->capacity = cap;
    }
    walk->decls[walk->count++] = decl;
}


/* 0 is unsupported, 1 is ground, 2 depends on the receiver; visit each static DAG node once. */
static int receiver_template_shape(iface_proof *p, anchor_walk *walk, tc_sem *type) {
    if (!type) return 1;
    iface_entry *entry = iface_slot(&walk->visited, type, type, 3);
    if (!entry) abort();
    if (entry->state) return entry->state == 2 ? entry->result : 0;
    entry->state = 1;
    int result = 1;
    if (type->kind == TCS_NAMED) {
        if (name_eq(type->name, type->namelen, "$subtype$self", 13)) result = 2;
        else result = type->namelen > 16 && !memcmp(type->name, "$subtype$anchor$", 16);
    } else if (type->kind == TCS_ANY || type->kind == TCS_ERROR) result = 0;
    for (int i = -2; i < type->nmembers; i++) {
        tc_sem *child = i == -2 ? type->elem : i == -1 ? tc_sem_guard_type(type) : type->members[i];
        if (!child) continue;
        int shape = receiver_template_shape(p, walk, child);
        if (!shape) result = 0;
        else if (result && shape == 2) result = 2;
    }
    entry = iface_slot(&walk->visited, type, type, 3);
    if (!entry) abort();
    entry->state = 2; entry->result = result;
    if (result == 2) {
        if (p->receiver_pattern_count == p->receiver_pattern_cap) {
            if (p->receiver_pattern_cap > SIZE_MAX / 2 / sizeof(*p->receiver_patterns)) abort();
            size_t capacity = p->receiver_pattern_cap ? p->receiver_pattern_cap * 2 : 16;
            tc_sem **patterns = realloc(p->receiver_patterns, capacity * sizeof(*patterns));
            if (!patterns) abort();
            p->receiver_patterns = patterns; p->receiver_pattern_cap = capacity;
        }
        p->receiver_patterns[p->receiver_pattern_count++] = type;
    }
    return result;
}

static int anchor_term(iface_proof *p, anchor_walk *walk, tc_sem *type, int initial) {
    if (!type) return 1;
    iface_entry *e = iface_slot(&walk->visited, type, type, initial);
    if (!e) abort();
    if (e->state) return e->state == 2 && e->result;
    e->state = 1;
    int ground = type->kind != TCS_NAMED && type->kind != TCS_ANY && type->kind != TCS_ERROR;
    if (type->kind == TCS_NOMINAL || type->kind == TCS_STRUCT || type->kind == TCS_JOIN)
        anchor_declaration(walk, (tc_decl *)type->decl);
    if (type->elem && !anchor_term(p, walk, type->elem, initial)) ground = 0;
    for (int i = 0; i < type->nmembers; i++)
        if (!anchor_term(p, walk, type->members[i], initial)) ground = 0;
    if (tc_sem_guard_type(type) && !anchor_term(p, walk, tc_sem_guard_type(type), initial)) ground = 0;
    if (type->qualifiers && !anchor_term(p, walk, tc_sem_unqual(p->sem, type), initial)) ground = 0;
    if (ground || (initial && type->kind != TCS_ANY && type->kind != TCS_ERROR)) anchor_add(p, type);
    e = iface_slot(&walk->visited, type, type, initial);
    if (!e) abort();
    e->state = 2; e->result = ground;
    return ground;
}

static tc_gbind *anchor_bindings(iface_proof *p, tc_decl *owner, tc_method *method, int *count) {
    int nm = method ? method->ngenerics : 0;
    int no = owner ? owner->ngenerics : 0;
    if (no > INT32_MAX - nm) abort();
    *count = no + nm;
    tc_gbind *binds = *count ? malloc((size_t)*count * sizeof(*binds)) : NULL;
    if (*count && !binds) abort();
    for (int i = 0; i < *count; i++) {
        tc_generic *g = i < nm ? &method->generics[i] : &owner->generics[i - nm];
        char marker[64]; int n = snprintf(marker, sizeof marker, "$subtype$anchor$%d", i);
        if (n < 0 || (size_t)n >= sizeof marker) abort();
        binds[i] = (tc_gbind){ g->name, g->namelen,
            proof_named(p, marker, n) };
    }
    return binds;
}

static void anchor_inventory(iface_proof *p) {
    if (p->anchors_ready) return;
    p->anchors_ready = 1;
    anchor_walk walk = {0}; iface_proof_init(&walk.visited, p->sem, p->scope, NULL);
    tc_sem *roots[] = { p->root_from, p->root_to };
    for (int side = 0; side < 2; side++) if (roots[side]) {
        anchor_declaration(&walk, (tc_decl *)roots[side]->decl);
        for (int i = 0; i < roots[side]->nmembers; i++) anchor_term(p, &walk, roots[side]->members[i], 1);
    }
    tc_scope *saved = p->scope;
    size_t body_offset = p->root_body ? 1 : 0;
    for (size_t i = 0; i < body_offset || i - body_offset < walk.count; i++) {
        tc_decl *decl = body_offset && i == 0 ? NULL : walk.decls[i - body_offset];
        tc_type *body = decl ? decl->aliased : p->root_body;
        tc_scope *owner_scope = tc_scope_new(proof_arena(p), saved);
        for (int g = 0; decl && g < decl->ngenerics; g++)
            tc_scope_add(owner_scope, TC_SYM_GENERIC, decl->generics[g].name, decl->generics[g].namelen, NULL);
        p->scope = owner_scope;
        int nbinds; tc_gbind *binds = anchor_bindings(p, decl, NULL, &nbinds);
        for (int j = 0; j < body->nsupers; j++) {
            tc_sem *raw = owner_type(p, decl, protected_self(p), body->supers[j]);
            tc_sem *pattern = tc_subst(p->sem, raw, binds, nbinds);
            receiver_template_shape(p, &walk, pattern);
            anchor_term(p, &walk, pattern, 0);
        }
        free(binds);
        for (int j = 0; j < body->nmethods; j++) {
            tc_method *method = &body->methods[j];
            p->scope = tc_scope_new(proof_arena(p), owner_scope);
            for (int g = 0; g < method->ngenerics; g++)
                tc_scope_add(p->scope, TC_SYM_GENERIC, method->generics[g].name, method->generics[g].namelen, NULL);
            binds = anchor_bindings(p, decl, method, &nbinds);
            tc_sem *raw = owner_signature(p, decl, protected_self(p), method);
            tc_sem *pattern = tc_subst(p->sem, raw, binds, nbinds);
            receiver_template_shape(p, &walk, pattern);
            anchor_term(p, &walk, pattern, 0);
            free(binds);
        }
    }
    p->scope = saved;
    free(walk.decls); iface_proof_dispose(&walk.visited);
}

static size_t certificate_hash(tc_sem *from, tc_sem *to, int strict, tc_sem **fixed) {
    size_t h = ((uintptr_t)from->decl >> 3) ^ ((uintptr_t)to->decl >> 5);
    h = h * 33 + (size_t)strict;
    h = h * 33 + from->qualifiers; h = h * 33 + to->qualifiers;
    h = h * 33 + (size_t)from->nmembers; h = h * 33 + (size_t)to->nmembers;
    for (size_t i = 0; i < (size_t)from->nmembers + (size_t)to->nmembers; i++)
        h = h * 33 + ((uintptr_t)fixed[i] >> 3);
    return h;
}


typedef struct {
    iface_proof *proof;
    tc_sem *receiver, *from, *to;
    size_t *partition;
    receiver_bindings bindings;
} receiver_pattern_ctx;

static tc_sem *certificate_argument(tc_sem *from, tc_sem *to, size_t slot) {
    return slot < (size_t)from->nmembers ? from->members[slot] : to->members[slot - from->nmembers];
}

static int receiver_pattern_symbol(void *user, tc_sem *from, tc_sem *to, tc_relation_proof_kind mode) {
    receiver_pattern_ctx *ctx = user;
    if (mode != TC_REL_IDENTITY || from->kind != TCS_NAMED) return 0;
    if (name_eq(from->name, from->namelen, "$subtype$self", 13))
        return tc_sem_prove(ctx->proof->sem, ctx->receiver, to, TC_REL_IDENTITY, NULL);
    if (from->namelen <= 16 || memcmp(from->name, "$subtype$anchor$", 16)) return 0;
    for (size_t i = 0; i < ctx->bindings.count; i++) if (ctx->bindings.items[i].hole == from) {
        receiver_capture *capture = &ctx->bindings.items[i];
        tc_sem *expected = capture->anchor ? capture->anchor : certificate_argument(ctx->from, ctx->to, capture->slot);
        return tc_sem_prove(ctx->proof->sem, expected, to, TC_REL_IDENTITY, NULL);
    }
    receiver_capture capture = { .hole = from, .slot = SIZE_MAX };
    size_t total = certificate_arity(ctx->from, ctx->to);
    for (size_t i = 0; i < total; i++)
        if (tc_sem_prove(ctx->proof->sem, certificate_argument(ctx->from, ctx->to, i), to, TC_REL_IDENTITY, NULL)) {
            capture.slot = ctx->partition[i];
            break;
        }
    if (capture.slot == SIZE_MAX) {
        if (!anchor_contains(ctx->proof, to)) return 0;
        capture.anchor = to;
    }
    if (ctx->bindings.count >= SIZE_MAX / sizeof(*ctx->bindings.items)) abort();
    receiver_capture *items = realloc(ctx->bindings.items, (ctx->bindings.count + 1) * sizeof(*items));
    if (!items) abort();
    ctx->bindings.items = items;
    items[ctx->bindings.count++] = capture;
    return 1;
}

static tc_sem *receiver_pattern_instantiate(iface_proof *p, tc_sem *pattern, tc_sem *receiver,
                                           receiver_bindings *bindings, tc_sem **slots, size_t nslots) {
    if (bindings->count >= INT32_MAX) abort();
    tc_gbind *map = proof_array(bindings->count + 1, sizeof(*map));
    map[0] = (tc_gbind){ "$subtype$self", 13, receiver };
    for (size_t i = 0; i < bindings->count; i++) {
        receiver_capture *capture = &bindings->items[i];
        if (!capture->anchor && capture->slot >= nslots) { free(map); return NULL; }
        map[i + 1] = (tc_gbind){ capture->hole->name, capture->hole->namelen,
            capture->anchor ? capture->anchor : slots[capture->slot] };
    }
    tc_sem *result = tc_subst(p->sem, pattern, map, (int)bindings->count + 1);
    free(map);
    return result;
}

static size_t receiver_pattern_match(iface_proof *p, tc_sem *receiver, tc_sem *actual,
                                     tc_sem *from, tc_sem *to, size_t *partition, receiver_bindings *bindings) {
    if (!receiver) return 0;
    size_t total = certificate_arity(from, to);
    tc_sem **slots = proof_array(total, sizeof(*slots));
    for (size_t i = 0; i < total; i++) slots[i] = certificate_argument(from, to, i);
    for (size_t i = 0; i < p->receiver_pattern_count; i++) {
        receiver_pattern_ctx ctx = { .proof = p, .receiver = receiver, .from = from, .to = to, .partition = partition };
        tc_relation_proof proof = { .symbolic = receiver_pattern_symbol, .user = &ctx };
        int match = tc_sem_prove(p->sem, p->receiver_patterns[i], actual, TC_REL_IDENTITY, &proof);
        if (match) {
            /* Captures must reproduce the entire actual type without permissive callbacks. */
            tc_sem *instance = receiver_pattern_instantiate(p, p->receiver_patterns[i], receiver, &ctx.bindings, slots, total);
            match = tc_sem_prove(p->sem, instance, actual, TC_REL_IDENTITY, NULL);
        }
        if (match) { *bindings = ctx.bindings; free(slots); return i + 1; }
        free(ctx.bindings.items);
    }
    free(slots);
    return 0;
}

static int receiver_bindings_equal(receiver_bindings *a, receiver_bindings *b) {
    if (a->count != b->count) return 0;
    for (size_t i = 0; i < a->count; i++) {
        receiver_capture *x = &a->items[i], *y = &b->items[i];
        if (x->hole != y->hole || x->slot != y->slot || x->anchor != y->anchor) return 0;
    }
    return 1;
}

static iface_certificate *certificate_slot(iface_proof *p, tc_sem *from, tc_sem *to, int strict, tc_sem *receiver) {
    anchor_inventory(p);
    size_t total = certificate_arity(from, to);
    tc_sem **fixed = proof_array(total, sizeof(*fixed));
    for (size_t i = 0; i < total; i++) {
        tc_sem *arg = certificate_argument(from, to, i);
        if (anchor_contains(p, arg)) fixed[i] = arg;
    }
    size_t *partition = proof_array(total, sizeof(*partition));
    for (size_t i = 0; i < total; i++) {
        tc_sem *arg = certificate_argument(from, to, i);
        partition[i] = i;
        for (size_t j = 0; j < i; j++)
            if (tc_sem_prove(p->sem, arg, certificate_argument(from, to, j), TC_REL_IDENTITY, NULL)) {
                partition[i] = partition[j];
                break;
            }
    }
    size_t *patterns = proof_array((size_t)to->nmembers, sizeof(*patterns));
    receiver_bindings *captures = proof_array((size_t)to->nmembers, sizeof(*captures));
    for (int i = 0; i < to->nmembers; i++)
        patterns[i] = receiver_pattern_match(p, receiver, to->members[i], from, to, partition, &captures[i]);
    size_t hash = certificate_hash(from, to, strict, fixed);
    hash = hash * 33 + !!receiver;
    for (size_t i = 0; i < total; i++) hash = hash * 33 + partition[i];
    for (int i = 0; i < to->nmembers; i++) {
        hash = hash * 33 + patterns[i];
        for (size_t j = 0; j < captures[i].count; j++) {
            receiver_capture *capture = &captures[i].items[j];
            hash = hash * 33 + capture->slot;
            hash = hash * 33 + ((uintptr_t)capture->hole >> 3);
            hash = hash * 33 + ((uintptr_t)capture->anchor >> 3);
        }
    }
    if (!p->certificate_cap || p->certificate_count >= p->certificate_cap / 2 - 1) {
        if (p->certificate_cap > SIZE_MAX / 2 / sizeof(*p->certificates)) abort();
        size_t cap = p->certificate_cap ? p->certificate_cap * 2 : 16;
        iface_certificate **table = proof_array(cap, sizeof(*table));
        for (size_t i = 0; i < p->certificate_cap; i++) {
            iface_certificate *entry = p->certificates[i];
            while (entry) {
                iface_certificate *next = entry->next;
                size_t slot = entry->hash & (cap - 1);
                entry->next = table[slot]; table[slot] = entry; entry = next;
            }
        }
        free(p->certificates); p->certificates = table; p->certificate_cap = cap;
    }
    size_t slot = hash & (p->certificate_cap - 1);
    for (iface_certificate *entry = p->certificates[slot]; entry; entry = entry->next)
        if (entry->hash == hash && entry->from == from->decl && entry->to == to->decl &&
            entry->strict == strict && entry->from_qualifiers == from->qualifiers &&
            entry->to_qualifiers == to->qualifiers && entry->nfrom == from->nmembers &&
            entry->nto == to->nmembers && entry->hidden_source == !!receiver &&
            (!to->nmembers || !memcmp(entry->receiver_pattern, patterns, (size_t)to->nmembers * sizeof(*patterns))) &&
            (!total || (!memcmp(entry->partition, partition, total * sizeof(*partition)) &&
                        !memcmp(entry->fixed, fixed, total * sizeof(*fixed))))) {
            int same = 1;
            for (int i = 0; i < to->nmembers && same; i++)
                same = receiver_bindings_equal(&entry->pattern_bindings[i], &captures[i]);
            if (!same) continue;
            for (int i = 0; i < to->nmembers; i++) free(captures[i].items);
            free(captures); free(fixed); free(patterns); free(partition);
            return entry;
        }
    iface_certificate *entry = proof_array(1, sizeof(*entry));
    entry->from = (tc_decl *)from->decl; entry->to = (tc_decl *)to->decl;
    entry->nfrom = from->nmembers; entry->nto = to->nmembers; entry->strict = strict;
    entry->from_qualifiers = from->qualifiers; entry->to_qualifiers = to->qualifiers;
    entry->hash = hash; entry->fixed = fixed; entry->hidden_source = !!receiver;
    entry->receiver_pattern = patterns; entry->partition = partition; entry->pattern_bindings = captures;
    if (p->certificate_count == SIZE_MAX) abort();
    entry->ordinal = p->certificate_count++;
    entry->next = p->certificates[slot]; p->certificates[slot] = entry;
    return entry;
}

/* Proof symbols never escape a query; distinct live certificates use distinct ordinals. */
static tc_sem *certificate_variable(iface_proof *p, size_t ordinal, int side, size_t index) {
    char name[96];
    int n = snprintf(name, sizeof(name), "$subtype$proof$%zu$%d$%zu", ordinal, side, index);
    if (n < 0 || (size_t)n >= sizeof(name)) abort();
    return proof_named(p, name, n);
}

static int certificate_types(iface_proof *p, iface_certificate *entry) {
    if (entry->nfrom < 0 || entry->nto < 0 || (size_t)entry->nfrom > SIZE_MAX - (size_t)entry->nto) abort();
    size_t total = (size_t)entry->nfrom + (size_t)entry->nto;
    tc_sem **all = proof_array(total, sizeof(*all));
    unsigned char *ready = proof_array(total, sizeof(*ready));
    for (size_t i = 0; i < total; i++) {
        size_t representative = entry->partition[i];
        if (representative >= total) goto unsupported;
        if (all[representative]) { all[i] = all[representative]; continue; }
        tc_sem *fixed = NULL;
        int pattern = 0;
        for (size_t j = i; j < total; j++) if (entry->partition[j] == representative) {
            if (entry->fixed[j]) fixed = entry->fixed[j];
            if (j >= (size_t)entry->nfrom && entry->receiver_pattern[j - entry->nfrom]) pattern = 1;
        }
        if (pattern && representative < (size_t)entry->nfrom) goto unsupported;
        all[representative] = fixed ? fixed : certificate_variable(p, entry->ordinal, 0, representative);
        all[i] = all[representative]; ready[representative] = !pattern;
    }
    entry->symbolic_from = tc_sem_nominal_g(p->sem, entry->from, entry->from->name, entry->from->namelen, all, entry->nfrom);
    if (entry->from_qualifiers) entry->symbolic_from = tc_sem_const(p->sem, entry->symbolic_from);
    if (entry->hidden_source) {
        char name[80];
        int len = snprintf(name, sizeof name, "$subtype$certreceiver$%zu", entry->ordinal);
        if (len < 0 || (size_t)len >= sizeof name) abort();
        entry->symbolic_receiver = receiver_make(p, entry->symbolic_from, name, len);
        for (;;) {
            int pending = 0, progress = 0;
            for (int i = 0; i < entry->nto; i++) if (entry->receiver_pattern[i]) {
                size_t representative = entry->partition[(size_t)entry->nfrom + i];
                if (ready[representative]) continue;
                pending = 1;
                int available = 1;
                for (size_t k = 0; k < entry->pattern_bindings[i].count; k++) {
                    receiver_capture *capture = &entry->pattern_bindings[i].items[k];
                    if (!capture->anchor) {
                        if (capture->slot >= total) goto unsupported;
                        if (!ready[entry->partition[capture->slot]]) available = 0;
                    }
                }
                if (!available) continue;
                size_t pattern = entry->receiver_pattern[i] - 1;
                if (pattern >= p->receiver_pattern_count) goto unsupported;
                tc_sem *value = receiver_pattern_instantiate(p, p->receiver_patterns[pattern],
                    entry->symbolic_receiver, &entry->pattern_bindings[i], all, total);
                if (!value) goto unsupported;
                for (size_t j = (size_t)entry->nfrom; j < total; j++)
                    if (entry->partition[j] == representative) all[j] = value;
                ready[representative] = 1; progress = 1;
            }
            if (!pending) break;
            if (!progress) goto unsupported;
        }
    }
    entry->symbolic_to = tc_sem_nominal_g(p->sem, entry->to, entry->to->name, entry->to->namelen,
                                         all ? all + entry->nfrom : NULL, entry->nto);
    if (entry->to_qualifiers) entry->symbolic_to = tc_sem_const(p->sem, entry->symbolic_to);
    free(all); free(ready);
    return 1;
unsupported:
    entry->symbolic_from = entry->symbolic_receiver = NULL;
    free(all); free(ready);
    return 0;
}

static int nominal_body(iface_proof *p, tc_sem *from, tc_sem *to, int strict) {
    tc_sem *implementing = receiver_for_entry(p, from, to, strict);
    from = receiver_bound(from);
    tc_decl *fd = (tc_decl *)from->decl, *td = (tc_decl *)to->decl;
    tc_binds fb, ib; tc_binds_of_v(&fb, fd, from); tc_binds_of_v(&ib, td, to);
    int fn = fd->ngenerics < from->nmembers ? fd->ngenerics : from->nmembers;
    int in = td->ngenerics < to->nmembers ? td->ngenerics : to->nmembers;
    inst_ctx ix = { fb.p, fb.n, ib.p, ib.n, implementing };
    int result = fb.n == fn && ib.n == in && satisfies_body(p, from, td->aliased, td, strict, &ix);
    tc_binds_free(&fb); tc_binds_free(&ib);
    return result;
}

static int prove_certificate(iface_proof *p, tc_sem *from, tc_sem *to, int strict) {
    tc_sem *receiver = is_receiver(from) ? from : NULL;
    from = receiver_bound(from);
    tc_decl *fd = (tc_decl *)from->decl, *td = (tc_decl *)to->decl;
    if (from->nmembers != fd->ngenerics || to->nmembers != td->ngenerics) return 0;
    iface_certificate *e = certificate_slot(p, from, to, strict, receiver);
    if (e->state == 2) return e->result;
    if (e->state == 1) {
        if (p->method_depth <= e->method_depth) return 0;
        p->assumptions++; return 1;
    }
    if (!e->symbolic_from && !certificate_types(p, e)) return 0;
    e->state = 1; e->method_depth = p->method_depth;
    size_t assumptions = p->assumptions;
    p->certificate_depth++;
    int result = nominal_body(p, e->symbolic_receiver ? e->symbolic_receiver : e->symbolic_from, e->symbolic_to, strict);
    p->certificate_depth--;
    /* Recursive assumptions remain local to the candidate that justified them. */
    e->state = p->assumptions == assumptions ? 2 : 0;
    e->result = result;
    return result;
}

static int prove_nominal(iface_proof *p, tc_sem *from, tc_sem *to, int strict) {
    if (!from || !to || from->kind != TCS_NOMINAL || to->kind != TCS_NOMINAL ||
        (tc_sem_is_const(from) && !tc_sem_is_const(to))) return 0;
    tc_decl *fd = (tc_decl *)receiver_bound(from)->decl, *td = (tc_decl *)to->decl;
    if (!fd || !td || fd->kind != TC_D_TYPE || td->kind != TC_D_TYPE ||
        !fd->aliased || !td->aliased || td->aliased->kind != TC_T_INTERFACE) return 0;
    if (is_receiver(from) && tc_sem_prove(p->sem, receiver_bound(from), tc_sem_unqual(p->sem, to), TC_REL_IDENTITY, NULL)) return 1;
    if (!p->root_from) { p->root_from = receiver_bound(from); p->root_to = to; }
    if (p->certificate_depth) return prove_certificate(p, from, to, strict);
    iface_entry *entry = iface_slot(p, from, to, strict);
    if (!entry) return 0;
    if (entry->state == 2) return entry->result;
    if (entry->state == 1) {
        if (p->method_depth <= entry->method_depth) return 0;
        p->assumptions++;
        return 1;
    }
    if (expanding_state(p, from, to, strict)) return prove_certificate(p, from, to, strict);
    entry->state = 1; entry->method_depth = p->method_depth;
    size_t assumptions = p->assumptions;
    iface_frame frame = { from, to, strict, p->active };
    p->active = &frame;
    int result = nominal_body(p, from, to, strict);
    p->active = frame.parent;
    entry = iface_slot(p, from, to, strict);
    if (!entry) return 0;
    /* A provisional recursive result cannot escape a failed overload candidate. */
    entry->state = p->assumptions == assumptions ? 2 : 0;
    entry->result = result;
    return result;
}

int tc_satisfies_iface_inst_scoped(tc_sem_ctx *c, tc_scope *scope,
                                  tc_decl *from, tc_gbind *fb, int nfb,
                                  tc_decl *iface, tc_gbind *ib, int nib, int strict,
                                  const tc_subtype_source *source) {
    iface_proof p; iface_proof_init(&p, c, scope, source);
    tc_sem *f = bound_nominal(&p, from, fb, nfb), *i = bound_nominal(&p, iface, ib, nib);
    int result = prove_nominal(&p, f, i, strict);
    iface_proof_dispose(&p);
    return result;
}

int tc_satisfies_iface_inst(tc_sem_ctx *c, tc_scope *scope,
                            tc_decl *from, tc_gbind *fb, int nfb,
                            tc_decl *iface, tc_gbind *ib, int nib, int strict) {
    return tc_satisfies_iface_inst_scoped(c, scope, from, fb, nfb, iface, ib, nib, strict, NULL);
}

int tc_satisfies_iface(tc_sem_ctx *c, tc_scope *scope, tc_decl *from, tc_decl *iface) {
    return tc_satisfies_iface_inst(c, scope, from, NULL, 0, iface, NULL, 0, 0);
}

int tc_satisfies_iface_strict(tc_sem_ctx *c, tc_scope *scope, tc_decl *from, tc_decl *iface) {
    return tc_satisfies_iface_inst(c, scope, from, NULL, 0, iface, NULL, 0, 1);
}

int tc_satisfies_iface_body_inst_scoped(tc_sem_ctx *c, tc_scope *scope,
                                       tc_decl *from, tc_gbind *fb, int nfb,
                                       tc_type *body, tc_gbind *ib, int nib,
                                       const tc_subtype_source *source) {
    iface_proof p; iface_proof_init(&p, c, scope, source);
    tc_sem *f = bound_nominal(&p, from, fb, nfb);
    p.root_from = f; p.root_body = body;
    inst_ctx ix = { fb, nfb, ib, nib, receiver_for_entry(&p, f, NULL, 0) };
    int result = satisfies_body(&p, f, body, NULL, 0, &ix);
    iface_proof_dispose(&p);
    return result;
}

int tc_satisfies_iface_body_scoped(tc_sem_ctx *c, tc_scope *scope, tc_decl *from,
                                  tc_type *body, const tc_subtype_source *source) {
    return tc_satisfies_iface_body_inst_scoped(c, scope, from, NULL, 0, body, NULL, 0, source);
}

int tc_satisfies_iface_body(tc_sem_ctx *c, tc_scope *scope, tc_decl *from, tc_type *body) {
    return tc_satisfies_iface_body_scoped(c, scope, from, body, NULL);
}

int tc_is_strenum_decl(tc_decl *d) {
    return d && d->kind == TC_D_TYPE && d->aliased && d->aliased->kind == TC_T_STRENUM;
}

int ovl_arg_fits(tc_sem_ctx *c, tc_scope *scope, tc_sem *a, tc_sem *p) {
    if (!a || !p) return 0;
    if (tc_sem_assignable(c, a, p)) return 1;
    if (p->kind == TCS_NULLABLE) p = p->elem;
    if (a->kind != TCS_NOMINAL || p->kind != TCS_NOMINAL || !a->decl || !p->decl) return 0;
    tc_decl *ad = (tc_decl *)a->decl, *pd = (tc_decl *)p->decl;
    if (ad->kind != TC_D_TYPE || !ad->aliased || pd->kind != TC_D_TYPE || !pd->aliased) return 0;
    if (pd->aliased->kind != TC_T_INTERFACE) return 0;
    return tc_nominal_implements(c, scope, ad, p);
}
