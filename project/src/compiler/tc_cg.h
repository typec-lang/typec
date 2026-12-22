/**
 * tc_cg.h - the AST → IR lowering module's INTERNAL header, shared by tc_codegen.c and the
 * tc_cg_*.c files. Not part of the public API (that is tc_codegen.h). Names are unprefixed on purpose:
 * they are the same helpers the docs, guards and campaign receipts refer to; the module is one unit
 * of design split across files by concern.
 *
 *   tc_codegen.c   the driver: sem→IR type collapse, coloring, aliases, globals, jobs, mono drain, IR passes
 *   tc_cg_ctx.c    context primitives, marks, elementary emitters, coercion, the slot rule (lower_expr_as),
 *                  truthiness / condition branching, stringification, sem helpers
 *   tc_cg_names.c  declarations by name, program-level names, mono registry, type lookups, dispatch keys,
 *                  impl-bundle attr binding
 *   tc_cg_calls.c  every call shape (`lower_e_call` = a chain of `lower_call_<shape>` statics, each
 *                  answering CG_UNHANDLED when the call is not its shape), the argument rule, generic
 *                  binds of a call, result shaping, coroutine resume, operator-method dispatch, builtin
 *                  method tables, protocol calls
 *   tc_cg_ops.c    operators, `++`/`--`, casts, `is`
 *   tc_cg_data.c   literals, identifiers, members, indexing, assignment, struct layout, `?.` re-entry
 *   tc_cg_match.c  match / select / if-expr, patterns, runtime type tests
 *   tc_cg_stmt.c   statements, block-shaped expressions, the two dispatchers, return / yield
 *   tc_cg_fn.c     function, method and lambda bodies, the function epilogue
 */
#ifndef TC_CG_H
#define TC_CG_H

#include "tc_codegen.h"

#define TC_STR_LENGTH       0x00   /* unary STR_OP: the string's length in code points */
#define TC_STR_BYTES_LENGTH 0x01   /* unary STR_OP: the string's size in bytes */
#define TC_STR_CP_AT_BYTE   0x13   /* binary STR_OP: the code point at a byte offset, as a string */
#include "tc_lower.h"
#include "tc_subtype.h"
#include "tc_rel.h"
#include "tc_opt.h"
#include "tc_sync.h"

#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>


/* one generic instantiation: a generic decl specialized at concrete type args.
 * Dedup is by (decl, gbind type pointers) — types are hash-consed so pointer-equal. */
typedef struct {
    tc_decl  *decl;
    tc_gbind  binds[TC_MAX_GENERICS]; int nbinds;
    char     *name; int namelen;     /* mangled instantiation name, e.g. identity$0 */
    int       lowered;
    /* METHOD-level generic instantiation: `method` is the class method, `binds`
     * are the CLASS's arguments (empty for a non-generic class) and `mbinds` the method's own.
     * Name = "<class mono>.<method>$<margs>". A generic method has NO erased base body and NO
     * vtable slot — only these instantiations exist, exactly as in the reference. */
    tc_method *method;
    tc_gbind   mbinds[TC_MAX_GENERICS]; int nmbinds;
    int        parent;               /* the instance whose body asked for this one, or -1 */
    tc_decl   *ns;
} mono_inst;

/* a dispatch key used through an interface, with the parameter types it spells */
typedef struct { const char *key; int keylen; const char *name; int namelen; tc_sem **types; int ntypes; } cg_dsig;

typedef struct { mono_inst *insts; int n, cap; tc_module *mod; tc_arena *arena; tc_mutex lock;
                 cg_dsig *dsigs; int ndsigs, dsigcap;
                 int expanding_reported;                   /* TCE06008 once per program (mono_expanding) */
                 int lowering; } mono_reg;                 /* the instance the drain is lowering, or -1 */

