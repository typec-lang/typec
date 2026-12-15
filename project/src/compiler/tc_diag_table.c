/**
 * tc_diag_table.c - Reads the diagnostic table. See tc_diag_table.h.
 */
#include "tc_diag_table.h"

#include <stdarg.h>
#include <stdio.h>

static const struct { const char *code, *name; int severity; } rows[TC_RULE_COUNT] = {
#define X(id, code, name, severity) { code, name, severity },
    TC_DIAG_APPENDIX(X)
    TC_DIAG_COMPILER(X)
#undef X
};

const char *tc_rule_code(tc_rule rule) { return rows[rule].code; }
const char *tc_rule_name(tc_rule rule) { return rows[rule].name; }
int tc_rule_is_warning(tc_rule rule) { return rows[rule].severity == TC_WARNING; }

int tc_diag_format(const tc_diag *d, char *buf, size_t cap) {
    const char *path = d->path ? d->path : "<input>";
    if (d->col) return snprintf(buf, cap, "%s:%u:%u: %s: %s\n", path, d->line, d->col, d->code, d->msg);
    return snprintf(buf, cap, "%s:%u: %s: %s\n", path, d->line, d->code, d->msg);
}

void tc_diag_print(tc_rule rule, const char *fmt, ...) {
    fprintf(stderr, "%s: ", tc_rule_code(rule));
    va_list ap;
    va_start(ap, fmt);
    vfprintf(stderr, fmt, ap);
    va_end(ap);
}
