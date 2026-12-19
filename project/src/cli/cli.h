/* cli.h — the pieces shared by the two front ends.
 *
 * `typec` (src/cli/main.c) ships the product surface: compile, run, check, test.
 * `typec-dev` (src/dev/main.c) carries the harnesses and the compiler-internals dumps, so none
 * of that is compiled into the binary users get.
 *
 * Both link the same tc_* libraries; the split is about what is EXPOSED, not what is built. */
#ifndef TC_CLI_H
#define TC_CLI_H

#include <stddef.h>
#include "tc_arena.h"
#include "tc_ast.h"

/* ---- the product surface ---------------------------------------------------------------- */
int cmd_package_test(const char *dir, int nflags, char **original);
int cmd_run(const char *path, int uargc, char **uargv, int suite);       /* compile, then run it here */
int cmd_run_tvbc(const char *path, int uargc, char **uargv);  /* run bytecode, no compiler */
int cmd_reserialize(const char *in, const char *out);          /* load a .tvbc, serialize it back (idempotence test) */
int cmd_compile_only(const char *path, const char *out);      /* -c */
int cmd_compile_an(const char *path, const char *out);        /* typec-dev compile-an: the analysis of permissions and sharing is not run */
void cli_suppress_style_warnings(void);
int cli_spawn_notes(const char *scope);
int cmd_check(const char *path);                              /* --check: type-check only */

/* ---- harnesses ------------------------------------------------------------------------- */
int cmd_compile_no_spawn_proofs(const char *path, const char *out);
int cmd_e2e(const char *dir);            /* compile + run each program against its //@exit */
int cmd_mt_check(const char *dir);       /* 1 thread vs N: the bytecode must be byte-identical */
int cmd_check_mt(const char *path);      /* serial vs parallel: the DIAGNOSTICS must match */
int cmd_expect_compile_error(const char *path); /* exact codegen diagnostic assertion */
int cmd_compile_error_probe(const char *path, int nthreads); /* isolated child phase report */

/* ---- compiler-internals dumps ----------------------------------------------------------- */
int cmd_lex(const char *path);
int cmd_parse(const char *path);
int cmd_parse_expr(const char *path);
int cmd_parse_type(const char *path);
int cmd_type_expr(const char *path);
int cmd_lower_type(const char *path);
int cmd_symbols(const char *path);
int cmd_flow_dump(const char *path);
int cmd_ops(const char *path, int all, int mode);
int cmd_ops_test(const char *dir, int update);
int cmd_ops_corpus(int argc, char **argv);
int cmd_an(const char *path, int mode);
int cmd_an_test(const char *dir, int verbose);
int cmd_an_corpus(int argc, char **argv);
int cmd_codegen(const char *path);
int cmd_bench_cg(const char *path, int iters);

/* The conformance runner needs the multi-module loader to see a file the way `check` does. */
tc_module *load_program(tc_arena *a, const char *path, int *errors, int *out_nfiles);
tc_module *load_program_quiet(tc_arena *a, const char *path, int *errors, int *out_nfiles);

/* Exit codes. A program's own code passes straight through, so the two failures the driver
 * owns need numbers a program is unlikely to choose. */
#define TYPEC_EXIT_USAGE      64
#define TYPEC_EXIT_COMPILE    65
#define TYPEC_EXIT_VM_FAULT   70

#endif /* TC_CLI_H */