typedef struct {
    tc_arena   *arena;
    tc_check   *cc;
    tc_ir_func *fn;
    struct { const char *name; int len; tc_vreg reg;
             tc_sem *sem;                   /* corrected type for THIS instantiation, or NULL to use
                                             * the checker's stamp — see cg_bind_sem */
    } vars[256];
    int         nvars;
    int         vars_floor;                    /* lookups stop here: a default value sees no local of the calling frame */
    struct { int brk, cont; } loops[32];     /* break/continue target labels */
    int         nloops;
    tc_gbind   *gbinds; int ngbinds;          /* active type-param substitution (monomorphization) */
    int         nlambdas;                      /* per-enclosing-function lambda counter (deterministic lambda names) */
    struct cg_nested *nested;                  /* the nested functions declared so far, visible to this body */
    tc_decl    *nested_self;                   /* lower_lambda: the nested function being lifted */
    tc_gbind   *nested_binds; int nested_nbinds; /* and its type arguments, when it is generic */
    struct cg_lifted **nested_tree;
    /* optional chaining (`?.`): lower the receiver once, guard it, then re-enter the normal
     * (non-optional) lowering with the receiver pre-supplied — so every access kind is covered. */
    tc_expr    *qdot_done;                     /* this expr's `?.` is already guarded → treat as `.` */
    tc_expr    *prelowered_expr; tc_vreg prelowered_reg;
    mono_reg   *mono;                          /* module-wide instantiation registry */
    tc_module  *mod;                           /* to resolve callee names → decls */
    tc_ir_program *prog;                       /* for method coloring (interface virtual dispatch) */
    unsigned char *snull; int snull_cap;       /* per-vreg: value carries a BNT scalar null bit */
    const tc_expr *drop_yield;                 /* the `yield` a statement discards the inputs of */
    int hold_reads;                            /* a local read yields a copy: a later operand may write the local */
    int want_tail, did_tail;                   /* `return self(args)` → TAILREC (reference v1 gate mirrored) */
    unsigned char *b01;   int b01_cap;         /* per-vreg: bool register is PROVABLY 0/1. Default (unset)
                                                * = truthy-encoded (any nonzero = true — LuaJIT &&/|| raw
                                                * copies, bool params, call results, …). FAIL-SAFE polarity:
                                                * observation sites (stores, ==, casts, FFI/spawn/chan)
                                                * normalize anything not proven clean — a missed mark costs
                                                * two words, never correctness. Truthiness consumers (if,
                                                * &&, ||, !) read raw bits directly and never pay. */
    tc_sem     *struct_hint;                   /* expected struct type for the next struct literal (field types/nullability) */
    const tc_expr *expected_expr;              /* exact result construction receiving a temporary type context */
    tc_sem     *expected_sem;                  /* scoped by lower_expr_as; never applies to its condition or arguments */
    tc_sem     *ret_sem;                       /* declared return type — the expected type for `return <literal>` */
    tc_sem     *this_sem;                      /* override for `this` — impl-bundle bodies were CHECKED with this=the impl,
                                                  but lower for a CLASS: its stamps must read as the including class */
    tc_sem     *self_sem;                      /* the receiver's own nominal, always set while lowering a method.
                                                * Distinct from this_sem, which is an impl-bundle OVERRIDE and is
                                                * NULL in an ordinary method — this one is what a bare attribute
                                                * name needs to become `this.<name>`. */
    int         do_active, do_end;             /* inside a do-EXPRESSION: `return v` stores to do_res and jumps do_end */
    tc_vreg     do_res; tc_ir_type do_ty; tc_sem *do_sem;   /* the do-expression's value slot, its IR type and its sem */
    tc_decl    *ns;                            /* enclosing namespace during lowering (sibling + dotted names) */
    struct { const tc_decl *ns; tc_scope *scope; } ns_scopes[4]; int nns_scopes;
    tc_expr    *ovr_stack[32]; int novr_stack;  /* calls currently being re-resolved; guards
                                                * expr_sem -> reresolve_overload -> expr_sem.
                                                * Per-EXPRESSION, not a single flag: arguments are
                                                * strict subexpressions, so a nested overloaded call
                                                * must get re-resolved too. */
    tc_expr   **ovr_e; tc_sem **ovr_s; int novr, ovr_cap;   /* calls whose overload was re-resolved for THIS
                                                * instantiation: the checker's stamped result type belongs to
                                                * a different overload, so expr_sem must read the corrected one */
    const tc_type *impl_bundle;                /* impl-bundle body being lowered FOR a class: its declared
                                                * attrs are bound POSITIONALLY to host fields by `impl X(a,b)` */
    const char **implb; int *implblens; int nimplb;   /* host field name per bundle attr index */
    tc_vreg    *last_dests; int last_ndests;   /* result regs of the most recently lowered call, so
                                                * `return f(…)` can forward a MULTI-VALUE return whole
                                                * instead of just dests[0] */
    tc_vreg     when_tok; int when_tok_set;     /* the reply token of the `when` expression being lowered: the body
                                                * lambda (mode 7) takes it as a hidden upvalue and ends in ASK_REPLY */
    struct { tc_expr *e; tc_vreg v; } *pre; int npre, pre_cap;   /* rest-call arguments already evaluated in source order,
                                                * waiting for the component array that holds them */
} cg_ctx;

