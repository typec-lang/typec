/**
 * tc_chk.h - the type CHECKER's INTERNAL header, shared by tc_check.c and the tc_chk_*.c files.
 * Not part of the public API (that is tc_check.h). Names are unprefixed on purpose: they are the
 * names the spec notes, guards and campaign receipts refer to; the checker is one unit of design
 * split across files by concern.
 *
 *   tc_check.c        the driver: lifecycle, the phase order, the parallel body phase
 *   tc_chk_ctx.c      diagnostics, @Type records and displays, per-thread scratch, scope/file plumbing
 *   tc_chk_builtins.c the closed builtin surfaces (array/string/coroutine/channel/process) and FFI externs
 *   tc_chk_relate.c   assignability, literal fit, operator typing (typescript-go's relater.go)
 *   tc_chk_infer.c    generic inference: bind, infer from arguments, re-check, constraints (inference.go)
 *   tc_chk_member.c   member lookup on every receiver, method-overload resolution, `a.b`
 *   tc_chk_call.c     which callee `f(args)` names, and applying it (arity, arguments, generics)
 *   tc_chk_expr.c     `type_of` and one `type_of_<kind>` per remaining expression form
 *   tc_chk_match.c    patterns, exhaustiveness, and the `match` / `select` forms
 *   tc_chk_flow.c     the three flow lattices, the const census, statically-known conditions
 *   tc_chk_stmt.c     `check_stmt` and one `check_s_<kind>` per statement form, fn/method bodies
 *   tc_chk_decl.c     the whole-module pre-pass and per-declaration body-phase checking
 */
#ifndef TC_CHK_H
#define TC_CHK_H

#include "tc_lenient.h"
#include "tc_check.h"
#include "tc_rel.h"
#include "tc_lower.h"
#include "tc_subtype.h"
#include "tc_pool.h"
#include "tc_parse.h"
#include "tc_flow.h"
#include "tc_dataflow.h"
#include "tc_sync.h"

#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* The narrowed VARIANT CONSTRUCTOR a reference is known to hold at a use — the answer of the
 * second flow lattice (tc_chk_flow.c, flow_ctor_at). NULL means "not narrowed to one ctor". */
typedef struct { const char *name; int len; } ctor_fact;

/* The two non-index answers of pick_overload (tc_chk_member.c): no candidate accepts the call,
 * or more than one accepts it equally well (TCE09028). */
enum { TC_OVL_NONE = -1, TC_OVL_AMBIGUOUS = -2 };


/* The per-thread recursion scratch, defined in tc_chk_ctx.c and read by the expression and body
 * walks. RESET PROTOCOL, and it is deliberately not uniform: tc_check_reset_scratch() and
 * tc_check_init() clear all three, but a parallel check job (chk_job) clears only the two DEPTH
 * counters and leaves tl_provisional alone — a worker inherits the root checker's provisional
 * state, and zeroing it there would memoize a provisional inferred return as if it were final.
 * Do not "normalize" the three sites. */
extern TC_TLS const tc_expr *tl_inprog[128];
extern TC_TLS int  tl_ninprog;
extern TC_TLS tc_decl *tl_inferstack[64];
extern TC_TLS int  tl_ninfer;
extern TC_TLS int  tl_provisional;
extern TC_TLS int  tl_nprov;
/* The function or method whose body this thread is checking: the owner of the diagnostics reported meanwhile. */
extern TC_TLS const void *tl_body_unit;

/* ---- shared functions, by module ---------------------------------------------------------- */

/* tc_chk_ctx.c */
/* Types stamped while tl_provisional is set are listed; prov_unstamp(mark) clears those listed since
 * `mark` when the inference ends, so the real check types them again. */
