/**
 * tc_ast.h - Abstract syntax tree for Type-C.
 *
 * Nodes are arena-allocated and never freed individually. This first cut covers
 * expressions and type expressions; declarations and statements land next.
 * Lists are stored as a (count, pointer-to-array) pair, the array in the arena.
 */

#ifndef TC_AST_H
#define TC_AST_H

#include <stdatomic.h>
#include <stdint.h>

#include "tc_arena.h"
#include "tc_token.h"

/* Synthetic operator tag for right-shift `>>` (lexed as two `>` tokens, so it
 * has no token kind of its own). Stored in tc_expr.op. */
#define TC_OP_SHR ((tc_token_kind)(TC_TOK__COUNT + 1))
#define TC_MAX_GENERICS 16         /* type parameters per declaration: the checker and codegen bind at most this many */
#define TC_MAX_STRUCT_FIELDS 255   /* fields per struct: the bytecode struct shape holds at most this many */

typedef struct tc_expr tc_expr;
typedef struct tc_type tc_type;
typedef struct tc_stmt tc_stmt;         /* statement (defined later) */
typedef struct tc_decl tc_decl;         /* declaration (defined later) */
typedef struct tc_param tc_param;       /* function parameter (defined later) */
typedef struct tc_field tc_field;       /* struct / variant-ctor field */
typedef struct tc_vctor tc_vctor;       /* variant constructor */
typedef struct tc_enumcase tc_enumcase; /* enum case */
typedef struct tc_method tc_method;     /* interface/class/impl method */
typedef struct tc_attr tc_attr;         /* class/impl attribute */
typedef struct tc_fieldref {            /* binder: attribute name -> flow reference id */
    const char *name; int namelen; int32_t ref;
} tc_fieldref;

typedef enum tc_expr_kind {
    TC_E_INT, TC_E_FLOAT, TC_E_DOUBLE, TC_E_STR, TC_E_BINSTR,
    TC_E_BOOL, TC_E_NULL, TC_E_THIS, TC_E_WILDCARD, TC_E_UNREACHABLE,
    TC_E_IDENT,    /* name */
    TC_E_UNARY,    /* op, a */
    TC_E_POSTOP,   /* a, op (++/--) */
    TC_E_DENULL,   /* a   (a!) */
    TC_E_BINARY,   /* op, a, b */
    TC_E_ASSIGN,   /* op, a=target, b=value; for `op=` on a class, struct or type parameter c = the checker-built `a op b` */
    TC_E_CALL,     /* a=callee, list=args */
    TC_E_INDEX,    /* a=base, list=indexes */
    TC_E_MEMBER,   /* a=base, name, op==TC_TOK_QDOT if nullable `?.` */
    TC_E_IS,       /* a, type */
    TC_E_CAST,     /* a, type, op = AS / AS! / AS? (TC_KW_AS, see cast_op) */
    TC_E_TUPLE,    /* list */
    TC_E_ARRAY,    /* list */
    TC_E_STRUCT,   /* list + fnames (a bare name `x` has fname x); a NULL fname is a spread or an item with no name */
    TC_E_IF,       /* a=cond, b=then, c=else (else-if desugared to nested TC_E_IF) */
    TC_E_MATCH,    /* a=target, cases */
    TC_E_LETIN,    /* (deferred) */
    TC_E_SELECT,   /* (deferred) */
    TC_E_NEW,      /* type? = instance type, list = args */
    TC_E_LAMBDA,   /* params, ret(type), body_expr(a)/block, is_cfn */
    TC_E_CHANNEL,  /* type = element type, a = capacity (opt) */
    TC_E_SPAWN,    /* a = fn expr, mode (0/link=1/monitor=2) */
    TC_E_WITH,    /* sender-side message arena builder: a=send member, b=lambda */
    TC_E_WHEN,     /* `when a as x { … }` / `when a as x => expr`: a = the shared handle, b = the body as a
                    * LAMBDA whose single `mut` param is the binder, mode = 1 for the expression form;
                    * c = the checker-built `a.post(b)` / `a.ask(b)` call that codegen lowers */
    TC_E_YIELD,    /* a = value (opt) */
    TC_E_THROW,    /* a */
    TC_E_COROUTINE,/* a = fn expr */
    TC_E_DO,       /* block */
    TC_E_STRCONS,  /* a = expr  (string(expr)) — currently parsed as a call */
    TC_E_ERROR
} tc_expr_kind;

