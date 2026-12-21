/**
 * tc_check.h - The demand-driven type checker.
 *
 * `tc_type_of(cc, e)` is lazy + memoized (cached on `e->sem`) with a per-node
 * in-progress stack for cycle detection — the request-evaluator model.
 * This first cut types expressions (literals, identifiers, unary,
 * binary, cast, is, tuple, array, denull, `??`) and emits TCE/TCW diagnostics
 * for the operator/compatibility rules. Statement/decl checking and full
 * inference (overloads, generics) build on top.
 */

#ifndef TC_CHECK_H
#define TC_CHECK_H

#include <stdio.h>

#include "tc_ast.h"
#include "tc_sem.h"
#include "tc_resolve.h"
#include "tc_diag_table.h"

/* the inferred type of a named binding (for @Type assertion checking) */
typedef struct tc_typerec {
    const char *name; int namelen;
    uint32_t    line;             /* source line of the binding */
    void       *type;             /* tc_sem* */
    const char *display;          /* preferred display string (fn sigs w/ param names), or NULL */
    const void *unit;             /* the function or method body whose check recorded it, or NULL */
} tc_typerec;

struct tc_instance_registry;

typedef struct { tc_expr *lit; void *decl; } tc_big_lit;
typedef struct { tc_sem *type; unsigned char *unused; } tc_inferred_result;

