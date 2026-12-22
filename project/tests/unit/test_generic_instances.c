#include "tc_chk.h"
#include "tc_unit.h"

typedef struct {
    tc_arena arena;
    tc_sem_ctx sem;
    tc_check check;
    tc_module *module;
    tc_scope *scope;
} instance_fixture;

typedef struct {
    const void *source;
    unsigned char *bytes;
    size_t size;
} instance_snapshot;

typedef struct {
    instance_snapshot *items;
    int count, capacity;
} instance_snapshots;

static void instance_remember(instance_snapshots *s, const void *source, size_t size) {
    if (!source || !size) return;
    for (int i = 0; i < s->count; i++) if (s->items[i].source == source) return;
    if (s->count == s->capacity) {
        s->capacity = s->capacity ? s->capacity * 2 : 32;
        s->items = realloc(s->items, sizeof(*s->items) * (size_t)s->capacity);
        if (!s->items) abort();
    }
    unsigned char *bytes = malloc(size);
    if (!bytes) abort();
    memcpy(bytes, source, size);
    s->items[s->count++] = (instance_snapshot){source, bytes, size};
}

static void instance_snapshot_expr(instance_snapshots *, const tc_expr *);
static void instance_snapshot_stmt(instance_snapshots *, const tc_stmt *);

static void instance_snapshot_params(instance_snapshots *s, const tc_param *p, int n) {
    instance_remember(s, p, sizeof(*p) * (size_t)n);
    for (int i = 0; i < n; i++) instance_snapshot_expr(s, p[i].def);
}

static void instance_snapshot_decl(instance_snapshots *s, const tc_decl *d) {
    if (!d) return;
    instance_remember(s, d, sizeof(*d));
    instance_snapshot_params(s, d->params, d->nparams);
    instance_remember(s, d->vars, sizeof(*d->vars) * (size_t)d->nvars);
    for (int i = 0; i < d->nvars; i++) instance_snapshot_expr(s, d->vars[i].init);
    for (int i = 0; i < d->nsubdecls; i++) instance_snapshot_decl(s, d->subdecls[i]);
    instance_snapshot_expr(s, d->body_expr);
    instance_snapshot_stmt(s, d->body_block);
}

static void instance_snapshot_expr(instance_snapshots *s, const tc_expr *e) {
    if (!e) return;
    instance_remember(s, e, sizeof(*e));
    if (e->flow) {
        const tc_flow_use *use = e->flow;
        instance_remember(s, use, sizeof(*use));
        instance_remember(s, use->flow, sizeof(*use->flow));
    }
    instance_snapshot_params(s, e->params, e->nparams);
    instance_snapshot_expr(s, e->a);
    instance_snapshot_expr(s, e->b);
    instance_snapshot_expr(s, e->c);
    for (int i = 0; i < e->nlist; i++) instance_snapshot_expr(s, e->list[i]);
    for (int i = 0; i < e->ncases; i++) {
        instance_snapshot_expr(s, e->cases[i].pat);
        instance_snapshot_expr(s, e->cases[i].guard);
        instance_snapshot_expr(s, e->cases[i].body);
    }
    instance_snapshot_stmt(s, e->block);
}

static void instance_snapshot_stmt(instance_snapshots *s, const tc_stmt *st) {
    if (!st) return;
    instance_remember(s, st, sizeof(*st));
    instance_remember(s, st->vars, sizeof(*st->vars) * (size_t)st->nvars);
    for (int i = 0; i < st->nvars; i++) instance_snapshot_expr(s, st->vars[i].init);
    for (int i = 0; i < st->nstmts; i++) instance_snapshot_stmt(s, st->stmts[i]);
    instance_snapshot_expr(s, st->expr);
    instance_snapshot_expr(s, st->cond);
    instance_snapshot_expr(s, st->update);
    instance_snapshot_expr(s, st->iter);
    instance_snapshot_expr(s, st->iter_end);
    instance_snapshot_expr(s, st->iter_step);
    instance_snapshot_stmt(s, st->then_s);
    instance_snapshot_stmt(s, st->else_s);
    instance_snapshot_stmt(s, st->init);
    instance_snapshot_decl(s, st->fndecl);
    for (int i = 0; i < st->nscases; i++) {
        instance_snapshot_expr(s, st->scases[i].pat);
        instance_snapshot_expr(s, st->scases[i].guard);
        instance_snapshot_expr(s, st->scases[i].body_expr);
        instance_snapshot_stmt(s, st->scases[i].body_block);
    }
}

static void instance_unchanged(instance_snapshots *s) {
    for (int i = 0; i < s->count; i++) {
        T_ASSERT(memcmp(s->items[i].source, s->items[i].bytes, s->items[i].size) == 0);
        free(s->items[i].bytes);
    }
    free(s->items);
}

static void instance_source(tc_decl *d, const char *path) {
    d->src_path = path;
    for (int i = 0; i < d->nsubdecls; i++) instance_source(d->subdecls[i], path);
}

static tc_module *instance_parse(tc_arena *arena, const char *path, const char *source) {
    tc_parser parser;
    tc_parser_init(&parser, arena, path, source, strlen(source));
    tc_module *module = tc_parse_module(&parser);
    T_ASSERT_EQ_I(parser.errors, 0);
    for (int i = 0; i < module->ndecls; i++) instance_source(module->decls[i], path);
    return module;
}

static void instance_begin(instance_fixture *f, const char *source) {
    static const char path[] = "generic-instances.tc";
    tc_arena_init(&f->arena, 4096);
    f->module = instance_parse(&f->arena, path, source);
    tc_sem_ctx_init(&f->sem, &f->arena);
    tc_scope_prefer_src(NULL, NULL);
    f->scope = tc_resolve_module(&f->arena, f->module);
    tc_check_init(&f->check, &f->sem, f->scope, path);
    tc_check_module(&f->check, f->module);
    // Abstract checking still rejects unbounded overloads until the final integration slice.
}