/* cast_op values for TC_E_CAST */
typedef enum { TC_CAST_AS, TC_CAST_AS_QUESTION } tc_cast_op;

/* one arm of a match expression: `pat (if guard)? => body` (patterns are parsed
 * as expressions in this first cut and reinterpreted by the checker). */
typedef struct tc_case { tc_expr *pat; tc_expr **alts; int nalts; tc_expr *guard; tc_expr *body; } tc_case;

struct tc_expr {
    tc_expr_kind kind;
    uint32_t     line, col;
    tc_token_kind op;       /* unary/binary/assign/postop operator */
    tc_cast_op   cast_op;   /* for TC_E_CAST */
    int          paren;     /* parentheses end an enclosing optional chain */
    int          brace_start; /* an `if`/`match` branch value that starts with `{` */
    int          detached;  /* TC_E_WHEN: the result is fresh and comes to the asker as its own copy */
    int          lit_ok;    /* TC_E_INT: its context has taken its range */
    tc_expr     *a, *b, *c;          /* operands (c: if-else branch) */
    tc_case     *cases; int ncases;  /* TC_E_MATCH arms */
    tc_expr    **list; int  nlist;   /* args / elements / tuple members */
    const char **fnames; int *fnamelens; /* named-struct field names (or NULL) */
    signed char *fspread;   /* TC_E_STRUCT: element i was written `...expr` (NULL = no spreads) */
    tc_type     *type;      /* for is / cast / new instance-type / channel elem */
    tc_type    **tlist; int ntlist;  /* generic type args on a call / reference */
    const char  *name; int  namelen; /* ident / member name */
    tc_token     tok;       /* literal token (carries value text + base/suffix) */
    tc_param    *params; int nparams; /* lambda */
    tc_stmt     *block;     /* lambda block body / do block */
    int          is_cfn;    /* lambda / coroutine cfn flag */
    int          shared_init; /* lambda: it wraps the call of a `shared spawn` */
    int          ret_const; /* lambda: `-> const` with no type */
    int          const_mark; /* written after `const`: only a pattern reads this, to refuse it */
    int          mode;      /* spawn mode (0/link=1/monitor=2) */
    void        *sem;       /* checker: memoized semantic type (tc_sem*) */
    const char  *nctor; int nctorlen;   /* MEMBER: checker-stamped narrowed variant ctor (stored `as?` flow typing) */
    int          is_callee;             /* MEMBER: the callee of a call (`recv.m(args)`), set before the callee is typed */
    int          member_base;           /* parser: this expression is the `a` of an `a.b` */
    const struct tc_decl *enum_case;    /* MEMBER: the checker resolved `E.Case`, a case of this enum, through a base that names an enum type */
    tc_decl     *coro_src;              /* CALL: resume of an instance known to come from this cfn: its defaults apply */
    void        *rdecl;                 /* CALL: the overload decl the checker resolved — codegen dispatches the SAME one */
    int          guard_index;           /* CALL: the resolved callee's guarded parameter + 1, 0 without a guard */
    void        *guard_claim;           /* CALL: the type that guard claims for this call (tc_sem*) */
    void        *rmethod;               /* MEMBER: selected method, never a function field; CALL/operators: resolved overload.
                                         * The tc_method pointer preserves checker selection and receiver category in codegen. */
    tc_expr     *rstore;                /* POSTOP / UNARY `++` `--` on `x[i]`: the checker's assignment node for the step's result, `[]=` on it */
    void        *rvar;                  /* IDENT / MEMBER: the module or namespace `let` this name resolved to */
    tc_decl     *rfn;                   /* IDENT / MEMBER: the function this name resolved to */
    struct tc_method *rextern;          /* MEMBER: the extern member this name resolved to */
    tc_decl    **rfns; int nrfns;       /* IDENT: its overload set */
    void        *fn_want;               /* IDENT / MEMBER: the function type its context expects of the value (tc_sem*) */
    tc_expr     *empty_lit;             /* checker: the empty array literal this value takes no type of its own from; its type comes
                                         * from the values it is joined with or from the expected type (spec 3.4.4) */
    tc_vctor    *pat_ctor;              /* pattern: the constructor it names */
    tc_decl     *pat_variant;           /* pattern: the variant of that constructor */
    int          pat_whole;             /* pattern: it matches every value of that constructor */
    void        *pat_type;              /* pattern: the type a type pattern tests (tc_sem*) */
    void       **targs; int ntargs;     /* CALL / BINARY / UNARY / POSTOP / INDEX: the checker's resolved type arguments for the
                                         * callee's OWN generic parameters (free fn, method or operator method), in declaration order; a NULL entry is
                                         * an unbound parameter. Codegen monomorphizes from THIS — never by re-inferring,
                                         * which could disagree with the checker's LUB. */
    void        *flow;                  /* binder: tc_flow_use* — the flow node + reference id at this use (NULL = untrackable) */
    _Atomic signed char writes_local;   /* codegen memo of expr_writes_local: 0 = unknown, 1 = no, 2 = yes */
    void        *end_flow;              /* binder, LAMBDA/DO: the flow node at the fall-through off the block's end */
    int          exhaustive;            /* checker, MATCH: the unguarded arms cover the subject */
    signed char  const_truth;           /* binder or checker: a condition's constant value: 1 true, 2 false, 0 not constant */
    int          rest_done;             /* CALL / INDEX: the checker settled the callee's rest group (rest_k > 0: the arguments
                                         * were regrouped, rest_p fixed ones before the rest_k component arrays; -1: the count did not fit) */
    int          rest_p, rest_k;
    tc_expr     *spread_dropped;        /* CALL: a refused spread argument, taken out of the list; still a read of its names */
    int          rest_comp;             /* ARRAY built by that regrouping: component number (1-based); rest_group holds the rest_k
                                         * component arrays, so codegen evaluates every group's arguments in source order */
    tc_expr    **rest_group;
};