void prov_stamped(tc_expr *e);
void prov_unstamp(int mark);
/* A trial check of an expression: see tc_chk_ctx.c. */
typedef struct tc_trial { int exprs, decls, diags, trecs; const void *unit; void *last_diag; } tc_trial;
extern TC_TLS int tl_trial;
void tc_trial_begin(tc_check *cc, tc_trial *t);
int  tc_trial_end(tc_check *cc, tc_trial *t, char *why, size_t n);
void tc_trial_stamped(tc_expr *e);
void tc_trial_declared(tc_decl *d);
tc_typerec *record_type(tc_check *cc, const char *name, int len, uint32_t line, tc_sem *t);
tc_typerec *record_use_type(tc_check *cc, const char *name, int len, uint32_t line, tc_sem *t);
char *cov_alloc(tc_check *cc, int n);
tc_sem *P(tc_check *cc, tc_sem_kind k);
int const_attr_write_allowed(tc_check *cc, const tc_expr *recv);
int same_file(const char *a, const char *b);
int name_visible(tc_check *cc, tc_sym *s);
int type_name_not_imported(tc_check *cc, const tc_type *t);
void tc_check_diag_lock_init(void);
void diag_at(tc_check *cc, uint32_t line, uint32_t col, tc_rule rule, const char *fmt, ...);
void diag_general(tc_check *cc, uint32_t line, uint32_t col, tc_rule rule, const char *fmt, ...);   /* dropped where the rule already has a message at this place */
void diag_explain(tc_check *cc, tc_sem *from, tc_sem *to);
void diag(tc_check *cc, const tc_expr *e, tc_rule rule, const char *fmt, ...);
void diag_note(tc_check *cc, const tc_expr *e, tc_rule rule, const char *text);
int prim_ctor_kind(const char *n, int len, tc_sem_kind *out);
int is_num(tc_sem_kind k);
int is_int(tc_sem_kind k);
int unknown_operand(tc_sem_kind k);
const char *enter_decl_src(tc_check *cc, const tc_decl *d);
void leave_decl_src(tc_check *cc, const char *prev);
tc_scope *decl_home_scope(tc_check *cc, tc_decl *d);
void check_s_let(tc_check *cc, tc_stmt *s, tc_scope *sc, tc_sem *ret);
tc_sem *generic_witness(tc_check *cc, tc_sem *param, tc_sem *arg);
int check_result_has_type(tc_check *cc, const tc_expr *empty, uint32_t line, uint32_t col);
tc_sem *lower_decl_type(tc_check *cc, tc_decl *d, tc_type *t);
int name_eq(const char *a, int al, const char *b, int bl);
int sem_std_shared(const tc_sem *t);
int sem_send_end(const tc_sem *t);
tc_decl *chk_find_fn_decl(tc_check *cc, const char *nm, int nl);
const char *build_coroutine_display(tc_check *cc, tc_expr *init);
int sem_is_builtin_decl(const void *d);
int sem_is_builtin(tc_sem *s, const tc_decl *b);
int in_std_shared(const tc_check *cc);
/* inside a `when` body, run by its owner (a spawned lambda in it is not) */
int tc_in_when_body(tc_check *cc);
int int_literal_fits(tc_expr *lit, tc_sem_kind k);
int int_literal_in_range(tc_expr *e, tc_sem_kind k);
int tc_arena_scalar(tc_sem *t);
int tc_lightweight(tc_check *cc, tc_sem *t);   /* a channel message copies: 1 yes, 0 no, 2 undecided until substitution */
int tc_scope_in_when_body(const tc_scope *q);
tc_vardecl *global_var_of(tc_sym *s);
const char *format_fn_display(tc_check *cc, tc_decl *d, tc_sem *sig);
const char *generic_fn_inst_display(tc_check *cc, tc_expr *init);
tc_scope *ns_member_scope(tc_check *cc, tc_scope *g, tc_decl *nsd);

/* tc_chk_builtins.c */
tc_method *builtin_proto_decl(tc_check *cc, const char *proto, int plen, const char *nm, int nl);
tc_method *proto_method_decl(tc_check *cc, const tc_sem *recv, const char *nm, int nl, int want_np);
tc_sem *proto_method_arity(tc_check *cc, const tc_sem *recv, const char *nm, int nl, int want_np);
tc_sem *setter_call_sig(tc_check *cc, tc_sem *sig, int na);
tc_sem *proto_method_sig(tc_check *cc, tc_sem *recv, const char *nm, int nl, int want_np);
tc_sem *proto_method(tc_check *cc, const tc_sem *recv, const char *nm, int nl);
tc_sem *proto_operator_call(tc_check *cc, tc_expr *e, tc_sem *base, const char *opn, int opl, tc_expr **args, tc_sem **at, int na);
tc_sem *builtin_nom(tc_check *cc, const tc_decl *sentinel, const char *name, int len, tc_sem **args, int nargs);
void load_builtins(tc_check *cc);
void check_guard_result(tc_check *cc, const tc_param *params, int n, const tc_type *ret);
tc_sem *lower_proto_method(tc_check *cc, tc_method *me, tc_sem *elem);
tc_sem *builtin_proto_member(tc_check *cc, const char *proto, int plen,
                                    const char *nm, int nl, tc_sem *elem);