static tc_decl *instance_find(instance_fixture *f, const char *name) {
    for (int i = 0; i < f->module->ndecls; i++) {
        tc_decl *d = f->module->decls[i];
        if (d->name && name_eq(d->name, d->namelen, name, (int)strlen(name))) return d;
    }
    T_ASSERT(0);
    return NULL;
}

static tc_decl *instance_check(instance_fixture *f, const tc_decl *original, tc_sem *arg,
                                tc_arena *arena, tc_check *check) {
    tc_arena_init(arena, 4096);
    tc_check_init(check, &f->sem, f->scope, "caller.tc");
    check->scratch = arena;
    check->module = f->module;
    return tc_check_fn_instance(check, original, &arg, 1);
}

static int instance_has_code(const tc_check *check, const char *code) {
    for (int i = 0; i < check->ndiags; i++)
        if (strcmp(check->diags[i].code, code) == 0) return 1;
    return 0;
}

static void instance_end(instance_fixture *f) {
    tc_check_dispose(&f->check);
    tc_scope_prefer_src(NULL, NULL);
    tc_sem_ctx_destroy(&f->sem);
    tc_arena_destroy(&f->arena);
}

static void instance_selected_overloads(void) {
    instance_fixture f;
    instance_begin(&f,
        "fn choose(x:uint)->uint=x\n"
        "fn choose(x:string)->uint=17u\n"
        "fn target<T>(x:T)->uint=choose(x)\n");
    tc_decl *original = instance_find(&f, "target");
    instance_snapshots snapshot = {0};
    for (int i = 0; i < f.module->ndecls; i++) instance_snapshot_decl(&snapshot, f.module->decls[i]);
    instance_remember(&snapshot, f.scope->syms, sizeof(*f.scope->syms) * (size_t)f.scope->nsyms);
    tc_arena arenas[2]; tc_check checks[2]; tc_decl *copies[2];
    tc_sem_kind kinds[] = {TCS_UINT, TCS_STRING};
    for (int i = 0; i < 2; i++) {
        copies[i] = instance_check(&f, original, tc_sem_prim(&f.sem, kinds[i]), &arenas[i], &checks[i]);
        T_ASSERT(copies[i] && copies[i] != original);
        T_ASSERT_EQ_I(checks[i].errors, 0);
        if (copies[i] && copies[i]->body_expr) {
            T_ASSERT(copies[i]->body_expr != original->body_expr);
            T_ASSERT(copies[i]->body_expr->rdecl == f.module->decls[i]);
            T_ASSERT_EQ_I(((tc_sem *)copies[i]->body_expr->list[0]->sem)->kind, kinds[i]);
            T_ASSERT(copies[i]->body_expr->list[0]->flow != original->body_expr->list[0]->flow);
        }
    }
    if (copies[0] && copies[1]) T_ASSERT(copies[0]->body_expr->rdecl != copies[1]->body_expr->rdecl);
    for (int i = 0; i < 2; i++) { tc_check_dispose(&checks[i]); tc_arena_destroy(&arenas[i]); }
    instance_unchanged(&snapshot);
    instance_end(&f);
}

static void instance_initializer_bodies(void) {
    instance_fixture f;
    instance_begin(&f,
        "fn pick(x:int)->uint=1u\n"
        "fn pick(x:string)->uint=2u\n"
        "cfn gen<K>(a:K, f:fn(K)->uint=fn(x:K)->uint=pick(x))->uint { yield f(a) return 0u }\n"
        "type Box<T> = class {\n"
        "    let f:fn(T)->uint=fn(x:T)->uint=pick(x)\n"
        "    mut fn init(g:fn(T)->uint=fn(x:T)->uint=pick(x)) {}\n"
        "}\n"
        "fn test()->uint {\n"
        "    let a=coro gen<int> let b=coro gen<string>\n"
        "    return a(1)+b(\"two\")+new Box<int>().f(1)+new Box<string>().f(\"two\")\n"
        "}\n");
    T_ASSERT_EQ_I(f.check.errors, 0);
    tc_decl *gen = instance_find(&f, "gen"), *box = instance_find(&f, "Box");
    const tc_method *ctor = &box->aliased->methods[0];
    tc_sem_kind kinds[] = { TCS_INT, TCS_STRING };
    for (int i = 0; i < 2; i++) {
        tc_sem *arg = tc_sem_prim(&f.sem, kinds[i]);
        tc_decl *stream = tc_check_instance_body(&f.check, gen, &arg, 1);
        tc_decl *fields = tc_check_instance_body(&f.check, box, &arg, 1);
        tc_method *init = tc_check_instance_method_body(&f.check, box, ctor, &arg, 1);
        T_ASSERT(stream && stream != gen);
        T_ASSERT(fields && fields != box);
        T_ASSERT(init && init != ctor);
        if (!stream || !fields || !init) continue;
        tc_expr *values[] = { stream->params[1].def, fields->aliased->attrs[0].init, init->params[0].def };
        tc_expr *sources[] = { gen->params[1].def, box->aliased->attrs[0].init, ctor->params[0].def };
        for (int j = 0; j < 3; j++) {
            T_ASSERT(values[j] && values[j] != sources[j]);
            if (!values[j] || !sources[j]) continue;
            const tc_expr *call = values[j]->a;
            T_ASSERT(call && call != sources[j]->a && call->rdecl == f.module->decls[i]);
            T_ASSERT(call && call->nlist == 1 && call->list[0]->sem == arg);
        }
    }
    instance_end(&f);
}

