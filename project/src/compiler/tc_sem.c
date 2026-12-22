/**
 * tc_sem.c - Interned semantic types. See tc_sem.h.
 */

#include "tc_sem.h"
#include "tc_ast.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

const struct tc_decl tc_b_process, tc_b_channel, tc_b_sender, tc_b_receiver,
                     tc_b_coroutine, tc_b_chanstatus, tc_b_procstatus, tc_b_inbox;

static void grow(tc_sem_ctx *c);
static tc_sem *intern_d(tc_sem_ctx *c, tc_sem_kind kind, tc_sem *elem, tc_sem **m, int n,
                        int flag, const char **fn, int *fl, void *decl, const char *name, int namelen,
                        const char *ctor, int ctorlen, uint8_t qualifiers);
static tc_sem *intern_contract(tc_sem_ctx *c, tc_sem_kind kind, tc_sem *elem, tc_sem **m, int n,
                               int flag, const char **fn, int *fl, void *decl, const char *name, int namelen,
                               const char *ctor, int ctorlen, uint8_t qualifiers, const tc_fn_contract *contract);

void tc_sem_ctx_init(tc_sem_ctx *c, tc_arena *a) {
    c->arena = a;
    c->global_scope = NULL;
    /* Interning happens on worker threads in BOTH parallel phases (the checker's
     * per-decl jobs and codegen's per-decl lowering), so this arena crosses
     * threads by construction. Marking it here covers every entry point at once —
     * the alternative, marking it at each call site that happens to go parallel,
     * is what let the mono registry share it under a different lock. */
    tc_arena_set_shared(a);
    for (int k = 0; k < TCS_PRIM_COUNT; k++) {
        tc_sem *t = tc_arena_alloc(a, sizeof(tc_sem));
        memset(t, 0, sizeof(*t));
        atomic_init(&t->cq, NULL);
        atomic_init(&t->uq, NULL);
        t->kind = (tc_sem_kind)k;
        t->contains_const = 0;
        c->prims[k] = t;
    }
    c->nbuckets = 64;
    c->count = 0;
    c->buckets = calloc(c->nbuckets, sizeof(tc_sem *));
    c->named = NULL;
    c->nnamed = c->named_cap = 0;
    c->strenums = NULL;
    c->anons = NULL;
    c->nanons = c->anons_cap = 0;
    c->nstrenums = c->strenums_cap = 0;
    c->ifaces = NULL;
    c->nifaces = c->ifaces_cap = 0;
    tc_mutex_init(&c->lock);
}

void tc_sem_ctx_destroy(tc_sem_ctx *c) {
    tc_mutex_destroy(&c->lock);
    free(c->buckets);
    free(c->named);
    free(c->strenums);
    free(c->anons);
    free(c->ifaces);
    c->buckets = NULL; c->named = NULL; c->strenums = NULL; c->anons = NULL; c->ifaces = NULL;
    c->nstrenums = c->strenums_cap = 0;
    c->nifaces = c->ifaces_cap = 0;
    c->nbuckets = c->count = c->nnamed = c->named_cap = 0;
}

tc_sem *tc_sem_named(tc_sem_ctx *c, const char *name, int len) {
    tc_mutex_lock(&c->lock);
    tc_sem *r = NULL;
    for (size_t k = 0; k < c->nnamed; k++)
        if (c->named[k]->namelen == len && memcmp(c->named[k]->name, name, (size_t)len) == 0) { r = c->named[k]; break; }
    if (!r) {
        tc_sem *t = tc_arena_alloc(c->arena, sizeof(tc_sem));
        memset(t, 0, sizeof(*t));
        atomic_init(&t->cq, NULL);
        atomic_init(&t->uq, NULL);
        t->kind = TCS_NAMED;
        t->contains_const = 0;
        t->name = name; t->namelen = len;
        if (c->nnamed == c->named_cap) {
            c->named_cap = c->named_cap ? c->named_cap * 2 : 16;
            c->named = realloc(c->named, sizeof(tc_sem *) * c->named_cap);
        }
        c->named[c->nnamed++] = t;
        r = t;
    }
    tc_mutex_unlock(&c->lock);
    return r;
}

tc_sem *tc_sem_nominal_g(tc_sem_ctx *c, void *decl, const char *name, int len, tc_sem **args, int nargs) {
    return tc_sem_vctor(c, decl, name, len, args, nargs, NULL, 0);
}

