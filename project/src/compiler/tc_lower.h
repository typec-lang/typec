/**
 * tc_lower.h - Lower an AST type expression (tc_type, syntax) to an interned
 * semantic type (tc_sem). Structural types lower fully; named types resolve
 * through a scope (when given) to nominal-by-identity or structural bodies.
 */

#ifndef TC_LOWER_H
#define TC_LOWER_H

#include "tc_ast.h"
#include "tc_sem.h"
#include "tc_resolve.h"

/* Lower without resolution: names that aren't primitives become TCS_NAMED. */
tc_sem *tc_lower_type(tc_sem_ctx *c, const tc_type *ast);

/* Lower resolving names through `scope`: class/variant/enum/interface/opaque →
 * a TCS_NOMINAL (by decl identity, contents never traversed); struct & pure
 * aliases → their structural body; recursion terminates via a nominal back-edge. */
tc_sem *tc_lower_type_scoped(tc_sem_ctx *c, tc_scope *scope, const tc_type *ast);

/* The fields of a struct instance (`Box<int>`, or a recursive back-edge to a struct) as a plain
 * struct type, one level deep, its arguments put in. NULL when `t` is not one, or when no checker
 * has given the context a scope to read the declaration in. */
tc_sem *tc_lower_struct_instance(tc_sem_ctx *c, tc_sem *t);
tc_sem *tc_lower_variant_payload(tc_sem_ctx *c, tc_sem *t, const tc_field *field);
/* A method header of the declaration behind the instance `t` as a callable, the instance's arguments put
 * in and `Self` the instance; super `i` of that declaration the same way. NULL when `t` is not an
 * instance the context can read. */
tc_sem *tc_lower_method_signature(tc_sem_ctx *c, tc_sem *t, const tc_method *m);
tc_sem *tc_lower_method_signature_as(tc_sem_ctx *c, tc_sem *t, const tc_method *m, tc_sem *as);   /* `Self` stands for `as` */
tc_sem *tc_lower_super_instance(tc_sem_ctx *c, tc_sem *t, int i);

/* Two string-literal types name one set of strings, in any order, repeats counted once (spec 3.1.14). */
int tc_same_strenum_set(const tc_type *a, const tc_type *b);

/* Build a callable from resolved types and borrowed syntax; guard claims resolve in scope.
 * params may be NULL for unmarked signatures; an unresolved guard parameter yields TCS_ERROR. */
tc_sem *tc_lower_function_scoped(tc_sem_ctx *c, tc_scope *scope,
                               const tc_param *params, tc_sem **param_types, int nparams,
                               const tc_type *result_ast, tc_sem *result, int is_cfn);

#endif /* TC_LOWER_H */