static void instance_result_dependencies(void) {
    instance_fixture f;
    instance_begin(&f,
        "fn convert(x:uint)->uint=x\n"
        "fn convert(x:string)->bool=true\n"
        "fn only(x:uint)->uint=x\n"
        "fn only(x:string)->uint=17u\n"
        "fn target<T>(x:T)->uint { let value=convert(x) return only(value) }\n");
    tc_decl *original = instance_find(&f, "target");
    instance_snapshots snapshot = {0}; instance_snapshot_decl(&snapshot, original);
    for (int i = 0; i < 2; i++) {
        tc_arena arena; tc_check check;
        tc_decl *copy = instance_check(&f, original, tc_sem_prim(&f.sem, i ? TCS_STRING : TCS_UINT), &arena, &check);
        T_ASSERT(copy != NULL);
        if (!i) T_ASSERT_EQ_I(check.errors, 0);
        else {
            T_ASSERT(check.errors > 0);
            T_ASSERT(instance_has_code(&check, "TCE09032"));
            for (int d = 0; d < check.ndiags; d++) T_ASSERT_EQ_S(check.diags[d].path, "generic-instances.tc");
        }
        tc_check_dispose(&check); tc_arena_destroy(&arena);
    }
    instance_unchanged(&snapshot);
    instance_end(&f);
}

static void instance_existing_permissions(void) {
    instance_fixture f;
    instance_begin(&f,
        "type Point=struct { x:int }\n"
        "fn touch(x:uint)->int=0\n"
        "fn touch(mut x:Point)->int=0\n"
        "fn target<T>(x:T)->int { let const held=x return touch(held) }\n");
    tc_type point = { .kind = TC_T_NAME, .name = "Point", .namelen = 5 };
    tc_decl *original = instance_find(&f, "target");
    tc_scope_prefer_src(original->src_path, f.module);
    tc_sem *point_sem = tc_lower_type_scoped(&f.sem, f.scope, &point);
    instance_snapshots snapshot = {0}; instance_snapshot_decl(&snapshot, original);
    for (int i = 0; i < 2; i++) {
        tc_arena arena; tc_check check;
        tc_decl *copy = instance_check(&f, original, i ? point_sem : tc_sem_prim(&f.sem, TCS_UINT), &arena, &check);
        T_ASSERT(copy != NULL);
        if (!i) T_ASSERT_EQ_I(check.errors, 0);
        else T_ASSERT(instance_has_code(&check, "TCE30001") || instance_has_code(&check, "TCE09032"));
        tc_check_dispose(&check); tc_arena_destroy(&arena);
    }
    instance_unchanged(&snapshot);
    instance_end(&f);
}

static void instance_generic_shadowing(void) {
    instance_fixture f;
    instance_begin(&f,
        "fn target<T>(x:T)->T {\n"
        " fn innerGeneric<T>(y:T)->T=y\n"
        " let value=innerGeneric(\"inner\")\n"
        " return x\n"
        "}\n");
    tc_decl *original = instance_find(&f, "target");
    instance_snapshots snapshot = {0}; instance_snapshot_decl(&snapshot, original);
    tc_arena arena; tc_check check;
    tc_decl *copy = instance_check(&f, original, tc_sem_prim(&f.sem, TCS_UINT), &arena, &check);
    T_ASSERT(copy != NULL);
    T_ASSERT_EQ_I(check.errors, 0);
    if (copy && copy->body_block && copy->body_block->nstmts == 3) {
        tc_decl *nested = copy->body_block->stmts[0]->fndecl;
        T_ASSERT(nested != original->body_block->stmts[0]->fndecl);
        T_ASSERT_EQ_I(nested->ngenerics, 1);
        T_ASSERT_EQ_I(((tc_sem *)nested->body_expr->sem)->kind, TCS_NAMED);
        T_ASSERT_EQ_I(((tc_sem *)copy->body_block->stmts[1]->vars[0].init->sem)->kind, TCS_STRING);
        T_ASSERT_EQ_I(((tc_sem *)copy->body_block->stmts[2]->expr->sem)->kind, TCS_UINT);
    } else T_ASSERT(0);
    tc_check_dispose(&check); tc_arena_destroy(&arena);
    instance_unchanged(&snapshot);
    instance_end(&f);
}

static void instance_alias_shadowing(void) {
    instance_fixture f;
    instance_begin(&f,
        "type Alias<T> = T[]\n"
        "fn target<T>(x:T)->string[] {\n"
        " let values:Alias<string> = [\"inner\"]\n"
        " return values\n"
        "}\n");
    tc_decl *original = instance_find(&f, "target");
    tc_decl *alias = instance_find(&f, "Alias");
    instance_snapshots snapshot = {0};
    instance_snapshot_decl(&snapshot, original);
    instance_remember(&snapshot, alias->aliased, sizeof(*alias->aliased));
    tc_arena arena; tc_check check;
    tc_decl *copy = instance_check(&f, original, tc_sem_prim(&f.sem, TCS_UINT), &arena, &check);
    T_ASSERT(copy != NULL);
    T_ASSERT_EQ_I(check.errors, 0);
    if (copy && copy->body_block) {
        tc_sem *result = copy->body_block->stmts[1]->expr->sem;
        T_ASSERT(result && result->kind == TCS_ARRAY);
        if (result && result->kind == TCS_ARRAY) T_ASSERT_EQ_I(result->elem->kind, TCS_STRING);
    }
    tc_check_dispose(&check); tc_arena_destroy(&arena);
    instance_unchanged(&snapshot);
    instance_end(&f);
}