static inline int tc_reverse_marker(const tc_expr *ix) {
    return ix && !ix->paren && ix->kind == TC_E_UNARY && ix->op == TC_TOK_MINUS;
}

static inline int tc_reverse_index(const tc_expr *e) {
    return e && e->nlist == 1 && tc_reverse_marker(e->list[0]);
}

static inline const char *tc_index_operator(const tc_expr *e, int write) {
    if (tc_reverse_index(e)) return write ? "[-]=" : "[-]";
    return write ? "[]=" : "[]";
}

/* TC_E_STRUCT item i is a bare name `x`, short for `x: x`; its fname is the name's own text. */
static inline int tc_struct_item_bare(const tc_expr *e, int i) {
    return e->fnames && e->fnames[i] && e->list[i] && e->list[i]->kind == TC_E_IDENT && e->list[i]->name == e->fnames[i];
}

typedef enum tc_type_kind_ast {
    TC_T_NAME,     /* dotted reference + optional generic args */
    TC_T_ARRAY,    /* of */
    TC_T_NULLABLE, /* of */
    TC_T_TUPLE,    /* list */
    TC_T_UNION,    /* list */
    TC_T_JOIN,     /* list */
    TC_T_FN,       /* list = parameter types, fn_params = metadata, ret, is_cfn */
    TC_T_STRUCT,   /* fields */
    TC_T_VARIANT,  /* ctors */
    TC_T_ENUM,     /* ecases + enc */
    TC_T_INTERFACE,/* supers + methods */
    TC_T_CLASS,    /* supers + attrs + methods */
    TC_T_IMPL,     /* supers + attrs + methods */
    TC_T_OPAQUE,   /* is_ptr */
    TC_T_STRENUM,  /* senum */
    TC_T_GUARD,    /* type guard `name is of` (return-type position only) */
    TC_T_CONST,    /* `const of` */
    TC_T_ERROR
} tc_type_kind_ast;

