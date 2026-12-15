/**
 * tc_flow.h - Control-flow graph for flow-sensitive analyses.
 *
 * Built once per function body by a purely syntactic pass that runs after parsing
 * and before type checking, then treated as IMMUTABLE. Narrowing and move analysis
 * are backward queries over this graph rather than forward mutation of symbol state,
 * so nothing can leak past a branch and nothing needs unwinding.
 *
 * The construction contract is ported from typescript-go's binder. Two invariants are
 * DISCIPLINE, not something a consumer validates — breaking either fails silently:
 *
 *   1. A loop label's FIRST antecedent is the non-looping entry edge. It is wired
 *      before the condition and body are bound. Loop-label queries terminate only
 *      because of this.
 *   2. Condition nodes exist only for narrowing expressions (tc_flow_is_narrowing).
 *      Creating them unconditionally makes the graph enormous for no benefit.
 *
 * Because the graph is immutable and shared, parallel body checking reads it with
 * no locking at all.
 */

#ifndef TC_FLOW_H
#define TC_FLOW_H

#include <stdint.h>

#include "tc_arena.h"
#include "tc_ast.h"

typedef struct tc_flow tc_flow;

enum {
    TC_FLOW_UNREACHABLE   = 1u << 0,
    TC_FLOW_START         = 1u << 1,   /* function entry */
    TC_FLOW_BRANCH_LABEL  = 1u << 2,
    TC_FLOW_LOOP_LABEL    = 1u << 3,
    TC_FLOW_ASSIGN        = 1u << 4,   /* a reference was written */
    TC_FLOW_TRUE_COND     = 1u << 5,
    TC_FLOW_FALSE_COND    = 1u << 6,
    TC_FLOW_REFERENCED    = 1u << 8,   /* at least one query reaches this node */
    TC_FLOW_SHARED        = 1u << 9,   /* more than one path flows in — worth caching */
    TC_FLOW_ITERATE       = 1u << 10,  /* with EFFECT: foreach asks `node` for its next element */
    TC_FLOW_CLOSURE       = 1u << 11,  /* closure entry; captured paths lose outer refinements */
    TC_FLOW_EFFECT        = 1u << 12,  /* potential user code, suspension or a field write; not an assignment or move */
    TC_FLOW_NULL_GUARD    = 1u << 13,  /* branch-end feasibility filter; TRUE/FALSE means null/non-null */
    TC_FLOW_CALL          = 1u << 14,  /* a call; path facts are judged here at query time */
    TC_FLOW_MATCH_BYPASS  = 1u << 15,  /* the no-arm-matched path; closed when `covered` is set */
    TC_FLOW_PATTERN       = 1u << 16,  /* with TRUE/FALSE_COND: `node` is a pattern tested on reference `ref` */
    TC_FLOW_PART          = 1u << 17,  /* with ASSIGN: the reference gets a part of `node`, not its value */

    TC_FLOW_LABEL         = TC_FLOW_BRANCH_LABEL | TC_FLOW_LOOP_LABEL,
    TC_FLOW_CONDITION     = TC_FLOW_TRUE_COND | TC_FLOW_FALSE_COND
};

/* Antecedent cons list — labels only. Single-antecedent nodes use `antecedent`. */
typedef struct tc_flow_edge { tc_flow *flow; struct tc_flow_edge *next; } tc_flow_edge;

struct tc_flow {
    uint32_t       flags;
    uint32_t       id;           /* dense, module-global — the cache key */
    int32_t        ref;          /* ASSIGN/MOVE: the reference id written; else -1 */
    uint32_t       line, col;
    tc_expr       *node;         /* CONDITION/NULL_GUARD: condition; ASSIGN/MOVE: write; EFFECT: operation (NULL unconditional). */
                                /* NULL_GUARD only filters; it must not restore facts after branch effects. */
    tc_flow       *antecedent;   /* non-label: the single predecessor */
    tc_flow_edge  *antecedents;  /* label: the predecessor list (reverse source order) */
    int            nantecedents;
    const int     *covered;      /* MATCH_BYPASS: the match's checker-stamped `exhaustive` */
};

/* What a flow node writes, and what a use reads. Dense ids so matching is one
 * integer compare and (flow-node, reference) pairs key the query caches directly. */
enum { TC_REF_NONE = -1 };
enum { TC_FLOW_USE_PATH = 1u << 0 };  /* field/path access, including bare class attributes */

/* Attached to every narrowable use site (see tc_ast.h `tc_expr.flow`). */
typedef struct tc_flow_use {
    tc_flow *flow;   /* the flow node in effect at this use */
    int32_t  ref;    /* which reference this use reads */
    uint32_t flags;  /* TC_FLOW_USE_*; plain bindings have no flags */
    const void *binding_origin; /* exact tc_vardecl/tc_param identity; NULL when no origin is available */
    const char *binding_name;   /* a local binding's declaring name pointer (tc_scope_find_binding); else NULL */
    tc_vardecl *saved;   /* the `let` this use reads, when it can hold a saved condition */
} tc_flow_use;

/* Build the graph for every function/method/lambda body in the module. Nodes are
 * arena-allocated; the graph is immutable once this returns. Idempotent. */
void tc_flow_build_module(tc_arena *a, tc_module *m);

/* The reference an expression reads, or TC_REF_NONE when it is not trackable. This is
 * how a condition (`x != null`) is matched against the reference being queried — an
 * integer compare, and exact under shadowing because ids are per-binding. */
static inline int32_t tc_flow_ref_of(const tc_expr *e) {
    return (e && e->flow) ? ((const tc_flow_use *)e->flow)->ref : (int32_t)TC_REF_NONE;
}

/* Field and path references are odd, plain bindings even. */
static inline int tc_flow_ref_is_path(int32_t ref) { return ref >= 0 && (ref & 1); }

static inline tc_flow *tc_flow_at(const tc_expr *e) {
    return (e && e->flow) ? ((const tc_flow_use *)e->flow)->flow : NULL;
}

/* Is `e` an expression whose truth value narrows something? Exposed because the
 * checker applies the same filter when deciding whether a condition node is worth
 * consulting. */
int tc_flow_is_narrowing(const tc_expr *e);

/* Debug: print a function's flow graph (the `flow-dump` command). */
void tc_flow_dump_module(const tc_module *m);

#endif /* TC_FLOW_H */