static void instance_nullable_normalization(void) {
    instance_fixture f;
    instance_begin(&f,
        "fn target<T>(x:T)->T? {\n"
        " let value:T?=x\n"
        " return value\n"
        "}\n");
    tc_decl *original = instance_find(&f, "target");
    instance_snapshots snapshot = {0}; instance_snapshot_decl(&snapshot, original);
    tc_sem *nullable = tc_sem_nullable(&f.sem, tc_sem_prim(&f.sem, TCS_UINT));
    for (int i = 0; i < 2; i++) {
        tc_arena arena; tc_check check;
        tc_decl *copy = instance_check(&f, original, i ? tc_sem_prim(&f.sem, TCS_VOID) : nullable, &arena, &check);
        T_ASSERT(copy != NULL);
        if (!i) {
            T_ASSERT_EQ_I(check.errors, 0);
            if (copy && copy->body_block) T_ASSERT(copy->body_block->stmts[1]->expr->sem == nullable);
        } else T_ASSERT(instance_has_code(&check, "TCE03009"));
        tc_check_dispose(&check); tc_arena_destroy(&arena);
    }
    instance_unchanged(&snapshot);
    instance_end(&f);
}

static void instance_namespace_home(void) {
    instance_fixture f;
    instance_begin(&f,
        "fn choose(x:uint)->uint=1u\n"
        "namespace N {\n"
        " fn choose(x:string)->uint=2u\n"
        " fn target<T>(x:T)->uint=choose(x)\n"
        "}\n");
    tc_decl *ns = instance_find(&f, "N");
    tc_decl *original = tc_namespace_child(ns, "target", 6, NULL);
    tc_decl *chosen = tc_namespace_child(ns, "choose", 6, NULL);
    T_ASSERT(original && chosen);
    if (!original || !chosen) { instance_end(&f); return; }
    instance_snapshots snapshot = {0};
    for (int i = 0; i < ns->nsubdecls; i++) instance_snapshot_decl(&snapshot, ns->subdecls[i]);
    instance_remember(&snapshot, f.scope->syms, sizeof(*f.scope->syms) * (size_t)f.scope->nsyms);
    const char *source = tc_scope_cur_src();
    tc_arena arena; tc_check check;
    tc_decl *copy = instance_check(&f, original, tc_sem_prim(&f.sem, TCS_STRING), &arena, &check);
    T_ASSERT(copy && copy->body_expr && copy->body_expr->rdecl == chosen);
    T_ASSERT_EQ_I(check.errors, 0);
    T_ASSERT(tc_scope_cur_src() == source);
    T_ASSERT(check.scope == f.scope && check.global_scope == f.scope && check.module == f.module);
    T_ASSERT_EQ_S(check.path, "caller.tc");
    tc_check_dispose(&check); tc_arena_destroy(&arena);
    instance_unchanged(&snapshot);
    instance_end(&f);
}

static void instance_import_home(void) {
    instance_fixture f;
    tc_arena_init(&f.arena, 4096);
    static const char dependency[] = "dependency.tc", caller[] = "caller.tc";
    tc_module *dep = instance_parse(&f.arena, dependency,
        "local type Payload=string\n"
        "type Bag<T> = fn(Payload)->T\n"
        "fn consume(x:Payload)->uint=9u\n");
    tc_module *user = instance_parse(&f.arena, caller,
        "from dependency import consume, Bag\n"
        "fn target<Payload>(x:Payload)->uint=consume(\"ok\")\n"
        "fn aliasTarget<Payload>(x:Payload)->uint {\n"
        " let f:Bag<uint> = fn(s:string)->uint=7u\n"
        " return f(\"ok\")\n"
        "}\n");
    user->decls[0]->import_src = dependency;
    f.module = tc_arena_alloc(&f.arena, sizeof(*f.module));
    memset(f.module, 0, sizeof(*f.module));
    f.module->ndecls = dep->ndecls + user->ndecls;
    f.module->decls = tc_arena_alloc(&f.arena, sizeof(*f.module->decls) * (size_t)f.module->ndecls);
    memcpy(f.module->decls, dep->decls, sizeof(*dep->decls) * (size_t)dep->ndecls);
    memcpy(f.module->decls + dep->ndecls, user->decls, sizeof(*user->decls) * (size_t)user->ndecls);
    tc_sem_ctx_init(&f.sem, &f.arena);
    tc_scope_prefer_src(NULL, NULL);
    f.scope = tc_resolve_module(&f.arena, f.module);
    tc_check_init(&f.check, &f.sem, f.scope, caller);
    tc_check_module(&f.check, f.module);
    instance_snapshots snapshot = {0};
    for (int i = 0; i < f.module->ndecls; i++) instance_snapshot_decl(&snapshot, f.module->decls[i]);
    instance_remember(&snapshot, f.scope->syms, sizeof(*f.scope->syms) * (size_t)f.scope->nsyms);
    tc_scope_prefer_src(caller, f.module);
    for (int i = 0; i < 2; i++) {
        tc_decl *original = instance_find(&f, i ? "aliasTarget" : "target");
        tc_arena arena; tc_check check;
        tc_decl *copy = instance_check(&f, original, tc_sem_prim(&f.sem, TCS_UINT), &arena, &check);
        T_ASSERT(copy != NULL);
        T_ASSERT_EQ_I(check.errors, 0);
        if (!i && copy) T_ASSERT(copy->body_expr->rdecl == dep->decls[2]);
        if (i && copy && copy->body_block) {
            tc_sem *signature = copy->body_block->stmts[1]->expr->a->sem;
            T_ASSERT(signature && signature->kind == TCS_FUNCTION && signature->nmembers == 1);
            if (signature && signature->kind == TCS_FUNCTION && signature->nmembers == 1)
                T_ASSERT_EQ_I(signature->members[0]->kind, TCS_STRING);
        }
        T_ASSERT(tc_scope_cur_src() == caller);
        T_ASSERT(tc_scope_lookup(f.scope, "consume", 7)->decl == dep->decls[2]);
        tc_check_dispose(&check); tc_arena_destroy(&arena);
    }
    instance_unchanged(&snapshot);
    instance_end(&f);
}