/* the read-modify-write sites below all start with this; an operator with no lowering is an
 * error at the site (the store must never be silently dropped) */

/* The bindings that make a method's DECLARED types concrete at one call site: the enclosing
 * instantiation (cg->gbinds — this body may itself be a monomorph), the receiver's class
 * arguments (`Box<int?>` binds Box's T), and the method's own generic arguments (`fn m<U>` binds
 * U for this call). Every question about a method's types at a call — a parameter's type for
 * literal hints and null-bit discipline, the return type's nullability — goes through
 * method_sem_at(), which applies the three in that order. Answering any of them from a partial
 * substitution is how `assertNull<T>(actual: T?)` called with `bool?` lost its null bit: `T?`
 * with T unbound is not a nullable scalar, so the argument travelled with no bit and the callee
 * saw non-null (layered corpus: the bpt/bas/bnax families, ~80 programs). */
typedef struct { tc_gbind *cbinds; int ncb; tc_gbind *mbinds; int nmb; const tc_decl *host; } method_ctx;

/* A nested function as this body sees it. `closure` holds it when it has captures and is a value;
 * `caps` hold its captures where no closure exists: inside itself, and for a `cfn`. A generic one
 * with captures has no `name`: `caps` are the values held at its declaration, `cap_names` what it
 * calls them, and `insts` the instances lifted in this body; `binds` are an instance's arguments.
 * Inside an instance `tree` lists the instances lifted from the same call, so recursion through
 * other type arguments ends. */
typedef struct cg_lifted {
    tc_gbind *binds; int nbinds;
    const char *name; int len;
    const char **cap_names; int *cap_lens; int ncaps;
    struct cg_lifted *next;
} cg_lifted;

typedef struct cg_nested {
    tc_decl *decl;
    const char *name; int len;
    tc_vreg closure;
    tc_vreg *caps; int ncaps;
    const char **cap_names; int *cap_lens;
    struct cg_nested *insts;
    tc_gbind *binds; int nbinds;
    cg_lifted **tree;
    struct cg_nested *next;
} cg_nested;

/* "this rule does not apply to this expression — try the next one", returned by the per-shape
 * lowerings that `lower_e_call` / `lower_e_binary` dispatch through. Distinct from TC_VREG_NONE,
 * which means the lowering was the right one and FAILED. */
#define CG_UNHANDLED ((tc_vreg)0xFFFFFFFEu)

/* ---- shared functions, by module ---------------------------------------------------------- */

