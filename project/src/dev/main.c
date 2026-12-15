/* typec-dev — the workshop.
 *
 * Test harnesses and compiler-internals dumps. Kept out of `typec` so the shipped compiler
 * contains only the compiler: nothing here spawns processes or writes scratch files on a
 * user's machine.
 *
 * Links the same tc_* libraries as typec; the split is about what is exposed.
 */
#define _GNU_SOURCE

#include <stdio.h>
#include <string.h>
#include <stdlib.h>

#include "cli.h"
#include "tc_arena.h"
#include "tc_conform.h"

static void usage(void) {
    fprintf(stderr,
        "usage: typec-dev <verb> …\n"
        "\n"
        "harnesses\n"
        "  e2e [dir]           compile + run each program against its //@exit  (default tests/e2e)\n"
        "  test <dir>          the @Error / @Type / @NoError assertions\n"
        "  mt-check [dir]      1 thread vs N: the bytecode must be byte-identical\n"
        "  check-mt <path>     serial vs parallel: the diagnostics must match\n"
        "  expect-compile-error <file>  assert the first-line codegen error expectation\n"
        "  ops-test <dir> [update]      each program's operations against its .ops file\n"
        "  ops-corpus [-n] <path>...    lower every program under the paths, print the totals (-n: check only)\n"
        "  an-test <dir>                the @Error / @NoError assertions against the analysis over operations\n"
        "  an-corpus <path>...          lower and judge every program under the paths, print the totals, the time and the limits\n"
        "  compile-no-spawn-proofs <path> <out.tvbc> compile with runtime sharing checks and no spawn proofs\n"
        "  compile-an <path> <out.tvbc> compile without the analysis of permissions and sharing\n"
        "\n"
        "inspect one file (<path>: a .tc file, or a folder with module.json)\n"
        "  check <path>        type-check, print diagnostics\n"
        "  ops <path> [all|types]  type-check, print the operations of every body (all: the standard library too;\n"
        "                      types: then the type data)\n"
        "  ops-count <path>    type-check, lower, print the number of bodies, operations and unhandled forms\n"
        "  an <path> [facts]   type-check, lower, print what the analysis over operations reports (facts: the facts of\n"
        "                      every body)\n"
        "  codegen <path>      dump the generated code of the entry file\n"
        "  bench-cg <file> [n] time codegen, serial vs parallel\n"
        "  lex | parse | parse-expr | parse-type | type-expr | lower-type | symbols | flow-dump\n");
}

int main(int argc, char **argv) {
    tc_arena_stats = getenv("TYPEC_MEM") != NULL;

    if (argc < 2 || strcmp(argv[1], "-h") == 0 || strcmp(argv[1], "--help") == 0) {
        usage(); return argc < 2 ? TYPEC_EXIT_USAGE : 0;
    }

    if (argc >= 2 && strcmp(argv[1], "e2e") == 0)      return cmd_e2e(argc > 2 ? argv[2] : "tests/e2e");
    if (argc >= 2 && strcmp(argv[1], "mt-check") == 0) return cmd_mt_check(argc > 2 ? argv[2] : "tests/e2e");
    if (argc == 4 && strcmp(argv[1], "_compile-error-probe") == 0) {
        unsigned threads = 0;
        const char *p = argv[3];
        if (!*p) return TYPEC_EXIT_USAGE;
        while (*p) {
            if (*p < '0' || *p > '9' || threads > 1024) return TYPEC_EXIT_USAGE;
            threads = threads * 10 + (unsigned)(*p++ - '0');
        }
        if (threads > 1024) return TYPEC_EXIT_USAGE;
        return cmd_compile_error_probe(argv[2], (int)threads);
    }
    if (argc >= 4 && strcmp(argv[1], "reserialize") == 0) return cmd_reserialize(argv[2], argv[3]);
    if (argc >= 3 && strcmp(argv[1], "bench-cg") == 0) return cmd_bench_cg(argv[2], argc > 3 ? atoi(argv[3]) : 20);
    if (argc >= 3 && strcmp(argv[1], "ops") == 0) return cmd_ops(argv[2], argc > 3 && strcmp(argv[3], "all") == 0, argc > 3 && strcmp(argv[3], "types") == 0 ? 2 : 0);
    if (argc >= 3 && strcmp(argv[1], "ops-count") == 0) return cmd_ops(argv[2], 1, 1);
    if (argc >= 3 && strcmp(argv[1], "ops-test") == 0) return cmd_ops_test(argv[2], argc > 3 && strcmp(argv[3], "update") == 0);
    if (argc >= 3 && strcmp(argv[1], "ops-corpus") == 0) return cmd_ops_corpus(argc - 2, argv + 2);
    if (argc >= 3 && strcmp(argv[1], "an") == 0) return cmd_an(argv[2], argc > 3 && !strcmp(argv[3], "facts"));
    if (argc >= 3 && strcmp(argv[1], "an-test") == 0) return cmd_an_test(argv[2], argc > 3);
    if (argc >= 3 && strcmp(argv[1], "an-corpus") == 0) return cmd_an_corpus(argc - 2, argv + 2);
    if (argc == 4 && strcmp(argv[1], "compile-no-spawn-proofs") == 0) return cmd_compile_no_spawn_proofs(argv[2], argv[3]);
    if (argc == 4 && strcmp(argv[1], "compile-an") == 0) return cmd_compile_an(argv[2], argv[3]);
    if (argc >= 3 && strcmp(argv[1], "test") == 0) {
        tc_conform_set_loader(load_program_quiet);
        return tc_conform_run(argv[2], argc > 3);
    }
    if (argc == 3) {
        if (strcmp(argv[1], "lex") == 0)        return cmd_lex(argv[2]);
        if (strcmp(argv[1], "parse") == 0)      return cmd_parse(argv[2]);
        if (strcmp(argv[1], "parse-expr") == 0) return cmd_parse_expr(argv[2]);
        if (strcmp(argv[1], "parse-type") == 0) return cmd_parse_type(argv[2]);
        if (strcmp(argv[1], "type-expr") == 0)  return cmd_type_expr(argv[2]);
        if (strcmp(argv[1], "lower-type") == 0) return cmd_lower_type(argv[2]);
        if (strcmp(argv[1], "symbols") == 0)    return cmd_symbols(argv[2]);
        if (strcmp(argv[1], "flow-dump") == 0)  return cmd_flow_dump(argv[2]);
        if (strcmp(argv[1], "check") == 0)      return cmd_check(argv[2]);
        if (strcmp(argv[1], "check-mt") == 0)   return cmd_check_mt(argv[2]);
        if (strcmp(argv[1], "expect-compile-error") == 0) return cmd_expect_compile_error(argv[2]);
        if (strcmp(argv[1], "codegen") == 0)    return cmd_codegen(argv[2]);
    }

    fprintf(stderr, "typec-dev: unknown verb '%s'\n\n", argv[1]);
    usage();
    return TYPEC_EXIT_USAGE;
}