tc_sem *tc_sem_vctor(tc_sem_ctx *c, void *decl, const char *name, int len, tc_sem **args, int nargs,
                     const char *ctor, int ctorlen) {
    /* Interned by (decl, args, ctor) through the shared hash table. The constructor tag is
     * part of the key: without it `Result` and `Result.Ok` are literally the same object and
     * no assignability rule can separate them. */
    return intern_d(c, TCS_NOMINAL, NULL, args, nargs, 0, NULL, NULL, decl, name, len, ctor, ctorlen, 0);
}

tc_sem *tc_sem_nominal(tc_sem_ctx *c, void *decl, const char *name, int len) {
    return tc_sem_nominal_g(c, decl, name, len, NULL, 0);
}

tc_sem *tc_sem_prim(tc_sem_ctx *c, tc_sem_kind k) {
    if ((int)k < 0 || (int)k >= TCS_PRIM_COUNT) return c->prims[TCS_ERROR];
    return c->prims[k];
}

/* FNV-1a over (kind, elem, member ptrs, flag, field names, ctor). Children are
 * already interned, so member identity is enough.
 *
 * NOTE: this table now holds NOMINALS too. They used to live in a separate `c->noms` array
 * searched LINEARLY — 2.47M comparisons (52 per lookup) on a 29k-line self-host check, next
 * to 133k hashes, and it grew with the program while holding the global intern mutex. Folding
 * them in here is what "faster hashing" was actually reaching for; swapping FNV-1a for
 * xxh3 would have addressed under 1% of the cost. */
static uint64_t hash_sem(tc_sem_kind kind, tc_sem *elem, tc_sem **m, int n,
                         int flag, const char **fn, int *fl, void *decl,
                         const char *ctor, int ctorlen, uint8_t qualifiers, const char *name, int namelen,
                         const tc_fn_contract *contract) {
    uint64_t h = 1469598103934665603ULL;
    h = (h ^ ((uint64_t)kind | ((uint64_t)qualifiers << 32))) * 1099511628211ULL;
    h = (h ^ (uint64_t)(uintptr_t)elem) * 1099511628211ULL;
    h = (h ^ (uint64_t)n) * 1099511628211ULL;
    h = (h ^ (uint64_t)flag) * 1099511628211ULL;
    h = (h ^ (uint64_t)(uintptr_t)decl) * 1099511628211ULL;   /* named structs are distinct by decl identity */
    for (int i = 0; i < n; i++) h = (h ^ (uint64_t)(uintptr_t)m[i]) * 1099511628211ULL;
    if (kind == TCS_STRUCT && fn) for (int i = 0; i < n; i++)
        for (int k = 0; k < fl[i]; k++) h = (h ^ (uint8_t)fn[i][k]) * 1099511628211ULL;
    if (contract) {
        h = (h ^ (uint64_t)(uintptr_t)contract->guard_type) * 1099511628211ULL;
        h = (h ^ (uint64_t)(contract->guard_param + 1)) * 1099511628211ULL;
        h = (h ^ (uint64_t)contract->returns_new) * 1099511628211ULL;
        if (contract->param_mut)
            for (int i = 0; i < n; i++) h = (h ^ contract->param_mut[i]) * 1099511628211ULL;
    }
    if (ctor) for (int k = 0; k < ctorlen; k++) h = (h ^ (uint8_t)ctor[k]) * 1099511628211ULL;
    /* Unqualified names use c->named; qualified names share this table and
     * must distinguish const T from const U without a declaration pointer. */
    if (kind == TCS_NAMED)
        for (int k = 0; k < namelen; k++) h = (h ^ (uint8_t)name[k]) * 1099511628211ULL;
    return h;
}

static int same(const tc_sem *t, tc_sem_kind kind, tc_sem *elem, tc_sem **m, int n,
                int flag, const char **fn, int *fl, void *decl, const char *ctor, int ctorlen,
                uint8_t qualifiers, const char *name, int namelen, const tc_fn_contract *contract) {
    if (t->kind != kind || t->qualifiers != qualifiers || t->elem != elem || t->nmembers != n || t->flag != flag || t->decl != decl) return 0;
    if (kind == TCS_NAMED && (t->namelen != namelen || memcmp(t->name, name, (size_t)namelen) != 0)) return 0;
    if ((t->ctor == NULL) != (ctor == NULL)) return 0;        /* `Result` vs `Result.Ok` */
    if (ctor && (t->ctorlen != ctorlen || memcmp(t->ctor, ctor, (size_t)ctorlen) != 0)) return 0;
    for (int i = 0; i < n; i++) if (t->members[i] != m[i]) return 0;
    if (kind == TCS_STRUCT) {
        if ((t->fnames != NULL) != (fn != NULL)) return 0;
        if (fn) for (int i = 0; i < n; i++)
            if (t->fnamelens[i] != fl[i] || memcmp(t->fnames[i], fn[i], (size_t)fl[i]) != 0) return 0;
    } else if (kind == TCS_FUNCTION) {
        const tc_fn_contract *old = t->contract;
        if ((old != NULL) != (contract != NULL)) return 0;
        if (old && (old->returns_new != contract->returns_new || old->guard_param != contract->guard_param || old->guard_type != contract->guard_type ||
                    (old->param_mut != NULL) != (contract->param_mut != NULL))) return 0;
        if (old && old->param_mut && memcmp(old->param_mut, contract->param_mut, (size_t)n) != 0) return 0;
    }
    return 1;
}

