/* Unit: tc_subst (src/tc_subtype.c) — generic substitution.
 *
 * Two invariants, each learned from a real defect:
 *
 *  1. IDENTITY-PRESERVING. When a substitution changes nothing, the ORIGINAL pointer
 *     comes back. Types are hash-consed, so a rebuild lands on the same pointer anyway —
 *     but only after re-interning every subtree under `tc_sem_ctx.lock`, ONE GLOBAL MUTEX.
 *     Instantiating a generic whose body mentions the parameter in one place used to lock
 *     the intern table once per node of the whole type.
 *
 *  2. NO MEMBER CLAMP. The member vector used to be a fixed 16/64/256 buffer, so a type
 *     with more members than the buffer silently LOST the overflow — a 40-field struct
 *     came back with 32 fields and no diagnostic. `subst_members` now heap-allocates past
 *     its inline 32.
 *
 * HONESTY NOTE about invariant 1 (measured 2026-07-31): deleting the fast path — making
 * every case rebuild unconditionally — does NOT make the identity assertions below fail.
 * Hash-consing is faithful, so the rebuild lands on the very same pointer; the fast path
 * buys mutex traffic, not a different answer. These assertions therefore LOCK THE CONTRACT
 * (a substitution must never hand back a different or wrong type) rather than detect a
 * removed optimisation, which is not observable from C without instrumenting the intern
 * table. Invariant 2 is the one that bites: with the clamp restored the three `nmembers`
 * assertions below report 32 where 40 is required. */
#include "tc_arena.h"
#include "tc_sem.h"
#include "tc_subtype.h"
#include "tc_unit.h"

