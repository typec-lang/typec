/* Unit: the summaries of the fields a function may write (tc_chk_writes.c), read through the calls the flow facts use. */
#include <string.h>

#include "tc_chk.h"
#include "tc_unit.h"

static const tc_decl *decl_named(const tc_module *m, const char *name) {
    for (int i = 0; i < m->ndecls; i++)
        if (m->decls[i]->name && strlen(name) == (size_t)m->decls[i]->namelen && !memcmp(m->decls[i]->name, name, strlen(name))) return m->decls[i];
    return NULL;
}

static const void *summary_of(const tc_check *cc, const tc_module *m, const char *name) {
    const tc_decl *d = decl_named(m, name);
    T_ASSERT(d != NULL);
    const void *s = d ? tc_writes_of(cc, d) : NULL;
    T_ASSERT(s != NULL);
    return s;
}

static const tc_method *method_of_type(const tc_module *m, const char *type, const char *name) {
    const tc_decl *d = decl_named(m, type);
    for (int i = 0; d && d->aliased && i < d->aliased->nmethods; i++)
        if (strlen(name) == (size_t)d->aliased->methods[i].namelen && !memcmp(d->aliased->methods[i].name, name, strlen(name))) return &d->aliased->methods[i];
    return NULL;
}

static tc_sem *type_named(tc_check *cc, const char *name) {
    tc_type type = { .kind = TC_T_NAME, .name = name, .namelen = (int)strlen(name) };
    return tc_lower_type_scoped(cc->sem, cc->scope, &type);
}

void suite_writes(void) {
    static const char path[] = "writes.tc";
    static const char source[] =
        "type Box = class {\n"
        "    let n: int\n"
        "    let xs: int[]\n"
        "    mut fn init() { this.n = 0  this.xs = [] }\n"
        "    mut fn bump() -> void { this.n = this.n + 1 }\n"
        "    fn size() -> int = this.n\n"
        "}\n"
        "type Other = class { let m: int  mut fn init() { this.m = 0 } }\n"
        "type Pair = struct { a: int[], b: int[] }\n"
        "type Sink = interface { fn keep(xs: int[]) -> void }\n"
        "fn writeTop(mut b: Box) { b.n = 1 }\n"
        "fn viaCall(mut b: Box) { writeTop(b) }\n"
        "fn viaMethod(mut b: Box) { b.bump() }\n"
        "fn push(mut xs: int[]) { xs.push(1) }\n"
        "fn run(f: fn() -> void) { f() }\n"
        "fn viaSink(mut xs: int[], mut s: Sink) { s.keep(xs) }\n"
        "fn quiet() {}\n";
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
    T_ASSERT_EQ_I(cc.errors, 0);
    tc_scope_prefer_src(path, module);

    tc_sem *box = type_named(&cc, "Box"), *other = type_named(&cc, "Other"), *pair = type_named(&cc, "Pair");

    const void *top = summary_of(&cc, module, "writeTop");
    T_ASSERT(tc_writes_field(&cc, top, "n", 1, box));
    T_ASSERT(!tc_writes_field(&cc, top, "xs", 2, box));
    T_ASSERT(!tc_writes_field(&cc, top, "n", 1, other));

    T_ASSERT(tc_writes_field(&cc, summary_of(&cc, module, "viaCall"), "n", 1, box));
    T_ASSERT(tc_writes_field(&cc, summary_of(&cc, module, "viaMethod"), "n", 1, box));
    T_ASSERT(!tc_writes_field(&cc, summary_of(&cc, module, "viaMethod"), "xs", 2, box));
    T_ASSERT(!tc_writes_field(&cc, summary_of(&cc, module, "push"), "n", 1, box));
    T_ASSERT(tc_writes_field(&cc, summary_of(&cc, module, "run"), "n", 1, box));
    T_ASSERT(tc_writes_field(&cc, summary_of(&cc, module, "viaSink"), "m", 1, other));
    T_ASSERT(!tc_writes_field(&cc, summary_of(&cc, module, "quiet"), "n", 1, box));

    const tc_method *bump = method_of_type(module, "Box", "bump"), *size = method_of_type(module, "Box", "size");
    T_ASSERT(bump && tc_writes_field(&cc, tc_writes_of(&cc, bump), "n", 1, box));
    T_ASSERT(size && tc_writes_of(&cc, size) && !tc_writes_field(&cc, tc_writes_of(&cc, size), "n", 1, box));

    T_ASSERT(tc_writes_alias(&cc, box, box));
    T_ASSERT(!tc_writes_alias(&cc, box, other));
    T_ASSERT(tc_writes_alias(&cc, pair, pair));
    T_ASSERT(tc_writes_alias(&cc, NULL, box));

    tc_scope_prefer_src(NULL, NULL);
    tc_check_dispose(&cc);
    tc_arena_destroy(&arena);
}
