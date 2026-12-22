#include "tc_chk.h"
#include "tc_unit.h"

typedef struct {
    tc_arena arena;
    tc_sem_ctx sem;
    tc_check check;
} expansion_fixture;

static void expansion_begin(expansion_fixture *f) {
    tc_arena_init(&f->arena, 4096);
    tc_sem_ctx_init(&f->sem, &f->arena);
    tc_check_init(&f->check, &f->sem, NULL, "entry.tc");
}

static void expansion_end(expansion_fixture *f) {
    tc_check_dispose(&f->check);
    tc_sem_ctx_destroy(&f->sem);
    tc_arena_destroy(&f->arena);
}

static tc_decl expansion_function(const char *name, const char *path, uint32_t line,
                                   tc_generic *generics, int count) {
    tc_decl result = {0};
    result.kind = TC_D_FN;
    result.name = name; result.namelen = (int)strlen(name);
    result.src_path = path; result.line = line; result.col = 1;
    result.generics = generics; result.ngenerics = count;
    return result;
}

static void expansion_call(expansion_fixture *f, tc_decl *caller, tc_decl *callee,
                           tc_sem **args, int count, uint32_t line) {
    tc_gbind binds[TC_MAX_GENERICS] = {0};
    T_ASSERT(count <= TC_MAX_GENERICS);
    if (count > TC_MAX_GENERICS) return;
    for (int i = 0; i < count; i++) binds[i].type = args[i];
    f->check.cur_decl = caller;
    record_generic_call(&f->check, callee, binds, count, line, 5);
}

static void expansion_run(expansion_fixture *f, tc_decl **roots, int count, int errors) {
    tc_module module = { .decls = roots, .ndecls = count };
    void *saved = f->check.cur_decl;
    check_expanding_chains(&f->check, &module);
    T_ASSERT(f->check.cur_decl == saved);
    T_ASSERT_EQ_I(f->check.errors, errors);
    T_ASSERT_EQ_I(f->check.ndiags, errors);
    for (int i = 0; i < f->check.ndiags; i++)
        T_ASSERT_EQ_S(f->check.diags[i].code, "TCE06008");
}

static void expansion_cleaned(tc_decl *fn) {
    T_ASSERT(fn->gcalls == NULL);
    T_ASSERT_EQ_I(fn->ngcalls, 0);
    T_ASSERT_EQ_I(fn->gcalls_cap, 0);
}

static void expansion_deep_and_shared(void) {
    expansion_fixture f;
    expansion_begin(&f);
    tc_generic generic = { .name = "T", .namelen = 1 };
    tc_decl deep = expansion_function("deep", "deep.tc", 7, &generic, 1);
    tc_decl *roots[] = { &deep };
    tc_sem types[601] = {0};
    types[0].kind = TCS_NAMED; types[0].name = "T"; types[0].namelen = 1;
    for (int i = 1; i <= 600; i++) {
        types[i].kind = TCS_ARRAY; types[i].elem = &types[i - 1];
    }
    tc_sem *args[] = { &types[600] };
    expansion_call(&f, &deep, &deep, args, 1, 23);
    expansion_run(&f, roots, 1, 1);
    if (f.check.ndiags) {
        T_ASSERT_EQ_S(f.check.diags[0].path, "deep.tc");
        T_ASSERT_EQ_I(f.check.diags[0].line, 23);
        T_ASSERT_EQ_I(f.check.diags[0].col, 5);
    }
    expansion_cleaned(&deep);
    expansion_end(&f);

    expansion_begin(&f);
    tc_decl shared = expansion_function("shared", "dag.tc", 9, &generic, 1);
    roots[0] = &shared;
    tc_sem dag[81] = {0};
    tc_sem *children[80][2];
    dag[0].kind = TCS_UINT;
    for (int i = 1; i <= 80; i++) {
        children[i - 1][0] = children[i - 1][1] = &dag[i - 1];
        dag[i].kind = TCS_TUPLE; dag[i].members = children[i - 1]; dag[i].nmembers = 2;
    }
    args[0] = &dag[80];
    expansion_call(&f, &shared, &shared, args, 1, 17);
    expansion_run(&f, roots, 1, 0);
    expansion_cleaned(&shared);
    expansion_end(&f);
}

