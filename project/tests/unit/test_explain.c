/* Diagnostic explanations name the types involved.
 *
 * `tc_sem_explain` used to bottom out at "no structural insight to add" whenever neither side
 * was an array, nullable, struct, function or tuple — so the commonest error in the language,
 * `let n: int = "hello"`, printed `TCE30001: initializer does not satisfy the declared type` and
 * named NEITHER type. Every rule added since then (066 bare generics, 065 invariance, 042
 * constructor types) had the same problem: the compiler knew exactly why and said nothing.
 *
 * These assert the message TEXT, which the inline harness cannot do — it matches on code only.
 * That is the whole reason this suite exists.
 */
#include <string.h>

#include "tc_unit.h"
#include "tc_arena.h"
#include "tc_sem.h"
#include "tc_rel.h"
#include "tc_ast.h"

static tc_arena A;
static tc_sem_ctx C;

static const char *explain(tc_sem *from, tc_sem *to, char *buf, size_t cap) {
    buf[0] = 0;
    tc_sem_explain(&C, from, to, buf, cap);
    return buf;
}

void suite_explain(void) {
    tc_arena_init(&A, 1 << 16);
    tc_sem_ctx_init(&C, &A);
    char b[1024];

    tc_sem *i32 = tc_sem_prim(&C, TCS_INT);
    tc_sem *u   = tc_sem_prim(&C, TCS_UINT);
    tc_sem *str = tc_sem_prim(&C, TCS_STRING);
    tc_sem *any = tc_sem_prim(&C, TCS_ANY);

    /* the base case that was missing: both types named */
    explain(str, i32, b, sizeof b);
    T_ASSERT(strstr(b, "'string'") != NULL);
    T_ASSERT(strstr(b, "'int'") != NULL);

    /* two numeric types name the cast that exists rather than the generic line */
    explain(u, i32, b, sizeof b);
    T_ASSERT(strstr(b, "as int") != NULL);

    /* number -> string points at the conversion that exists */
    explain(i32, str, b, sizeof b);
    T_ASSERT(strstr(b, "string(x)") != NULL);

    /* an UNKNOWN on either side must stay silent — naming `any` explains nothing, and this
     * is what keeps the new base case from adding noise to every generic-substitution site */
    T_ASSERT(tc_sem_explain(&C, any, i32, b, sizeof b) == 0);
    T_ASSERT(tc_sem_explain(&C, i32, any, b, sizeof b) == 0);
    tc_sem *named = tc_sem_named(&C, "T", 1);
    T_ASSERT(tc_sem_explain(&C, named, i32, b, sizeof b) == 0);

    /* assignable pairs still explain nothing at all */
    T_ASSERT(tc_sem_explain(&C, i32, i32, b, sizeof b) == 0);

    /* arrays keep their structural chain rather than collapsing to the base case */
    explain(tc_sem_array(&C, str), tc_sem_array(&C, i32), b, sizeof b);
    T_ASSERT(strstr(b, "array element") != NULL);

    /* a same-decl generic mismatch drills to the argument that differs, rather than leaving
     * the reader to diff `Box<Box<int>>` against `Box<Box<string>>` by eye */
    {
        tc_decl fake; memset(&fake, 0, sizeof fake);
        tc_sem *bi = tc_sem_nominal_g(&C, &fake, "Box", 3, &i32, 1);
        tc_sem *bs = tc_sem_nominal_g(&C, &fake, "Box", 3, &str, 1);
        tc_sem *a2[1]; a2[0] = bi; tc_sem *bbi = tc_sem_nominal_g(&C, &fake, "Box", 3, a2, 1);
        a2[0] = bs;               tc_sem *bbs = tc_sem_nominal_g(&C, &fake, "Box", 3, a2, 1);
        explain(bbi, bbs, b, sizeof b);
        T_ASSERT(strstr(b, "invariant") != NULL);
        T_ASSERT(strstr(b, "type argument 1") != NULL);
        T_ASSERT(strstr(b, "'int'") != NULL);
    }

    /* nullable keeps its narrow-first hint */
    explain(tc_sem_nullable(&C, i32), i32, b, sizeof b);
    T_ASSERT(strstr(b, "narrow first") != NULL);

    tc_sem_ctx_destroy(&C);
    tc_arena_destroy(&A);
}
