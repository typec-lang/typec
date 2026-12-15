/* Unit: parser smoke — module shape, the statement-boundary rule, and the enum
 * integer-literal restriction, asserted at the AST level (no checker, no VM). */
#include <stdio.h>
#include <string.h>
#include "tc_arena.h"
#include "tc_ast.h"
#include "tc_parse.h"
#include "tc_unit.h"

static tc_module *parse_src(tc_arena *a, const char *src, int *perrors) {
    tc_parser p;
    tc_parser_init(&p, a, "<unit>", src, strlen(src));
    tc_module *m = tc_parse_module(&p);
    *perrors = p.errors;
    return m;
}

static void extern_headers(void) {
    static const struct { const char *header; int exact_errors; } invalid[] = {
        { "fn bad(value: int) -> int = 99", 1 },
        { "fn bad(value: int) -> int { if true { return value } return 0 }", 1 },
        { "fn bad<T>() -> int", 1 },
        { "fn bad<T>(value: T) -> int", 1 },
        { "cfn bad(value: int) -> int", 1 },
        { "fn +(value: int) -> int", 1 },
        { "fn bad | alias(value: int) -> int", 1 },
        { "static fn bad() -> int", 1 },
        { "let ignored = 1", 0 }
    };
    for (size_t i = 0; i < sizeof(invalid) / sizeof(invalid[0]); i++) {
        char source[512];
        snprintf(source, sizeof(source),
            "extern lib from \"lib\" {\n%s\nfn good() -> void\n}\nfn after() -> int = 42\n", invalid[i].header);
        tc_arena arena; tc_arena_init(&arena, 4096);
        int errors = 0;
        tc_module *module = parse_src(&arena, source, &errors);
        if (invalid[i].exact_errors) T_ASSERT_EQ_I(errors, invalid[i].exact_errors);
        else T_ASSERT(errors > 0);
        T_ASSERT_EQ_I(module->ndecls, 2);
        if (module->ndecls == 2) {
            tc_decl *native = module->decls[0];
            T_ASSERT_EQ_I(native->kind, TC_D_EXTERN);
            int expected_methods = invalid[i].exact_errors ? 2 : 1;
            T_ASSERT_EQ_I(native->nmethods, expected_methods);
            if (native->nmethods == expected_methods) {
                T_ASSERT_EQ_I(native->methods[expected_methods - 1].namelen, 4);
                T_ASSERT(!memcmp(native->methods[expected_methods - 1].name, "good", 4));
            }
            T_ASSERT_EQ_I(module->decls[1]->kind, TC_D_FN);
            T_ASSERT_EQ_I(module->decls[1]->namelen, 5);
            T_ASSERT(!memcmp(module->decls[1]->name, "after", 5));
        }
        tc_arena_destroy(&arena);
    }
    tc_arena arena; tc_arena_init(&arena, 4096);
    int errors = 0;
    tc_module *module = parse_src(&arena,
        "extern lib from \"lib\" { fn read(value: int) -> int fn reset() -> void }\n"
        "fn identity<T>(value: T) -> T = value\n"
        "fn ordinary(value: int = 7) -> int { return value }\n"
        "type Box = class {\n"
        " fn identity<T>(value: T) -> T = value\n"
        " fn ordinary(value: int = 7) -> int { return value }\n"
        " fn +|add(value: int) -> int = value\n"
        "}\n", &errors);
    T_ASSERT_EQ_I(errors, 0);
    T_ASSERT_EQ_I(module->ndecls, 4);
    if (module->ndecls == 4) {
        T_ASSERT_EQ_I(module->decls[1]->ngenerics, 1);
        T_ASSERT(module->decls[2]->params[0].def != NULL);
        tc_type *box = module->decls[3]->aliased;
        T_ASSERT_EQ_I(box->nmethods, 3);
        if (box->nmethods == 3) {
            T_ASSERT_EQ_I(box->methods[0].ngenerics, 1);
            T_ASSERT(box->methods[0].body_expr != NULL);
            T_ASSERT(box->methods[1].params[0].def != NULL);
            T_ASSERT(box->methods[1].body_block != NULL);
            T_ASSERT_EQ_I(box->methods[2].nalts, 1);
            T_ASSERT_EQ_I(box->methods[2].namelen, 1);
            T_ASSERT(box->methods[2].name[0] == '+');
        }
    }
    tc_arena_destroy(&arena);
}