struct tc_type {
    tc_type_kind_ast kind;
    uint32_t   line, col;
    const char *name; int namelen;   /* TC_T_NAME (covers dotted path) */
    tc_type    *of;                  /* array element / nullable base */
    tc_type   **list; int nlist;     /* tuple/union/join members or fn params */
    tc_type   **gargs; int ngargs;   /* generic args on a NAME */
    tc_type    *ret;                 /* fn return type */
    int         ret_const;           /* fn: `-> const` with no type */
    int         is_cfn;
    int         is_coro;             /* TC_T_FN written `coro(…) -> T`: the instance type */
    int         rest_bad;            /* TC_T_FN written with a `...( … )` group: a function type has none */
    /* type-introducer bodies */
    union {
        tc_field *fields;       /* TC_T_STRUCT; nfields entries */
        tc_param *fn_params;    /* TC_T_FN; nlist entries, types alias list entries */
    };
    int nfields;               /* zero for TC_T_FN */
    int join_operand;          /* written as an operand of `&`: the join checks its `@field` overrides */
    tc_vctor     *ctors;   int nctors;    /* variant */
    tc_enumcase  *ecases;  int necases;   /* enum */
    tc_token_kind enc;                    /* enum encoding: TC_KW_INT/UINT/BYTE or 0; a name after `as` is resolved by the checker */
    tc_type      *enum_as;                /* enum: the type written after `as`, or NULL */
    int           enum_as_state;          /* checker: 0 not resolved yet, 1 one of the three, 2 its name is an error, 3 another type */
    tc_type     **supers;  int nsupers;   /* interface/class/impl super types */
    int           n_impl_supers;          /* trailing `impl X` reuse bundles within nsupers (must resolve to impls) */
    const char  **implb; int *implblens; int nimplb;   /* on an `impl X(a, b)` SUPER entry: the class-field binding names */
    tc_method    *methods; int nmethods;  /* interface/class/impl methods */
    tc_attr      *attrs;   int nattrs;    /* class/impl attributes */
    struct tc_stmt *static_block;         /* class-level `static { … }` init block (first) */
    struct tc_stmt *static_blocks[8]; int n_static_blocks;  /* all static blocks, in source order */
    int static_block_rank[8];                               /* checker: each block's place in the initialization order, plus one */
    int           is_ptr;                 /* opaque<ptr> */
    int           opaque_named;           /* opaque: the whole body of a `type X = opaque…` declaration */
    int           opaque_bad_word;        /* opaque<word> with a word other than `ptr` */
    int returns_new;
    const char  **senum; int *senumlens; int nsenum; /* string-enum cases */
};

/* ---- variable declarations, statements, declarations, module ---------- */

typedef struct tc_vardecl {
    int          is_local, is_const, is_nullable;
    const char  *name; int namelen;
    tc_type     *type;   /* annotation, or NULL */
    tc_expr     *init;   /* initializer, or NULL */
    char         dkind;  /* destructuring: '[' / '{' / '(' ; 0 = single var */
    const char **delems; int *delemlens; int ndelems; /* destructuring binding (target) names */
    const char **dfields; int *dfieldlens;            /* source field names (`{field: bind}`); = delems when not renamed */
    signed char *dnull;                               /* per-element nullable `?` flag */
    uint32_t    *delemlines;                          /* per-element binding source line (for @Type) */
    int          drest;                               /* index of the `...rest` element, or -1 */
    int          dbadspread;                          /* a spread is not last, or there are two */
    int          init_rank;                           /* global: its place in the initialization order */
    /* A global destructuring holds one tc_vardecl per bound name: each is its own global. */
    struct tc_vardecl *dvars;                         /* per element; a `_` has no name */
    struct tc_vardecl *dsource;                       /* element: the destructuring declaration */
    void        *dsem;                                /* element: checker type (tc_sem*) */
    int          dtyped;                              /* the elements' types are known */
    void        *init_flow;                           /* binder: the flow node just before the initializer runs */
    int          reassigned;                          /* binder: some assignment targets this binding */
} tc_vardecl;