/* tc_chk_relate.c */
int is_int_literal(tc_expr *x);
void check_literal_range(tc_check *cc, tc_expr *e, tc_sem_kind k);
void check_int_literal(tc_check *cc, tc_expr *e);
void check_big_int_literals(tc_check *cc);
void check_channel_capacity(tc_check *cc, tc_expr *cap);
int is_float_literal(tc_expr *x);
int opcon_mixed_numeric(tc_check *cc, tc_expr *e, tc_gbind *b, int nb);
void fn_value_context(tc_check *cc, tc_expr *e, tc_sem *want);
tc_sem *generic_fn_value(tc_check *cc, tc_expr *e, tc_decl *fd, tc_sem *r);
/* The same for the arguments of a method of `recv` named `nm`: an operator, `init`, a static or prototype method. */
void fn_args_context(tc_check *cc, tc_expr *site, tc_sem *recv, const char *nm, int nl, tc_expr **args, int na);   /* spec 3.4.2: the expected type reaches the function names `e` may evaluate to */
tc_sem *fn_value_want(tc_check *cc, const tc_expr *e);           /* the function type expected of the function name `e`, or NULL */
int same_type_ctx(tc_check *cc, tc_sem *a, tc_sem *b);            /* one type under two descriptions (spec 2.3.2) */
int joins_branches(const tc_expr *e);         /* a result target can check several values individually */
int join_unknown(tc_check *cc, tc_sem *t);   /* a join operand that decides nothing: any, a callee's free type parameter, an error */
int is_empty_array_literal(const tc_expr *e);
tc_expr *untyped_empty(const tc_expr *e);     /* the empty array literal a value with no type of its own comes from, or NULL */
int untyped_empty_use(tc_check *cc, const tc_expr *x);
tc_sem *join_untyped_empty(tc_check *cc, tc_expr **ua, tc_sem *a, tc_expr *eb, tc_sem *b);
tc_sem *num_literal_join(tc_expr *ea, tc_sem *a, tc_expr *eb, tc_sem *b);
tc_sem *eval_opcon(tc_check *cc, tc_expr *e, tc_gbind *b, int nb);
int is_enum_sem(tc_sem *s);
int sem_opaque_kind(tc_sem *s);               /* 0: not opaque, 1: integer-backed `opaque`, 2: `opaque<ptr>` */
tc_sem *enum_backing(tc_check *cc, tc_sem *s);
int is_strenum_sem(const tc_sem *s);
int is_string_sem(const tc_sem *s);           /* string or a string union (spec 3.1.14) */
int has_text_form(tc_check *cc, tc_sem *s);   /* string, number, bool, enum, string union: what `+` and `#` turn into text */
tc_sem *check_arith(tc_check *cc, tc_expr *e, tc_sem *a, tc_sem *b);
tc_sem *check_bitwise(tc_check *cc, tc_expr *e, tc_sem *a, tc_sem *b);
tc_sem *check_compare(tc_check *cc, tc_expr *e, tc_sem *a, tc_sem *b);
tc_sem *try_operator(tc_check *cc, tc_expr *e, tc_sem *a, tc_sem *b, tc_token_kind op);
int opcon_satisfied(tc_check *cc, tc_expr *e, tc_gbind *b, int nb);
tc_sem *generic_unary_operator(tc_check *cc, tc_expr *e, tc_sem *a);
typedef struct tc_instance_bind {
    const tc_generic *params;
    tc_sem *const *args;
} tc_instance_bind;

typedef struct tc_bound_path {
    const tc_sem *param;
    const struct tc_bound_path *prev;
} tc_bound_path;
int result_has_deferred_type(tc_sem *t);
tc_sem *scope_param_in(tc_check *cc, tc_sem *t, const tc_bound_path *path);
int overload_covers_params(tc_check *cc, tc_sem **sigs, const int *minar, const int *generic, int nc,
                           tc_sem **at, int na, tc_sem **miss, tc_sem **param);
