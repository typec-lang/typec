#include "tc_chk.h"
#include "tc_unit.h"

/* An argument that already has an error, passed to a type parameter, reports its own error only:
 * it is not taken for an inbox (no TCE34016 on the same line). */
void suite_error_argument(void) {
    static const char path[] = "error-argument.tc";
    static const char source[] =
        "fn idf<T>(x: T) -> T = x\n"
        "fn main() -> int {\n"
        "    let a = idf(if true => 1 else \"s\")\n"
        "    let b = idf<int>({})\n"
        "    return 0\n"
        "}\n";
    static const char *const codes[] = { "TCE09010", "TCE10013" };
    tc_arena arena; tc_arena_init(&arena, 4096);
    tc_parser parser; tc_parser_init(&parser, &arena, path, source, strlen(source));
    tc_module *module = tc_parse_module(&parser);
    T_ASSERT_EQ_I(parser.errors, 0);
    for (int i = 0; i < module->ndecls; i++) module->decls[i]->src_path = path;
    tc_sem_ctx sem; tc_sem_ctx_init(&sem, &arena);
    tc_scope_prefer_src(NULL, NULL);
    tc_scope *scope = tc_resolve_module(&arena, module);
    tc_check cc; tc_check_init(&cc, &sem, scope, path);
    tc_check_module(&cc, module);
    T_ASSERT_EQ_I(cc.errors, 2);
    int errors = 0;
    for (int i = 0; i < cc.ndiags; i++) {
        if (cc.diags[i].warn) continue;
        if (errors < 2) {
            T_ASSERT_EQ_S(cc.diags[i].code, codes[errors]);
            T_ASSERT_EQ_I(cc.diags[i].line, (uint32_t)(3 + errors));
        }
        errors++;
    }
    T_ASSERT_EQ_I(errors, 2);
    tc_check_dispose(&cc);
    tc_scope_prefer_src(NULL, NULL);
    tc_sem_ctx_destroy(&sem);
    tc_arena_destroy(&arena);
}
