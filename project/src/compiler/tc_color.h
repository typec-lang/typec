/**
 * tc_color.h - Slot coloring for structurally-dispatched names.
 *
 * Interface methods dispatch STRUCTURALLY on names: a class satisfies any interface whose methods
 * it has, so the caller cannot know a method's position in the class. Every distinct NAME gets
 * one program-wide slot, and every shape carrying that name puts it there.
 *
 * The compaction: two names that never appear in the SAME shape can share a slot, because no
 * single object is ever indexed by both. That is graph coloring — nodes are names, an edge
 * joins names that coexist in some shape, and a color is a slot. Greedy coloring of that graph
 * keeps the per-shape slot table near the size of the largest shape instead of the size of the
 * whole program's name universe.
 *
 * Correctness needs only "same name → same slot"; the coloring is what keeps it affordable.
 * (Sequential numbering is a legal degenerate coloring — it is simply the worst one.)
 *
 * Determinism is REQUIRED, not merely nice: typec lowers functions in parallel and the battery
 * asserts byte-identical output at 1 and 16 threads. Node order is therefore fixed as
 * degree-descending with an id-ascending tie-break, independent of discovery order.
 */
#ifndef TC_COLOR_H
#define TC_COLOR_H

#include "tc_arena.h"

/* A shape is one class/interface: the set of name-ids it carries. */
typedef struct {
    const int *ids;      /* name-ids in this shape (duplicates tolerated) */
    int        nids;
} tc_color_shape;

typedef struct {
    int *slot;           /* name-id -> slot; -1 for a name no shape mentions */
    int  nnames;         /* length of `slot` */
    int  nslots;         /* chromatic number: the program-wide slot count */
} tc_coloring;

/* Color `nnames` name-ids over `nshapes` shapes into `out` (arena-allocated).
 *
 * Returns 0 on success, -1 if the result would exceed `max_slots` (the caller's ABI limit,
 * e.g. 65535 for a u16 bytecode field) — the caller reports that as a diagnostic rather than
 * emitting a binary the loader cannot represent.
 *
 * A name-id no shape mentions gets slot -1: callers must treat that as "never allocated", not
 * as slot 0. Empty input is not an error; it yields nslots == 0. */
int tc_color_assign(tc_arena *a, const tc_color_shape *shapes, int nshapes,
                    int nnames, int max_slots, tc_coloring *out);

#endif