void report_uncovered(tc_check *cc, tc_expr *e, const char *nm, int nl, tc_sem *miss, tc_sem *param);
tc_sem *open_overload_result(tc_check *cc, tc_sem **sigs, const int *minar, int nc, tc_sem **at, int na);
int method_is_overloaded(tc_check *cc, tc_expr *e, tc_sem *recv, const char *nm, int nl);
int method_overloads_cover(tc_check *cc, tc_expr *e, tc_sem *recv, const char *nm, int nl, tc_sem **at, int na, tc_sem **result);
int operator_overloads_open(tc_check *cc, tc_expr *e, tc_sem *recv, const char *nm, int nl, tc_sem **at, int na);
int is_iface_nominal(tc_sem *t);
int sem_is_value_struct(tc_sem *t);
tc_sem *class_iface_lub(tc_check *cc, tc_sem *a, tc_sem *b);
tc_sem *join_nominals(tc_check *cc, tc_sem *a, tc_sem *b);   /* class_iface_lub through a nullable on either side */
int assignable_ctx(tc_check *cc, tc_expr *e, tc_sem *from, tc_sem *to);
int strenum_names_literal(tc_sem *t, const tc_expr *e);
int variant_constructor_contextual(tc_check *cc, tc_expr *e, tc_sem *actual, tc_sem *expected);
/* Strict scoped proof; supplies no literal conversions or recovery-type evidence. */
int prove_type_ctx(tc_check *cc, tc_sem *from, tc_sem *to, tc_relation_proof_kind kind);
int prove_iface_body_ctx(tc_check *cc, tc_sem *arg, tc_type *body,
                         tc_gbind *target_binds, int count,
                         tc_scope *required_scope, const char *required_source);
/* Returns -1 when checked evidence is unavailable; never checks or changes method bodies. */
int prove_checked_type_readonly(tc_check *cc, tc_sem *from, tc_sem *to, tc_relation_proof_kind kind);
typedef struct {
    unsigned char *matches;
    int count, considered;
} tc_variant_rows;
/* Returns the matching row count, or -1 for unavailable evidence; caller frees rows->matches. */
int prove_variant_rows_readonly(tc_check *cc, tc_sem *from, tc_sem *to, tc_variant_rows *rows);
/* -1: unrelated cast; 0: invalid callable contract; 1: validated or generic checked deferral. */
int callable_cast_fit(tc_check *cc, tc_expr *cast, tc_sem *from, tc_sem *to);
tc_sem *join_types(tc_check *cc, tc_sem *a, tc_sem *b);
/* NULL means the accumulated type is complete. A mask records arguments
 * absent from all constructors encountered during just this inference. */
tc_sem *join_more_types(tc_check *cc, tc_sem *a, tc_sem *b, unsigned char **unused, const unsigned char *other);
typedef struct {
    tc_sem *target, *result;
    unsigned char *unused;
    tc_expr *literal, *empty;
    int hint, clash;
} tc_branch_join;
tc_branch_join branch_context(tc_check *cc, tc_expr *e);
void check_branch(tc_check *cc, tc_branch_join *join, tc_expr *body, int tail);
tc_sem *branch_result(tc_check *cc, tc_branch_join *join, tc_expr *e, const char *message);
int sem_mentions_named_structurally(tc_sem *t, const char *name, int len, int depth);
int sem_mentions_named(tc_sem *t, const char *name, int len, int depth);
int sem_has_named(tc_sem *t, int depth);
int is_bnt(tc_sem *t);
/* Is what a value of this type holds read through a const reference? Sees through `?`. */
int sem_readonly(const tc_sem *t);
int sem_holds_readonly(const tc_sem *t);
/* `x.f` read through `from`: deep const reaches the result. */
tc_sem *read_through(tc_check *cc, const tc_sem *from, tc_sem *result);
int type_mentions_const(const tc_type *t);
/* The receiving type of argument i: an unmarked parameter takes a read-only argument. */
tc_sem *arg_receiver(tc_check *cc, tc_sem *from, tc_sem *sig, int i);
int arg_fits_kept(tc_check *cc, tc_expr *e, tc_sem *from, tc_sem *sig, int i);
int arg_fits(tc_check *cc, tc_expr *e, tc_sem *from, tc_sem *sig, int i);
tc_rule arg_code(tc_check *cc, tc_expr *arg, tc_sem *from, tc_sem *sig, int i, tc_sem *recv, tc_rule other);
/* TCE30004 when only const stops `from` fitting `to`, otherwise `other`. */
tc_rule fit_code(tc_check *cc, tc_expr *e, tc_sem *from, tc_sem *to, tc_rule other);
void diag_missing_fields_too(tc_check *cc, tc_expr *e, tc_sem *to, tc_rule given);
tc_sem *const_actual_result(tc_check *cc, tc_expr *e, tc_sem *r);
void const_receiver_call(tc_check *cc, tc_expr *e, tc_sem **rp);

/* Is this type provably CONTENT-BLIND — i.e. can only null make it falsy? True for string, array,
 * struct, function and class/interface/variant/string-enum. Deliberately false for enums (backing
 * integers) and for anything unresolved, so unknowns land on the safe side. */
int sem_never_falsy(tc_sem *sem);

/* Guards every truth-testing position: `if`/`while`/`for` conditions, the if-expression, and the
 * operands of `!`, `&&`, `||`. `pos` names the position for the message ("a condition", "an
 * operand of '&&'"). `code` is TCE09006 for a condition, TCE09021 for a unary operator.
 * Returns 1 if usable, 0 if it diagnosed. */
