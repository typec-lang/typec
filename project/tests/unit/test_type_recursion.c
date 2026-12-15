#include "tc_chk.h"
#include "tc_unit.h"

static void recursion_source(tc_decl *d, const char *path) {
    d->src_path = path;
    for (int i = 0; i < d->nsubdecls; i++) recursion_source(d->subdecls[i], path);
}

static tc_module *recursion_parse(tc_arena *a, const char *path, const char *source) {
    tc_parser p;
    tc_parser_init(&p, a, path, source, strlen(source));
    tc_module *m = tc_parse_module(&p);
    T_ASSERT_EQ_I(p.errors, 0);
    for (int i = 0; i < m->ndecls; i++) recursion_source(m->decls[i], path);
    return m;
}

static void recursion_check(tc_arena *a, tc_module *m, const char *path,
                            const char *const *error_paths, const int *error_lines, int errors) {
    tc_sem_ctx sem;
    tc_sem_ctx_init(&sem, a);
    tc_scope_prefer_src(NULL, NULL);
    tc_scope *scope = tc_resolve_module(a, m);
    for (int parallel = 0; parallel < 2; parallel++) {
        tc_check cc;
        tc_check_init(&cc, &sem, scope, path);
        if (parallel) tc_check_module_mt(&cc, m, 4);
        else tc_check_module(&cc, m);
        T_ASSERT_EQ_I(cc.errors, errors);
        T_ASSERT_EQ_I(cc.ndiags, errors);
        for (int i = 0; i < errors && i < cc.ndiags; i++) {
            T_ASSERT_EQ_S(cc.diags[i].code, "TCE03002");
            T_ASSERT_EQ_S(cc.diags[i].path, error_paths[i]);
            T_ASSERT_EQ_I(cc.diags[i].line, error_lines[i]);
        }
        tc_check_dispose(&cc);
        tc_scope_prefer_src(NULL, NULL);
    }
    tc_sem_ctx_destroy(&sem);
}

static void recursion_long_lowering(void) {
    tc_arena a;
    tc_arena_init(&a, 4096);
    char source[8192];
    size_t at = (size_t)snprintf(source, sizeof(source),
        "type Node = struct { first: A0?, second: A0? }\n");
    for (int i = 0; i < 95; i++)
        at += (size_t)snprintf(source + at, sizeof(source) - at, "type A%d = A%d\n", i, i + 1);
    snprintf(source + at, sizeof(source) - at, "type A95 = Node\n");
    tc_module *m = recursion_parse(&a, "long-recursion.tc", source);
    tc_sem_ctx sem;
    tc_sem_ctx_init(&sem, &a);
    tc_scope_prefer_src(NULL, NULL);
    tc_scope *scope = tc_resolve_module(&a, m);
    tc_scope_prefer_src("long-recursion.tc", m);
    tc_type node = { .kind = TC_T_NAME, .name = "Node", .namelen = 4 };
    tc_sem *s = tc_lower_type_scoped(&sem, scope, &node);
    T_ASSERT_EQ_I(s->kind, TCS_STRUCT);
    T_ASSERT_EQ_I(s->nmembers, 2);
    if (s->kind == TCS_STRUCT && s->nmembers == 2) {
        T_ASSERT_EQ_I(s->members[0]->kind, TCS_NULLABLE);
        T_ASSERT(s->members[0] == s->members[1]);
        if (s->members[0]->kind == TCS_NULLABLE) {
            T_ASSERT_EQ_I(s->members[0]->elem->kind, TCS_NOMINAL);
            T_ASSERT(s->members[0]->elem->decl == m->decls[0]);
        }
    }
    tc_scope_prefer_src(NULL, NULL);
    tc_sem_ctx_destroy(&sem);
    recursion_check(&a, m, "long-recursion.tc", NULL, NULL, 0);
    tc_arena_destroy(&a);
}

static void recursion_namespaces(void) {
    tc_arena a;
    tc_arena_init(&a, 4096);
    static const char path[] = "namespaces-recursion.tc";
    tc_module *m = recursion_parse(&a, path,
        "type Target = int\n"
        "namespace Outer {\n"
        " type Target = struct { next: Target }\n"
        " namespace Inner { type Alias = Target }\n"
        "}\n"
        "fn main() -> int = 0\n");
    const char *paths[] = { path, path };
    int lines[] = { 3, 4 };
    recursion_check(&a, m, path, paths, lines, 2);
    tc_arena_destroy(&a);

    tc_arena_init(&a, 4096);
    m = recursion_parse(&a, path,
        "namespace Outer {\n"
        " namespace Inner { type Node = struct { next: Outer.Inner.Node? } }\n"
        " type Alias = Inner.Node\n"
        "}\n"
        "fn main() -> int = 0\n");
    recursion_check(&a, m, path, NULL, NULL, 0);
    tc_arena_destroy(&a);
}

static void recursion_import_context(void) {
    tc_arena a;
    tc_arena_init(&a, 4096);
    static const char first[] = "first.tc", second[] = "second.tc", user[] = "user.tc";
    tc_module *parts[3];
    parts[0] = recursion_parse(&a, first,
        "type Node = struct { next: Node }\n"
        "type Wrapper<T> = struct { value: T }\n");
    parts[1] = recursion_parse(&a, second, "type Node = int\n");
    parts[2] = recursion_parse(&a, user,
        "from first import Node as Imported, Wrapper\n"
        "from second import Node\n"
        "type Good = Node\n"
        "type Bad = Wrapper<Imported>\n"
        "fn main() -> int = 0\n");
    parts[2]->decls[0]->import_src = first;
    parts[2]->decls[1]->import_src = second;
    tc_module merged = { 0 };
    for (int p = 0; p < 3; p++) merged.ndecls += parts[p]->ndecls;
    merged.decls = tc_arena_alloc(&a, sizeof(*merged.decls) * (size_t)merged.ndecls);
    int at = 0;
    for (int p = 0; p < 3; p++)
        for (int i = 0; i < parts[p]->ndecls; i++) merged.decls[at++] = parts[p]->decls[i];
    const char *paths[] = { first, user };
    int lines[] = { 1, 4 };
    recursion_check(&a, &merged, user, paths, lines, 2);
    tc_arena_destroy(&a);
}

void suite_type_recursion(void) {
    recursion_long_lowering();
    recursion_namespaces();
    recursion_import_context();
}
