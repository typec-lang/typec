/**
 * tc_sem.h - Semantic (interned) type representation.
 *
 * Distinct from the AST type expressions (`tc_type` in tc_ast.h, which is
 * syntax). A `tc_sem` is a resolved, canonical type. All types are **interned**
 * (hash-consed): each distinct type is built exactly once, so structural
 * equality is a pointer compare (`tc_sem_equal`) — the key performance decision.
 * Structural composites (array/nullable/tuple/union/join) hash
 * on their already-interned children; nominal types intern by (declaration identity,
 * type arguments, variant-constructor tag) through the SAME table — they used to live in
 * a separate array searched linearly, which cost 52 comparisons per lookup.
 */

#ifndef TC_SEM_H
#define TC_SEM_H

#include <stddef.h>
#include <stdint.h>
#include <stdatomic.h>

#include "tc_arena.h"
#include "tc_sync.h"

typedef enum tc_sem_kind {
    /* leaf / primitive kinds (one interned singleton each) */
    TCS_ERROR, TCS_ANY, TCS_NEVER, TCS_VOID, TCS_NULL,
    TCS_INT, TCS_UINT, TCS_BYTE, TCS_F32, TCS_F64, TCS_BOOL, TCS_STRING,
    /* composite kinds */
    TCS_NULLABLE, TCS_ARRAY, TCS_TUPLE, TCS_UNION, TCS_JOIN,
    TCS_FUNCTION,                      /* elem=return, members=params, flag=cfn */
    TCS_STRUCT,                        /* members=field types, fnames=field names */
    TCS_NOMINAL,                       /* class/variant/enum/interface/opaque, by decl identity */
    /* a named reference with no resolved decl (generic param / unresolved) */
    TCS_NAMED
} tc_sem_kind;

#define TCS_PRIM_COUNT TCS_NULLABLE   /* number of leaf kinds (first composite) */
#define TC_SEM_CONST 1u
#define TC_SEM_DEFERRED 2u

typedef struct tc_sem tc_sem;
typedef struct tc_fn_contract {
    const uint8_t *param_mut;          /* nmembers bytes; NULL means all parameters are unmarked */
    tc_sem *guard_type;                /* claimed type, or NULL for an ordinary function */
    int guard_param;                   /* parameter position, or -1 without a guard */
    int returns_new;
} tc_fn_contract;

struct tc_sem {
    tc_sem_kind kind;
    uint8_t     qualifiers;            /* part of intern identity; does not change runtime representation */
    uint8_t     contains_const;        /* immutable presence in this node, elem or members; not identity */
    uint8_t     contains_contract;     /* immutable mut/guard presence, including nested contracts */
    uint8_t     contains_function;     /* immutable callable presence in semantic children; not identity */
    tc_sem     *elem;                  /* ARRAY element / NULLABLE base / FUNCTION return */
    tc_sem    **members; int nmembers; /* TUPLE/UNION/JOIN / FUNCTION params / STRUCT field types */
    const char *name; int namelen;     /* TCS_NAMED / TCS_NOMINAL */
    int         flag;                  /* FUNCTION: is_cfn */
    union {                           /* selected only by kind; never inspect another kind's payload */
        struct { const char **fnames; int *fnamelens; }; /* STRUCT fields in declaration order */
        const tc_fn_contract *contract; /* FUNCTION; NULL is the unmarked, non-guard contract */
    };
    void       *decl;                  /* TCS_NOMINAL: the defining decl (identity) */
    /* TCS_NOMINAL over a variant decl: the constructor tag, or NULL for the bare variant.
     * `Result.Ok<int, never>` and `Result<int, never>` share a decl and an argument vector
     * and differ ONLY here, so this is part of the intern key. Everything downstream of the
     * checker (layout, codegen, match) may ignore it: a constructor value IS a variant value
     * at runtime, which is why the tag rides on TCS_NOMINAL instead of a separate kind. */
    const char *ctor; int ctorlen;
    /* Canonical views use acquire/release publication after atomic_init.
     * Many-to-one normalization means these are not inverse sibling links. */
    _Atomic(tc_sem *) cq, uq;
};

typedef struct tc_sem_ctx {
    tc_arena *arena;                   /* types are arena-allocated */
    tc_sem   *prims[TCS_PRIM_COUNT];   /* leaf singletons, indexed by kind */
    tc_sem  **buckets; size_t nbuckets, count; /* open-addressed intern table */
    tc_sem  **named; size_t nnamed, named_cap; /* interned named refs (by name) */
    void    **strenums; size_t nstrenums, strenums_cap; /* synthetic decls of inline string-literal types (tc_lower.c) */
    struct tc_sem_anon **anons; size_t nanons, anons_cap; /* synthetic decls of inline interface and variant types (tc_lower.c) */
    void    **ifaces; size_t nifaces, ifaces_cap;       /* tc_sem_iface: the common interface of a class pair (tc_chk_relate.c) */
    tc_mutex  lock;                    /* guards all interning (hash-cons + sem-arena alloc) — shared across threads */
    void     *global_scope;            /* the top scope, set by the checker: a relation reads a struct instance's fields through it */
} tc_sem_ctx;

typedef struct tc_sem_anon {           /* one inline type: its canonical text within one file and namespace */
    const char *key;
    const void *src, *ns;
    void       *decl;
} tc_sem_anon;

typedef struct tc_sem_iface {          /* one class/interface pair and its inferred common interface (NULL: none) */
    const void *a, *b;                 /* the two decls, lower address first */
    void       *decl;                  /* the synthetic interface decl, or NULL when the pair shares no method */
    const char *contract;              /* its requirements, normalized: one text is one type, whichever pair found it */
} tc_sem_iface;

