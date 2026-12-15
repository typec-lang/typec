/**
 * tc_resolve.h - Lexical scopes, symbol tables, and name resolution.
 *
 * Builds a module's top-level symbol table (types, functions with overload sets,
 * variables, namespaces) and resolves type-name references against it, honoring
 * generic parameters via nested scopes. This is the pass that lets `TC_T_NAME`
 * bind to a declaration — the precondition for nominal sem types and the checker.
 */

#ifndef TC_RESOLVE_H
#define TC_RESOLVE_H

#include "tc_arena.h"
#include "tc_ast.h"

typedef enum {
    TC_SYM_TYPE, TC_SYM_FN, TC_SYM_VAR, TC_SYM_PARAM,
    TC_SYM_GENERIC, TC_SYM_NAMESPACE, TC_SYM_IMPORT
} tc_sym_kind;

typedef struct tc_sym {
    tc_sym_kind kind;
    const char *name; int namelen;
    tc_decl    *decl;                        /* defining decl, or NULL */
    const char *home;                        /* the file this binding belongs to: the decl's src_path, or for an
                                              * `import X as Y` alias the IMPORTING file — an import is not re-exported */
    int         is_alias;                    /* an `import X as Y` binding: owned by `home`, never merged into */
    struct tc_import_item *import_item;      /* the import item an alias binding came from */
    int         is_local;                    /* a global variable's own `local` (a destructured one has no `var`) */
    tc_vardecl *var;                         /* TC_SYM_VAR at module level: the `let` variable this symbol binds — set for the
                                              * plain global AND for an `import X as Y` alias, so both type through one path */
    int         binding;                     /* checker: this global's initializer is being typed (cycle detection) */
    tc_decl   **overloads; int noverloads;   /* TC_SYM_FN: the overload set */
    void       *type;                        /* tc_sem*, current (possibly flow-narrowed) type */
    void       *decl_type;                   /* tc_sem*, the un-narrowed declared type (for assignment) */
    void       *unbound_type;                /* tc_sem*, a `let const` local: its type without the binding's read-only access */
    const void *flow_origin;                 /* exact local tc_vardecl/tc_param identity; NULL for other bindings */
    int         fixed;                       /* the binding cannot be reassigned (`let const`, an unmarked parameter) */
    struct tc_decl *coro_src;                /* a name bound once to `coro f`: the cfn f, whose defaults its resumes use */
    int         const_truthy;                /* const with a folded literal init: 0=unknown, 1=truthy, 2=falsy */
    int         is_iter;                     /* a `foreach` iterator variable — immutable (TCE192) */
    /* Move state and flow-narrowing state used to live here, mutated forward as the
     * checker walked. Both are now derived on demand from the binder's flow graph
     * (tc_dataflow.c), so `type` below is the DECLARED type and never changes. */
    const char *const_ctor;  int const_ctorlen;    /* `let const c = V.Ctor(…)` — tag known forever (TCW09800 only;
                                                    * deliberately NOT wired into narrowed member access) */
    const void *result_op;                   /* tc_expr*: the await/tryAwait/recv/tryRecv whose T slot this
                                              * binding holds until it is reassigned */
    const void *await_all;
} tc_sym;

typedef struct tc_scope_binding { const char *name; struct tc_scope *scope; int idx; } tc_scope_binding;

typedef struct tc_scope {
    struct tc_scope *parent;
    tc_arena        *arena;
    const tc_decl   *namespace_decl; /* populated lexical namespace only; locals/formals leave NULL */
    tc_sym          *syms; int nsyms, cap;
    int              fn_boundary;   /* a function/lambda param scope — crossing it = a capture */
    tc_scope_binding *bindings; int nbindings, bindingcap;   /* fn_boundary: the locals under it (tc_scope_find_binding) */
    int              arena_body;
    int              when_body;     /* the param scope of a `when` body: a capture crossing it must be sendable (TCE34012),
                                     * and nothing below it may wait (TCE34014) */
    int              spawn_body;    /* the param scope of a spawned lambda: its own process, which may wait */
} tc_scope;

tc_scope *tc_scope_new(tc_arena *a, tc_scope *parent);
tc_sym   *tc_scope_add(tc_scope *s, tc_sym_kind k, const char *name, int len, tc_decl *decl);
tc_sym   *tc_scope_lookup(tc_scope *s, const char *name, int len);        /* walks parents */
tc_sym   *tc_scope_lookup_local(tc_scope *s, const char *name, int len);
tc_sym   *tc_scope_lookup_decl_kind(tc_scope *s, const char *name, int len, int decl_kind);
/* The variable or parameter declared at `name` (the declaring occurrence's own text pointer) under a
 * fn_boundary scope around `s`, even when its block is closed. NULL when there is none. */
tc_sym   *tc_scope_find_binding(tc_scope *s, const char *name);
/* THE "current file" of name resolution (thread-local). Multi-file builds merge every file's
 * declarations into one module scope, so a name may be bound more than once; while code from file
 * `src` is being checked or lowered, a same-named symbol declared IN `src` wins, else the one `src`
 * IMPORTS the name from (`m` supplies the import decls), else the first non-`local` binding. `src`
 * is a plain equality key: decls carry the loader's interned path (one pointer per module), and
 * NULL matches decl-less symbols (params, generics, builtins) and modules not loaded through the
 * program loader (`typec parse`, harnesses). Set at every unit of work (a check job, a codegen job)
 * and restored after; read back with tc_scope_cur_src() (diagnostics attribute to it). */
void        tc_scope_prefer_src(const char *src, const tc_module *m);
/* Is this symbol private to its module? An overload set is, only when every overload is. */
int tc_sym_is_local(const tc_sym *y);
int tc_sym_in_reach(const tc_sym *y);
/* Is namespace `ns`'s `local` member (the variable `var` of a `let`) out of reach of the file being resolved? */
int tc_ns_member_hidden(const tc_decl *ns, const tc_decl *member, const tc_vardecl *var);
const char *tc_scope_cur_src(void);
const tc_module *tc_scope_cur_module(void);

/* Reuse only a proven lexical namespace from hint; otherwise bind its home in scratch.
 * The module-level home returns global unchanged and allocates nothing. */
tc_scope *tc_scope_decl_home(tc_arena *scratch, tc_scope *global, tc_scope *hint, const tc_decl *decl);

int tc_is_builtin_type(const char *name, int len);   /* a type name every module knows */

/* Build the module's top-level scope (types/fns/lets/namespaces). */
tc_scope *tc_resolve_module(tc_arena *a, const tc_module *m);

/* The nested namespace a dotted import item (`graphics.shapes`) names in the module whose file is
 * `from` (NULL: any file). NULL when a segment is not an exported namespace; `stop` then names the
 * segment that failed. */
tc_decl *tc_import_path_namespace(const tc_module *m, const char *from, const tc_import_item *it, const char **stop, int *stoplen);

/* Walk every type reference; report unresolved names to stderr. Returns count. */
int tc_resolve_check(tc_scope *scope, const tc_module *m, const char *path);

void tc_scope_print(const tc_scope *s);

#endif /* TC_RESOLVE_H */
