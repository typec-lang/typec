/* Unit: tc_arena — alignment, growth across blocks, strndup, reuse after destroy. */
#include <stdint.h>
#include <string.h>
#include "tc_arena.h"
#include "tc_unit.h"

void suite_arena(void) {
    tc_arena a;
    tc_arena_init(&a, 64);                       /* tiny blocks force growth */

    void *p1 = tc_arena_alloc(&a, 1);
    void *p2 = tc_arena_alloc(&a, 1);
    T_ASSERT(p1 != NULL && p2 != NULL && p1 != p2);
    T_ASSERT(((uintptr_t)p1 % 8) == 0);          /* every allocation is at least 8-aligned */
    T_ASSERT(((uintptr_t)p2 % 8) == 0);

    void *big = tc_arena_alloc(&a, 4096);        /* larger than the block size */
    T_ASSERT(big != NULL);
    memset(big, 0xAB, 4096);                     /* fully writable */

    void *al = tc_arena_alloc_aligned(&a, 32, 64);
    T_ASSERT(al != NULL && ((uintptr_t)al % 64) == 0);

    char *d = tc_arena_strndup(&a, "hello world", 5);
    T_ASSERT_EQ_S(d, "hello");

    /* many small allocations spanning many blocks stay distinct + writable */
    char *ptrs[256];
    for (int i = 0; i < 256; i++) { ptrs[i] = (char *)tc_arena_alloc(&a, 24); ptrs[i][0] = (char)i; }
    int ok = 1;
    for (int i = 0; i < 256; i++) if (ptrs[i][0] != (char)i) ok = 0;
    T_ASSERT(ok);

    tc_arena_destroy(&a);
    tc_arena_init(&a, 0);                        /* reusable after destroy (default block size) */
    void *p3 = tc_arena_alloc(&a, 8);
    T_ASSERT(p3 != NULL);
    tc_arena_destroy(&a);
}