static tc_sem *intern_d(tc_sem_ctx *c, tc_sem_kind kind, tc_sem *elem, tc_sem **m, int n,
                        int flag, const char **fn, int *fl, void *decl, const char *name, int namelen,
                        const char *ctor, int ctorlen, uint8_t qualifiers) {
    return intern_contract(c, kind, elem, m, n, flag, fn, fl, decl, name, namelen, ctor, ctorlen, qualifiers, NULL);
}

static tc_sem *intern_contract(tc_sem_ctx *c, tc_sem_kind kind, tc_sem *elem, tc_sem **m, int n,
                               int flag, const char **fn, int *fl, void *decl, const char *name, int namelen,
                               const char *ctor, int ctorlen, uint8_t qualifiers, const tc_fn_contract *contract) {
    tc_mutex_lock(&c->lock);                                 /* hash-cons + sem-arena alloc is one atomic step */
    if (c->count * 10 >= c->nbuckets * 7) grow(c);
    uint64_t h = hash_sem(kind, elem, m, n, flag, fn, fl, decl, ctor, ctorlen, qualifiers, name, namelen, contract);
    size_t mask = c->nbuckets - 1;
    size_t i = h & mask;
    tc_sem *r = NULL;
    while (c->buckets[i]) {
        if (same(c->buckets[i], kind, elem, m, n, flag, fn, fl, decl, ctor, ctorlen, qualifiers, name, namelen, contract)) { r = c->buckets[i]; break; }
        i = (i + 1) & mask;
    }
    if (!r) {                                                /* not present → build + insert at the empty slot `i` */
        tc_sem *t = tc_arena_alloc(c->arena, sizeof(tc_sem));
        memset(t, 0, sizeof(*t));
        atomic_init(&t->cq, NULL);
        atomic_init(&t->uq, NULL);
        t->kind = kind;
        t->qualifiers = qualifiers;
        t->elem = elem;
        t->flag = flag;
        t->decl = decl; t->name = name; t->namelen = namelen;
        t->ctor = ctor; t->ctorlen = ctorlen;
        if (n) {
            t->members = tc_arena_alloc(c->arena, sizeof(tc_sem *) * n);
            memcpy(t->members, m, sizeof(tc_sem *) * n);
            t->nmembers = n;
        }
        t->contains_const = (qualifiers & TC_SEM_CONST) != 0 || (elem && elem->contains_const);
        t->contains_contract = contract != NULL || (elem && elem->contains_contract);
        t->contains_function = kind == TCS_FUNCTION || (elem && elem->contains_function);
        for (int j = 0; j < n; j++) {
            t->contains_const |= m[j]->contains_const;
            t->contains_contract |= m[j]->contains_contract;
            t->contains_function |= m[j]->contains_function;
        }
        if (contract) {
            size_t bytes = contract->param_mut ? (size_t)n : 0;
            if (bytes > SIZE_MAX - sizeof(tc_fn_contract)) abort();
            tc_fn_contract *owned = tc_arena_alloc(c->arena, sizeof(*owned) + bytes);
            owned->returns_new = contract->returns_new;
            owned->guard_type = contract->guard_type;
            owned->guard_param = contract->guard_param;
            owned->param_mut = NULL;
            if (bytes) {
                uint8_t *permissions = (uint8_t *)(owned + 1);
                memcpy(permissions, contract->param_mut, bytes);
                owned->param_mut = permissions;
            }
            t->contract = owned;
            if (owned->guard_type) {
                t->contains_const |= owned->guard_type->contains_const;
                t->contains_contract |= owned->guard_type->contains_contract;
                t->contains_function |= owned->guard_type->contains_function;
            }
        } else if (kind == TCS_STRUCT && fn) {
            t->fnames = tc_arena_alloc(c->arena, sizeof(char *) * n);
            t->fnamelens = tc_arena_alloc(c->arena, sizeof(int) * n);
            for (int j = 0; j < n; j++) {
                t->fnames[j] = tc_arena_strndup(c->arena, fn[j], (size_t)fl[j]);
                t->fnamelens[j] = fl[j];
            }
        }
        c->buckets[i] = t;
        c->count++;
        r = t;
    }
    tc_mutex_unlock(&c->lock);
    return r;
}

