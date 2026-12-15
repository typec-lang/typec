/* The diagnostic table against Appendix A of the specification.
 *
 * Reads the specification at $TYPEC_SPEC, else beside the checkout, else the copy of the appendix
 * in tests/unit/appendix-a.md (a worktree or a machine without the specification). Every row of
 * the appendix must be in the table with the same code and rule name, every named row of the
 * table in the appendix, and a code's prefix must be its severity. */
#include "tc_unit.h"
#include "tc_arena.h"
#include "tc_diag_table.h"
#include "tc_parse.h"
#include "tc_chk.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

typedef struct { char code[16], name[64]; int seen; } appendix_row;

static appendix_row rows[512];
static int nrows;

/* `| `TCE01001` | `import.unknown-module` | ...` */
static void read_row(const char *line) {
    if (strncmp(line, "| `TC", 5) != 0 || nrows == 512) return;
    const char *code = line + 3, *end = strchr(code, '`');
    if (!end || (size_t)(end - code) >= sizeof rows[0].code) return;
    const char *name = strstr(end, "| `");
    if (!name) return;
    name += 3;
    const char *nend = strchr(name, '`');
    if (!nend || (size_t)(nend - name) >= sizeof rows[0].name) return;
    memcpy(rows[nrows].code, code, (size_t)(end - code));
    rows[nrows].code[end - code] = 0;
    memcpy(rows[nrows].name, name, (size_t)(nend - name));
    rows[nrows].name[nend - name] = 0;
    rows[nrows].seen = 0;
    nrows++;
}

static int read_appendix(const char *path) {
    FILE *f = fopen(path, "r");
    if (!f) return 0;
    char line[2048];
    int in = 0;
    nrows = 0;
    while (fgets(line, sizeof line, f)) {
        if (strncmp(line, "# Appendix A", 12) == 0) in = 1;
        else if (strncmp(line, "# Appendix B", 12) == 0) in = 0;
        else if (in) read_row(line);
    }
    fclose(f);
    return nrows > 0;
}

static void table_equals_appendix(void) {
    const char *env = getenv("TYPEC_SPEC");
    int found = (env && *env && read_appendix(env)) || read_appendix(TC_SPEC_PATH) || read_appendix(TC_APPENDIX_COPY);
    T_ASSERT(found);

    for (int r = 0; r < TC_RULE_COUNT; r++) {
        const char *code = tc_rule_code((tc_rule)r), *name = tc_rule_name((tc_rule)r);
        int in_appendix = 0;
        for (int i = 0; i < nrows; i++) {
            if (strcmp(rows[i].code, code) == 0) {
                T_ASSERT_EQ_S(name, rows[i].name);
                rows[i].seen++;
                in_appendix = 1;
            }
        }
        if (name[0]) { if (!in_appendix) fprintf(stderr, "  not in Appendix A: %s %s\n", code, name); T_ASSERT(in_appendix); }
        T_ASSERT_EQ_I(tc_rule_is_warning((tc_rule)r), code[2] == 'W');
        for (int o = 0; o < r; o++) T_ASSERT(strcmp(tc_rule_code((tc_rule)o), code) != 0);
    }
    for (int i = 0; i < nrows; i++) {
        if (rows[i].seen != 1) fprintf(stderr, "  table row for %s %s: %d\n", rows[i].code, rows[i].name, rows[i].seen);
        T_ASSERT_EQ_I(rows[i].seen, 1);
    }
}

static void parse_errors_are_records(void) {
    static const char src[] = "fn main() -> int {\n    let a = 1 < 2\n    let x := 1\n    return 0\n}\n$\n";
    tc_arena a; tc_arena_init(&a, 0);
    tc_parser p; tc_parser_init(&p, &a, "t.tc", src, sizeof src - 1);
    p.quiet = 1;
    tc_module *m = tc_parse_module(&p);
    T_ASSERT_EQ_I(m->ndiags, 2);
    T_ASSERT_EQ_I(m->diags[0].line, 6);
    T_ASSERT_EQ_S(m->diags[0].code, "TCE12002");
    T_ASSERT_EQ_I(m->diags[1].line, 3);
    T_ASSERT_EQ_S(m->diags[1].code, "TCE12006");
    T_ASSERT_EQ_I(m->diags[1].rule, TC_RULE_SYNTAX_INVALID_SOURCE);
    tc_arena_destroy(&a);
}

/* Check `src` with `threads` checker threads and return what tc_check_print_diags prints. */
static char *printed_diags(const char *src, int threads) {
    static const char path[] = "order.tc";
    tc_arena a; tc_arena_init(&a, 0);
    tc_parser p; tc_parser_init(&p, &a, path, src, strlen(src));
    tc_module *m = tc_parse_module(&p);
    T_ASSERT_EQ_I(p.errors, 0);
    for (int i = 0; i < m->ndecls; i++) m->decls[i]->src_path = path;
    tc_sem_ctx sem; tc_sem_ctx_init(&sem, &a);
    tc_scope_prefer_src(NULL, NULL);
    tc_scope *scope = tc_resolve_module(&a, m);
    tc_check cc; tc_check_init(&cc, &sem, scope, path);
    tc_check_module_mt(&cc, m, threads);
    T_ASSERT_EQ_I(cc.errors, 0);
    char *text = calloc(1, 8192);
    FILE *f = tmpfile();
    T_ASSERT(f != NULL);
    if (f && text) {
        tc_check_print_diags(&cc, 0, f);
        rewind(f);
        size_t n = fread(text, 1, 8191, f);
        text[n] = 0;
        fclose(f);
    }
    tc_check_dispose(&cc);
    tc_sem_ctx_destroy(&sem);
    tc_arena_destroy(&a);
    tc_scope_prefer_src(NULL, NULL);
    return text;
}

/* Printed diagnostics come out in one order, by line then column, whatever the thread count. */
static void diags_print_in_order(void) {
    static const char src[] =
        "fn pr(ch: channel<int>) -> int {\n"
        "    let (m, st) = ch.recv()\n"
        "    return 0\n"
        "}\n"
        "fn a() -> int { let x = 1  if true { return 1 }  return 2 }\n"
        "fn b() -> int {\n"
        "    let y = 2\n"
        "    let z = 3\n"
        "    return 0\n"
        "}\n"
        "fn c() -> int { let w = 4  return 0 }\n";
    char *serial = printed_diags(src, 1);
    char *first = printed_diags(src, 8), *second = printed_diags(src, 8);
    T_ASSERT(serial && first && second);
    if (!serial || !first || !second) { free(serial); free(first); free(second); return; }
    T_ASSERT_EQ_S(first, serial);
    T_ASSERT_EQ_S(second, serial);
    int lines = 0;
    unsigned prev_line = 0, prev_col = 0;
    for (const char *q = serial; (q = strstr(q, "order.tc:")) != NULL; lines++) {
        unsigned line = 0, col = 0;
        T_ASSERT_EQ_I(sscanf(q, "order.tc:%u:%u:", &line, &col), 2);
        T_ASSERT(line > prev_line || (line == prev_line && col >= prev_col));
        prev_line = line; prev_col = col;
        q += 9;
    }
    T_ASSERT(lines >= 6);
    free(serial); free(first); free(second);
}

void suite_diag_table(void) {
    table_equals_appendix();
    parse_errors_are_records();
    diags_print_in_order();
}
