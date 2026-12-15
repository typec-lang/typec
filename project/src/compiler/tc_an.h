#ifndef TC_AN_H
#define TC_AN_H

#include <stdint.h>
#include <stdio.h>

#include "tc_ops.h"

typedef struct tc_an_diag {
    const char *path;
    uint32_t line, col;
    tc_rule rule;
    char msg[232];
} tc_an_diag;

typedef struct tc_an_stats {
    long bodies, walks, rounds, applied;
    long objects, edges, fact_nodes, fact_edges;
    long folded;        /* bodies that reached the object limit: their new objects are one object */
    long deep;          /* reads past the depth limit of a parameter: answered with all it reaches */
    long nested;        /* function values run past the nesting limit: judged as an unknown target */
    long unsettled;     /* groups of recursive bodies stopped at the round limit: judged as unknown targets */
    long unready;       /* uses of a body whose facts are not there, outside its group: judged as unknown targets */
    long retried;       /* walks of the whole program repeated because the answer about every function value changed */
} tc_an_stats;

typedef struct tc_an tc_an;

tc_an *tc_an_run(const tc_ops *p);
void   tc_an_free(tc_an *a);

int    tc_an_count(const tc_an *a);
const tc_an_diag *tc_an_at(const tc_an *a, int i);
const tc_an_stats *tc_an_stats_of(const tc_an *a);
void   tc_an_print(const tc_an *a, FILE *out);
void   tc_an_print_facts(const tc_an *a, const char *skip_prefix, FILE *out);

#endif
