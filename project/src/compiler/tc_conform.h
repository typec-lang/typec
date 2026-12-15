/**
 * tc_conform.h - Native conformance runner over the inline-annotated corpus.
 *
 * Parses `/// @Error(TCEnnn)`, `/// @NoError`, `/// @Warn(...)`, `/// @NoWarn(...)`, `/// @Type(...)`
 * annotations from each `.tc` file, runs the full pipeline (parse → resolve →
 * check), and compares emitted diagnostics to the assertions. Files split into:
 *   - positive (no `@Error` annotation) → should check clean (false-positive metric)
 *   - negative (has `@Error`)            → the expected code(s) should be emitted
 */

#ifndef TC_CONFORM_H
#define TC_CONFORM_H

#include "tc_arena.h"
#include "tc_ast.h"

/* The program loader (root file + every `from … import` module, merged; the CLI's load_program).
 * Installed by main so a corpus file with imports is checked exactly like `typec check` checks it —
 * a multi-file inline test can then assert cross-file rules. NULL = parse the one file only. */
typedef tc_module *(*tc_conform_loader)(tc_arena *a, const char *path, int *errors, int *out_nfiles);
void tc_conform_set_loader(tc_conform_loader loader);

/* A reporter runs after the check of each file and may replace the records of `cc` with its own:
 * the annotations are then matched against what it left there. NULL = the checker's own records. */
struct tc_check;
typedef void (*tc_conform_reporter)(struct tc_check *cc, tc_module *m);
void tc_conform_set_reporter(tc_conform_reporter reporter);

/* Run on a file or directory (recursive). Prints a summary; returns 0 if all pass. */
int tc_conform_run(const char *path, int verbose);

#endif /* TC_CONFORM_H */