static void instance_namespace_memos(void) {
    instance_fixture f;
    instance_begin(&f,
        "namespace N {\n"
        " let const label:string=\"ok\"\n"
        " fn target<T>(x:T)->string=label\n"
        "}\n");
    tc_decl *ns = instance_find(&f, "N");
    tc_decl *original = tc_namespace_child(ns, "target", 6, NULL);
    T_ASSERT(original != NULL);
    if (!original) { instance_end(&f); return; }
    instance_snapshots snapshot = {0}; instance_snapshot_decl(&snapshot, ns);
    tc_arena arena; tc_check check;
    tc_decl *copy = instance_check(&f, original, tc_sem_prim(&f.sem, TCS_UINT), &arena, &check);
    T_ASSERT_EQ_I(check.errors, 0);
    T_ASSERT(copy && copy->body_expr && ((tc_sem *)copy->body_expr->sem)->kind == TCS_STRING);
    tc_check_dispose(&check); tc_arena_destroy(&arena);
    instance_unchanged(&snapshot);
    instance_end(&f);
}

static void instance_namespace_free_names(void) {
    instance_fixture f;
    instance_begin(&f,
        "namespace N {\n"
        " type Payload=string\n"
        " type Bag<T> = fn(Payload)->T\n"
        " fn consume(x:Payload)->uint=9u\n"
        " fn target<Payload>(x:Payload)->uint {\n"
        "  let f:Bag<uint> = fn(s:string)->uint=7u\n"
        "  return consume(\"ok\")+f(\"ok\")\n"
        " }\n"
        "}\n");
    tc_decl *ns = instance_find(&f, "N");
    tc_decl *original = tc_namespace_child(ns, "target", 6, NULL);
    tc_decl *consume = tc_namespace_child(ns, "consume", 7, NULL);
    T_ASSERT(original && consume);
    if (!original || !consume) { instance_end(&f); return; }
    instance_snapshots snapshot = {0}; instance_snapshot_decl(&snapshot, ns);
    tc_arena arena; tc_check check;
    tc_decl *copy = instance_check(&f, original, tc_sem_prim(&f.sem, TCS_UINT), &arena, &check);
    T_ASSERT_EQ_I(check.errors, 0);
    tc_expr *sum = copy->body_block->stmts[1]->expr;
    T_ASSERT(sum && sum->a && sum->b);
    if (sum && sum->a && sum->b) {
        T_ASSERT(sum->a->rdecl == consume);
        tc_sem *signature = sum->b->a->sem;
        T_ASSERT(signature && signature->kind == TCS_FUNCTION && signature->nmembers == 1);
        if (signature && signature->kind == TCS_FUNCTION && signature->nmembers == 1)
            T_ASSERT_EQ_I(signature->members[0]->kind, TCS_STRING);
    }
    tc_check_dispose(&check); tc_arena_destroy(&arena);
    instance_unchanged(&snapshot);
    instance_end(&f);
}

static void instance_nested_lexical_binding(void) {
    instance_fixture f;
    instance_begin(&f,
        "fn target<T>(x:T)->T {\n"
        " fn inner(y:T)->T=y\n"
        " return inner(x)\n"
        "}\n");
    tc_decl *original = instance_find(&f, "target");
    instance_snapshots snapshot = {0}; instance_snapshot_decl(&snapshot, original);
    const tc_sem_kind kinds[] = { TCS_UINT, TCS_STRING };
    for (int i = 0; i < 2; i++) {
        tc_arena arena; tc_check check;
        tc_decl *copy = instance_check(&f, original, tc_sem_prim(&f.sem, kinds[i]), &arena, &check);
        T_ASSERT_EQ_I(check.errors, 0);
        tc_decl *inner = copy->body_block->stmts[0]->fndecl;
        tc_expr *call = copy->body_block->stmts[1]->expr;
        T_ASSERT(inner != original->body_block->stmts[0]->fndecl && inner->is_nested);
        T_ASSERT(call->rdecl == inner);
        T_ASSERT(inner->body_expr->sem && call->sem);
        if (inner->body_expr->sem && call->sem) {
            T_ASSERT_EQ_I(((tc_sem *)inner->body_expr->sem)->kind, kinds[i]);
            T_ASSERT_EQ_I(((tc_sem *)call->sem)->kind, kinds[i]);
        }
        tc_check_dispose(&check); tc_arena_destroy(&arena);
    }
    instance_unchanged(&snapshot);
    instance_end(&f);
}

static void instance_anonymous_type_lifetime(void) {
    instance_fixture f;
    instance_begin(&f,
        "fn target<T>(x:T)->string {\n"
        " let value: \"left\" | \"right\" = \"left\"\n"
        " return value\n"
        "}\n");
    tc_decl *original = instance_find(&f, "target");
    tc_type *syntax = original->body_block->stmts[0]->vars[0].type;
    instance_snapshots snapshot = {0}; instance_snapshot_decl(&snapshot, original);
    instance_remember(&snapshot, syntax, sizeof(*syntax));
    tc_sem *before = tc_lower_type_scoped(&f.sem, f.scope, syntax);
    tc_arena arena; tc_check check;
    tc_decl *copy = instance_check(&f, original, tc_sem_prim(&f.sem, TCS_UINT), &arena, &check);
    T_ASSERT_EQ_I(check.errors, 0);
    T_ASSERT(copy && copy->body_block->stmts[0]->vars[0].type == syntax);
    T_ASSERT(before->kind == TCS_NOMINAL && before->decl != NULL);
    if (before->kind == TCS_NOMINAL && before->decl)
        T_ASSERT(((tc_decl *)before->decl)->aliased == syntax);
    tc_check_dispose(&check); tc_arena_destroy(&arena);
    T_ASSERT(tc_lower_type_scoped(&f.sem, f.scope, syntax) == before);
    instance_unchanged(&snapshot);
    instance_end(&f);
}