/* tc_cg_ctx.c */
void cg_mark_snull(cg_ctx *cg, tc_vreg r);
void cg_mark_b01(cg_ctx *cg, tc_vreg r);
int  cg_is_b01(cg_ctx *cg, tc_vreg r);
void cg_clear_b01(cg_ctx *cg, tc_vreg r);
int cg_is_snull(cg_ctx *cg, tc_vreg r);
void emit_label(cg_ctx *cg, int id);
void emit_jmp(cg_ctx *cg, int id);
void emit_br(cg_ctx *cg, tc_vreg c, int t, int f);
void emit_mov(cg_ctx *cg, tc_vreg dst, tc_vreg src, tc_ir_type ty);
void emit_mov_into(cg_ctx *cg, tc_vreg dst, tc_vreg src, tc_ir_type ty, tc_sem *slot);
void mark_nb_read(cg_ctx *cg, tc_ir_instr *in, tc_vreg d);
void set_nb_bits(cg_ctx *cg, tc_ir_instr *st, tc_vreg val);
void set_nb_store(cg_ctx *cg, tc_ir_instr *st, tc_vreg val, tc_sem *slot);
tc_vreg bool_norm2(cg_ctx *cg, tc_vreg v, tc_ir_type ty);
tc_vreg f32_slot(cg_ctx *cg, tc_vreg v, tc_ir_type ty);
tc_vreg lower_arg(cg_ctx *cg, tc_expr *x);
tc_vreg cg_lookup(cg_ctx *cg, const char *name, int len);
int expr_writes_local(tc_expr *e);
int stmt_writes_local(tc_stmt *s);
tc_vreg cg_held_read(cg_ctx *cg, tc_vreg r, tc_ir_type ty);
tc_vreg lower_saved(cg_ctx *cg, tc_expr *e);
void cg_bind(cg_ctx *cg, const char *name, int len, tc_vreg r);
void cg_bind_sem(cg_ctx *cg, const char *name, int len, tc_sem *sem);
tc_scope *cg_ns_scope(cg_ctx *cg, const tc_decl *ns);
tc_scope *cg_scope(cg_ctx *cg);
tc_sem *cg_body_type(cg_ctx *cg, const tc_type *t);
tc_sem *expr_sem(cg_ctx *cg, tc_expr *e);
tc_ir_type expr_irtype(cg_ctx *cg, tc_expr *e);
tc_ir_type lower_irtype(cg_ctx *cg, tc_type *t);
tc_ir_type *alloc_field_array(cg_ctx *cg, int n);
int lit_truth(const tc_expr *e);
int ast_pure(tc_expr *e);
int sem_is_array(tc_sem *t);
tc_ir_type *dest_types(cg_ctx *cg, tc_ir_instr *in, int n);
int sem_nullable(tc_sem *t);
int sem_scalar_nullable(tc_sem *t);
int cast_code(tc_ir_type from, tc_ir_type to);
tc_vreg cg_global_load(cg_ctx *cg, int gi);
void cg_global_store(cg_ctx *cg, int gi, tc_vreg v);
tc_vreg coerce_scalar(cg_ctx *cg, tc_vreg v, tc_ir_type from, tc_ir_type to);
int int_literal_into_float(tc_expr *e, tc_sem *want);                 /* a bare int literal that `lower_expr_as` adapts to a float `want` */
tc_ir_type lowered_irtype(cg_ctx *cg, tc_expr *e, tc_sem *want);      /* the IR type `lower_expr_as(e, want)` produced */
tc_vreg const_bool(cg_ctx *cg, int v);
tc_vreg stringify_scalar(cg_ctx *cg, tc_vreg a, tc_ir_type at);
tc_vreg bool_to_string(cg_ctx *cg, tc_vreg v);
void truthy_reg_br(cg_ctx *cg, tc_vreg v, tc_sem *sem, tc_ir_type ty, int Ltrue, int Lfalse);
void lower_cond_br(cg_ctx *cg, tc_expr *e, int Ltrue, int Lfalse);
int cg_cond_fixed(cg_ctx *cg, tc_expr *e);
/* THROW's code operand: tv_process.h's table */
#define TV_TRAP_NULL         3
#define TV_TRAP_BOUNDS       4
#define TV_TRAP_UNREACHABLE 13
#define TV_TRAP_ZERO_STEP   17
void emit_trap_if(cg_ctx *cg, tc_vreg cond, const char *msg, int code);
tc_vreg emit_null_test(cg_ctx *cg, tc_vreg v, tc_ir_type ty);
tc_vreg lower_expr_as(cg_ctx *cg, tc_expr *e, tc_sem *want);

