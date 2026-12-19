/* typec — the compiler.
 *
 *   typec <path> [args…]        compile and run it, here, now
 *   typec test [dir]           run the package test suites
 *   typec -c <path> [-o out]    compile only, write a .tvbc
 *   typec --check <path>        type-check only, run nothing
 *   typec --run <file.tvbc>     run bytecode, no compiler involved
 *
 * <path> is a folder holding a module.json, or a single .tc file.
 *
 * The harnesses and the compiler-internals dumps live in `typec-dev`, so none of that is
 * compiled into the binary users get. Shared machinery is in cli.c.
 */
#define _GNU_SOURCE

#include <stdio.h>
#include <string.h>
#include <stdlib.h>

#include "cli.h"
#include "tc_arena.h"
#include "tv_diagnostics.h"

static void usage(void) {
    fprintf(stderr,
        "usage: typec <path> [args…]      compile and run (a folder with module.json, or a .tc file)\n"
        "       typec test [dir]         run *_test.tc files in the configured test folder\n"
        "       typec -c <path> [-o out]  compile only, write a .tvbc\n"
        "       typec --check <path>      type-check only\n"
        "       typec --run <file.tvbc>   run bytecode without compiling\n"
        "\n"
        "Put --no-style-warnings first to hide style warnings.\n"
        "Use --spawn-notes=module|dependencies|all|none before the command to override module.json.\n"
        "Spawn notes apply to source builds and runs. --check stops before spawn analysis.\n\n"
        "exit: 65 did not compile · 70 the bytecode did not load · 64 usage · else the program's own status\n");
}

int main(int argc, char **argv) {
    if (argc == 2 && !strcmp(argv[1], "--diagnostics")) return tv_print_diagnostics();
    tc_arena_stats = getenv("TYPEC_MEM") != NULL;   /* before any arena exists */

    char **original = argv;
    while (argc > 1) {
        if (!strcmp(argv[1], "--no-style-warnings")) cli_suppress_style_warnings();
        else if (!strncmp(argv[1], "--spawn-notes=", 14)) {
            if (!cli_spawn_notes(argv[1] + 14)) { usage(); return TYPEC_EXIT_USAGE; }
        } else break;
        argc--; argv++;
    }
    if (argc < 2) { usage(); return TYPEC_EXIT_USAGE; }

    if (strcmp(argv[1], "-h") == 0 || strcmp(argv[1], "--help") == 0) { usage(); return 0; }

    if (strcmp(argv[1], "--run") == 0) {
        if (argc < 3) { usage(); return TYPEC_EXIT_USAGE; }
        return cmd_run_tvbc(argv[2], argc - 3, argv + 3);
    }

    if (strcmp(argv[1], "--check") == 0) {
        if (argc != 3) { usage(); return TYPEC_EXIT_USAGE; }
        return cmd_check(argv[2]) == 0 ? 0 : TYPEC_EXIT_COMPILE;
    }

    if (strcmp(argv[1], "-c") == 0) {
        if (argc < 3) { usage(); return TYPEC_EXIT_USAGE; }
        const char *out = NULL;
        if (argc >= 5 && strcmp(argv[3], "-o") == 0) out = argv[4];
        else if (argc != 3) { usage(); return TYPEC_EXIT_USAGE; }
        return cmd_compile_only(argv[2], out);
    }

    if (!strcmp(argv[1], "test")) {
        if (argc > 3) { usage(); return TYPEC_EXIT_USAGE; }
        return cmd_package_test(argc == 3 ? argv[2] : ".", (int)(argv - original), original);
    }

    /* Internal child invocation, one independent compiler and VM per suite. */
    if (!strcmp(argv[1], "--test-suite") && argc == 3)
        return cmd_run(argv[2], 0, NULL, 1);

    /* Use ./test for a program directory named test. */
    return cmd_run(argv[1], argc - 2, argv + 2, 0);
}