struct tc_param {
    int flows;
    int          is_mut;
    int          rest;   /* a component of the declaration's `...( … )` group: `type` is the component type's array */
    const char  *name; int namelen;
    tc_type     *type;   /* may be NULL (inferred lambda param) */
    tc_expr     *def;    /* default value, or NULL */
    void        *sem;    /* Checker type for inferred lambda parameters or static method parameters.
                         * Static signatures retain declaration-scope names before generic substitution. */
};

typedef struct tc_generic {
    const char  *name; int namelen;
    tc_type     *constraint; /* may be NULL */
} tc_generic;

/* an operator constraint `<expr> -> result` in a `<… || -T -> R>` generic list:
 * the result param's type is whatever applying `expr` to the (bound) params yields */
typedef struct tc_opcon {
    tc_expr     *expr;       /* the operator expression (`-T`, `(A > B)`, `T + T`, …) */
    const char  *result; int resultlen;
} tc_opcon;

typedef enum {
    TC_S_BLOCK, TC_S_LET, TC_S_RETURN, TC_S_EXPR, TC_S_IF, TC_S_WHILE,
    TC_S_BREAK, TC_S_CONTINUE, TC_S_FOR, TC_S_FOREACH, TC_S_MATCH, TC_S_DOWHILE,
    TC_S_FNDECL, TC_S_SELECT,
    TC_S_ERROR
} tc_stmt_kind;

/* one arm of a match statement: `pat (if guard)? (=> expr | block)` */
typedef struct tc_scase {
    tc_expr *pat; tc_expr *guard;
    tc_expr **alts; int nalts;        /* the patterns after `pat`: `p1, p2, p3 { … }` */
    tc_expr *body_expr; tc_stmt *body_block;
} tc_scase;

struct tc_stmt {
    tc_stmt_kind kind;
    uint32_t     line, col;
    tc_stmt    **stmts; int nstmts;   /* BLOCK */
    tc_vardecl  *vars;  int nvars;    /* LET */
    tc_expr     *expr;                /* RETURN (opt) / EXPR */
    tc_expr     *cond;                /* IF / WHILE / DOWHILE / FOR cond / MATCH target */
    tc_stmt     *then_s;              /* IF/WHILE/FOR/FOREACH/DOWHILE body (block) */
    tc_stmt     *else_s;              /* IF else (block or if) */
    tc_stmt     *init;                /* FOR init */
    tc_expr     *update;              /* FOR update */
    const char  *var1; int var1len; uint32_t var1line;   /* FOREACH value var */
    tc_type     *var1type;           /* FOREACH explicit value-var type annotation (`foreach x : T in …`) */
    const char  *var2; int var2len; uint32_t var2line;   /* FOREACH index var (optional) */
    tc_expr     *iter, *iter_end, *iter_step; /* FOREACH collection / range */
    const char **tnames; int *tlens; int ntnames;   /* FOREACH `(a, b) in co(args)`: the tuple bindings */
    void        *coro_inst;           /* FOREACH over `co(args)`: the instance's type (stamped by the checker) */
    int          is_range;            /* FOREACH range form */
    int          direct_iter;
    union {
        void    *range_sem;
        void    *iterator_sem;
    };
    tc_scase    *scases; int nscases; /* MATCH arms */
    int          exhaustive;          /* MATCH: the checker found its arms cover the subject */
    tc_decl     *fndecl;              /* FNDECL: nested function declaration */
    void        *flow;                /* binder: the flow node on entry to this statement */
    void        *end_flow;            /* binder, WHILE/DOWHILE/FOR: the flow node after the loop */
};