static void instance_registry_contract(void) {
    instance_fixture f;
    instance_begin(&f,
        "fn choose(x:uint)->uint=x\n"
        "fn choose(x:string)->uint=17u\n"
        "fn target<T>(x:T)->uint=choose(x)\n");
    tc_decl *original = instance_find(&f, "target");
    tc_sem *uint_arg = tc_sem_prim(&f.sem, TCS_UINT);
    tc_sem *string_arg = tc_sem_prim(&f.sem, TCS_STRING);
    tc_sem *bool_arg = tc_sem_prim(&f.sem, TCS_BOOL);
    const char *first = "first-caller.tc", *second = "second-caller.tc";
    int initial_errors = f.check.errors;
    instance_snapshots snapshot = {0};
    for (int i = 0; i < f.module->ndecls; i++) instance_snapshot_decl(&snapshot, f.module->decls[i]);
    T_ASSERT(tc_check_instance_body(&f.check, original, &uint_arg, 1) == NULL);
    T_ASSERT(tc_check_instance_request(&f.check, original, &uint_arg, 1, first, 3, 5));
    T_ASSERT(tc_check_instance_request(&f.check, original, &uint_arg, 1, first, 4, 5));
    T_ASSERT(tc_check_instance_request(&f.check, original, &string_arg, 1, first, 5, 5));
    T_ASSERT(tc_check_instance_request(&f.check, original, &bool_arg, 1, first, 10, 5));
    T_ASSERT(tc_check_instance_request(&f.check, original, &bool_arg, 1, second, 10, 5));
    T_ASSERT(tc_check_instance_body(&f.check, original, &uint_arg, 1) == NULL);
    tc_sem *invalid[] = { NULL, tc_sem_named(&f.sem, "T", 1),
                          tc_sem_prim(&f.sem, TCS_ANY), tc_sem_prim(&f.sem, TCS_ERROR) };
    for (int i = 0; i < 4; i++)
        T_ASSERT(!tc_check_instance_request(&f.check, original, &invalid[i], 1, first, 20, 5));
    T_ASSERT(!tc_check_instance_request(&f.check, original, &uint_arg, 0, first, 20, 5));
    tc_check_instances_drain(&f.check);
    T_ASSERT_EQ_I(f.check.errors, initial_errors + 2);
    tc_decl *uint_body = tc_check_instance_body(&f.check, original, &uint_arg, 1);
    tc_decl *string_body = tc_check_instance_body(&f.check, original, &string_arg, 1);
    T_ASSERT(uint_body && string_body && uint_body != string_body && uint_body != original);
    if (uint_body && string_body) {
        T_ASSERT(uint_body->body_expr->rdecl == f.module->decls[0]);
        T_ASSERT(string_body->body_expr->rdecl == f.module->decls[1]);
        T_ASSERT_EQ_I(((tc_sem *)uint_body->body_expr->sem)->kind, TCS_UINT);
    }
    T_ASSERT(tc_check_instance_body(&f.check, original, &bool_arg, 1) == NULL);
    int roots = 0;
    for (int i = 0; i < f.check.ndiags; i++) {
        const tc_diag *d = &f.check.diags[i];
        if (strcmp(d->code, "TCE09032") != 0) continue;
        T_ASSERT_EQ_I(d->line, 10); T_ASSERT_EQ_I(d->col, 5);
        T_ASSERT(d->path == first || d->path == second);
        T_ASSERT(strstr(d->msg, "target") != NULL);
        T_ASSERT(strstr(d->msg, "generic-instances.tc") != NULL ||
                 (d->detail && strstr(d->detail, "generic-instances.tc")));
        roots |= d->path == first ? 1 : 2;
    }
    T_ASSERT_EQ_I(roots, 3);
    T_ASSERT(tc_check_instance_request(&f.check, original, &uint_arg, 1, second, 30, 5));
    tc_check_instances_drain(&f.check);
    T_ASSERT(tc_check_instance_body(&f.check, original, &uint_arg, 1) == uint_body);
    T_ASSERT_EQ_I(f.check.errors, initial_errors + 2);
    instance_unchanged(&snapshot);
    tc_check_instances_dispose(&f.check);
    T_ASSERT(f.check.instances == NULL);
    T_ASSERT(tc_check_instance_body(&f.check, original, &uint_arg, 1) == NULL);
    tc_check_instances_dispose(&f.check);
    instance_end(&f);
}