int spread_override_fault(tc_check *cc, tc_expr *lit, int at);
int cond_operand_ok(tc_check *cc, tc_expr *e, tc_sem *t, const char *pos, tc_rule code);
int void_read(const tc_expr *e);
void void_arguments(tc_check *cc, tc_expr *e);
int void_not_a_value(tc_check *cc, tc_expr *e, tc_sem *t, const char *pos);
int tuple_not_destructured(tc_check *cc, tc_expr *e, tc_sem *t);
tc_rule tuple_value_rule(const tc_expr *e);     /* TCE05022 for a written tuple, TCE05020 for a call's */
void tuple_kept(tc_check *cc, tc_expr *e);       /* TCE05022: a tuple branch value outside the function's tail position */
typedef enum { IS_AT_RUNTIME, IS_NEVER, IS_ALWAYS, IS_UNLESS_NULL } is_answer;
is_answer is_answer_of(tc_check *cc, tc_sem *src, tc_sem *t);   /* what `x is t` needs, for `x` of type `src` */
is_answer variant_is_answer(tc_check *cc, tc_sem *src, tc_sem *t);   /* tc_chk_match.c: two variant declarations */
int sem_is_int_enum(tc_sem *s);
enum { FFI_OK, FFI_NO_REPRESENTATION, FFI_NULLABLE_BASIC };
int ffi_param_fault(tc_check *cc, tc_sem *t);
int ffi_result_fault(tc_check *cc, tc_sem *t);

/* tc_chk_instance.c: after abstract body checking; isolated checker owns its scratch arena. */
/* Returns a private checked body in scratch; original declarations and flows stay unchanged. */
static inline int instance_owner_arity(const tc_decl *owner, const tc_method *method) {
    if (!owner || !method) return 0;
    if (method->is_static && (!owner->aliased || owner->aliased->kind != TC_T_IMPL)) return 0;
    return owner->ngenerics;
}

struct tc_nested_home {
    const tc_decl *source;
    const tc_decl *outer;
    const tc_method *method;
    tc_scope *scope;
    tc_sem *self;
    int in_static;
};

void save_nested_home(tc_check *cc, tc_decl *d, tc_scope *scope);
tc_decl *tc_check_fn_instance(tc_check *isolated, const tc_decl *original, tc_sem **args, int nargs);
tc_method *tc_check_method_instance(tc_check *isolated, const tc_decl *cls, const tc_method *method, tc_sem **args, int nargs);

/* tc_chk_infer.c */
void bind_generics(tc_check *cc, tc_scope *s, const tc_generic *gs, int n);
void check_generic_constraints(tc_check *cc, const tc_generic *gs, int n, uint32_t line, uint32_t col);
void check_generic_shadow(tc_check *cc, tc_scope *outer, const tc_generic *gs, int n, const char *own, int ownlen,
                          uint32_t line, uint32_t col);
tc_sem *generic_constraint(tc_check *cc, const tc_sem *g);
int satisfies_constraint_b(tc_check *cc, tc_sem *arg, tc_type *constraint, tc_gbind *binds, int nb);
int satisfies_decl_constraint(tc_check *cc, tc_sem *arg, tc_type *constraint,
                              tc_gbind *binds, int nb, tc_decl *owner,
                              tc_generic *generics, int ngenerics);
int type_args_satisfy_bounds(tc_check *cc, tc_sem *t);
void check_type_opcons(tc_check *cc, tc_sem *t, uint32_t line, uint32_t col);   /* TCE06004 at a generic type's instantiation */
int type_args_satisfy_opcons(tc_check *cc, tc_sem *t);

/* tc_chk_call.c: grouped rest parameters (spec 2.5.2.1) */
int  rest_group_of(const tc_param *ps, int np, int *P, int *K);   /* P fixed parameters before K components; 0 when no group */
void rest_rewrite_call(tc_check *cc, tc_expr *e, const tc_param *ps, int np, int trailing, const char *nm, int nl);
void check_rest_decl(tc_check *cc, uint32_t line, uint32_t col, const tc_param *ps, int np, int rest_bad, const char *forbidden);
int prim_supports_unary(tc_sem *m, const char *uop);   /* tc_chk_expr.c: the built-in unary or postfix operator `uop` on a primitive */
int sem_has_channel(tc_sem *t);
void generic_infer_binds(tc_check *cc, tc_expr *e, tc_sem **members, int nmembers,
                                tc_sem **at, int na, tc_gbind *binds, int nb, int nexplicit,
                                unsigned *skip_mask);
