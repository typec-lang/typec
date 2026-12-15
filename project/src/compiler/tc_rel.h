/**
 * tc_rel.h - Type compatibility relations on interned semantic types.
 *
 *   - tc_sem_assignable(from, to): ordered first-match assignability. Two numeric
 *     types never convert implicitly, at any depth; an unsuffixed literal adapts in
 *     the checker (assignable_by_shape), not here.
 *   - tc_sem_common(a, b): least-upper-bound — never drops out, null factors to
 *     `T?`, distinct numerics have none, no value-union (error otherwise).
 * Pure functions over tc_sem; the ctx is only used to build result types
 * (nullable wrappers, the error sentinel) in commonType.
 */

#ifndef TC_REL_H
#define TC_REL_H

#include "tc_sem.h"

int     tc_sem_assignable(tc_sem_ctx *c, tc_sem *from, tc_sem *to);

/* Optional proof for qualified class/interface-to-interface fits; NULL keeps the relation pure. */
typedef int (*tc_nominal_fit_fn)(void *user, tc_sem *from, tc_sem *to);
int     tc_sem_conversion_free(tc_sem_ctx *c, tc_sem *from, tc_sem *to,
                               tc_nominal_fit_fn nominal_fit, void *user);

typedef enum {
    TC_REL_IDENTITY,
    TC_REL_CONVERSION_FREE,
    TC_REL_GUARD_CLAIM
} tc_relation_proof_kind;
typedef int (*tc_symbolic_fit_fn)(void *user, tc_sem *from, tc_sem *to,
                                  tc_relation_proof_kind kind);
typedef struct {
    tc_nominal_fit_fn nominal;
    tc_symbolic_fit_fn symbolic;
    void *user;
} tc_relation_proof;

/* Strict proof: unequal symbolic states require evidence; NULL keeps symbols rigid.
 * Existing inference relations retain their separate deferred-symbol behavior. */
int     tc_sem_prove(tc_sem_ctx *c, tc_sem *from, tc_sem *to,
                     tc_relation_proof_kind kind, const tc_relation_proof *proof);
tc_sem *tc_sem_common(tc_sem_ctx *c, tc_sem *a, tc_sem *b);
/* Common nonempty ordered prefix of resolved structs; preserves deep const qualification.
 * Unresolved/non-struct inputs and an empty prefix produce the error type. */
tc_sem *tc_sem_struct_common_prefix(tc_sem_ctx *c, tc_sem *a, tc_sem *b);
int     tc_sem_contains_named(tc_sem *t);   /* an unbound generic `T` anywhere inside (`T`, `T[]`, `fn(T)`, `Box<T>`) */
/* Two enum declarations are one type: the same backing choice and the same cases, in order, with the same values (spec 3.2). */
int     tc_enum_decls_identical(const struct tc_decl *a, const struct tc_decl *b);
/* Static rejection reason for a resolved channel payload, through nullable wrappers; callers diagnose.
 * NULL means no known rejection, not proof of validity for NULL/error/unresolved semantic types. */
const char *tc_sem_channel_message_error(const tc_sem *type);

/* ---- explanation chains -------------------------------------------------
 * Why a relation failed, as a nested chain: "field 'origin': …" → "array element: …"
 * → "byte is not assignable to int inside a container". A deep structural mismatch used
 * to collapse into one flat sentence naming only the outermost pair.
 *
 * This is DELIBERATELY separate from `tc_sem_assignable`, which stays a pure yes/no with
 * no output parameter on the hot path. The chain is built only when a diagnostic is
 * actually being emitted — the same split typescript-go's relater makes, where an
 * ErrorChain is constructed only in reporting mode.
 *
 * Writes a NUL-terminated, newline-separated chain into `buf` and returns the number of
 * frames written (0 when the types are in fact assignable, so there is nothing to say).
 * Never truncates in silence: on hitting the frame limit the last line says so. */
#define TC_EXPLAIN_MAX_FRAMES 8
int tc_sem_explain(tc_sem_ctx *c, tc_sem *from, tc_sem *to, char *buf, size_t cap);

#endif /* TC_REL_H */