static void instance_registry_growth(void) {
    instance_fixture f;
    instance_begin(&f, "fn target<A,B>(x:A,y:B)->uint=1u\n");
    tc_decl *original = instance_find(&f, "target");
    instance_snapshots snapshot = {0}; instance_snapshot_decl(&snapshot, original);
    tc_sem *number = tc_sem_prim(&f.sem, TCS_UINT);
    tc_sem *text = tc_sem_prim(&f.sem, TCS_STRING);
    tc_sem *args[2] = { number, number };
    tc_sem *shapes[20];
    for (int i = 0; i < 20; i++) {
        shapes[i] = args[0];
        T_ASSERT(tc_check_instance_request(&f.check, original, args, 2, "growth.tc", (uint32_t)i + 1, 1));
        args[0] = tc_sem_array(&f.sem, args[0]);
    }
    args[0] = number; args[1] = text;
    T_ASSERT(tc_check_instance_request(&f.check, original, args, 2, "copied-args.tc", 1, 1));
    args[0] = tc_sem_prim(&f.sem, TCS_BOOL); args[1] = number;
    tc_sem *deep = number;
    for (int i = 0; i < 300; i++) deep = tc_sem_array(&f.sem, deep);
    args[0] = deep;
    T_ASSERT(tc_check_instance_request(&f.check, original, args, 2, "deep.tc", 1, 1));
    args[0] = tc_sem_array(&f.sem, tc_sem_prim(&f.sem, TCS_ANY));
    T_ASSERT(!tc_check_instance_request(&f.check, original, args, 2, "invalid.tc", 1, 1));
    args[0] = tc_sem_array(&f.sem, tc_sem_named(&f.sem, "Open", 4));
    T_ASSERT(!tc_check_instance_request(&f.check, original, args, 2, "invalid.tc", 2, 1));
    args[0] = deep; args[1] = NULL;
    for (int i = 0; i < 16; i++)
        T_ASSERT(!tc_check_instance_request(&f.check, original, args, 2, "invalid.tc", 3, 1));
    tc_decl generic_type = { .kind = TC_D_TYPE, .ngenerics = 1 };
    args[0] = tc_sem_nominal(&f.sem, &generic_type, "OpenBox", 7); args[1] = number;
    T_ASSERT(!tc_check_instance_request(&f.check, original, args, 2, "invalid.tc", 4, 1));
    tc_check_instances_drain(&f.check);
    T_ASSERT_EQ_I(f.check.errors, 0);
    tc_decl *previous = NULL;
    for (int i = 0; i < 20; i++) {
        args[0] = shapes[i]; args[1] = number;
        tc_decl *body = tc_check_instance_body(&f.check, original, args, 2);
        T_ASSERT(body && body != original && body != previous);
        if (body) T_ASSERT_EQ_I(((tc_sem *)body->body_expr->sem)->kind, TCS_UINT);
        previous = body;
    }
    args[0] = number; args[1] = text;
    tc_decl *retained = tc_check_instance_body(&f.check, original, args, 2);
    T_ASSERT(retained != NULL);
    args[0] = tc_sem_prim(&f.sem, TCS_BOOL); args[1] = number;
    T_ASSERT(tc_check_instance_body(&f.check, original, args, 2) == NULL);
    args[0] = deep;
    T_ASSERT(tc_check_instance_body(&f.check, original, args, 2) != NULL);
    tc_check borrowed = f.check;
    tc_check_instances_dispose(&borrowed);
    T_ASSERT(borrowed.instances == NULL && f.check.instances != NULL);
    args[0] = number; args[1] = text;
    T_ASSERT(tc_check_instance_body(&f.check, original, args, 2) == retained);
    if (retained) T_ASSERT_EQ_I(((tc_sem *)retained->body_expr->sem)->kind, TCS_UINT);
    instance_unchanged(&snapshot);
    tc_check_dispose(&f.check);
    T_ASSERT(f.check.instances == NULL);
    T_ASSERT(tc_check_instance_body(&f.check, original, args, 2) == NULL);
    instance_end(&f);
}

static void instance_diagnostic_paths(void) {
    static const char first[] = "diag-first.tc", second[] = "diag-second.tc";
    for (int parallel = 0; parallel < 2; parallel++) {
        instance_fixture f;
        tc_arena_init(&f.arena, 4096);
        tc_module *a = instance_parse(&f.arena, first, "fn one()->uint=missing\n");
        tc_module *b = instance_parse(&f.arena, second, "fn two()->uint=missing\n");
        f.module = tc_arena_alloc(&f.arena, sizeof(*f.module));
        memset(f.module, 0, sizeof(*f.module));
        f.module->ndecls = 2;
        f.module->decls = tc_arena_alloc(&f.arena, 2 * sizeof(*f.module->decls));
        f.module->decls[0] = a->decls[0]; f.module->decls[1] = b->decls[0];
        tc_sem_ctx_init(&f.sem, &f.arena);
        tc_scope_prefer_src(NULL, NULL);
        f.scope = tc_resolve_module(&f.arena, f.module);
        tc_check_init(&f.check, &f.sem, f.scope, first);
        if (parallel) tc_check_module_mt(&f.check, f.module, 4);
        else tc_check_module(&f.check, f.module);
        T_ASSERT_EQ_I(f.check.errors, 2);
        int paths = 0;
        uint32_t line = 0, col = 0;
        for (int i = 0; i < f.check.ndiags; i++) {
            tc_diag *d = &f.check.diags[i];
            T_ASSERT_EQ_S(d->code, "TCE001");
            if (!i) { line = d->line; col = d->col; }
            else { T_ASSERT_EQ_I(d->line, line); T_ASSERT_EQ_I(d->col, col); }
            paths |= d->path == first ? 1 : d->path == second ? 2 : 0;
        }
        T_ASSERT_EQ_I(paths, 3);
        f.check.cur_decl = NULL;
        tc_scope_prefer_src(first, f.module);
        diag_at(&f.check, 77, 3, TC_RULE_TCE001, "same diagnostic");
        diag_at(&f.check, 77, 3, TC_RULE_TCE001, "same diagnostic");
        char same_file[] = "diag-first.tc";
        tc_scope_prefer_src(same_file, f.module);
        diag_at(&f.check, 77, 3, TC_RULE_TCE001, "same diagnostic");
        T_ASSERT_EQ_I(f.check.errors, 3);
        f.check.path = NULL;
        tc_scope_prefer_src(NULL, NULL);
        diag_at(&f.check, 78, 3, TC_RULE_TCE001, "null path");
        diag_at(&f.check, 78, 3, TC_RULE_TCE001, "null path");
        tc_scope_prefer_src(first, f.module);
        diag_at(&f.check, 78, 3, TC_RULE_TCE001, "null path");
        T_ASSERT_EQ_I(f.check.errors, 5);
        instance_end(&f);
    }
}

