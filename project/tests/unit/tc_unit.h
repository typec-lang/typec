/* tc_unit — the tiny in-tree unit-test harness (no dependencies, C11).
 *
 * A suite is a void(void) function using T_ASSERT/T_ASSERT_EQ_I/T_ASSERT_EQ_S;
 * unit_main.c lists the suites and reports `unit: N checks, M failures`. A failed
 * assert names its file:line and keeps going — one broken invariant shouldn't hide
 * the rest of the report. */
#ifndef TC_UNIT_H
#define TC_UNIT_H

#include <stdio.h>
#include <string.h>

extern int t_checks, t_fails;

#define T_ASSERT(cond) do { \
    t_checks++; \
    if (!(cond)) { t_fails++; fprintf(stderr, "  FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond); } \
} while (0)

#define T_ASSERT_EQ_I(got, want) do { \
    long long g_ = (long long)(got), w_ = (long long)(want); \
    t_checks++; \
    if (g_ != w_) { t_fails++; fprintf(stderr, "  FAIL %s:%d: %s == %lld, want %lld\n", __FILE__, __LINE__, #got, g_, w_); } \
} while (0)

#define T_ASSERT_EQ_S(got, want) do { \
    const char *g_ = (got), *w_ = (want); \
    t_checks++; \
    if (!g_ || strcmp(g_, w_) != 0) { t_fails++; fprintf(stderr, "  FAIL %s:%d: %s == \"%s\", want \"%s\"\n", __FILE__, __LINE__, #got, g_ ? g_ : "(null)", w_); } \
} while (0)

#endif
