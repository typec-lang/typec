/* Slot coloring (tc_color.c) — the invariant the whole feature rests on.
 *
 * The CORRECTNESS property is "two names that coexist in some shape never share a slot"; the
 * COMPACTION property is "the slot count stays near the largest shape, not the whole program's
 * name universe". Both are asserted here directly, over the graph, rather than inferred from a
 * program's exit code — a wrong coloring shows up in an e2e test as a garbled field read, which
 * says nothing about which pair collided.
 *
 * Determinism gets its own test because typec lowers in parallel and the battery diffs bytecode
 * at 1 vs 16 threads: the same input must always give the same slots.
 */
#include <stdlib.h>
#include <string.h>

#include "tc_unit.h"
#include "tc_arena.h"
#include "tc_color.h"

/* no two names sharing a shape may share a slot */
static void assert_no_conflict(const tc_color_shape *shapes, int nshapes, const tc_coloring *c) {
    for (int s = 0; s < nshapes; s++)
        for (int i = 0; i < shapes[s].nids; i++)
            for (int j = i + 1; j < shapes[s].nids; j++) {
                int u = shapes[s].ids[i], v = shapes[s].ids[j];
                if (u == v) continue;
                T_ASSERT(c->slot[u] != c->slot[v]);
            }
}

void suite_color(void) {
    tc_arena a; tc_arena_init(&a, 0);

    /* ---- the width-subtyping shape: Big{a,b,c} and Small{b} ------------- */
    {
        static const int big[]   = { 0, 1, 2 };   /* a, b, c */
        static const int small[] = { 1 };         /* b */
        tc_color_shape sh[2] = { { big, 3 }, { small, 1 } };
        tc_coloring c;
        T_ASSERT_EQ_I(tc_color_assign(&a, sh, 2, 3, 65535, &c), 0);
        assert_no_conflict(sh, 2, &c);
        /* the whole point: `b` is at ONE slot, whichever type you view the object through */
        T_ASSERT(c.slot[1] >= 0);
        T_ASSERT_EQ_I(c.nslots, 3);
    }

    /* ---- disjoint shapes SHARE slots (this is the compaction) ----------- */
    {
        static const int s1[] = { 0, 1 };
        static const int s2[] = { 2, 3 };
        static const int s3[] = { 4, 5 };
        tc_color_shape sh[3] = { { s1, 2 }, { s2, 2 }, { s3, 2 } };
        tc_coloring c;
        T_ASSERT_EQ_I(tc_color_assign(&a, sh, 3, 6, 65535, &c), 0);
        assert_no_conflict(sh, 3, &c);
        /* 6 names, but no shape holds more than 2 → 2 slots, not 6 */
        T_ASSERT_EQ_I(c.nslots, 2);
    }

    /* ---- a name no shape carries is -1, NOT slot 0 ---------------------- */
    {
        static const int only[] = { 0, 2 };
        tc_color_shape sh[1] = { { only, 2 } };
        tc_coloring c;
        T_ASSERT_EQ_I(tc_color_assign(&a, sh, 1, 4, 65535, &c), 0);
        T_ASSERT(c.slot[0] >= 0);
        T_ASSERT(c.slot[2] >= 0);
        T_ASSERT_EQ_I(c.slot[1], -1);      /* never allocated — must not alias slot 0 */
        T_ASSERT_EQ_I(c.slot[3], -1);
    }

    /* ---- a repeated name in one shape is not adjacent to itself --------- */
    {
        static const int dup[] = { 0, 0, 1 };
        tc_color_shape sh[1] = { { dup, 3 } };
        tc_coloring c;
        T_ASSERT_EQ_I(tc_color_assign(&a, sh, 1, 2, 65535, &c), 0);
        T_ASSERT(c.slot[0] >= 0);
        T_ASSERT(c.slot[0] != c.slot[1]);
        T_ASSERT_EQ_I(c.nslots, 2);
    }

    /* ---- determinism: identical input, identical slots ------------------ */
    {
        static const int p[] = { 3, 1, 4 };
        static const int q[] = { 1, 5, 9, 2 };
        static const int r[] = { 6, 5, 3 };
        tc_color_shape sh[3] = { { p, 3 }, { q, 4 }, { r, 3 } };
        tc_coloring c1, c2;
        T_ASSERT_EQ_I(tc_color_assign(&a, sh, 3, 10, 65535, &c1), 0);
        T_ASSERT_EQ_I(tc_color_assign(&a, sh, 3, 10, 65535, &c2), 0);
        T_ASSERT_EQ_I(c1.nslots, c2.nslots);
        for (int i = 0; i < 10; i++) T_ASSERT_EQ_I(c1.slot[i], c2.slot[i]);
        assert_no_conflict(sh, 3, &c1);
    }

    /* ---- empty input is not an error ------------------------------------ */
    {
        tc_coloring c;
        T_ASSERT_EQ_I(tc_color_assign(&a, NULL, 0, 0, 65535, &c), 0);
        T_ASSERT_EQ_I(c.nslots, 0);
    }
    {
        tc_color_shape sh[1] = { { NULL, 0 } };   /* a shape with no fields */
        tc_coloring c;
        T_ASSERT_EQ_I(tc_color_assign(&a, sh, 1, 3, 65535, &c), 0);
        T_ASSERT_EQ_I(c.nslots, 0);
    }

    /* ---- the ABI limit is reported, not aborted ------------------------- */
    {
        static int wide[64];
        for (int i = 0; i < 64; i++) wide[i] = i;
        tc_color_shape sh[1] = { { wide, 64 } };   /* one shape of 64 names → needs 64 slots */
        tc_coloring c;
        T_ASSERT_EQ_I(tc_color_assign(&a, sh, 1, 64, 8, &c), -1);   /* over the caller's limit */
        T_ASSERT_EQ_I(c.nslots, 64);                                /* still reports what it needed */
        T_ASSERT_EQ_I(tc_color_assign(&a, sh, 1, 64, 65535, &c), 0);
        T_ASSERT_EQ_I(c.nslots, 64);
    }

    /* ---- a chain: 0-1, 1-2, 2-3 needs only 2 slots ---------------------- */
    {
        static const int e1[] = { 0, 1 };
        static const int e2[] = { 1, 2 };
        static const int e3[] = { 2, 3 };
        tc_color_shape sh[3] = { { e1, 2 }, { e2, 2 }, { e3, 2 } };
        tc_coloring c;
        T_ASSERT_EQ_I(tc_color_assign(&a, sh, 3, 4, 65535, &c), 0);
        assert_no_conflict(sh, 3, &c);
        T_ASSERT_EQ_I(c.nslots, 2);        /* a path is 2-colorable; greedy finds it here */
    }

    tc_arena_destroy(&a);
}