static void instance_namespace_home_reuse(void) {
    instance_fixture f;
    instance_begin(&f,
        "namespace Outer {\n"
        " type Value=string\n"
        " namespace Inner { fn target<T>(x:T)->Value=\"ok\" }\n"
        "}\n"
        "fn globalTarget<T>(x:T)->T=x\n");
    tc_decl *outer = instance_find(&f, "Outer");
    tc_decl *inner = tc_namespace_child(outer, "Inner", 5, NULL);
    tc_decl *target = tc_namespace_child(inner, "target", 6, NULL);
    T_ASSERT(target && inner && outer);
    if (!target || !inner || !outer) { instance_end(&f); return; }
    tc_arena scratch; tc_arena_init(&scratch, 4096);
    tc_scope *home = tc_scope_decl_home(&scratch, f.scope, NULL, target);
    T_ASSERT(home->namespace_decl == inner);
    T_ASSERT(home->parent->namespace_decl == outer && home->parent->parent == f.scope);
    T_ASSERT(tc_scope_decl_home(&scratch, f.scope, home, target) == home);
    tc_scope *local = tc_scope_new(&scratch, home);
    tc_sym *shadow = tc_scope_add(local, TC_SYM_TYPE, "Value", 5, NULL);
    shadow->type = tc_sem_prim(&f.sem, TCS_UINT);
    tc_scope *selected = tc_scope_decl_home(&scratch, f.scope, local, target);
    T_ASSERT(selected == home && selected != local);
    T_ASSERT(tc_scope_lookup(selected, "Value", 5)->decl == outer->subdecls[0]);
    T_ASSERT(tc_scope_decl_home(&scratch, f.scope, local, instance_find(&f, "globalTarget")) == f.scope);

    tc_scope *foreign = tc_scope_new(&scratch, NULL);
    tc_scope *foreign_home = tc_scope_decl_home(&scratch, foreign, local, target);
    T_ASSERT(foreign_home != home);
    T_ASSERT(foreign_home->parent->parent == foreign);
    T_ASSERT(tc_scope_decl_home(&scratch, foreign, foreign_home, target) == foreign_home);
    tc_scope *wrong_parent = tc_scope_new(&scratch, home->parent);
    tc_scope *malformed = tc_scope_new(&scratch, wrong_parent);
    malformed->namespace_decl = inner;
    tc_scope *repaired = tc_scope_decl_home(&scratch, f.scope, malformed, target);
    T_ASSERT(repaired != malformed && repaired->parent->parent == f.scope);
    tc_arena_destroy(&scratch);
    instance_end(&f);
}

static void instance_registry_root_identity(void) {
    instance_fixture f;
    instance_begin(&f,
        "fn choose(x:uint)->uint=x\n"
        "fn choose(x:string)->uint=1u\n"
        "fn target<T>(x:T)->uint=choose(x)\n"
        "fn other<T>(x:T)->uint=choose(x)\n");
    tc_decl *target = instance_find(&f, "target"), *other = instance_find(&f, "other");
    tc_sem *bad = tc_sem_prim(&f.sem, TCS_BOOL);
    int initial = f.check.errors;
    char paths[2][20] = { "root-caller.tc", "root-caller.tc" };
    for (int i = 0; i < 80; i++) {
        T_ASSERT(tc_check_instance_request(&f.check, target, &bad, 1, paths[0], (uint32_t)i + 1, 3));
        T_ASSERT(tc_check_instance_request(&f.check, target, &bad, 1, paths[1], (uint32_t)i + 1, 3));
        T_ASSERT(tc_check_instance_request(&f.check, target, &bad, 1, "other-caller.tc", (uint32_t)i + 1, 3));
    }
    T_ASSERT(tc_check_instance_request(&f.check, other, &bad, 1, paths[0], 1, 3));
    f.check.path = NULL;
    T_ASSERT(tc_check_instance_request(&f.check, target, &bad, 1, NULL, 99, 3));
    T_ASSERT(tc_check_instance_request(&f.check, target, &bad, 1, NULL, 99, 3));
    T_ASSERT(tc_check_instance_request(&f.check, target, &bad, 1, paths[0], 99, 3));
    tc_check_instances_drain(&f.check);
    T_ASSERT_EQ_I(f.check.errors, initial + 163);
    int roots = 0, null_paths = 0, other_jobs = 0;
    for (int i = 0; i < f.check.ndiags; i++) {
        const tc_diag *d = &f.check.diags[i];
        if (strcmp(d->code, "TCE09032") != 0) continue;
        roots++;
        if (!d->path) null_paths++;
        if (strstr(d->msg, "'other'")) other_jobs++;
    }
    T_ASSERT_EQ_I(roots, 163);
    T_ASSERT_EQ_I(null_paths, 1);
    T_ASSERT_EQ_I(other_jobs, 1);
    T_ASSERT(tc_check_instance_request(&f.check, target, &bad, 1, paths[1], 80, 3));
    tc_check_instances_drain(&f.check);
    T_ASSERT_EQ_I(f.check.errors, initial + 163);
    instance_end(&f);
}

void suite_generic_instances(void) {
    instance_selected_overloads();
    instance_initializer_bodies();
    instance_result_dependencies();
    instance_existing_permissions();
    instance_generic_shadowing();
    instance_alias_shadowing();
    instance_nullable_normalization();
    instance_namespace_home();
    instance_import_home();
    instance_namespace_memos();
    instance_namespace_free_names();
    instance_nested_lexical_binding();
    instance_anonymous_type_lifetime();
    instance_registry_contract();
    instance_registry_growth();
    instance_diagnostic_paths();
    instance_namespace_home_reuse();
    instance_registry_root_identity();
}
