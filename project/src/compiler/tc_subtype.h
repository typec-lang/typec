/**
 * tc_subtype.h - Declaration-level structural subtyping + generic unification.
 *
 * These operate purely over semantic types, declarations, and a scope — they do
 * NOT type expressions, so they live apart from the demand-driven checker:
 *   - interface satisfaction (`tc_satisfies_iface`) and declared inheritance
 *     (`tc_nominal_implements`) — Type-C interfaces are structural;
 *   - generic call-site inference: `tc_unify` binds type-param placeholders from
 *     argument types, `tc_subst` substitutes the bindings back into a type.
 */

#ifndef TC_SUBTYPE_H
#define TC_SUBTYPE_H

#include "tc_lenient.h"
#include "tc_ast.h"
#include "tc_resolve.h"
#include "tc_sem.h"
#include "tc_rel.h"   /* tc_sem_assignable — covariant RETURN positions in interface satisfaction */

/* ---- generic call-site inference -------------------------------------- */

typedef struct { const char *name; int len; tc_sem *type; } tc_gbind;

/* Unify a (possibly generic) parameter type against a concrete argument type,
 * binding any generic-name placeholders (TCS_NAMED) encountered. */
void    tc_unify(tc_sem *param, tc_sem *arg, tc_gbind *binds, int nbinds);
/* Second pass for what tc_unify left OPEN: also binds a parameter to a NAMED argument — the
 * ENCLOSING body's own generic (`fn outer<U>(ys: U[]) { inner(ys) }` binds inner.T := U). The
 * call's result then reads `U`, which resolves per instantiation, instead of leaking the callee's
 * parameter NAME `T` — which the enclosing substitution could capture (a Box<T=int> body typed
 * `inner(ys)` as int and cast an f64 result). Kept separate so ctor/variant inference is untouched. */
void    tc_unify_symbolic(tc_sem *param, tc_sem *arg, tc_gbind *binds, int nbinds);

/* Substitute bound generic names within a type. */
tc_sem *tc_subst(tc_sem_ctx *c, tc_sem *t, tc_gbind *binds, int nbinds);

/* ---- declaration-level structural subtyping --------------------------- */

/* Does `from`'s decl implement/extend the nominal `to` via declared supers? */
int     tc_nominal_implements(tc_sem_ctx *c, tc_scope *scope, tc_decl *from, tc_sem *to);
/* Overload choice: plain assignability, or a class value for an interface parameter it implements. */
int     ovl_arg_fits(tc_sem_ctx *c, tc_scope *scope, tc_sem *a, tc_sem *p);

/* Does `from` (a class/interface) structurally satisfy the interface `iface`
 * (every required method present with a compatible signature, transitively)? */
int     tc_satisfies_iface(tc_sem_ctx *c, tc_scope *scope, tc_decl *from, tc_decl *iface);
/* Strict variant for a *direct* interface assignment (`let a: I = classInst`): rejects a
 * class that only satisfies `I` via Self-binding (its methods take its own type, not `I`). */
/* Bindings for `d`'s generic parameters from a nominal instantiation's argument vector. */
int     tc_binds_of(tc_decl *d, tc_sem *inst, tc_gbind *out, int max);

/* The same, into a vector that GROWS.
 *
 * The fixed `tc_gbind[8]` this replaces silently dropped every parameter past the eighth. Those
 * reached `sig_compatible` as unsubstituted TCS_NAMED, hit its "matches anything" wildcard, and a
 * class whose NINTH type argument was wrong satisfied the interface anyway — accepted here,
 * SIGSEGV at runtime, rejected by the reference. A silent cap, one level down.
 * A bounded buffer either grows or reports. This one grows.
 *
 * Call `tc_binds_free` when done; it is a no-op unless the inline capacity was exceeded. */
typedef struct { tc_gbind inl[16]; tc_gbind *p; int n; } tc_binds;
void    tc_binds_of_v(tc_binds *b, tc_decl *d, tc_sem *inst);
void    tc_binds_free(tc_binds *b);

/* Does a method answer to `name` — its primary name, or any `fn a | b` alias? */
int     tc_method_answers_to(const tc_method *m, const char *name, int len);
/* Do two declarations share ANY name? One method under several names is still one method. */
int     tc_method_names_overlap(const tc_method *a, const tc_method *b);
/* Does `cm` answer to EVERY name of `im`? An interface's `fn a | b` is satisfied only by one method declaring both. */
int     tc_method_names_cover(const tc_method *cm, const tc_method *im);
int     tc_method_permissions_fit(const tc_method *cm, const tc_method *im);

/* Instantiated satisfaction: "is a `from<fb…>` an `iface<ib…>`?" — substitutes BOTH sides'
 * generic arguments before comparing method signatures, which is what an assignment asks.
 * The decl-only entry points answer the weaker "could some instantiation satisfy it?". */
int     tc_satisfies_iface_inst(tc_sem_ctx *c, tc_scope *scope,
                                tc_decl *from, tc_gbind *fb, int nfb,
                                tc_decl *iface, tc_gbind *ib, int nib, int strict);

/* Scoped symbolic proofs reuse the active nominal proof and its guarded method progress. */
typedef struct {
    tc_relation_proof relation;
    int method_depth;
} tc_subtype_proof_bridge;

/* Resolve owner names and bind Self to self_binding; owner/host substitution follows atomically. */
typedef struct {
    tc_sem *(*method)(void *user, tc_decl *owner, tc_sem *self_binding, tc_method *method);
    tc_sem *(*type)(void *user, tc_decl *owner, tc_sem *self_binding, tc_type *type);
    /* Discharge deferred symbolic obligations; absence does not prove unequal symbols fit. */
    int (*proof)(void *user, tc_sem *from, tc_sem *to, tc_relation_proof_kind kind,
                 const tc_subtype_proof_bridge *bridge);
    void *user;
} tc_subtype_source;

int     tc_satisfies_iface_inst_scoped(tc_sem_ctx *c, tc_scope *scope,
                                       tc_decl *from, tc_gbind *fb, int nfb,
                                       tc_decl *iface, tc_gbind *ib, int nib, int strict,
                                       const tc_subtype_source *source);
int     tc_satisfies_iface_body_inst_scoped(tc_sem_ctx *c, tc_scope *scope,
                                           tc_decl *from, tc_gbind *fb, int nfb,
                                           tc_type *body, tc_gbind *ib, int nib,
                                           const tc_subtype_source *source);
int     tc_satisfies_iface_body_scoped(tc_sem_ctx *c, tc_scope *scope,
                                       tc_decl *from, tc_type *iface_body,
                                       const tc_subtype_source *source);

int     tc_satisfies_iface_strict(tc_sem_ctx *c, tc_scope *scope, tc_decl *from, tc_decl *iface);

/* Same, against an anonymous interface *body* (e.g. an inline generic constraint
 * `T: interface { … }`). No Self-binding (no owning decl). */
int     tc_satisfies_iface_body(tc_sem_ctx *c, tc_scope *scope, tc_decl *from, tc_type *iface_body);

/* Is `d` a string-enum type declaration? */
int     tc_is_strenum_decl(tc_decl *d);

#endif /* TC_SUBTYPE_H */