void suite_subst(void) {
    tc_arena a; tc_arena_init(&a, 0);
    tc_sem_ctx c; tc_sem_ctx_init(&c, &a);

    tc_sem *i = tc_sem_prim(&c, TCS_INT);
    tc_sem *s = tc_sem_prim(&c, TCS_STRING);
    tc_sem *b = tc_sem_prim(&c, TCS_BOOL);
    tc_sem *T = tc_sem_named(&c, "T", 1);

    /* the only binding in play: T -> string. Nothing below mentions `U`. */
    tc_gbind bind_T = { "T", 1, s };
    tc_gbind bind_U = { "U", 1, s };

    /* ---- 1a. no-op substitution returns the ORIGINAL pointer ------------ */
    {
        /* a type with no `U` anywhere: int[]?, (int, bool), {x: int, y: bool}, fn(int)->bool */
        tc_sem *arr  = tc_sem_array(&c, i);
        tc_sem *nul  = tc_sem_nullable(&c, arr);
        tc_sem *tup2[2] = { i, b };
        tc_sem *tup  = tc_sem_tuple(&c, tup2, 2);
        const char *fn2[2] = { "x", "y" }; int fl2[2] = { 1, 1 };
        tc_sem *ft2[2] = { i, b };
        tc_sem *st   = tc_sem_struct(&c, fn2, fl2, ft2, 2);
        tc_sem *ps[1] = { i };
        tc_sem *fun  = tc_sem_function(&c, ps, 1, b, 0);
        int decl;
        tc_sem *nomargs[1] = { i };
        tc_sem *nom  = tc_sem_nominal_g(&c, &decl, "Box", 3, nomargs, 1);
        tc_sem *bare = tc_sem_nominal(&c, &decl, "Bare", 4);

        size_t before = c.count;

        T_ASSERT(tc_subst(&c, arr,  &bind_U, 1) == arr);
        T_ASSERT(tc_subst(&c, nul,  &bind_U, 1) == nul);
        T_ASSERT(tc_subst(&c, tup,  &bind_U, 1) == tup);
        T_ASSERT(tc_subst(&c, st,   &bind_U, 1) == st);
        T_ASSERT(tc_subst(&c, fun,  &bind_U, 1) == fun);
        T_ASSERT(tc_subst(&c, nom,  &bind_U, 1) == nom);
        T_ASSERT(tc_subst(&c, bare, &bind_U, 1) == bare);
        T_ASSERT(tc_subst(&c, i,    &bind_U, 1) == i);
        /* an unbound TCS_NAMED is left alone, it does not become the error type */
        T_ASSERT(tc_subst(&c, T,    &bind_U, 1) == T);

        /* the fast path means NOTHING was re-interned along the way */
        T_ASSERT_EQ_I((long long)(c.count - before), 0);
    }

    /* ---- 1b. a substitution that DOES change returns a NEW pointer ------- */
    {
        tc_sem *arrT = tc_sem_array(&c, T);
        tc_sem *r = tc_subst(&c, arrT, &bind_T, 1);
        T_ASSERT(r != arrT);
        T_ASSERT(r == tc_sem_array(&c, s));

        tc_sem *tupT[2] = { i, T };
        tc_sem *tup = tc_sem_tuple(&c, tupT, 2);
        tc_sem *tr = tc_subst(&c, tup, &bind_T, 1);
        T_ASSERT(tr != tup);
        tc_sem *want2[2] = { i, s };
        T_ASSERT(tr == tc_sem_tuple(&c, want2, 2));

        /* nested: (T[])? — the change has to propagate up through both wrappers */
        tc_sem *deep = tc_sem_nullable(&c, tc_sem_array(&c, T));
        tc_sem *dr = tc_subst(&c, deep, &bind_T, 1);
        T_ASSERT(dr != deep);
        T_ASSERT(dr == tc_sem_nullable(&c, tc_sem_array(&c, s)));

        /* and the sibling of a changed member keeps its identity */
        T_ASSERT(dr->elem->elem == s);
    }

    /* ---- 2. more than 32 members still substitutes IN FULL --------------- */
    {
#define N 40
        static tc_sem  *types[N];
        static const char *names[N];
        static int      lens[N];
        static char     buf[N][8];
        for (int k = 0; k < N; k++) {
            snprintf(buf[k], sizeof buf[k], "f%d", k);
            names[k] = buf[k];
            lens[k]  = (int)strlen(buf[k]);
            /* T at BOTH ends: the first makes the change detectable even under a clamp
             * (so `nmembers` catches truncation), the last is past the inline buffer. */
            types[k] = (k == 0 || k == N - 1) ? T : i;
        }
        tc_sem *big = tc_sem_struct(&c, names, lens, types, N);
        T_ASSERT_EQ_I(big->nmembers, N);

        tc_sem *r = tc_subst(&c, big, &bind_T, 1);
        T_ASSERT(r != big);
        T_ASSERT_EQ_I(r->nmembers, N);            /* the old clamp dropped members here */
        if (r->nmembers == N) {
            T_ASSERT(r->members[0] == s);
            T_ASSERT(r->members[1] == i);
            T_ASSERT(r->members[N - 1] == s);     /* past the inline buffer */
            T_ASSERT_EQ_S(r->fnames[N - 1], "f39");
        }

        /* the same past the inline buffer for a tuple and a function's params */
        tc_sem *tbig = tc_sem_tuple(&c, types, N);
        tc_sem *tr = tc_subst(&c, tbig, &bind_T, 1);
        T_ASSERT_EQ_I(tr->nmembers, N);
        if (tr->nmembers == N) T_ASSERT(tr->members[N - 1] == s);

        tc_sem *fbig = tc_sem_function(&c, types, N, b, 0);
        tc_sem *fr = tc_subst(&c, fbig, &bind_T, 1);
        T_ASSERT_EQ_I(fr->nmembers, N);
        if (fr->nmembers == N) T_ASSERT(fr->members[N - 1] == s);
        T_ASSERT(fr->elem == b);

        /* a >32-member type with NOTHING to substitute still keeps its identity */
        types[0] = i; types[N - 1] = i;
        tc_sem *nochange = tc_sem_struct(&c, names, lens, types, N);
        T_ASSERT(tc_subst(&c, nochange, &bind_T, 1) == nochange);
#undef N
    }

    tc_sem_ctx_destroy(&c);
    tc_arena_destroy(&a);
}