typedef struct tc_check {
    tc_sem_ctx *sem;
    tc_scope   *scope;            /* typed symbols: tc_sym.type holds the sem type */
    tc_scope   *global_scope;     /* the module scope (cc->scope moves into fn/method scopes; globals bind on demand from here) */
    const char *path;
    int         errors, warnings;
    /* NOTE: the cycle-detection stacks (type_of's in-progress set, infer_fn_ret's stack)
     * and the `provisional` flag used to live here. They are per-RECURSION scratch, and
     * parallel codegen calls the checker (tc_type_of) from many worker threads through a
     * single shared tc_check — so sharing them was a data race (TSan-confirmed).
     * They now live in thread-local storage inside tc_check.c. */
    tc_diag    *diags; int ndiags, diag_cap;  /* collected diagnostics */
    int         loopdepth;        /* enclosing loop nesting (break/continue check) */
    int         in_do;            /* inside a `do` block of the current function: a jump may not leave it */
    tc_typerec *trecs; int ntrecs, trec_cap;  /* inferred binding types */
    tc_module  *module;           /* for resolving `prototype T { … }` method blocks */
    tc_module  *builtins;         /* parsed builtin prototype surfaces (builtins dir; lazy — see load_builtins) */

    int         collecting;                    /* 1 while gathering a body's return types */
    tc_inferred_result *collected;             /* return types within this body */
    tc_big_lit *big_lits; int nbig_lits, big_lit_cap;   /* integer literals above int's maximum, context not yet known */
    tc_expr   **ovl_args;                      /* the call's argument expressions while an overload is picked */
    int         ovl_literal_ambiguous;         /* the pick left a literal argument with several numeric types */
    void       *collected_lit;                 /* tc_expr*: the last return while every one so far was a bare literal */
    void       *collected_empty;               /* tc_expr*: the returned value so far, while every one was an untyped empty array */
    void       *join_expected;                 /* tc_sem*: the target type of the next if/match/select/do/array expression, which then
                                                * checks each branch against it instead of needing a common type (spec 3.4.4) */
    const void *join_hint_node;                /* tc_expr*: join_expected adapts this node's literals only; it is not an expected type */
    void       *this_type;                     /* tc_sem* bound to `this` in a method body */
    int         mismatch_muted;                 /* a relation is asked on behalf of another rule: type.mismatch is not reported */
    int         in_static;                      /* checking a `static fn` — `this`/instance attrs are errors */
    void       *cur_ret;                        /* tc_sem* enclosing fn/lambda return type (for do-expr returns) */
    void       *cur_decl;                       /* tc_decl* enclosing fn/method decl (generic operator-constraint checks) */
    void       *cur_method;                     /* tc_method* being checked or inferred: its generics join the class's for operator checks */
    void       *coro_input;                      /* tc_sem*: what a `yield` of the current cfn evaluates to */
    const void *destructured;                    /* the initializer of the `let (…) =` being checked */
    tc_inferred_result *yield_lub;              /* yield types within this coroutine */
    void       *yield_lit;                       /* tc_expr*: the literal that lub came from, while every yield so far is one */
    void       *yield_empty;                     /* tc_expr*: the yielded value so far, while every one was an untyped empty array */
    /* The context of the expression `expect_node`: its expected type, NULL when it has none. A generic call
     * or `new` there takes undetermined type arguments from it and reports what stays undetermined. */
    const void *expect_node; void *expect_type;
    const void *fnval_node; void *fnval_expected;   /* a generic function passed to this fn-typed parameter */
    const void *tail_node;                       /* tc_expr*: this expression's value leaves the function (a tuple may stand there) */
    int         do_tail;                         /* the do-expression being checked is in tail position */
    int         do_clash;                        /* the do-expression's returns have no common type */
    void       *lam_expected;                    /* tc_sem* (FUNCTION) expected type for the next lambda — seeds inferred params (contextual typing) */
    int         when_pending;                    /* set by type_of_when: the next lambda is a `when` body (its scope gets when_body) */
    const void *spawn_lambda;                    /* set by type_of_spawn: this lambda is spawned (its scope gets spawn_body) */
    const void *spawn_call;                      /* set by type_of_spawn: the call it spawns (TCE34021 stands alone for a cfn) */
    const void *assign_index;                    /* set by type_of_assign: the `x[i] = v` target being typed (`[]=` owns its count) */
    const void *assign_value;                    /* the `v` of that plain assignment: the last argument of the `[]=` call */
    int         assign_setter;                   /* type_of_index resolved `[]=` for the target: the value is judged there */
    const void *assign_target;
    int         await_all_seen;
    const void *element_base;
    const void *await_all_tuple;                 /* a tuple being typed that holds both results and statuses of one awaitAll */
    struct { const char *elem, *index; const void *all; } status_loops[8];   /* `foreach i, st in statuses` bodies being checked */
    int         nstatus_loops;
    const void *self_hidden_call;                /* the call self_call_hidden reported: its arguments are not judged again */
    const void *inbox_ctor_ok;                   /* the `inbox<T>(cap)` a destructuring `let` initializes from */
    /* `moved_fields[16]` lived here — a fixed set for `move(this.f)`, documented
     * "straight-line only (cleared at control flow)". Both the cap and the restriction
     * are gone: `this.<field>` is a flow-graph reference and the move lattice answers for
     * it across branches, loops and merges (tc_dataflow.c). */
    tc_arena   *scratch;          /* scope/display allocations — per-thread during parallel body checking (defaults to sem->arena) */
    int         trec_base;        /* record_use_type looks back only to the current decl's records (cross-file (line,name) collisions) */
    const tc_type *ann_root;      /* the body of the named type being annotated: not an inline type */
    /* Recheck a private concrete body after phase one validated its source annotations. */
    int         concrete_instance;
    const void *instance_binds; int ninstance_binds;   /* tc_gbind[]: bind_generics binds these names to their type */
    const void *ann_mgens; int ann_nmgens;   /* tc_generic[] of the method whose SIGNATURE check_type_ann
                                              * is walking (methods aren't scopes at that point) */
    int         in_callee;        /* typing a CALL's member callee — bare proto-method refs are legal there */
    struct { const char *nm; int nl; } *asgn;   /* assignment census of the CURRENT fn body (effectively-const) */
    int         nasgn, asgn_cap;
    int         census_valid;     /* census computed for this body (else only true `const` is trusted) */
    int         in_cfn;           /* checking a coroutine-fn body (yield legality) */
    int         in_init;          /* checking an `init` body — const attrs may be assigned there */
    tc_type    *field_init_of;    /* checking an instance attribute's declaration initializer: its class */
    int         global_cycles;    /* reads of a global met while its own type was being found */
    const void *initializing[16];  /* tc_vardecl*: the `let`s whose initializer is being typed, innermost last */
    int         initializing_lambda[16]; /* lambda_depth when each was pushed: deeper means the use is inside a lambda */
    int         ninitializing;
    int         lambda_depth;     /* lambda bodies being checked, outermost first */
    struct tc_block_frame *blocks; /* the blocks being checked, innermost first */
    int         in_dead_code;     /* inside a region already reported as unreachable (TCW30800) */
    void       *dead_entry;       /* tc_flow*: entry of the unreachable do block or lambda body being checked;
                                   * reachability inside it is judged from this entry */
    void       *callee_ident;     /* tc_expr*: the IDENT callee of the call being typed (a nested fn may only be called) */
    const void *dropped_expr;             /* the expression statement being typed: its value is dropped (a tuple behind `?.` may end there) */
    tc_diag    *last_diag;        /* the most recent diagnostic, for diag_explain (see tc_diag::detail) */
    /* Per-decl arenas from the parallel body check. They must OUTLIVE the merge — trec display
     * strings point into them and trecs are copied SHALLOWLY into this checker — so they are
     * owned here and released by tc_check_dispose, which already frees the diags and trecs that
     * reference them. Before this they were simply dropped: reachable but ownerless, which is
     * fine for a batch compiler that exits but grows by ~175 MB per pass in anything long-lived.
     * Never free them earlier, and never with a bare free() — the blocks
     * need tc_arena_destroy. */
    tc_arena   *job_arenas; int njob_arenas;
    /* Module-owned concrete bodies survive codegen; only the serial post-body phase writes. */
    struct tc_instance_registry *instances;
    void *writes;                 /* the fields each function may write (tc_chk_writes.c), filled after the body phase */
    int flow_stale;               /* no summaries yet, and a call or operator ended a path fact */
    const void **reset_units; int nreset_units, reset_units_cap;   /* the bodies where that happened */
    int checking_again;           /* only bodies marked body_stale are checked */
    int no_analysis;              /* the analysis of permissions and sharing is not run (compile-an, and dev commands that lower themselves) */
    _Atomic(struct tc_decl *) gcall_decls_head;
    _Atomic(struct tc_decl *) *gcall_decls;
} tc_check;