/* tc_cg_names.c */
const char *type_ir_name(const tc_decl *d, int *len);
void cg_name_types(tc_arena *a, tc_module *m);
tc_sem *cg_decl_type(cg_ctx *cg, const tc_decl *owner, const tc_type *t);
tc_sem *cg_decl_type_cc(tc_check *cc, const tc_module *mod, const tc_decl *owner, const tc_type *t);
tc_decl *cg_type_seen_from(cg_ctx *cg, const tc_decl *at, const char *name, int len);
tc_decl *cg_type_decl(cg_ctx *cg, const char *name, int len);
tc_decl *cg_type_decl_of_path(cg_ctx *cg, tc_expr *e);
tc_decl *class_of_method(tc_module *m, const tc_method *me);
tc_decl *cg_ns_lookup(cg_ctx *cg, const char *name, int len, tc_vardecl **var, tc_decl **owner);
int global_of_decl(cg_ctx *cg, const void *decl);
tc_decl *impl_host_of(cg_ctx *cg, tc_decl *d);
int static_attr_global(cg_ctx *cg, tc_expr *base, const char *nm, int nl);
tc_decl *cg_fn_decl(cg_ctx *cg, const char *name, int len);
const char *fn_ir_name(cg_ctx *cg, tc_decl *d, int *outlen);
const char *fn_value_name(cg_ctx *cg, tc_expr *e, tc_decl *fd, int *outlen);
int call_binds(cg_ctx *cg, tc_decl *cd, tc_expr *e, tc_gbind *binds, int *nb);
tc_decl *impl_decl_of(cg_ctx *cg, const tc_decl *cls, const tc_type *sup);
int impl_adoption_binds(cg_ctx *cg, const tc_decl *host, const tc_decl *impl, tc_gbind *cb, int ncb, tc_gbind *out, int cap);
int global_of_ident(cg_ctx *cg, const char *name, int len);
tc_decl *cg_namespace_of_path(cg_ctx *cg, tc_expr *e);
const char *mono_get(cg_ctx *cg, tc_decl *d, tc_gbind *binds, int nbinds, int *out_len);
const char *mono_method_get(cg_ctx *cg, tc_decl *cls, const char *cname, int clen, tc_method *me,
                                   tc_gbind *cbinds, int ncb, tc_gbind *mbinds, int nmb, int *out_len);