void generic_recheck_args(tc_check *cc, tc_expr *e, tc_sem *sig,
                                 tc_sem **at, int na, tc_gbind *binds, int nb, unsigned skip_mask);
void stamp_call_targs(tc_check *cc, tc_expr *e, tc_gbind *binds, int nb);
typedef struct { tc_decl *callee; tc_sem **args; int nargs; uint32_t line, col; } tc_gcall;   /* one generic call out of a generic fn body */
void record_generic_call(tc_check *cc, tc_decl *callee, tc_gbind *binds, int nb, uint32_t line, uint32_t col);
void release_generic_calls(tc_check *cc);
void check_expanding_chains(tc_check *cc, tc_module *m);   /* TCE06008: f<T> needing f<T[]>, directly or through other functions, methods and generic types */
int strict_generic_ret(tc_check *cc, tc_expr *e, tc_sem *from, tc_sem *to);
int method_ret_self_depth(const tc_method *me);
tc_sem *self_result_as(tc_check *cc, tc_sem *a, int depth);
int names_scope_param(tc_check *cc, tc_sem *t, int depth);

/* tc_chk_member.c */
tc_sem *infer_method_ret(tc_check *cc, tc_decl *cls, tc_method *m);
/* The declared type of attribute `a` of `d`, without the binding's `const`: its annotation, else its initializer's type. */
tc_sem *attr_type(tc_check *cc, tc_decl *d, tc_attr *a);
tc_decl *proto_target_decl(tc_check *cc, tc_decl *d);
int mentions_method_generic(tc_sem *t, const tc_method *me);
int member_min_params(tc_check *cc, tc_expr *mem, int nparams);
tc_decl *namespace_fn_decl(tc_check *cc, tc_expr *mem);
int variant_ctor_compatible(tc_check *cc, tc_decl *vd, tc_decl *qd, const char *cn, int cl);
tc_decl *ctor_qualifier_decl(tc_check *cc, tc_expr *callee);
void unify_struct_literal(tc_check *cc, tc_sem *param, tc_sem *arg, tc_gbind *binds, int nb);
const char *tc_op_method_name(tc_token_kind op, int *len);
void check_fn_generic_use(tc_check *cc, tc_decl *d);
int self_call_hidden(tc_check *cc, tc_expr *e, tc_sem *recv, tc_method *me);   /* TCE30012 / TCE30001: Self through a hidden class */
tc_sem *join_member_declaring(tc_check *cc, tc_sem *join, const char *nm, int nl);   /* the member of `A & B` that declares nm */
tc_sem *bound_receiver(tc_check *cc, tc_sem *recv, const char *nm, int nl);          /* a T / join / nullable receiver resolved for an operator */
tc_sem *call_receiver(tc_check *cc, tc_sem *recv, const char *nm, int nl);           /* the same for a method call: a join stays whole */
tc_sem *method_signature(tc_check *cc, tc_decl *owner, tc_method *me);              /* a method's signature in its owner's home scope */
/* Resolve type-name receivers by symbol identity; ordinary values return NULL.
 * Receiver typing expands aliases while retaining the category distinction. */
tc_decl *member_type_receiver(tc_check *cc, tc_expr *receiver);
tc_decl *namespace_of_path(tc_check *cc, tc_expr *e);
tc_sem *member_receiver_type(tc_check *cc, tc_expr *receiver);
tc_sem *union_bound_operator(tc_check *cc, tc_expr *e, tc_sem *recv, const char *nm, int nl,
                             tc_expr **args, tc_sem **at, int na, int optional);    /* an operator through `T: A | B`: every alternative's */
int literal_args_ambiguous(tc_check *cc, tc_sem **sigs, const int *minar, int nc, tc_sem **at, int na);
int pick_overload(tc_check *cc, tc_sem **sigs, const int *minar, int nc, tc_sem **at, int na, int op, int *first_ok);
tc_method *resolve_method_overload(tc_check *cc, tc_sem *recv, const char *nm, int nl,
                                          tc_sem **at, int na, int op, tc_sem **sig, int *outcome);
tc_sem *resolve_method_call(tc_check *cc, tc_expr *e, tc_sem *recv, const char *nm, int nl,
                                   tc_expr **args, tc_sem **at, int na, int op);