/* Builtin prototype surfaces (parsed from the embedded builtins .tc files) — used by
 * the checker for member resolution and by codegen to lower bodied (FFI) builtins. */
tc_method *tc_builtin_method_pick(tc_check *cc, const char *proto, int plen,
                                  const char *nm, int nl, tc_sem **argsems, int nargs);
tc_expr   *tc_builtin_body_call(const tc_method *me);   /* the `return ext.f(…)` call, or NULL */
tc_decl   *tc_builtin_extern(tc_check *cc, const char *name, int len);

void    tc_check_init(tc_check *cc, tc_sem_ctx *sem, tc_scope *scope, const char *path);
void    tc_check_dispose(tc_check *cc);   /* frees the diagnostics buffer */
/* The checker prints nothing itself: the caller prints diags[first..] here, ordered by file, line,
 * column and code, each with its explanation lines. */
void    tc_check_print_diags(const tc_check *cc, int first, FILE *out);
tc_sem *tc_type_of(tc_check *cc, tc_expr *e);

/* After abstract/growth validation: enqueue an explicit-return, nonnested free-function instance. */
/* Returns 0 for unsupported/open requests; callers must not treat that as successful validation. */
int tc_check_instance_request(tc_check *cc, const tc_decl *original, tc_sem *const *args, int nargs,
                              const char *path, uint32_t line, uint32_t col);
/* Checks queued bodies and the instances they create; failures report at each root call. */
void tc_check_instances_scan(tc_check *cc, const tc_module *m);
/* A generic body (`caller`, `caller_method` or NULL) using the instance `original`/`method` with
 * the symbolic `args` (class arguments first, then the method's). */
typedef void (*tc_instance_edge)(void *ctx, const tc_decl *caller, const tc_method *caller_method, uint32_t line, uint32_t col,
                                 const tc_decl *original, const tc_method *method, tc_sem *const *args, int nargs);
void tc_check_instances_edges(tc_check *cc, const tc_module *m, tc_instance_edge edge, void *ctx);
/* Expanding generics: no instance of `original` (of `method` only, when given) is created. */
void tc_check_instance_refuse(tc_check *cc, const tc_decl *original, const tc_method *method);
void tc_check_instances_drain(tc_check *cc);
/* Only successfully checked bodies are returned; declaration identity remains the original key. */
tc_decl *tc_check_instance_body(const tc_check *cc, const tc_decl *original, tc_sem *const *args, int nargs);
tc_method *tc_check_instance_method_body(const tc_check *cc, const tc_decl *cls, const tc_method *method, tc_sem *const *args, int nargs);
typedef struct tc_instance_view {
    const tc_decl *original; const tc_method *method;
    tc_sem **args; int nargs;
    tc_decl *body; tc_method *method_body;
} tc_instance_view;
int tc_check_instance_count(const tc_check *cc);
int tc_check_instance_at(const tc_check *cc, int i, tc_instance_view *out);
void tc_check_instances_dispose(tc_check *cc);

/* Type-check a whole module: bind top-level fn/var symbol types, then walk every
 * function body. `cc->scope` must be the module scope from tc_resolve_module. */
/* NOTE: the checker's condition-reachability oracle (cond_static_truth) is
 * deliberately NOT exported. Its sym/sem tiers read flow-narrowing state that is
 * only valid during the check walk; consulting it from codegen folded a runtime
 * `is` check to a constant (differential gate, set5/opc_07). Codegen-time folding
 * uses its own literal-only evaluator in tc_codegen.c. */

void    tc_check_reset_scratch(void);   /* reset this thread's recursion scratch (pool threads are reused) */
void    tc_check_module(tc_check *cc, tc_module *m);
void    tc_check_decl_bodies(tc_check *cc, tc_module *m, tc_scope *g, int i);   /* one decl's body-grade checks (the parallel unit) */
void    tc_check_module_mt(tc_check *cc, tc_module *m, int nthreads);           /* parallel body phase; ==_module when nthreads<=1 */

#endif /* TC_CHECK_H */