const char *struct_mono_name(cg_ctx *cg, tc_decl *d, tc_gbind *binds, int nbinds, int *out_len);
void impl_remap_field(cg_ctx *cg, const char **name, int *len);
void set_impl_binding(cg_ctx *cg, tc_decl *cls, tc_decl *impl);
tc_decl *nominal_decl_of(tc_sem *t, tc_type_kind_ast k, int *nullable_out);
const tc_type *class_type_of(tc_sem *t);
tc_decl       *class_decl_of(tc_sem *t);
const tc_type *iface_type_of(tc_sem *t);
const tc_type *variant_type_of(tc_sem *t);
const tc_type *variant_type_of_n(tc_sem *t, int *nullable);
int class_has_method(const tc_type *ct, const char *name, int len);
int iface_method_names(cg_ctx *cg, tc_sem *isem, const char **names, int *lens, int cap, int n);
const tc_type *enum_type_of_path(cg_ctx *cg, tc_expr *e);
int64_t enum_case_value(const tc_type *et, const char *name, int len);
int variant_ctor_index(const tc_type *vt, const char *name, int len, int *nparams);
int cg_ctor_tag(cg_ctx *cg, const tc_type *vt, int ci);          /* the program-wide tag of constructor ci of vt */
int tc_cg_ctor_key(const tc_vctor *ct, char *buf, int cap);       /* `Name(p1,p2)` (tc_codegen.c) */
const char *class_mono_name(cg_ctx *cg, tc_sem *nt, int *outlen, tc_gbind *gb_out, int *ngb_out);
const tc_method *proto_method_by_arity(cg_ctx *cg, const tc_decl *td, const char *m, int mlen, int arity);
int proto_has_method(cg_ctx *cg, const tc_decl *td, const char *m, int mlen);
tc_decl *proto_target(cg_ctx *cg, const tc_decl *pd);
const tc_decl *proto_decl_of(const tc_sem *t);
const char *method_key_r(tc_ir_program *prog, tc_arena *a, tc_check *cc, const tc_method *me, int *outlen);
const char *method_key_bound(tc_ir_program *prog, tc_arena *a, tc_check *cc, const tc_method *me, tc_gbind *binds, int nbinds, int *outlen);
const char *method_key(cg_ctx *cg, const tc_method *me, int *outlen);
const char *method_key_types(tc_ir_program *prog, tc_arena *a, tc_check *cc, const tc_method *me, tc_gbind *binds, int nbinds, tc_sem ***types_out, int *outlen);
const char *dispatch_key(cg_ctx *cg, tc_sem *rsem, const tc_method *me, int *outlen);
int dispatch_key_noted(cg_ctx *cg, const char *key, int kl);
const char *mangle_method(cg_ctx *cg, const char *cls, int clen, const tc_method *me, int *outlen);
const tc_method *type_method_by_arity(const tc_type *ct, const char *nm, int nl, int arity);
int method_takes_count(const tc_method *me, int arity);
int iface_has_method(cg_ctx *cg, const tc_type *it, const char *m, int mlen);

/* tc_cg_calls.c */
tc_decl *reresolve_overload(cg_ctx *cg, tc_expr *e, tc_decl *cur);
const tc_method *repick_operator_overload(cg_ctx *cg, const tc_expr *e, tc_sem *ls, tc_sem *rs, const char *opn, int opl);
int op_dispatch(cg_ctx *cg, tc_expr *e, tc_sem *rs, const char *opn, int opl, int arity, const char **mname, int *mlen);
tc_ir_instr *emit_op_call(cg_ctx *cg, tc_expr *call, tc_sem *rsem, int kind, const char *mname, int mlen,
                          const char *opn, int opl, tc_vreg *args, int nargs, tc_ir_type rty);
tc_vreg op_call_result(cg_ctx *cg, tc_ir_instr *in, tc_expr *e);
tc_vreg binary_operator_on(cg_ctx *cg, tc_expr *e, tc_vreg lv);
tc_vreg string_concat_on(cg_ctx *cg, tc_expr *e, tc_vreg lv);
tc_vreg lower_coro_resume(cg_ctx *cg, tc_expr *e, tc_vreg coro);
int lower_coro_saved_args(cg_ctx *cg, tc_expr *e, tc_vreg **args, signed char **nb, int *nargs);
tc_vreg emit_coro_saved_resume(cg_ctx *cg, tc_vreg coro, tc_sem *inst, tc_vreg *args, signed char *nb, int nargs);
tc_vreg yield_input_dests(cg_ctx *cg, tc_ir_instr *in, tc_sem *rs);
tc_sem *coro_fn_sem(cg_ctx *cg, tc_sem *cs);
tc_sem *method_ret_sem_at(cg_ctx *cg, const tc_method *me, const method_ctx *mc);
/* Type a multi-dest call's results from its TUPLE return sem (fills desttypes
 * + per-dest null bits). Every hand-rolled dests[]/ndests site MUST call this —
 * an untyped ptr dest is invisible to the GC map and is collected while live. */
