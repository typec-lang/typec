/**
 * tc_dataflow.h - Backward dataflow queries over the binder's flow graph.
 *
 * ONE walk serves every flow-sensitive analysis. A caller supplies a lattice — what
 * a reference's fact is at function entry, what an assignment does to it, what a
 * condition proves, and how two paths merge — and gets the fact at any use site.
 * Narrowed types, narrowed variant constructors, and move state are three lattices
 * over the same graph.
 *
 * Nothing is mutated. There is no snapshot, no restore, and no unwinding, so a fact
 * cannot leak past a branch — the class of bug this replaces.
 *
 * The interesting part is loop convergence. A loop label's antecedents are (entry
 * edge, back edge...) — see tc_flow.h invariant 1. Walking the back edge re-enters
 * the same label, and re-entry returns the merge of the antecedents computed SO FAR,
 * flagged `incomplete`. Because the entry edge is always first, that partial merge is
 * exactly the non-looping fact, which is what makes the recursion bottom out at the
 * right answer instead of collapsing to the declared type.
 *
 * Incomplete results are never cached.
 */

#ifndef TC_DATAFLOW_H
#define TC_DATAFLOW_H

#include <stdint.h>

#include "tc_flow.h"

/* A lattice over opaque facts. NULL is a legal fact ("nothing known"); the engine
 * never dereferences one. */
typedef struct tc_lattice {
    void *ctx;

    /* Distinct analysis identity: see TC_DF_* below. The four high bits are
     * reserved for the engine's closure/effect/null-guard/dead-path policy cache key. */
    uint32_t tag;

    /* Anything the lattice's callbacks read that is NOT determined by (node, reference)
     * must be folded in here, or a cached fact gets reused where it is wrong. The flow
     * lattices fold in the innermost function boundary scope (the scope itself outside any
     * function), not the block scope of the use. */
    uint64_t ckey;

    /* The fact at function entry — the declared/un-narrowed state. */
    void *(*at_start)(void *ctx);

    /* The fact immediately after `f` assigned the reference (f->flags has ASSIGN). */
    void *(*at_assign)(void *ctx, const tc_flow *f);

    /* An assignment or call that decides the fact by itself, whatever came before: the fact,
     * or NULL to walk on. May be NULL. */
    void *(*at_node)(void *ctx, const tc_flow *f, int32_t ref);

    /* TC_FLOW_CALL: nonzero when the call never returns. NULL means every call returns. */
    int (*at_call)(void *ctx, const tc_flow *f);

    /* TC_FLOW_EFFECT: nonzero discards refinements and uses at_start(). NULL
     * follows the antecedent; initialization and move analysis do not opt in. */
    int (*reset_at_effect)(void *ctx, const tc_flow *f);

    /* The same for TC_FLOW_CALL, and for an ASSIGN of another reference. */
    int (*reset_at_call)(void *ctx, const tc_flow *f);
    int (*reset_at_assign)(void *ctx, const tc_flow *f);

    /* NULL_GUARD: false excludes this null/non-null edge before its branch effects.
     * NULL permits both edges; implementations must use stable type information. */
    int (*can_follow_null)(void *ctx, const tc_expr *value, int is_null);

    /* What `cond` being `sense` (1 = true branch, 0 = false) proves about the
     * reference, given the incoming fact. Return `in` when it proves nothing.
     * `&&`, `||` and `!` never reach here — the graph already decomposed them. */
    void *(*narrow)(void *ctx, void *in, tc_expr *cond, int sense);

    /* The same for a match arm's pattern tested on the queried reference. */
    void *(*narrow_pattern)(void *ctx, void *in, tc_expr *pat, int sense);

    /* A match arm's pattern tested on ANY reference, with the node that holds it. When set it
     * takes the place of narrow_pattern. */
    void *(*narrow_arm)(void *ctx, void *in, const tc_flow *f, int sense);

    /* Merge two paths. Called left-to-right over antecedents. */
    void *(*join)(void *ctx, void *a, void *b);

    /* The fact on an unreachable path — the identity for `join`. May be NULL. */
    void *(*at_never)(void *ctx);

    /* Fact equality, for antecedent dedupe and the loop early-out. May be NULL
     * (pointer equality is then used). */
    int (*equal)(void *ctx, void *a, void *b);

    /* Called once if the walk hits the depth limit, so the caller can report a
     * diagnostic instead of silently degrading (see "degrade loudly"). May be NULL;
     * the query then returns at_start()'s fact. */
    void (*on_limit)(void *ctx);

    /* Field/path refinement queries stop at closure entry. Other analyses and
     * captured local bindings follow its antecedent. Included in the cache key. */
    int reset_on_closure;

    /* Walk through never calls, constant conditions and covered match bypasses as if they
     * were open: the facts a statement in dead code would have. Included in the cache key. */
    int through_dead;

    /* The walk stops at this node with `anchor_fact`. Part of the identity: fold it into ckey. */
    const tc_flow *anchor;
    void *anchor_fact;

    /* Nodes one query may visit; past it on_limit runs and the answer is at_start(). 0: no limit. */
    int budget;
} tc_lattice;

/* Lattice tags — one per analysis, used to keep their cache entries apart. */
enum { TC_DF_TYPE = 1, TC_DF_CTOR = 2, TC_DF_REACH = 3, TC_DF_RESULT = 4, TC_DF_ORIGIN = 5, TC_DF_INBOX = 6, TC_DF_INIT = 7, TC_DF_SAVED = 8, TC_DF_ELEMENT = 9 };

/* Hard bound on walk depth. Reaching it calls `on_limit` and degrades to the
 * declared fact — it never overflows the stack and never truncates in silence. */
#define TC_DATAFLOW_MAX_DEPTH 2000

/* Slots of one thread's result cache; once it is 70% full, new results are not cached. */
#define TC_DATAFLOW_CACHE_MAX ((size_t)1 << 26)

/* The fact for `ref` at flow node `flow`. */
void *tc_dataflow_query(const tc_lattice *lat, const tc_flow *flow, int32_t ref);

/* Called by at_assign when its answer rests on a stamp the checker has not set yet (a back
 * edge): the answer, and every fact built on it, is cached only until the query ends. */
void tc_dataflow_unsettled(void);

/* Convenience: the fact at a use site (NULL `use->flow` means untrackable, so the
 * entry fact is returned). */
void *tc_dataflow_at_use(const tc_lattice *lat, const tc_expr *use);

/* Is there a live path from the function entry (or from `anchor`, when set) to `flow`? Uses
 * at_call and can_follow_null. An answer found through `anchor` is not cached. */
int tc_dataflow_reachable(const tc_lattice *lat, const tc_flow *flow);

/* Drop this thread's per-body caches. Call between function bodies. */
void tc_dataflow_reset(void);

/* Release this thread's cache memory (pool threads are reused; call at teardown). */
void tc_dataflow_release(void);

#endif /* TC_DATAFLOW_H */