static tc_sem *intern(tc_sem_ctx *c, tc_sem_kind kind, tc_sem *elem, tc_sem **m, int n,
                      int flag, const char **fn, int *fl) {
    return intern_d(c, kind, elem, m, n, flag, fn, fl, NULL, NULL, 0, NULL, 0, 0);
}

static void grow(tc_sem_ctx *c) {
    size_t old_n = c->nbuckets;
    tc_sem **old = c->buckets;
    c->nbuckets *= 2;
    c->buckets = calloc(c->nbuckets, sizeof(tc_sem *));
    size_t mask = c->nbuckets - 1;
    for (size_t j = 0; j < old_n; j++) {
        tc_sem *t = old[j];
        if (!t) continue;
        uint64_t h = hash_sem(t->kind, t->elem, t->members, t->nmembers, t->flag,
                              t->kind == TCS_STRUCT ? t->fnames : NULL,
                              t->kind == TCS_STRUCT ? t->fnamelens : NULL,
                              t->decl, t->ctor, t->ctorlen, t->qualifiers, t->name, t->namelen,
                              t->kind == TCS_FUNCTION ? t->contract : NULL);
        size_t i = h & mask;
        while (c->buckets[i]) i = (i + 1) & mask;
        c->buckets[i] = t;
    }
    free(old);
}

tc_sem *tc_sem_array(tc_sem_ctx *c, tc_sem *elem) {
    return intern(c, TCS_ARRAY, elem, NULL, 0, 0, NULL, NULL);
}

tc_sem *tc_sem_nullable(tc_sem_ctx *c, tc_sem *base) {
    if (base->kind == TCS_NULLABLE) return base;   /* flatten T?? -> T? */
    return intern(c, TCS_NULLABLE, base, NULL, 0, 0, NULL, NULL);
}

tc_sem *tc_sem_tuple(tc_sem_ctx *c, tc_sem **e, int n) {
    return intern(c, TCS_TUPLE, NULL, e, n, 0, NULL, NULL);
}

tc_sem *tc_sem_function(tc_sem_ctx *c, tc_sem **params, int n, tc_sem *ret, int is_cfn) {
    return intern(c, TCS_FUNCTION, ret, params, n, is_cfn, NULL, NULL);  /* elem = return */
}

tc_sem *tc_sem_function_contract(tc_sem_ctx *c, tc_sem **params, int n, tc_sem *ret, int is_cfn,
                                  const uint8_t *param_mut, int guard_param, tc_sem *guard_type) {
    return tc_sem_function_effects(c, params, n, ret, is_cfn, param_mut, guard_param, guard_type, 0);
}

int tc_sem_flow_scalar(const tc_sem *t) {
    while (t && t->kind == TCS_NULLABLE) t = t->elem;
    if (!t) return 0;
    if (t->kind >= TCS_NEVER && t->kind <= TCS_STRING) return 1;
    const tc_decl *d = t->kind == TCS_NOMINAL ? t->decl : NULL;
    return d && d->kind == TC_D_TYPE && d->aliased &&
           (d->aliased->kind == TC_T_ENUM || d->aliased->kind == TC_T_STRENUM);
}

tc_sem *tc_sem_function_effects(tc_sem_ctx *c, tc_sem **params, int n, tc_sem *ret, int is_cfn,
                                 const uint8_t *param_mut, int guard_param, tc_sem *guard_type, int returns_new) {
    if (n < 0 || (n && !params) ||
        (guard_type ? guard_param < 0 || guard_param >= n || !ret || ret->kind != TCS_BOOL
                    : guard_param != -1)) return tc_sem_prim(c, TCS_ERROR);
    int any = 0, normalize = 0;
    if (param_mut) for (int i = 0; i < n; i++) {
        if (param_mut[i] > 3) return tc_sem_prim(c, TCS_ERROR);
        if ((param_mut[i] & 2) && tc_sem_flow_scalar(params[i])) {
            normalize = 1;
            any |= param_mut[i] & 1;
        } else any |= param_mut[i];
    }
    if (!any && !guard_type && !returns_new) return tc_sem_function(c, params, n, ret, is_cfn);
    uint8_t local[32], *normalized = NULL;
    if (any && normalize) {
        normalized = n <= 32 ? local : malloc((size_t)n);
        if (!normalized) abort();
        for (int i = 0; i < n; i++) normalized[i] = param_mut[i] & (tc_sem_flow_scalar(params[i]) ? 1 : 3);
        param_mut = normalized;
    }
    tc_fn_contract contract = { any ? param_mut : NULL, guard_type, guard_param, returns_new };
    tc_sem *fn = intern_contract(c, TCS_FUNCTION, ret, params, n, is_cfn, NULL, NULL,
                                 NULL, NULL, 0, NULL, 0, 0, &contract);
    if (normalized && normalized != local) free(normalized);
    return fn;
}