tc_sem *member_type(tc_check *cc, tc_expr *e, tc_sem *base, const char *nm, int nl);
tc_sem *member_method(tc_check *cc, tc_sem *base, const char *nm, int nl, tc_method **method);
tc_method *resolve_recv_method(tc_sem *recv, const char *nm, int nl);
int nominal_has_method(tc_check *cc, tc_decl *d, const char *nm, int nl, int depth);
tc_sem *type_of_member(tc_check *cc, tc_expr *e);
int receiver_is_value(tc_check *cc, tc_expr *x);                  /* `x` is a value, not a type, namespace or module name */
int method_overload_sigs(tc_check *cc, tc_expr *e, tc_sem *recv, const char *nm, int nl, tc_sem **sigs, int *minar, int cap);
int methods_same_sig(tc_check *cc, tc_scope *g, tc_method *a, tc_method *b);
int nominal_arg_binds(const tc_sem *inst, tc_gbind *out);
int methods_same_sig_at(tc_check *cc, tc_method *a, tc_decl *ad, tc_gbind *ab, int nab, tc_method *b, tc_decl *bd, tc_gbind *bb, int nbb);
int methods_ambiguous_at(tc_check *cc, tc_method *a, tc_decl *ad, tc_gbind *ab, int nab, tc_method *b, tc_decl *bd, tc_gbind *bb, int nbb);
int class_override_status(tc_check *cc, tc_type *cb, tc_method *om);
int iface_cycle(tc_check *cc, tc_decl *start, tc_decl *cur, int depth);

/* tc_chk_call.c */
tc_sem *param_type(tc_check *cc, tc_param *pm);
tc_sem *type_of_call(tc_check *cc, tc_expr *e);
tc_sem *bind_method_generics(tc_check *cc, tc_expr *e, tc_method *gme, tc_sem *fn, tc_sem *recv, tc_expr **args, tc_sem **at, int na);

/* tc_chk_expr.c */
int in_optional_chain(tc_expr *e);
tc_sem *type_of(tc_check *cc, tc_expr *e);

/* tc_chk_match.c */
tc_sem *type_of_match(tc_check *cc, tc_expr *e);
tc_sem *type_of_select(tc_check *cc, tc_expr *e);
void check_s_match(tc_check *cc, tc_stmt *s, tc_scope *sc, tc_sem *ret);
void check_s_select(tc_check *cc, tc_stmt *s, tc_scope *sc, tc_sem *ret);

/* tc_chk_flow.c */
int census_assigned(tc_check *cc, const char *nm, int nl);
void census_expr(tc_check *cc, tc_expr *e);
void census_stmt(tc_check *cc, tc_stmt *st);
void check_unused_locals(tc_check *cc, tc_stmt *body, tc_expr *body_expr);
int cond_static_truth(tc_check *cc, tc_expr *e, int *truthy, int *deep);
typedef enum { FLOW_UNASSIGNED, FLOW_ASSIGNED, FLOW_NO_PATH } flow_assigned;
flow_assigned flow_assigned_at(tc_check *cc, tc_flow *at, int32_t ref);
tc_sem *flow_type_at(tc_check *cc, tc_expr *use, tc_sem *declared);
int result_op_call(const tc_expr *e);
int await_all_call(const tc_expr *e);
void unchecked_element(tc_check *cc, tc_expr *results, tc_expr *read);
void await_all_use(tc_check *cc, tc_expr *e, tc_sym *s);
void await_all_tuple(tc_check *cc, const tc_expr *t);
int status_loop_begin(tc_check *cc, const tc_stmt *s);
int flow_result_usable(tc_check *cc, tc_expr *use, const tc_sym *s);
int flow_inbox_passed(tc_check *cc, const tc_expr *use);
int flow_inbox_claimed(tc_check *cc, const tc_expr *use);
void check_owner_effects(tc_check *cc, tc_module *m);     /* tc_chk_effects.c */
void tc_writes_build(tc_check *cc, tc_module *m);         /* tc_chk_writes.c */
void tc_writes_free(tc_check *cc);
const void *tc_writes_of(const tc_check *cc, const void *fn);
int  tc_writes_field(tc_check *cc, const void *summary, const char *name, int len, tc_sem *holder);
int  tc_writes_alias(tc_check *cc, tc_sem *a, tc_sem *b);
int  tc_writes_variant_ctor(tc_check *cc, const tc_expr *e);
const ctor_fact *flow_ctor_at(tc_check *cc, tc_expr *use);
void tc_mark_inbox_use(tc_expr *e, int kind);
int flow_reachable(tc_check *cc, void *flow);
void *flow_enter_body(tc_check *cc, void *entry);
void flow_leave_body(tc_check *cc, void *prev);
void flow_stamp_condition(tc_check *cc, tc_expr *e);