void call_shape_dests(cg_ctx *cg, tc_ir_instr *in, tc_sem *rs);
tc_sem *fn_ret_sem(cg_ctx *cg, const tc_decl *d);
int recv_class_binds(tc_sem *rsem, tc_gbind *out, int cap);
const tc_method *resolved_method(cg_ctx *cg, tc_expr *call, tc_sem *rsem, const char *mn, int mnlen, int nargs);
const tc_method *reresolve_method(cg_ctx *cg, tc_expr **args, int na, int arity, tc_sem *rsem, const char *mn, int mnlen, const tc_method *cur);
tc_sem *reresolved_method_ret(cg_ctx *cg, tc_expr *e);
tc_vreg lower_e_coroutine(cg_ctx *cg, tc_expr *e);
tc_vreg lower_e_spawn(cg_ctx *cg, tc_expr *e);
tc_vreg lower_e_channel(cg_ctx *cg, tc_expr *e);
tc_vreg lower_e_new(cg_ctx *cg, tc_expr *e);
tc_vreg lower_e_call(cg_ctx *cg, tc_expr *e);
tc_ir_instr *emit_protocol_call(cg_ctx *cg, tc_vreg recv, tc_sem *rsem, const char *mn, int mnlen, tc_ir_type rty);

/* tc_cg_ops.c */
tc_ir_op compound_binop(tc_token_kind op);
tc_vreg byte_wrap(cg_ctx *cg, tc_vreg v, tc_ir_op op, tc_ir_type ty);
tc_vreg lower_e_binary(cg_ctx *cg, tc_expr *e);
tc_vreg lower_e_is(cg_ctx *cg, tc_expr *e);
tc_vreg lower_e_postop(cg_ctx *cg, tc_expr *e);
tc_vreg lower_e_unary(cg_ctx *cg, tc_expr *e);
tc_vreg lower_e_cast(cg_ctx *cg, tc_expr *e);

/* tc_cg_data.c */
int field_index(tc_sem *t, const char *name, int len);
tc_vreg lower_struct_rest(cg_ctx *cg, tc_vreg obj, tc_sem *st, int is_class, const char **taken, const int *takenlen, int ntaken);
int struct_field_count(tc_sem *st);
const char *struct_field_name_at(tc_sem *st, int i, int *len);
tc_sem *struct_field_sem_at(cg_ctx *cg, tc_sem *st, int i);
int struct_slot_of(cg_ctx *cg, tc_sem *st, const char *nm, int nl);
tc_sem *operator_param_sem(cg_ctx *cg, tc_expr *call, tc_sem *rsem, const char *opn, int opl, int arity, int pi);
tc_sem *operator_value_param_sem(cg_ctx *cg, tc_expr *call, tc_sem *rsem, const char *opn, int opl, int arity);
int operator_param_count(cg_ctx *cg, tc_expr *call, tc_sem *rsem, const char *opn, int opl, int arity);
int fill_operator_defaults(cg_ctx *cg, tc_expr *call, tc_sem *rsem, const char *opn, int opl, int arity,
                           tc_vreg *args, int nargs, int cap, int keep_last);
tc_sem *struct_field_sem(cg_ctx *cg, tc_sem *st, const char *nm, int nl);
tc_vreg lower_e_int(cg_ctx *cg, tc_expr *e);
tc_vreg lower_e_float(cg_ctx *cg, tc_expr *e);
tc_vreg lower_e_bool(cg_ctx *cg, tc_expr *e);
tc_vreg lower_e_ident(cg_ctx *cg, tc_expr *e);
tc_vreg lower_e_this(cg_ctx *cg, tc_expr *e);
tc_vreg lower_e_null(cg_ctx *cg, tc_expr *e);
tc_vreg lower_e_denull(cg_ctx *cg, tc_expr *e);
tc_vreg lower_e_assign(cg_ctx *cg, tc_expr *e);
tc_vreg lower_e_str(cg_ctx *cg, tc_expr *e);
tc_vreg lower_e_binstr(cg_ctx *cg, tc_expr *e);
tc_vreg lower_e_array(cg_ctx *cg, tc_expr *e);
tc_vreg lower_e_index(cg_ctx *cg, tc_expr *e);
tc_vreg lower_e_struct(cg_ctx *cg, tc_expr *e);
tc_vreg lower_e_member(cg_ctx *cg, tc_expr *e);
tc_expr *chain_qdot(cg_ctx *cg, tc_expr *e);
tc_vreg lower_optional(cg_ctx *cg, tc_expr *reenter, tc_expr *qdot, tc_expr *recv_e);