tc_sem *tc_sem_function_rebuild(tc_sem_ctx *c, const tc_sem *original, tc_sem **params,
                                 tc_sem *ret, int is_cfn) {
    if (!original || original->kind != TCS_FUNCTION) return tc_sem_prim(c, TCS_ERROR);
    const tc_fn_contract *contract = original->contract;
    return tc_sem_function_effects(c, params, original->nmembers, ret, is_cfn,
                                     contract ? contract->param_mut : NULL,
                                     contract ? contract->guard_param : -1,
                                     contract ? contract->guard_type : NULL, tc_sem_returns_new(original));
}

tc_sem *tc_sem_struct(tc_sem_ctx *c, const char **fn, int *fl, tc_sem **types, int n) {
    if (n > 256) n = 256;
    return intern(c, TCS_STRUCT, NULL, types, n, 0, fn, fl);
}

/* A named struct (`type Vec2 = struct {…}`): structurally identical to the anonymous form, but
 * interned distinctly by `decl` so it retains its name for display and prototype-method resolution. */
tc_sem *tc_sem_struct_named(tc_sem_ctx *c, void *decl, const char *name, int namelen,
                            const char **fn, int *fl, tc_sem **types, int n) {
    if (n > 256) n = 256;
    return intern_d(c, TCS_STRUCT, NULL, types, n, 0, fn, fl, decl, name, namelen, NULL, 0, 0);
}

static int cmp_ptr(const void *a, const void *b) {
    const tc_sem *x = *(tc_sem *const *)a, *y = *(tc_sem *const *)b;
    return (x < y) ? -1 : (x > y) ? 1 : 0;
}

/* Canonicalise a union/join: sort members by identity + dedup (sets). */
static tc_sem *intern_set(tc_sem_ctx *c, tc_sem_kind kind, tc_sem **m, int n) {
    tc_sem *s[256];
    if (n > 256) n = 256;
    memcpy(s, m, sizeof(tc_sem *) * n);
    qsort(s, n, sizeof(tc_sem *), cmp_ptr);
    int w = 0;
    for (int i = 0; i < n; i++) if (i == 0 || s[i] != s[i - 1]) s[w++] = s[i];
    if (w == 1) return s[0];   /* a one-element set is just that element */
    return intern(c, kind, NULL, s, w, 0, NULL, NULL);
}

tc_sem *tc_sem_union(tc_sem_ctx *c, tc_sem **m, int n) { return intern_set(c, TCS_UNION, m, n); }
tc_sem *tc_sem_join(tc_sem_ctx *c, tc_sem **m, int n)  { return intern_set(c, TCS_JOIN, m, n); }

/* A named join (`type Entity = A & B`) — like a named struct, distinct by decl, retains its name. */
tc_sem *tc_sem_join_named(tc_sem_ctx *c, void *decl, const char *name, int namelen, tc_sem **m, int n) {
    tc_sem *s[256]; if (n > 256) n = 256;
    memcpy(s, m, sizeof(tc_sem *) * n);
    qsort(s, n, sizeof(tc_sem *), cmp_ptr);
    int w = 0;
    for (int i = 0; i < n; i++) if (i == 0 || s[i] != s[i - 1]) s[w++] = s[i];
    return intern_d(c, TCS_JOIN, NULL, s, w, 0, NULL, NULL, decl, name, namelen, NULL, 0, 0);
}

/* Preserve every identity component when changing only the access qualifier. */
static tc_sem *requal(tc_sem_ctx *c, tc_sem *t, uint8_t qualifiers, tc_sem *elem) {
    if (t->qualifiers == qualifiers && t->elem == elem) return t;
    if (t->kind == TCS_NAMED && qualifiers == 0)
        return tc_sem_named(c, t->name, t->namelen);
    return intern_contract(c, t->kind, elem, t->members, t->nmembers, t->flag,
                           t->kind == TCS_STRUCT ? t->fnames : NULL,
                           t->kind == TCS_STRUCT ? t->fnamelens : NULL,
                           t->decl, t->name, t->namelen, t->ctor, t->ctorlen, qualifiers,
                           t->kind == TCS_FUNCTION ? t->contract : NULL);
}