/* tc_chk_init.c */
void check_init_flow(tc_check *cc, tc_decl *cls, tc_method *m, tc_scope *ms);

/* tc_chk_stmt.c */
void pattern_elem_types(tc_check *cc, uint32_t line, uint32_t col, tc_vardecl *v, tc_sem *it, tc_sem **out);
int stmt_has_return(tc_stmt *s);
int do_returns_adapt(tc_check *cc, tc_stmt *s, tc_sem *to);
int stmt_has_tuple_return(tc_stmt *s);
/* A block being checked: its statements, the one being checked (`at`) and the scope its names bind in. */
typedef struct tc_block_frame { const tc_stmt *block; struct tc_block_frame *outer; int at; tc_scope *scope; } tc_block_frame;
void check_block(tc_check *cc, tc_stmt *blk, tc_scope *parent, tc_sem *ret);
void check_block_in(tc_check *cc, tc_stmt *blk, tc_scope *sc, tc_sem *ret);   /* a function's outermost block: its parameters' scope */
int declared_later(const tc_check *cc, const char *name, int len);
/* A block being checked declares `name` further on, hiding the binding `s` found outside it: 1 after the
 * statement being checked, 2 in that statement itself. */
int declared_later_than(const tc_check *cc, const tc_sym *s, const char *name, int len);
int params_overlap(tc_check *cc, tc_scope *g, tc_param *a, tc_param *b, int n);
void check_fn(tc_check *cc, tc_decl *d, tc_scope *parent);
tc_sem *coro_input_sem(tc_check *cc, tc_sem **params, int n);
tc_sem *cfn_result(tc_check *cc);
int stmt_has_yield(const tc_stmt *st);
void check_cfn_body(tc_check *cc, const tc_stmt *block, uint32_t line, uint32_t col);
void check_body_end(tc_check *cc, tc_sem *result, int is_cfn, void *end_flow, uint32_t line, uint32_t col);
tc_sem *self_nominal(tc_check *cc, tc_scope *sc, tc_decl *cd);
void check_method(tc_check *cc, tc_decl *clsdecl, tc_method *m, tc_scope *parent);
void check_class_initializers(tc_check *cc, tc_decl *d, tc_type *b, tc_scope *hs);
tc_sem *infer_fn_ret(tc_check *cc, tc_decl *d);
tc_type *find_self_type(tc_type *t, int depth);
void check_dup_params(tc_check *cc, tc_param *params, int n, uint32_t line, uint32_t col);

/* tc_chk_perm.c */
tc_method *method_of(tc_check *cc, tc_sem *recv, const char *nm, int nl);
tc_expr *method_receiver(const tc_expr *e);
/* Can the body return something reached from `root` (a parameter's name; NULL is `this`)? `root_sem` is its type. */
int body_may_return(tc_check *cc, const tc_expr *body_expr, const tc_stmt *body_block, const char *root, int rootlen, tc_sem *root_sem);

/* tc_chk_recursion.c */
int pre_check_type_recursion(tc_check *cc, tc_module *m);
void check_global_reads(tc_check *cc, tc_module *m);       /* the read graph: TCE04002, TCE04004, the initialization order */

/* tc_chk_decl.c */
tc_sem *fn_sig(tc_check *cc, tc_decl *d);
tc_sem *global_type(tc_check *cc, const tc_vardecl *v, tc_sem *t);
void bind_global_var(tc_check *cc, tc_scope *g, tc_sym *y, tc_vardecl *v);
void check_type_ann(tc_check *cc, tc_type *t);
void check_type_reach(tc_check *cc, const tc_type *t);
int names_tuple(tc_check *cc, tc_type *t);   /* a tuple type, written out or through a name that stands for one */
void check_param_type(tc_check *cc, tc_type *t);
void check_instance_overloads(tc_check *cc, tc_sem *inst, uint32_t line, uint32_t col);
void check_instance_types(tc_check *cc, tc_type *t);
void check_callable_annotations(tc_check *cc, tc_param *params, int nparams, tc_type *ret);
int  check_channel_elem(tc_check *cc, tc_sem *el, uint32_t line, uint32_t col);
void check_self_misuse(tc_check *cc, tc_type *t);
void check_module_pre(tc_check *cc, tc_module *m);
void check_unused_imports(tc_check *cc, tc_module *m);
void check_body_fn_ns_alias(tc_check *cc, tc_module *m, tc_scope *g, int i);
void check_body_class(tc_check *cc, tc_module *m, tc_scope *g, int i);
void check_body_prototype(tc_check *cc, tc_module *m, tc_scope *g, int i);

#endif /* TC_CHK_H */