static void permission_headers(void) {
    tc_arena a; tc_arena_init(&a, 4096);
    int errors = 0;
    tc_module *m = parse_src(&a,
        "type I = interface { fn *(a: P) fn * *(a: Q) fn *\t*(a: R) fn *[](i: int) "
        "fn *+(a: P) fn *|(a: P) fn *()(a: P) fn value*() fn *both*() mut fn *put(mut *x*: P) } "
        "fn pure(*x: P, y*: P, *z*: P, f: fn(*P) -> new P) -> new const P = f(x)", &errors);
    T_ASSERT_EQ_I(errors, 0);
    T_ASSERT_EQ_I(m->ndecls, 2);
    if (!errors && m->ndecls == 2) {
        tc_type *t = m->decls[0]->aliased;
        const char *names[] = { "*", "*", "*", "[]", "+", "|", "()", "value", "both", "put" };
        T_ASSERT_EQ_I(t->nmethods, 10);
        for (int i = 0; i < t->nmethods && i < 10; i++) {
            tc_method *method = &t->methods[i];
            T_ASSERT_EQ_I(method->namelen, (int)strlen(names[i]));
            T_ASSERT(!memcmp(method->name, names[i], strlen(names[i])));
            T_ASSERT_EQ_I(method->flows_self, i != 0);
            T_ASSERT_EQ_I(method->is_pure, i != 9);
        }
        if (t->nmethods == 10) {
            tc_param *p = t->methods[9].params;
            T_ASSERT(p && p->flows && p->is_mut);
        }
        tc_decl *d = m->decls[1];
        T_ASSERT(d->ret && d->ret->returns_new);
        T_ASSERT_EQ_I(d->nparams, 4);
        if (d->nparams == 4) {
            for (int i = 0; i < 4; i++) T_ASSERT_EQ_I(d->params[i].flows, i < 3);
            tc_type *ft = d->params[3].type;
            T_ASSERT(ft && ft->kind == TC_T_FN && ft->fn_params && ft->fn_params[0].flows);
            T_ASSERT(ft && ft->ret && ft->ret->returns_new);
        }
    }
    T_ASSERT_EQ_I(m->ndiags, 3);
    for (int i = 0; i < m->ndiags; i++) {
        T_ASSERT(m->diags[i].warn);
        T_ASSERT_EQ_S(m->diags[i].code, "TCW05800");
    }
    m = parse_src(&a, "type Bad = interface { fn **(o: P) -> P }", &errors);
    T_ASSERT_EQ_I(errors, 1);
    T_ASSERT_EQ_I(m->ndiags, 1);
    if (m->ndiags) {
        T_ASSERT_EQ_S(m->diags[0].code, "TCE12006");
        T_ASSERT(strstr(m->diags[0].msg, "fn * *(") != NULL);
    }
    parse_src(&a, "type Bad = interface { fn */**/*(o: P) -> P }", &errors);
    T_ASSERT_EQ_I(errors, 1);
    parse_src(&a, "type Bad = interface { pure fn read() }", &errors);
    T_ASSERT_EQ_I(errors, 1);
    parse_src(&a, "type Bad = class { static mut fn read() {} }", &errors);
    T_ASSERT_EQ_I(errors, 1);
    parse_src(&a, "type Bad = class { static fn *read() {} }", &errors);
    T_ASSERT_EQ_I(errors, 1);
    parse_src(&a, "type Bad = fn(P*) -> P", &errors);
    T_ASSERT(errors > 0);
    tc_arena_destroy(&a);
}

