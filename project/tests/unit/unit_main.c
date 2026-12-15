/* typec-unit — runs every C-level suite; exits nonzero on any failure.
 * Add a suite: write tests/unit/test_<module>.c with `void suite_<module>(void)`
 * and list it here. The CMake glob picks the file up automatically. */
#include <stdio.h>
#include "tc_unit.h"

int t_checks = 0, t_fails = 0;

void suite_arena(void);
void suite_an_sets(void);
void suite_sem(void);
void suite_manifest(void);
void suite_parse(void);
void suite_irdump(void);
void suite_opt(void);
void suite_flow(void);
void suite_rel(void);
void suite_subst(void);
void suite_explain(void);
void suite_color(void);
void suite_isel(void);
void suite_isel_arith(void);
void suite_isel_float(void);
void suite_isel_left(void);
void suite_isel_array(void);
void suite_isel_strcat(void);
void suite_emit_exit(void);
void suite_emit_const_limit(void);
void suite_forloop(void);
void suite_long_jumps(void);
void suite_type_recursion(void);
void suite_receiver_capture(void);
void suite_static_arguments(void);
void suite_generic_expansion(void);
void suite_const_context(void);
void suite_fn_contract_context(void);
void suite_generic_instances(void);
void suite_struct_layout(void);
void suite_writes(void);
void suite_diag_table(void);
void suite_error_argument(void);
void suite_diagnostic_once(void);

typedef struct { const char *name; void (*fn)(void); } suite;

int spawn_proof_child(int alias);
void test_spawn_proof(const char *self);
static const char *self_path;
static void suite_spawn_proof(void) { test_spawn_proof(self_path); }

int main(int argc, char **argv) {
    if (argc == 3 && !strcmp(argv[1], "--spawn-proof"))
        return spawn_proof_child(!strcmp(argv[2], "alias"));
    self_path = argv[0];
    static const suite suites[] = {
        { "arena",    suite_arena },
        { "analysis-sets", suite_an_sets },
        { "diag-table", suite_diag_table },
        { "sem",      suite_sem },
        { "manifest", suite_manifest },
        { "parse",    suite_parse },
        { "irdump",   suite_irdump },
        { "opt",      suite_opt },
        { "flow",     suite_flow },
        { "rel",      suite_rel },
        { "subst",    suite_subst },
        { "explain",  suite_explain },
        { "color",    suite_color },
        { "isel",     suite_isel },
        { "isel-arith", suite_isel_arith },
        { "isel-float", suite_isel_float },
        { "isel-left",  suite_isel_left },
        { "isel-array", suite_isel_array },
        { "isel-strcat", suite_isel_strcat },
        { "spawn-proof", suite_spawn_proof },
        { "emit-exit", suite_emit_exit },
        { "emit-const-limit", suite_emit_const_limit },
        { "forloop", suite_forloop },
        { "long-jumps", suite_long_jumps },
        { "type-recursion", suite_type_recursion },
        { "receiver-capture", suite_receiver_capture },
        { "static-arguments", suite_static_arguments },
        { "generic-expansion", suite_generic_expansion },
        { "const-context", suite_const_context },
        { "fn-contract-context", suite_fn_contract_context },
        { "generic-instances", suite_generic_instances },
        { "struct-layout", suite_struct_layout },
        { "writes", suite_writes },
        { "error-argument", suite_error_argument },
        { "diagnostic-once", suite_diagnostic_once },
    };
    for (size_t i = 0; i < sizeof suites / sizeof suites[0]; i++) {
        int before = t_fails;
        suites[i].fn();
        printf("  %-10s %s\n", suites[i].name, t_fails == before ? "ok" : "FAILED");
    }
    printf("unit: %d checks, %d failure(s)\n", t_checks, t_fails);
    return t_fails ? 1 : 0;
}
