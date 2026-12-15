#include "tc_chk.h"
#include "tc_unit.h"

static void once_check(const char *source, const char *const *codes, int ncodes) {
    static const char path[] = "diagnostic-once.tc";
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
    T_ASSERT_EQ_I(cc.errors, ncodes);
    int used[8] = { 0 }, errors = 0;
    for (int i = 0; i < cc.ndiags; i++) {
        if (cc.diags[i].warn) continue;
        errors++;
        int found = 0;
        for (int k = 0; k < ncodes && k < 8 && !found; k++)
            if (!used[k] && strcmp(cc.diags[i].code, codes[k]) == 0) used[k] = found = 1;
        T_ASSERT_EQ_S(found ? "expected" : cc.diags[i].code, "expected");
    }
    T_ASSERT_EQ_I(errors, ncodes);
    tc_check_dispose(&cc);
    tc_scope_prefer_src(NULL, NULL);
    tc_sem_ctx_destroy(&sem);
    tc_arena_destroy(&arena);
}

void suite_diagnostic_once(void) {
    static const char *const nullable_and_const[] = { "TCE09021", "TCE09040" };
    static const char *const nullable[] = { "TCE09021" };
    static const char *const nullable_and_mixed[] = { "TCE09021", "TCE09003" };
    static const char *const ambiguous[] = { "TCE09028" };
    static const char *const no_overload[] = { "TCE09047" };
    static const char *const alias_cycle[] = { "TCE03003" };
    static const char *const infinite[] = { "TCE03002" };
    static const char *const untyped_empty[] = { "TCE10008" };

    once_check("fn f(p: int?) -> void { p += 1 }\nfn main() -> int { return 0 }\n", nullable_and_const, 2);
    once_check("fn f(mut p: int?) -> void { p -= 1 }\nfn main() -> int { return 0 }\n", nullable, 1);
    once_check("fn f(mut p: int?) -> void { p <<= 1 }\nfn main() -> int { return 0 }\n", nullable, 1);
    once_check("fn f(mut p: int?) -> void { p |= 1 }\nfn main() -> int { return 0 }\n", nullable, 1);
    once_check("fn f(p: int?) -> int { let a = p * 2  return 0 }\nfn main() -> int { return 0 }\n", nullable, 1);
    once_check("fn f(p: int?) -> int { let a = 1 + p  return 0 }\nfn main() -> int { return 0 }\n", nullable, 1);
    once_check("fn f(p: int?) -> int { let a = p & 1  return 0 }\nfn main() -> int { return 0 }\n", nullable, 1);
    once_check("fn f(p: int?) -> int { let a = p >> 1  return 0 }\nfn main() -> int { return 0 }\n", nullable, 1);
    once_check("fn f(p: int?) -> int { let a = p < 1  return 0 }\nfn main() -> int { return 0 }\n", nullable, 1);
    once_check("fn f(p: int?) -> int { let a = -p  return 0 }\nfn main() -> int { return 0 }\n", nullable, 1);
    once_check("fn f(mut p: int?) -> void { p++ }\nfn main() -> int { return 0 }\n", nullable, 1);
    once_check("fn f(q: string?) -> int { let a = q + \"b\"  return 0 }\nfn main() -> int { return 0 }\n", nullable, 1);
    once_check("fn f(mut q: string?) -> void { q += \"b\" }\nfn main() -> int { return 0 }\n", nullable, 1);
    once_check("fn f(mut x: int, p: int?) -> void { x += p }\nfn main() -> int { return 0 }\n", nullable, 1);
    once_check("fn f(p: f64?, x: int) -> int { let a = p + x  return 0 }\nfn main() -> int { return 0 }\n", nullable_and_mixed, 2);

    once_check("fn v(x: int) -> int = 5\nfn v(x: string) -> int = 6\n"
               "fn gen<T>(f: fn(x: T) -> int) -> int = 1\n"
               "fn main() -> int { return gen(v) }\n", ambiguous, 1);
    once_check("fn v(x: int) -> int = 5\nfn v(x: string) -> int = 6\n"
               "fn pick(f: fn(x: int) -> int) -> int = 1\nfn pick(f: fn(x: string) -> int) -> int = 2\n"
               "fn main() -> int { return pick(v) }\n", ambiguous, 1);
    once_check("fn v(x: int) -> int = 5\nfn v(x: string) -> int = 6\n"
               "fn two(f: fn(x: int) -> int, n: int) -> int = n\nfn two(f: fn(x: string) -> int, n: string) -> int = 3\n"
               "fn main() -> int { return two(v, true) }\n", no_overload, 1);

    once_check("type Loop = Loop\nfn take(l: Loop) -> int = 0\n"
               "fn main() -> int { let x: Loop = 1  let y: string = x  return take(x) + take(5) }\n", alias_cycle, 1);
    once_check("type Bad = struct { next: Bad }\nfn back(b: Bad) -> Bad = b\n"
               "fn main() -> int { let h: Bad = 1  let n: int = back(h)  return h.next.next }\n", infinite, 1);

    once_check("fn main() -> int { let h = null ?? []  let r: int[] = h  return 0 }\n", untyped_empty, 1);
    once_check("fn f(c: bool) -> int { let x = (if c => [] else []) as int[]  return 0 }\nfn main() -> int { return 0 }\n", untyped_empty, 1);
}