/* tc_cg_match.c */
tc_vreg emit_type_test(cg_ctx *cg, tc_vreg v, tc_sem *ssem, tc_type *target);
tc_vreg emit_ctor_tag_eq(cg_ctx *cg, tc_vreg v, tc_ir_type vty, int nullable, int tag_id);
tc_vreg lower_e_if(cg_ctx *cg, tc_expr *e);
tc_vreg lower_e_match(cg_ctx *cg, tc_expr *e);
void    lower_tail_match(cg_ctx *cg, tc_expr *e);   /* a match whose every arm leaves the function (a tuple result) */
void    emit_unreachable(cg_ctx *cg);
tc_vreg lower_e_select(cg_ctx *cg, tc_expr *e);
void lower_s_match(cg_ctx *cg, tc_stmt *s);
void lower_s_select(cg_ctx *cg, tc_stmt *s);

/* tc_cg_stmt.c */
tc_vreg lower_expr(cg_ctx *cg, tc_expr *e);
void set_ret_types(cg_ctx *cg, tc_ir_func *f, tc_sem *rs);
void emit_ret(cg_ctx *cg, tc_vreg r);
void lower_return(cg_ctx *cg, tc_expr *e);
void lower_stmt(cg_ctx *cg, tc_stmt *s);
void lower_global_pattern(cg_ctx *cg, tc_vardecl *v);

/* tc_cg_fn.c */
tc_vreg lower_e_lambda(cg_ctx *cg, tc_expr *e);
tc_vreg lower_e_when(cg_ctx *cg, tc_expr *e);
tc_vreg lower_e_with(cg_ctx *cg, tc_expr *e);
/* how a message crosses (tc_cg_calls.c): 0 a scalar, 1 a channel, 6 a lightweight object copied into a packet, 4 a when body, 2 an exported object (never admitted) */
int chan_send_prefix(cg_ctx *cg, tc_expr *val, tc_sem *payload);
tc_decl *cg_checked_body(cg_ctx *cg, tc_decl *d, const tc_gbind *binds, int n);
const tc_method *cg_checked_method(cg_ctx *cg, const tc_decl *owner, const tc_method *method, const tc_gbind *binds, int n);
tc_ir_func *lower_fn_inst(cg_ctx *parent, tc_decl *d, const char *name, int namelen, tc_gbind *gbinds, int ngbinds);
tc_ir_func *lower_fn(cg_ctx *parent, tc_decl *d);
cg_nested *nested_find(cg_ctx *cg, const tc_decl *d);
tc_vreg nested_value(cg_ctx *cg, cg_nested *n);
cg_nested *nested_instance(cg_ctx *cg, cg_nested *n, tc_gbind *binds, int nb);
cg_nested *nested_of_use(cg_ctx *cg, cg_nested *n, tc_expr *e);
void lower_s_fndecl(cg_ctx *cg, tc_stmt *s);
const char *lower_lambda(cg_ctx *parent, tc_expr *e, int *outlen, tc_vreg *cap_regs, int *ncaps);
tc_ir_func *lower_method_inst(cg_ctx *parent, tc_decl *cls, tc_method *me,
                                     const char *cname, int clen, tc_gbind *gbinds, int ngbinds);
tc_ir_func *lower_method_inst_g(cg_ctx *parent, tc_decl *cls, tc_method *me,
                                       const char *cname, int clen, tc_gbind *gbinds, int ngbinds,
                                       tc_gbind *mbinds, int nmbinds, const char *fname, int fnamelen);

#endif /* TC_CG_H */