void suite_parse(void) {
    permission_headers();
    extern_headers();
    tc_arena a; tc_arena_init(&a, 0);
    int errs;

    tc_module *m = parse_src(&a,
        "type P = struct { x: int, y: int }\n"
        "fn add(a: int, b: int) -> int = a + b\n"
        "fn main() -> int { return add(1, 2) }\n", &errs);
    T_ASSERT_EQ_I(errs, 0);
    T_ASSERT_EQ_I(m->ndecls, 3);
    T_ASSERT(m->decls[0]->kind == TC_D_TYPE);
    T_ASSERT(m->decls[1]->kind == TC_D_FN);
    T_ASSERT_EQ_I(m->decls[1]->nparams, 2);

    {
        tc_module *fm = parse_src(&a,
            "type F = fn(mut named: int[], string, other: bool) -> named is int[]\n"
            "type C = cfn(value: string) -> string\n"
            "type Empty = fn() -> void\n", &errs);
        T_ASSERT_EQ_I(errs, 0);
        T_ASSERT_EQ_I(fm->ndecls, 3);
        tc_type *f = fm->decls[0]->aliased;
        T_ASSERT(f->kind == TC_T_FN);
        T_ASSERT_EQ_I(f->nfields, 0);
        T_ASSERT_EQ_I(f->nlist, 3);
        T_ASSERT(f->fn_params != NULL);
        if (f->fn_params && f->nlist == 3) {
            T_ASSERT_EQ_I(f->fn_params[0].is_mut, 1);
            T_ASSERT_EQ_I(f->fn_params[0].namelen, 5);
            T_ASSERT(memcmp(f->fn_params[0].name, "named", 5) == 0);
            T_ASSERT(f->fn_params[1].name == NULL);
            T_ASSERT_EQ_I(f->fn_params[1].is_mut, 0);
            T_ASSERT_EQ_I(f->fn_params[2].namelen, 5);
            T_ASSERT(memcmp(f->fn_params[2].name, "other", 5) == 0);
            for (int i = 0; i < f->nlist; i++) {
                T_ASSERT(f->fn_params[i].type == f->list[i]);
                T_ASSERT(f->fn_params[i].def == NULL);
                T_ASSERT(f->fn_params[i].sem == NULL);
            }
        }
        T_ASSERT(f->ret->kind == TC_T_GUARD);
        T_ASSERT_EQ_I(f->ret->namelen, 5);
        T_ASSERT(memcmp(f->ret->name, "named", 5) == 0);
        tc_type *c = fm->decls[1]->aliased;
        T_ASSERT_EQ_I(c->is_cfn, 1);
        T_ASSERT_EQ_I(c->nfields, 0);
        T_ASSERT(c->fn_params != NULL);
        if (c->fn_params) T_ASSERT(c->fn_params[0].type == c->list[0]);
        tc_type *empty = fm->decls[2]->aliased;
        T_ASSERT_EQ_I(empty->nlist, 0);
        T_ASSERT_EQ_I(empty->nfields, 0);
        T_ASSERT(empty->fn_params == NULL);
    }
    {
        char source[4096]; size_t used = 0;
        used += (size_t)snprintf(source, sizeof source, "type Many = fn(");
        for (int i = 0; i < 65; i++)
            used += (size_t)snprintf(source + used, sizeof source - used,
                "%s%sp%d: int", i ? ", " : "", i == 31 || i == 32 || i == 64 ? "mut " : "", i);
        used += (size_t)snprintf(source + used, sizeof source - used, ") -> int\n");
        T_ASSERT(used < sizeof source);
        tc_module *fm = parse_src(&a, source, &errs);
        T_ASSERT_EQ_I(errs, 0);
        tc_type *f = fm->decls[0]->aliased;
        T_ASSERT_EQ_I(f->nlist, 65);
        T_ASSERT_EQ_I(f->nfields, 0);
        T_ASSERT(f->fn_params != NULL);
        if (f->fn_params && f->nlist == 65) {
            for (int i = 0; i < 65; i++) {
                T_ASSERT_EQ_I(f->fn_params[i].is_mut, i == 31 || i == 32 || i == 64);
                T_ASSERT(f->fn_params[i].type == f->list[i]);
            }
            T_ASSERT_EQ_I(f->fn_params[64].namelen, 3);
            T_ASSERT(memcmp(f->fn_params[64].name, "p64", 3) == 0);
        }
    }

    /* Diagnostics anchor on the OPERATOR, not the token after it. The parser consumed
     * `!` / `.` / `?.` and only then built the node, so its position came from the FOLLOWING
     * token — which for an operator last on its line is the NEXT LINE. */
    {
        tc_module *pm = parse_src(&a,
            "fn f(x: int) -> int {\n"      /* line 1 */
            "    let v = x!\n"             /* line 2, `!` at column 14 */
            "    return v\n"               /* line 3 */
            "}\n", &errs);
        T_ASSERT_EQ_I(errs, 0);
        tc_stmt *body = pm->decls[0]->body_block;
        tc_expr *init = body->stmts[0]->vars[0].init;      /* the `x!` node */
        T_ASSERT(init->kind == TC_E_DENULL);
        T_ASSERT_EQ_I(init->line, 2);                       /* not 3 */
        T_ASSERT_EQ_I(init->col, 14);                       /* the `!`, not the next token */
    }
    {
        tc_module *pm = parse_src(&a,
            "type P = struct { p: int }\n"  /* line 1 */
            "fn g(y: P) -> int {\n"         /* line 2 */
            "    let v = y?.p\n"            /* line 3, `?.` at column 14 */
            "    return v\n"
            "}\n", &errs);
        tc_stmt *body = pm->decls[1]->body_block;
        tc_expr *init = body->stmts[0]->vars[0].init;      /* the `y?.p` node */
        T_ASSERT(init->kind == TC_E_MEMBER);
        T_ASSERT_EQ_I(init->line, 3);
        T_ASSERT_EQ_I(init->col, 14);                       /* the `?.`, not `p` at 16 */
    }

    /* `(` on a NEW LINE must not attach as a call (statement boundary rule) */
    parse_src(&a,
        "fn main() -> int {\n"
        "    let x = 1\n"
        "    (x)\n"
        "    return x\n"
        "}\n", &errs);
    T_ASSERT_EQ_I(errs, 0);

    /* `-`, `+`, `!`, `(`, `[`, `++`, `--` first on a new line start a new statement (spec B.4);
     * inside parentheses, brackets or a struct literal the expression goes on */
    {
        const char *starts[] = { "-x", "+x", "!b", "(x)", "[x]", "++x", "--x" };
        for (unsigned i = 0; i < sizeof starts / sizeof starts[0]; ++i) {
            char src[256];
            snprintf(src, sizeof src, "fn f(x: int, b: bool) -> void {\n    g()\n    %s\n}\n", starts[i]);
            tc_module *pm = parse_src(&a, src, &errs);
            T_ASSERT_EQ_I(errs, 0);
            tc_stmt *body = pm->decls[0]->body_block;
            T_ASSERT_EQ_I(body->nstmts, 2);
            if (body->nstmts == 2) T_ASSERT(body->stmts[0]->expr->kind == TC_E_CALL);
        }
        tc_module *pm = parse_src(&a,
            "fn f(x: int) -> int {\n"
            "    let a = (x\n        - 1)\n"
            "    let b = [x\n        + 1]\n"
            "    let c = { v: x\n        - 1 }\n"
            "    let d = g(x\n        - 1)\n"
            "    let e = x -\n        1\n"
            "    return a\n"
            "}\n", &errs);
        T_ASSERT_EQ_I(errs, 0);
        tc_stmt *body = pm->decls[0]->body_block;
        T_ASSERT_EQ_I(body->nstmts, 6);
        if (body->nstmts == 6) {
            T_ASSERT(body->stmts[0]->vars[0].init->kind == TC_E_BINARY);
            T_ASSERT(body->stmts[1]->vars[0].init->list[0]->kind == TC_E_BINARY);
            T_ASSERT(body->stmts[2]->vars[0].init->list[0]->kind == TC_E_BINARY);
            T_ASSERT(body->stmts[3]->vars[0].init->list[0]->kind == TC_E_BINARY);
            T_ASSERT(body->stmts[4]->vars[0].init->kind == TC_E_BINARY);
        }
        pm = parse_src(&a, "fn f(x: int) -> void {\n    let h = (fn() {\n        g()\n        -x\n    })\n}\n", &errs);
        T_ASSERT_EQ_I(errs, 0);
        tc_stmt *lam = pm->decls[0]->body_block->stmts[0]->vars[0].init->block;
        T_ASSERT_EQ_I(lam->nstmts, 2);
    }

    /* enum case values are integer literals, possibly negative (spec 3.1.13) */
    parse_src(&a, "type S = enum { A = -1 }\nfn main() -> int = 0\n", &errs);
    T_ASSERT_EQ_I(errs, 0);
    parse_src(&a, "type S = enum { A = 1.5 }\nfn main() -> int = 0\n", &errs);
    T_ASSERT(errs > 0);
    parse_src(&a, "type S = enum { A = 3, B }\nfn main() -> int = 0\n", &errs);
    T_ASSERT_EQ_I(errs, 0);

    /* a statement select takes block arms only; a receive arm binds a name or `_`; an
     * expression select without a default parses (the checker reports it) */
    parse_src(&a, "fn f(a: channel<int>) -> void { select { v << a { } _ << a { } a >> 1 { } _ { } } }\n", &errs);
    T_ASSERT_EQ_I(errs, 0);
    parse_src(&a, "fn f(a: channel<int>) -> void { select { v << a => 1, _ => 2 } }\n", &errs);
    T_ASSERT_EQ_I(errs, 2);
    parse_src(&a, "fn f(a: channel<int>, x: int[]) -> void { select { x[0] << a { } } }\n", &errs);
    T_ASSERT_EQ_I(errs, 1);
    parse_src(&a, "fn f(a: channel<int>) -> int = select { 5 << a => 1, _ => 0 }\n", &errs);
    T_ASSERT_EQ_I(errs, 1);
    parse_src(&a, "fn f(a: channel<int>) -> int = select { v << a => v }\n", &errs);
    T_ASSERT_EQ_I(errs, 0);

    /* module-level return is the TCE12006 parse diagnostic */
    parse_src(&a, "return 1\n", &errs);
    T_ASSERT(errs > 0);

    /* Rebinding has no separate operator, regardless of the assignment target. */
    {
        const char *invalid[] = {
            "fn f() { let x = 1 x := 2 }",
            "fn f() { let const x = 1 x := 2 }",
            "fn f() { let p = { x: 1 } p.x := 2 }",
            "fn f() { let xs = [1] xs[0] := 2 }",
            "fn f() { let x = 1, y = 2 x = y := 3 }",
            "fn f() { let x = 1\n x :=\n 2\n }"
        };
        for (unsigned i = 0; i < sizeof invalid / sizeof invalid[0]; ++i) {
            parse_src(&a, invalid[i], &errs);
            T_ASSERT_EQ_I(errs, 1);
        }
        parse_src(&a,
            "fn f() { let x = 1, y = 2 x = y = 3 x += 1 "
            "let p = { x: 1 } p.x = x let xs = [1] xs[0] = x }", &errs);
        T_ASSERT_EQ_I(errs, 0);
    }

    tc_arena_destroy(&a);
}