tc_sem *tc_sem_unqual(tc_sem_ctx *c, tc_sem *t) {
    if (!tc_sem_is_const(t)) return t;
    tc_sem *cached = atomic_load_explicit(&t->uq, memory_order_acquire);
    if (cached) return cached;
    tc_sem *r = requal(c, t, t->qualifiers & ~TC_SEM_CONST, t->elem);
    /* Never cache the reverse edge on r: several mutable array element views
     * can normalize to t. The result here is its canonical identity only. */
    atomic_store_explicit(&t->uq, r, memory_order_release);
    return r;
}

static tc_sem *view_members(tc_sem_ctx *c, tc_sem *t, tc_sem **members) {
    int changed = 0, n = t->nmembers;
    for (int i = 0; i < n; i++) if (members[i] != t->members[i]) changed = 1;
    if (!changed) return t;
    if (t->kind == TCS_UNION) {
        qsort(members, (size_t)n, sizeof(*members), cmp_ptr);
        int w = 0;
        for (int i = 0; i < n; i++)
            if (!i || members[i] != members[i - 1]) members[w++] = members[i];
        n = w;
        if (n == 1) return members[0];
    }
    return intern_contract(c, t->kind, t->elem, members, n, t->flag,
                           t->kind == TCS_STRUCT ? t->fnames : NULL,
                           t->kind == TCS_STRUCT ? t->fnamelens : NULL,
                           t->decl, t->name, t->namelen, t->ctor, t->ctorlen, t->qualifiers,
                           t->kind == TCS_FUNCTION ? t->contract : NULL);
}

/* Normalize components only under outer readonly arrays; memoize shared nodes.
 * Stored fields, nominal arguments and callable contracts remain unchanged. */
typedef struct { tc_sem *from, *to; } norm_entry;
typedef struct { norm_entry *entries; size_t count, capacity; } norm_ctx;

static tc_sem *array_view_element(tc_sem_ctx *c, tc_sem *t, norm_ctx *memo) {
    for (size_t i = 0; i < memo->count; i++)
        if (memo->entries[i].from == t) return memo->entries[i].to;
    tc_sem *r = tc_sem_unqual(c, t);
    if (r->kind == TCS_ARRAY || r->kind == TCS_NULLABLE) {
        tc_sem *elem = array_view_element(c, r->elem, memo);
        if (elem != r->elem)
            r = r->kind == TCS_ARRAY ? tc_sem_array(c, elem) : tc_sem_nullable(c, elem);
    } else if (r->kind == TCS_TUPLE || r->kind == TCS_UNION) {
        tc_sem **members = r->nmembers ? malloc((size_t)r->nmembers * sizeof(*members)) : NULL;
        if (r->nmembers && !members) abort();
        for (int i = 0; i < r->nmembers; i++) members[i] = array_view_element(c, r->members[i], memo);
        r = view_members(c, r, members);
        free(members);
    }
    if (memo->count == memo->capacity) {
        size_t capacity = memo->capacity ? memo->capacity * 2 : 16;
        if (capacity < memo->capacity || capacity > SIZE_MAX / sizeof(norm_entry)) abort();
        norm_entry *entries = realloc(memo->entries, capacity * sizeof(*entries));
        if (!entries) abort();
        memo->entries = entries; memo->capacity = capacity;
    }
    memo->entries[memo->count++] = (norm_entry){ t, r };
    return r;
}

static int nominal_has_const_view(tc_sem *t) {
    const tc_decl *d = t->decl;
    if (d == &tc_b_process || d == &tc_b_channel || d == &tc_b_sender ||
        d == &tc_b_receiver || d == &tc_b_inbox || d == &tc_b_coroutine ||
        d == &tc_b_chanstatus || d == &tc_b_procstatus) return 0;
    if (!d || d->kind != TC_D_TYPE || !d->aliased) return 0;
    switch (d->aliased->kind) {
        case TC_T_ENUM: case TC_T_STRENUM: case TC_T_OPAQUE: case TC_T_IMPL:
            return 0;
        default: return 1; /* reference declaration or a finite recursive back-edge */
    }
}

tc_sem *tc_sem_deferred_result(tc_sem_ctx *c) {
    return requal(c, tc_sem_prim(c, TCS_ANY), TC_SEM_DEFERRED, NULL);
}