/* type-introducer member bodies (defined here so they can use tc_param etc.) */
struct tc_field { const char *name; int namelen; tc_type *type; int is_override; uint32_t line, col; };
struct tc_vctor { const char *name; int namelen; tc_field *params; int nparams; tc_expr *default_at; /* the first payload default written: rejected by the checker */ };
struct tc_enumcase { const char *name; int namelen; tc_expr *value; uint32_t line, col; };

/* The value of an enum case (spec 3.1.13): its literal, or one more than the case before it, the
 * first case being 0. Negative values keep their sign and a magnitude, so a uint case above
 * INT64_MAX is exact. `overflow` marks a case whose value left the 64-bit range. */
typedef struct tc_enum_value { int negative, overflow; uint64_t magnitude; } tc_enum_value;
void tc_enum_values(const tc_type *et, tc_enum_value *out);
/* -1 when `a` is below `b`, 0 when equal, 1 when above. */
int  tc_enum_value_compare(tc_enum_value a, tc_enum_value b);
/* The enum's stored values are signed: declared `as int`, or no backing declared and a negative case. */
int  tc_enum_signed(const tc_type *et);
struct tc_attr {
    uint32_t line, col;       /* the attribute's name */
    int is_local, is_static, is_const;
    const char *name; int namelen;
    tc_type *type; tc_expr *init;
    int init_rank;            /* static: its place in the initialization order */
    void *sem_type;           /* checker: the type inferred from `init` when there is no annotation */
    int inferring, type_cycle; /* checker: the inference is running; it met a read of this attribute */
};
struct tc_method {
    int flows_self;
    tc_decl *lexical_owner; /* declaration provenance, set before body checking */
    uint32_t line, col;
    int is_pure, is_static, is_override, is_local;
    int ret_const;                   /* `-> const` with no type */
    int ret_recursive;               /* checker: the inference walk met a call of this method */
    int is_cfn;                      /* declared with `cfn`: refused by the checker, a method is never a coroutine function */
    int rest_bad;                    /* the parameter list's rest group is empty (1) or not the only one (2) */
    int is_property;                 /* `name: type` member in a builtin prototype (no call parens) */
    const char *name; int namelen;   /* primary name */
    /* `fn get | [](…)` declares ONE method under SEVERAL names — the extra ones live here. They
     * were parsed and discarded, so the method existed only as `get`: calling `a[0]` still worked
     * (indexing falls back to `get`), but the class did not SATISFY an interface requiring `[]`,
     * which the reference accepts. Every "does this decl carry method X" question must consult
     * these as well as `name`. */
    struct { const char *name; int namelen; } *alts; int nalts;
    tc_generic *generics; int ngenerics;
    tc_opcon   *opcons; int nopcons;            /* `<U || (U + U) -> U>` operator constraints of the method's own generics */
    tc_param   *params;   int nparams;
    tc_type    *ret;
    tc_expr    *body_expr; tc_stmt *body_block; /* class/impl bodies; NULL for interface */
    tc_expr    *ret_empty;                      /* checker: the inferred result is an untyped empty array literal, this one */
    void       *sem_ret; int inferring;         /* Checker: inferred result or resolved explicit static result.
                                                 * inferring guards recursive result inference. */
    int         body_stale;                     /* checker: this body is being checked again (tc_check.c) */
    void       *exit_flow;                      /* binder: the flow node where every exit merges
                                                 * (tc_flow*). Nothing in the AST points at it, so
                                                 * it is the only way to ask "what is true at the
                                                 * end of this body" — used by definite assignment. */
    void       *end_flow;                       /* binder: the flow node at the fall-through off the body's end */
    /* binder: reference id per owning-type attribute, for fields the body never mentions
     * (those get no id lazily, and "never mentioned" is the case worth reporting). */
    struct tc_fieldref *field_refs; int nfield_refs;
    int32_t     this_ref;                       /* binder, `init`: see fbuild.this_ref */
};