static void expansion_parameter_cycles(void) {
    tc_generic generics[] = { { .name = "T", .namelen = 1 }, { .name = "U", .namelen = 1 } };
    tc_sem t = { .kind = TCS_NAMED, .name = "T", .namelen = 1 };
    tc_sem u = { .kind = TCS_NAMED, .name = "U", .namelen = 1 };
    tc_sem scalar = { .kind = TCS_UINT };
    tc_sem array_t = { .kind = TCS_ARRAY, .elem = &t };
    tc_sem array_u = { .kind = TCS_ARRAY, .elem = &u };
    tc_sem nullable_t = { .kind = TCS_NULLABLE, .elem = &t };
    tc_sem foreign = { .kind = TCS_NAMED, .name = "Other", .namelen = 5 };
    tc_sem foreign_array = { .kind = TCS_ARRAY, .elem = &foreign };
    tc_sem *cases[][2] = {
        { &t, &u }, { &u, &t }, { &array_u, &scalar },
        { &scalar, &scalar }, { &nullable_t, &u }, { &foreign_array, &u },
        { &u, &array_t }
    };
    for (int c = 0; c < 7; c++) {
        expansion_fixture f;
        expansion_begin(&f);
        tc_decl fn = expansion_function("cycle", "cycle.tc", 4, generics, 2);
        tc_decl *roots[] = { &fn };
        expansion_call(&f, &fn, &fn, cases[c], 2, 12);
        expansion_run(&f, roots, 1, c == 6);
        expansion_cleaned(&fn);
        expansion_end(&f);
    }
    expansion_fixture f;
    expansion_begin(&f);
    tc_decl fn = expansion_function("alternating", "alternating.tc", 2, generics, 2);
    tc_decl *roots[] = { &fn };
    tc_sem *reset[] = { &scalar, &t };
    expansion_call(&f, &fn, &fn, cases[2], 2, 14);
    expansion_call(&f, &fn, &fn, reset, 2, 15);
    expansion_run(&f, roots, 1, 1);
    expansion_cleaned(&fn);
    expansion_end(&f);
}

static void expansion_cross_module(void) {
    expansion_fixture f;
    expansion_begin(&f);
    tc_generic first_generic = { .name = "T", .namelen = 1 };
    tc_generic second_generic = { .name = "U", .namelen = 1 };
    tc_decl first = expansion_function("first", "first.tc", 4, &first_generic, 1);
    tc_decl second = expansion_function("second", "second.tc", 8, &second_generic, 1);
    tc_sem t = { .kind = TCS_NAMED, .name = "T", .namelen = 1 };
    tc_sem u = { .kind = TCS_NAMED, .name = "U", .namelen = 1 };
    tc_sem array = { .kind = TCS_ARRAY, .elem = &u };
    tc_sem *first_args[] = { &t }, *second_args[] = { &array };
    expansion_call(&f, &first, &second, first_args, 1, 13);
    expansion_call(&f, &second, &first, second_args, 1, 29);
    tc_decl *members[] = { &first };
    tc_decl namespace = { .kind = TC_D_NAMESPACE, .subdecls = members, .nsubdecls = 1 };
    tc_decl *roots[] = { &namespace };
    expansion_run(&f, roots, 1, 1);
    if (f.check.ndiags == 1) {
        T_ASSERT_EQ_S(f.check.diags[0].path, "second.tc");
        T_ASSERT_EQ_I(f.check.diags[0].line, 29);
        T_ASSERT(strstr(f.check.diags[0].msg, "'first'") != NULL);
    }
    expansion_cleaned(&first);
    expansion_cleaned(&second);
    expansion_end(&f);
}

static void expansion_captured_formal(void) {
    expansion_fixture f;
    expansion_begin(&f);
    tc_generic generic = { .name = "T", .namelen = 1 };
    tc_decl outer = expansion_function("outer", "entry.tc", 1, &generic, 1);
    tc_decl inner = expansion_function("inner", "entry.tc", 2, NULL, 0);
    struct tc_nested_home home = { .source = &inner, .outer = &outer };
    inner.is_nested = 1;
    inner.nested_home = &home;
    tc_sem t = { .kind = TCS_NAMED, .name = "T", .namelen = 1 };
    tc_sem array = { .kind = TCS_ARRAY, .elem = &t };
    tc_sem *args[] = { &array };
    tc_decl *roots[] = { &outer };
    f.check.concrete_instance = 1;
    expansion_call(&f, &inner, &outer, args, 1, 3);
    expansion_cleaned(&inner);
    f.check.concrete_instance = 0;
    expansion_call(&f, &inner, &outer, args, 1, 3);
    T_ASSERT_EQ_I(inner.ngcalls, 1);
    expansion_run(&f, roots, 1, 1);
    if (f.check.ndiags == 1) T_ASSERT_EQ_I(f.check.diags[0].line, 3);
    expansion_cleaned(&inner);
    expansion_end(&f);
}

void suite_generic_expansion(void) {
    expansion_captured_formal();
    expansion_deep_and_shared();
    expansion_parameter_cycles();
    expansion_cross_module();
}