tc_sem *tc_sem_const(tc_sem_ctx *c, tc_sem *t) {
    if (!t || tc_sem_is_const(t)) return t;
    tc_sem *cached = atomic_load_explicit(&t->cq, memory_order_acquire);
    if (cached) return cached;
    tc_sem *r = t;
    switch (t->kind) {
        case TCS_NULLABLE:
            r = tc_sem_nullable(c, tc_sem_const(c, t->elem));
            break;
        case TCS_TUPLE: case TCS_UNION: {
            tc_sem **members = t->nmembers ? malloc((size_t)t->nmembers * sizeof(*members)) : NULL;
            if (t->nmembers && !members) abort();
            for (int i = 0; i < t->nmembers; i++) members[i] = tc_sem_const(c, t->members[i]);
            r = view_members(c, t, members);
            free(members);
            break;
        }
        case TCS_ARRAY: {
            norm_ctx memo = {0};
            tc_sem *elem = array_view_element(c, t->elem, &memo);
            free(memo.entries);
            r = requal(c, t, t->qualifiers | TC_SEM_CONST, elem);
            break;
        }
        case TCS_STRUCT: case TCS_JOIN: case TCS_NAMED:
            r = requal(c, t, t->qualifiers | TC_SEM_CONST, t->elem);
            break;
        case TCS_NOMINAL:
            if (nominal_has_const_view(t)) r = requal(c, t, t->qualifiers | TC_SEM_CONST, t->elem);
            break;
        default: break; /* copied values have no additional const-qualified type */
    }
    /* Normalization and interning complete before publication. Multiple workers
     * compute the same canonical pointer; no lock is held across recursive work. */
    atomic_store_explicit(&t->cq, r, memory_order_release);
    return r;
}

static const char *prim_name(tc_sem_kind k) {
    switch (k) {
        case TCS_ERROR:  return "<error>";
        case TCS_ANY:    return "any";
        case TCS_NEVER:  return "never";
        case TCS_VOID:   return "void";
        case TCS_NULL:   return "null";
        case TCS_INT:    return "int";
        case TCS_UINT:   return "uint";
        case TCS_BYTE:   return "byte";
        case TCS_F32:    return "f32";
        case TCS_F64:    return "f64";
        case TCS_BOOL:   return "bool";
        case TCS_STRING: return "string";
        default:         return "?";
    }
}

static void app(char *buf, size_t cap, size_t *pos, const char *s) {
    while (*s && *pos + 1 < cap) buf[(*pos)++] = *s++;
    if (*pos < cap) buf[*pos] = '\0';
}

static void to_str(const tc_sem *t, char *buf, size_t cap, size_t *pos, int depth);

/* A function or coroutine type ends in its result type, so a `[]`, `?`, `|` or `&` written after it
 * would bind to that result. */
static int ends_in_result(const tc_sem *t) {
    return t->kind == TCS_FUNCTION ||
           (t->kind == TCS_NOMINAL && t->decl == &tc_b_coroutine && t->nmembers == 1 && t->members[0]->kind == TCS_FUNCTION);
}

/* `t` in parentheses when the text that follows it would otherwise bind inside it. */
static void to_str_operand(const tc_sem *t, int before_suffix, char *buf, size_t cap, size_t *pos, int depth) {
    int group = ends_in_result(t) ||
                (before_suffix && (t->kind == TCS_UNION || (t->kind == TCS_JOIN && !(t->name && t->namelen))));
    if (group) app(buf, cap, pos, "(");
    to_str(t, buf, cap, pos, depth);
    if (group) app(buf, cap, pos, ")");
}