typedef enum {
    TC_D_FN, TC_D_TYPE, TC_D_LET, TC_D_IMPORT,
    TC_D_NAMESPACE, TC_D_EXTERN, TC_D_PROTOTYPE, TC_D_ERROR
} tc_decl_kind;

/* One name of a `from m import a, ns.b as c` list: `path` is the whole dotted item, `name` its last
 * segment, `alias` the `as` name when written. */
typedef struct tc_import_item {
    const char *path; int pathlen;
    const char *name; int namelen;
    const char *alias; int aliaslen;
    _Atomic int used;               /* checker: a name resolved through this item */
} tc_import_item;

struct tc_decl {
    tc_decl_kind kind;
    uint32_t     line, col;
    int          is_local;
    int          ret_const;     /* FN: `-> const` with a body: the inferred result, deep const */
    int          ret_recursive; /* FN: the inference walk met a call of this function */
    struct tc_nested_home *nested_home;
    int          is_nested;  /* FN declared as a statement inside a body (TC_S_FNDECL): codegen lifts it where it is declared */
    int          body_stale; /* FN: this body is being checked again (tc_check.c) */
    const char  *src_path;   /* originating module file (multi-file builds; NULL = the root file) */
    int          std_mark;   /* tc_std_mark: this top-level declaration belongs to the standard library module the program
                              * loader resolved; a user declaration of the same name never carries it */
    tc_decl     *parent_ns;  /* the enclosing namespace of ANY namespace member (fn, let, nested namespace, and a TYPE /
                              * PROTOTYPE hoisted out to module level): program names are dotted paths (`Outer.Inner.f`,
                              * `Counter.Tally`) and bodies resolve unqualified names through this chain (the HOME scope) */
    int          basenamelen;/* TYPE hoisted out of a namespace: `name` is the dotted path (`Counter.Tally`); its last segment is
                              * name + namelen - basenamelen (0 = the whole name; see tc_decl_basename) */
    /* FN */
    int          is_cfn;
    int          rest_bad;     /* the parameter list's rest group is empty (1) or not the only one (2) */
    const char  *name; int namelen;
    tc_generic  *generics; int ngenerics;
    tc_param    *params;   int nparams;
    tc_type     *ret;          /* may be NULL */
    tc_expr     *body_expr;    /* `= expr`, or NULL */
    tc_stmt     *body_block;   /* `{ … }`, or NULL */
    /* TYPE */
    tc_type     *aliased;
    int          type_cyclic;  /* TYPE: the recursion pre-check refused it (alias cycle or no finite value); it lowers to the error type */
    /* LET */
    tc_vardecl  *vars; int nvars;
    /* IMPORT */
    const char  *import_path; int import_pathlen;
    const char  *import_src;   /* the imported module's interned src_path (set by the program loader; NULL if unresolved) */
    int          import_failed; /* the loader reported this import (unresolved, or TCE01010) and loaded nothing for it */
    uint8_t      import_refused;   /* an import that is itself an error (misplaced, duplicate): not also unused */
    int          import_all;
    int          import_implicit;   /* added by the parser (`shared` / `when` load std.concurrent.shared), not written */
    _Atomic int  import_all_used;   /* checker: some name of a `*` import resolved through it */
    struct tc_import_item *imports; int nimports;   /* imported names (+ `as` aliases) */
    /* NAMESPACE */
    tc_decl    **subdecls; int nsubdecls;
    /* PROTOTYPE: methods attached to a named type via a separate `prototype T { … }` block */
    tc_method   *methods; int nmethods;
    /* FN: operator constraints from a `<… || -T -> R>` generic list */
    tc_opcon    *opcons; int nopcons;
    void *end_flow;                 /* binder, FN: the flow node at the fall-through off the body's end */
    /* checker: memoized inferred return type (tc_sem*), for FN with no annotation */
    void        *sem_ret;
    tc_expr     *ret_empty;    /* checker, FN: the inferred result is an untyped empty array literal, this one */
    /* FN: position among same-name decls (set by codegen naming; -1 = single).
     * ATOMIC because it is a lazy memo on a SHARED decl, and codegen lowers one
     * job per decl on many threads — several can reach an un-memoized fn at once.
     * The value is derived from immutable AST, so every racer computes the same
     * thing and relaxed ordering is enough: this buys atomicity (no UB, no TSan
     * report), not synchronisation. */
    _Atomic int  fn_overload_ord;
    const char  *ir_name; int ir_namelen;
    int          dup_reported;            /* FN: duplicate-overload already diagnosed (TCE05001 dedup) */
    /* FN, generic: the calls its body makes to generic free functions, with the type arguments
     * the checker inferred, written over this function's own parameters (tc_gcall, tc_chk.h);
     * the expanding-instantiation pass walks them (check_expanding_chains) */
    void        *gcalls; int ngcalls, gcalls_cap;
    struct tc_decl *gcalls_next;
    const struct tc_sem_iface *common_origin; /* synthesized interface source pair; lexical ownership stays separate */
};