void    tc_sem_ctx_init(tc_sem_ctx *c, tc_arena *arena);
void    tc_sem_ctx_destroy(tc_sem_ctx *c);

tc_sem *tc_sem_prim(tc_sem_ctx *c, tc_sem_kind k);  /* a leaf type */
tc_sem *tc_sem_array(tc_sem_ctx *c, tc_sem *elem);
tc_sem *tc_sem_nullable(tc_sem_ctx *c, tc_sem *base);   /* flattens T?? -> T? */
tc_sem *tc_sem_tuple(tc_sem_ctx *c, tc_sem **elems, int n);
tc_sem *tc_sem_union(tc_sem_ctx *c, tc_sem **members, int n); /* canonical set */
tc_sem *tc_sem_join(tc_sem_ctx *c, tc_sem **members, int n);  /* canonical set */
tc_sem *tc_sem_join_named(tc_sem_ctx *c, void *decl, const char *name, int namelen, tc_sem **members, int n);
tc_sem *tc_sem_named(tc_sem_ctx *c, const char *name, int len); /* unresolved placeholder */
tc_sem *tc_sem_nominal(tc_sem_ctx *c, void *decl, const char *name, int len); /* by decl identity */
/* Builtin runtime types: each address is a unique decl identity. tc_decl and not char,
 * so reads of kind/aliased through tc_sem.decl land on an aligned, zeroed decl. */
extern const struct tc_decl tc_b_process, tc_b_channel, tc_b_sender, tc_b_receiver,
                            tc_b_coroutine, tc_b_chanstatus, tc_b_procstatus,
                            tc_b_inbox;   /* an inbox's receive end: moved, never copied */

/* generic nominal: interned by (decl, type args); args live in members/nmembers */
tc_sem *tc_sem_nominal_g(tc_sem_ctx *c, void *decl, const char *name, int len, tc_sem **args, int nargs);
/* variant constructor type: the same (decl, args) as the bare variant, tagged with a
 * constructor name. `ctor == NULL` degenerates to tc_sem_nominal_g. */
tc_sem *tc_sem_vctor(tc_sem_ctx *c, void *decl, const char *name, int len, tc_sem **args, int nargs,
                     const char *ctor, int ctorlen);
tc_sem *tc_sem_function(tc_sem_ctx *c, tc_sem **params, int n, tc_sem *ret, int is_cfn);
tc_sem *tc_sem_function_contract(tc_sem_ctx *c, tc_sem **params, int n, tc_sem *ret, int is_cfn,
                                  const uint8_t *param_mut, int guard_param, tc_sem *guard_type);
tc_sem *tc_sem_function_effects(tc_sem_ctx *c, tc_sem **params, int n, tc_sem *ret, int is_cfn,
                                 const uint8_t *param_mut, int guard_param, tc_sem *guard_type, int returns_new);
/* Original must be FUNCTION; params retains its arity and a guard retains BOOL ret.
 * Preserves permissions and guard identity; substitution must also substitute the claimed type. */
tc_sem *tc_sem_function_rebuild(tc_sem_ctx *c, const tc_sem *original, tc_sem **params,
                                 tc_sem *ret, int is_cfn);
int tc_sem_flow_scalar(const tc_sem *t);
static inline int tc_sem_permissions(const tc_sem *t, int index) {
    return t && t->kind == TCS_FUNCTION && index >= 0 && index < t->nmembers &&
           t->contract && t->contract->param_mut ? t->contract->param_mut[index] : 0;
}
static inline int tc_sem_param_mut(const tc_sem *t, int index) {
    return tc_sem_permissions(t, index) & 1;
}
static inline int tc_sem_param_flow(const tc_sem *t, int index) {
    return (tc_sem_permissions(t, index) & 2) != 0;
}
static inline int tc_sem_returns_new(const tc_sem *t) {
    return t && t->kind == TCS_FUNCTION && t->contract && t->contract->returns_new;
}
static inline int tc_sem_guard_param(const tc_sem *t) {
    return t && t->kind == TCS_FUNCTION && t->contract ? t->contract->guard_param : -1;
}
static inline tc_sem *tc_sem_guard_type(const tc_sem *t) {
    return t && t->kind == TCS_FUNCTION && t->contract ? t->contract->guard_type : NULL;
}
tc_sem *tc_sem_struct(tc_sem_ctx *c, const char **fnames, int *fnamelens, tc_sem **types, int n);
tc_sem *tc_sem_struct_named(tc_sem_ctx *c, void *decl, const char *name, int namelen,
                            const char **fnames, int *fnamelens, tc_sem **types, int n);

/* Internal canonical views; source qualifier validation belongs to the checker.
 * unqual changes outer identity only and never grants mutation permission. */
tc_sem *tc_sem_deferred_result(tc_sem_ctx *c);
static inline int tc_sem_is_deferred(const tc_sem *t) {
    return t && (t->qualifiers & TC_SEM_DEFERRED) != 0;
}
tc_sem *tc_sem_const(tc_sem_ctx *c, tc_sem *t);
tc_sem *tc_sem_unqual(tc_sem_ctx *c, tc_sem *t);
static inline int tc_sem_is_const(const tc_sem *t) {
    return t && (t->qualifiers & TC_SEM_CONST) != 0;
}

/* Interned ⇒ structural equality is identity. */
static inline int tc_sem_equal(const tc_sem *a, const tc_sem *b) { return a == b; }

void    tc_sem_to_string(const tc_sem *t, char *buf, size_t cap);

#endif /* TC_SEM_H */