static void to_str(const tc_sem *t, char *buf, size_t cap, size_t *pos, int depth) {
    int grouped_const = tc_sem_is_const(t) && (t->kind == TCS_ARRAY || t->kind == TCS_JOIN);
    if (tc_sem_is_const(t)) app(buf, cap, pos, grouped_const ? "const (" : "const ");
    switch (t->kind) {
        case TCS_ARRAY:    to_str_operand(t->elem, 1, buf, cap, pos, depth); app(buf, cap, pos, "[]"); break;
        case TCS_NULLABLE: to_str_operand(t->elem, 1, buf, cap, pos, depth); app(buf, cap, pos, "?");  break;
        case TCS_TUPLE:
            app(buf, cap, pos, "(");
            for (int i = 0; i < t->nmembers; i++) { if (i) app(buf, cap, pos, ", "); to_str(t->members[i], buf, cap, pos, depth + 1); }
            app(buf, cap, pos, ")");
            break;
        case TCS_UNION:
            for (int i = 0; i < t->nmembers; i++) { if (i) app(buf, cap, pos, " | "); to_str_operand(t->members[i], 0, buf, cap, pos, depth); }
            break;
        case TCS_JOIN:
            if (t->name && t->namelen) {              /* a named join alias displays by its name */
                for (int k = 0; k < t->namelen && *pos + 1 < cap; k++) buf[(*pos)++] = t->name[k];
                if (*pos < cap) buf[*pos] = '\0';
                break;
            }
            for (int i = 0; i < t->nmembers; i++) { if (i) app(buf, cap, pos, " & "); to_str_operand(t->members[i], 0, buf, cap, pos, depth); }
            break;
        case TCS_FUNCTION:
            app(buf, cap, pos, t->flag ? "cfn(" : "fn(");
            for (int i = 0; i < t->nmembers; i++) {
                if (i) app(buf, cap, pos, ", ");
                if (tc_sem_param_mut(t, i)) app(buf, cap, pos, "mut ");
                if (tc_sem_param_flow(t, i)) app(buf, cap, pos, "*");
                if (tc_sem_guard_type(t)) {
                    char parameter[32]; snprintf(parameter, sizeof parameter, "p%d: ", i);
                    app(buf, cap, pos, parameter);
                } else app(buf, cap, pos, "_: ");
                to_str(t->members[i], buf, cap, pos, depth);
            }
            app(buf, cap, pos, ")");
            if (tc_sem_guard_type(t)) {
                char guard[48]; snprintf(guard, sizeof guard, " -> p%d is ", tc_sem_guard_param(t));
                app(buf, cap, pos, guard);
                to_str(tc_sem_guard_type(t), buf, cap, pos, depth);
            } else if (t->elem) { app(buf, cap, pos, tc_sem_returns_new(t) ? " -> new " : " -> "); to_str(t->elem, buf, cap, pos, depth); }
            break;
        case TCS_STRUCT:
            if (t->name && t->namelen) {              /* a named struct alias displays by its name */
                for (int k = 0; k < t->namelen && *pos + 1 < cap; k++) buf[(*pos)++] = t->name[k];
                if (*pos < cap) buf[*pos] = '\0';
                break;
            }
            app(buf, cap, pos, depth > 0 ? "{ " : "struct { ");   /* a *nested* anonymous struct drops the `struct` keyword */
            for (int i = 0; i < t->nmembers; i++) {
                if (i) app(buf, cap, pos, ", ");
                for (int k = 0; k < t->fnamelens[i] && *pos + 1 < cap; k++) buf[(*pos)++] = t->fnames[i][k];
                if (*pos < cap) buf[*pos] = '\0';
                app(buf, cap, pos, ": ");
                to_str(t->members[i], buf, cap, pos, depth);
            }
            app(buf, cap, pos, " }");
            break;
        case TCS_NAMED:
        case TCS_NOMINAL:
            if (t->decl == &tc_b_coroutine && t->nmembers == 1 && t->members[0]->kind == TCS_FUNCTION) {
                char sig[512]; size_t q = 0; sig[0] = '\0';      /* `coro(…) -> T`: the signature's `fn` is the instance's `coro` */
                to_str(t->members[0], sig, sizeof sig, &q, depth + 1);
                const char *params = strchr(sig, '(');
                app(buf, cap, pos, "coro"); app(buf, cap, pos, params ? params : "()");
                break;
            }
            for (int k = 0; k < t->namelen && *pos + 1 < cap; k++) buf[(*pos)++] = t->name[k];
            if (t->ctor) {                                     /* variant constructor: `Result.Ok` */
                if (*pos + 1 < cap) buf[(*pos)++] = '.';
                for (int k = 0; k < t->ctorlen && *pos + 1 < cap; k++) buf[(*pos)++] = t->ctor[k];
            }
            if (*pos < cap) buf[*pos] = '\0';
            if (t->kind == TCS_NOMINAL && t->nmembers > 0) {   /* generic args nest one level deeper */
                app(buf, cap, pos, "<");
                for (int i = 0; i < t->nmembers; i++) { if (i) app(buf, cap, pos, ", "); to_str(t->members[i], buf, cap, pos, depth + 1); }
                app(buf, cap, pos, ">");
            }
            break;
        default: app(buf, cap, pos, prim_name(t->kind)); break;
    }
    if (grouped_const) app(buf, cap, pos, ")");
}

void tc_sem_to_string(const tc_sem *t, char *buf, size_t cap) {
    size_t pos = 0;
    if (cap) buf[0] = '\0';
    to_str(t, buf, cap, &pos, 0);
}