/* A declaration's own (unqualified) name — for a type hoisted out of a namespace the last segment
 * of its dotted path. */
const char *tc_decl_basename(const tc_decl *d, int *len);

/* THE dotted program name of `name` declared inside namespace `ns` (any depth): "Outer.Inner.name".
 * Used by the parser when hoisting namespace types and by codegen when naming namespace functions
 * and globals, so both spell the path identically. Arena-allocated, NUL-terminated. */
const char *tc_decl_dotted_name(tc_arena *a, const tc_decl *ns, const char *name, int len, int *outlen);

/* The direct member of namespace `ns` named `name` — a nested namespace, a hoisted type (by its base
 * name), a fn, a prototype, or a `let` variable (the LET decl, with *var = the variable) — or NULL. */
tc_decl *tc_namespace_child(const tc_decl *ns, const char *name, int len, tc_vardecl **var);

/* What the compiler relies on a standard library declaration for. The program loader sets the mark on
 * the declarations of the modules it resolved under the standard library root. */
typedef enum tc_std_mark {
    TC_STD_NONE = 0,
    TC_STD_SHARED,         /* `Shared<T>` of std.concurrent.shared: the type `shared<T>` names */
    TC_STD_SHARED_SPAWN,   /* `__sharedSpawn` of std.concurrent.shared: what `shared spawn` calls */
    TC_STD_CHAN_STATUS,    /* `ChannelStatus` of std.concurrent.primitives */
    TC_STD_PROC_STATUS     /* `ProcessStatus` of std.concurrent.primitives */
} tc_std_mark;

/* The names the parser gives `shared<T>` and `shared spawn`. A use is recognised by the address of
 * these arrays, which no name read from a source file has, and resolves only to the marked declaration. */
extern const char tc_kw_shared_type[];
extern const char tc_kw_shared_spawn[];

typedef struct tc_module {
    tc_decl **decls; int ndecls;
    tc_type **opaques; int nopaques;   /* every `opaque` type written in the module, for the checker */
    struct tc_diag *diags; int ndiags, diag_cap;   /* diagnostics from lexing, parsing and loading */
    const char *std_shared_src;          /* the src_path of the stdlib module std.concurrent.shared, when the program loads it */
    struct tc_decl *std_chan_status, *std_proc_status;   /* the status enums of std.concurrent.primitives, when the program loads it */
} tc_module;

/* Value of a TC_E_INT literal, as a 64-bit BIT PATTERN. Unsigned across the whole u64
 * range (strtoll saturates at INT64_MAX) and handles `0b`/`0o`. */
uint64_t tc_int_literal(const char *text);
int tc_int_literal_value(const char *text, uint64_t *out);
double tc_float_literal(const char *text, uint32_t len);

/* Pretty-print AST nodes as S-expressions (for debugging). */
void tc_expr_print(const tc_expr *e, int indent);
void tc_type_print(const tc_type *t);
void tc_stmt_print(const tc_stmt *s, int indent);
void tc_decl_print(const tc_decl *d, int indent);
void tc_module_print(const tc_module *m);

#endif /* TC_AST_H */
