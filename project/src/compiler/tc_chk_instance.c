#include "tc_chk.h"

typedef enum { COPY_EXPR, COPY_STMT, COPY_DECL } copy_kind;
typedef struct {
    const void *source;
    void *target;
    copy_kind kind;
} copy_entry;
typedef struct {
    tc_arena *arena;
    copy_entry *entries;
    size_t count, capacity;
} body_copy;

static size_t copy_hash(const void *p) {
    uintptr_t n = (uintptr_t)p >> 3;
    return (size_t)((n ^ (n >> 16)) * (uintptr_t)2654435761u);
}

static void copy_grow(body_copy *c) {
    size_t capacity = c->capacity ? c->capacity * 2 : 128;
    if (capacity < c->capacity || capacity > SIZE_MAX / sizeof(copy_entry)) abort();
    copy_entry *entries = calloc(capacity, sizeof(*entries));
    if (!entries) abort();
    for (size_t i = 0; i < c->capacity; i++) {
        if (!c->entries[i].source) continue;
        size_t slot = copy_hash(c->entries[i].source) & (capacity - 1);
        while (entries[slot].source) slot = (slot + 1) & (capacity - 1);
        entries[slot] = c->entries[i];
    }
    free(c->entries);
    c->entries = entries;
    c->capacity = capacity;
}

static void *copy_node(body_copy *c, const void *source, size_t size, copy_kind kind, int *fresh) {
    if (!c->capacity || c->count >= c->capacity / 2) copy_grow(c);
    size_t slot = copy_hash(source) & (c->capacity - 1);
    while (c->entries[slot].source) {
        if (c->entries[slot].source == source) {
            if (c->entries[slot].kind != kind) abort();
            *fresh = 0;
            return c->entries[slot].target;
        }
        slot = (slot + 1) & (c->capacity - 1);
    }
    void *target = tc_arena_alloc(c->arena, size);
    memcpy(target, source, size);
    c->entries[slot] = (copy_entry){ source, target, kind };
    c->count++;
    *fresh = 1;
    return target;
}

static void *copy_array(body_copy *c, const void *source, int count, size_t size) {
    if (!source || count <= 0) return NULL;
    if ((size_t)count > SIZE_MAX / size) abort();
    void *target = tc_arena_alloc(c->arena, (size_t)count * size);
    memcpy(target, source, (size_t)count * size);
    return target;
}

static tc_expr *copy_expr(body_copy *c, const tc_expr *e);
static tc_stmt *copy_stmt(body_copy *c, const tc_stmt *s);
static tc_decl *copy_decl(body_copy *c, const tc_decl *d);

static tc_param *copy_params(body_copy *c, const tc_param *params, int n) {
    tc_param *out = copy_array(c, params, n, sizeof(*out));
    for (int i = 0; i < n; i++) {
        out[i].def = copy_expr(c, params[i].def);
        out[i].sem = NULL;
    }
    return out;
}

static tc_expr **copy_exprs(body_copy *c, tc_expr *const *exprs, int n) {
    tc_expr **out = copy_array(c, exprs, n, sizeof(*out));
    for (int i = 0; i < n; i++) out[i] = copy_expr(c, exprs[i]);
    return out;
}

/* Type syntax stays immutable and outlives the shared semantic context's interned types. */
static tc_expr *copy_expr(body_copy *c, const tc_expr *e) {
    if (!e) return NULL;
    int fresh;
    tc_expr *out = copy_node(c, e, sizeof(*out), COPY_EXPR, &fresh);
    if (!fresh) return out;
    out->sem = NULL;
    out->nctor = NULL; out->nctorlen = 0;
    out->rdecl = NULL; out->rmethod = NULL; out->rstore = NULL; out->pat_type = NULL;
    out->targs = NULL; out->ntargs = 0; out->coro_src = NULL;
    out->flow = NULL; out->is_callee = 0;
    out->end_flow = NULL; out->exhaustive = 0; out->const_truth = 0; out->writes_local = 0;
    out->end_flow = NULL; out->exhaustive = 0; out->const_truth = 0;
    out->a = copy_expr(c, e->a);
    out->b = copy_expr(c, e->b);
    out->c = e->kind == TC_E_ASSIGN || e->kind == TC_E_WHEN ? NULL : copy_expr(c, e->c);
    out->list = copy_exprs(c, e->list, e->nlist);
    out->params = copy_params(c, e->params, e->nparams);
    out->block = copy_stmt(c, e->block);
    out->cases = copy_array(c, e->cases, e->ncases, sizeof(*out->cases));
    for (int i = 0; i < e->ncases; i++) {
        out->cases[i].pat = copy_expr(c, e->cases[i].pat);
        out->cases[i].alts = copy_exprs(c, e->cases[i].alts, e->cases[i].nalts);
        out->cases[i].guard = copy_expr(c, e->cases[i].guard);
        out->cases[i].body = copy_expr(c, e->cases[i].body);
    }
    return out;
}

static tc_vardecl *copy_vars(body_copy *c, const tc_vardecl *vars, int n) {
    tc_vardecl *out = copy_array(c, vars, n, sizeof(*out));
    for (int i = 0; i < n; i++) out[i].init = copy_expr(c, vars[i].init);
    return out;
}

static tc_stmt *copy_stmt(body_copy *c, const tc_stmt *s) {
    if (!s) return NULL;
    int fresh;
    tc_stmt *out = copy_node(c, s, sizeof(*out), COPY_STMT, &fresh);
    if (!fresh) return out;
    out->coro_inst = out->range_sem = NULL;
    out->direct_iter = 0;
    out->flow = NULL; out->end_flow = NULL; out->exhaustive = 0;
    out->stmts = copy_array(c, s->stmts, s->nstmts, sizeof(*out->stmts));
    for (int i = 0; i < s->nstmts; i++) out->stmts[i] = copy_stmt(c, s->stmts[i]);
    out->vars = copy_vars(c, s->vars, s->nvars);
    out->expr = copy_expr(c, s->expr);
    out->cond = copy_expr(c, s->cond);
    out->update = copy_expr(c, s->update);
    out->iter = copy_expr(c, s->iter);
    out->iter_end = copy_expr(c, s->iter_end);
    out->iter_step = copy_expr(c, s->iter_step);
    out->then_s = copy_stmt(c, s->then_s);
    out->else_s = copy_stmt(c, s->else_s);
    out->init = copy_stmt(c, s->init);
    out->fndecl = copy_decl(c, s->fndecl);
    out->scases = copy_array(c, s->scases, s->nscases, sizeof(*out->scases));
    for (int i = 0; i < s->nscases; i++) {
        out->scases[i].pat = copy_expr(c, s->scases[i].pat);
        out->scases[i].guard = copy_expr(c, s->scases[i].guard);
        out->scases[i].alts = copy_exprs(c, s->scases[i].alts, s->scases[i].nalts);
        out->scases[i].body_expr = copy_expr(c, s->scases[i].body_expr);
        out->scases[i].body_block = copy_stmt(c, s->scases[i].body_block);
    }
    return out;
}

static tc_decl *copy_decl(body_copy *c, const tc_decl *d) {
    if (!d) return NULL;
    if (d->kind != TC_D_FN) abort();
    int fresh;
    tc_decl *out = copy_node(c, d, sizeof(*out), COPY_DECL, &fresh);
    if (!fresh) return out;
    out->sem_ret = NULL;
    out->gcalls = NULL; out->ngcalls = out->gcalls_cap = 0;
    out->dup_reported = 0;
    atomic_init(&out->fn_overload_ord, -1);
    out->params = copy_params(c, d->params, d->nparams);
    out->body_expr = copy_expr(c, d->body_expr);
    out->body_block = copy_stmt(c, d->body_block);
    out->opcons = copy_array(c, d->opcons, d->nopcons, sizeof(*out->opcons));
    for (int i = 0; i < d->nopcons; i++) out->opcons[i].expr = copy_expr(c, d->opcons[i].expr);
    return out;
}

static tc_method *copy_method(body_copy *c, const tc_method *m) {
    tc_method *out = tc_arena_alloc(c->arena, sizeof(*out));
    memcpy(out, m, sizeof(*out));
    out->sem_ret = NULL; out->inferring = 0;
    out->exit_flow = NULL; out->end_flow = NULL; out->field_refs = NULL; out->nfield_refs = 0;
    out->params = copy_params(c, m->params, m->nparams);
    out->body_expr = copy_expr(c, m->body_expr);
    out->body_block = copy_stmt(c, m->body_block);
    return out;
}

static tc_scope *copy_scope_to(tc_arena *arena, const tc_scope *source, const tc_scope *stop, tc_scope *tail) {
    if (!source || source == stop) return tail;
    tc_scope *parent = copy_scope_to(arena, source->parent, stop, tail);
    tc_scope *out = tc_scope_new(arena, parent);
    *out = *source;
    out->parent = parent;
    out->arena = arena;
    out->bindings = NULL; out->nbindings = out->bindingcap = 0;
    out->nsyms = out->cap = source->nsyms;
    if (source->nsyms) {
        out->syms = tc_arena_alloc(arena, (size_t)source->nsyms * sizeof(*out->syms));
        memcpy(out->syms, source->syms, (size_t)source->nsyms * sizeof(*out->syms));
    } else out->syms = NULL;
    return out;
}

static tc_scope *copy_scope(tc_arena *arena, const tc_scope *source) {
    return copy_scope_to(arena, source, NULL, NULL);
}

void save_nested_home(tc_check *cc, tc_decl *d, tc_scope *scope) {
    if (!d->src_path) d->src_path = tc_scope_cur_src();
    const tc_decl *outer = cc->cur_decl;
    if (!d->ngenerics && !cc->cur_method && (!outer || (!outer->ngenerics && !outer->nested_home))) return;
    struct tc_nested_home *home = tc_arena_alloc(cc->scratch, sizeof(*home));
    home->source = cc->concrete_instance && d->nested_home ? d->nested_home->source : d;
    home->outer = outer;
    home->method = outer ? NULL : cc->cur_method;
    home->scope = d->ngenerics ? copy_scope_to(cc->scratch, scope, cc->global_scope, NULL) : NULL;
    home->self = cc->this_type;
    home->in_static = cc->in_static;
    d->nested_home = home;
}

static void bind_instance_args(tc_scope *scope, const tc_generic *generics, int n, tc_sem *const *args) {
    for (int i = 0; i < n; i++) {
        tc_sym *binding = tc_scope_add(scope, TC_SYM_TYPE, generics[i].name, generics[i].namelen, NULL);
        if (!binding) abort();
        binding->type = args[i];
    }
}

tc_method *tc_check_method_instance(tc_check *isolated, const tc_decl *cls, const tc_method *method,
                                    tc_sem **args, int nargs) {
    if (!isolated || !isolated->scratch || !cls || !method) abort();
    int nclass = instance_owner_arity(cls, method);
    if (nargs != nclass + method->ngenerics) abort();
    body_copy copy = { .arena = isolated->scratch };
    tc_method *out = copy_method(&copy, method);
    tc_scope *saved_scope = isolated->scope, *saved_global = isolated->global_scope;
    const char *saved_path = isolated->path, *saved_source = tc_scope_cur_src();
    const tc_module *saved_module = tc_scope_cur_module();
    isolated->global_scope = copy_scope(isolated->scratch, saved_global ? saved_global : saved_scope);
    isolated->scope = isolated->global_scope;
    const tc_decl *source = method->lexical_owner ? method->lexical_owner : cls;
    isolated->path = source->src_path ? source->src_path : saved_path;
    tc_scope_prefer_src(source->src_path, isolated->module);
    tc_scope *home = decl_home_scope(isolated, (tc_decl *)source);
    int prototype = source->kind == TC_D_PROTOTYPE;
    tc_type shell = *cls->aliased;
    shell.methods = out; shell.nmethods = 1; shell.nattrs = 0; shell.n_static_blocks = 0;
    tc_decl holder = prototype ? *source : *cls;
    if (prototype) { holder.methods = out; holder.nmethods = 1; }
    else holder.aliased = &shell;
    tc_decl *holder_ptr = &holder;
    tc_module module = { .decls = &holder_ptr, .ndecls = 1 };
    tc_flow_build_module(isolated->scratch, &module);
    tc_dataflow_reset();
    tc_instance_bind binds[2];
    int nb = 0;
    if (nclass) binds[nb++] = (tc_instance_bind){cls->generics, args};
    if (method->ngenerics) binds[nb++] = (tc_instance_bind){method->generics, args + nclass};
    int saved_instance = isolated->concrete_instance;
    isolated->concrete_instance = 1;
    isolated->instance_binds = binds; isolated->ninstance_binds = nb;
    check_method(isolated, (tc_decl *)cls, out, home);
    isolated->instance_binds = NULL; isolated->ninstance_binds = 0;
    isolated->concrete_instance = saved_instance;
    tc_dataflow_reset();
    isolated->scope = saved_scope; isolated->global_scope = saved_global;
    isolated->path = saved_path;
    tc_scope_prefer_src(saved_source, saved_module);
    free(copy.entries);
    return out;
}

static tc_decl *check_field_instance(tc_check *cc, const tc_decl *cls, tc_sem **args) {
    body_copy copy = { .arena = cc->scratch };
    tc_decl *out = tc_arena_alloc(cc->scratch, sizeof(*out));
    *out = *cls;
    tc_type *b = tc_arena_alloc(cc->scratch, sizeof(*b));
    *b = *cls->aliased;
    out->aliased = b;
    b->nmethods = b->n_static_blocks = 0;
    b->attrs = copy_array(&copy, b->attrs, b->nattrs, sizeof(*b->attrs));
    int has_init = 0;
    for (int i = 0; i < b->nattrs; i++) {
        tc_attr *a = &b->attrs[i];
        a->init = a->is_static ? NULL : copy_expr(&copy, a->init);
        if (a->init) { a->sem_type = NULL; has_init = 1; }
    }
    if (!has_init) return out;
    const char *saved_source = tc_scope_cur_src();
    const tc_module *saved_module = tc_scope_cur_module();
    cc->scope = cc->global_scope = copy_scope(cc->scratch, cc->global_scope ? cc->global_scope : cc->scope);
    cc->path = cls->src_path ? cls->src_path : cc->path;
    tc_scope_prefer_src(cls->src_path, cc->module);
    tc_module module = { .decls = &out, .ndecls = 1 };
    tc_flow_build_module(cc->scratch, &module);
    tc_dataflow_reset();
    tc_instance_bind bind = {cls->generics, args};
    cc->concrete_instance = 1;
    cc->instance_binds = &bind; cc->ninstance_binds = 1;
    check_class_initializers(cc, (tc_decl *)cls, b, decl_home_scope(cc, (tc_decl *)cls));
    cc->instance_binds = NULL; cc->ninstance_binds = 0;
    tc_dataflow_reset();
    tc_scope_prefer_src(saved_source, saved_module);
    free(copy.entries);
    return out;
}

tc_decl *tc_check_fn_instance(tc_check *isolated, const tc_decl *original, tc_sem **args, int nargs) {
    if (!isolated || !isolated->scratch || !original || original->kind != TC_D_FN ||
        nargs != original->ngenerics || (nargs && !args)) abort();
    for (int i = 0; i < nargs; i++) if (!args[i]) abort();
    body_copy copy = { .arena = isolated->scratch };
    tc_decl *out = copy_decl(&copy, original);
    out->generics = NULL; out->ngenerics = 0;
    tc_scope *saved_scope = isolated->scope, *saved_global = isolated->global_scope;
    const char *saved_path = isolated->path, *saved_source = tc_scope_cur_src();
    const tc_module *saved_module = tc_scope_cur_module();
    isolated->global_scope = copy_scope(isolated->scratch, saved_global ? saved_global : saved_scope);
    isolated->scope = isolated->global_scope;
    isolated->path = original->src_path ? original->src_path : saved_path;
    tc_scope_prefer_src(original->src_path, isolated->module);
    const struct tc_nested_home *home = original->nested_home;
    tc_scope *outer = home ? copy_scope_to(isolated->scratch, home->scope, NULL, isolated->global_scope) : decl_home_scope(isolated, out);
    tc_scope *parent = tc_scope_new(isolated->scratch, outer);
    bind_instance_args(parent, original->generics, original->ngenerics, args);
    tc_module module = { .decls = &out, .ndecls = 1 };
    tc_flow_build_module(isolated->scratch, &module);
    tc_dataflow_reset();
    int saved_instance = isolated->concrete_instance;
    isolated->concrete_instance = 1;
    isolated->scope = parent;
    for (int i = 0; i < original->nparams; i++) check_instance_types(isolated, original->params[i].type);
    check_instance_types(isolated, original->ret);
    isolated->scope = isolated->global_scope;
    void *saved_this = isolated->this_type;
    int saved_static = isolated->in_static;
    if (home) {
        isolated->this_type = home->self;
        isolated->in_static = home->in_static;
        isolated->lambda_depth++;
    }
    check_fn(isolated, out, parent);
    if (home) {
        isolated->lambda_depth--;
        isolated->this_type = saved_this;
        isolated->in_static = saved_static;
    }
    isolated->concrete_instance = saved_instance;
    tc_dataflow_reset();
    isolated->scope = saved_scope; isolated->global_scope = saved_global;
    isolated->path = saved_path;
    tc_scope_prefer_src(saved_source, saved_module);
    free(copy.entries);
    return out;
}


#define INSTANCE_LIMIT 65536u

typedef enum { INSTANCE_QUEUED, INSTANCE_CHECKING, INSTANCE_CHECKED, INSTANCE_FAILED } instance_status;

typedef struct instance_job {
    const tc_decl *original;          /* the function, or the class of `method` */
    const tc_method *method;
    tc_sem **args;
    int nargs;
    instance_status status;
    tc_arena arena;
    tc_decl *body;
    tc_method *method_body;
    tc_diag *diags;
    int ndiags;
    struct instance_job **deps;       /* the instances this body creates */
    int ndeps, deps_cap;
    unsigned mark;
} instance_job;

typedef struct {
    instance_job *job;
    const char *path;
    uint32_t line, col;
    int reported;
} instance_root;

typedef struct { const tc_decl *original; const tc_method *method; } instance_refusal;

struct tc_instance_registry {
    tc_check *owner;
    instance_job **table, **jobs;
    size_t table_cap, njobs, job_cap;
    instance_root *roots;
    size_t nroots, root_cap;
    size_t *root_table, root_table_cap;
    instance_refusal *refused;        /* expanding generics (TCE06008): never instantiated */
    size_t nrefused, refused_cap;
    int draining;
    unsigned mark;
};

static void *instance_alloc(size_t count, size_t size) {
    if (size && count > SIZE_MAX / size) abort();
    void *result = calloc(count ? count : 1, size ? size : 1);
    if (!result) abort();
    return result;
}

static size_t instance_pointer_hash(const void *pointer) {
    uintptr_t value = (uintptr_t)pointer;
    value ^= value >> 17;
    value *= (uintptr_t)0xed5ad4bbU;
    value ^= value >> 11;
    return (size_t)value;
}

static int instance_concrete(tc_sem *const *args, int nargs) {
    const tc_sem **todo = NULL, **seen = NULL;
    size_t ntodo = 0, todo_cap = 0, nseen = 0, seen_cap = 0;
    int valid = 1;
    for (int i = 0; i < nargs; i++) {
        tc_sem *type = args[i];
        if (!type || type->kind == TCS_ANY || type->kind == TCS_ERROR || type->kind == TCS_NAMED) {
            free(todo);
            return 0;
        }
        if (type->kind >= TCS_PRIM_COUNT) {
            if (!todo) { todo_cap = (size_t)nargs; todo = instance_alloc(todo_cap, sizeof(*todo)); }
            todo[ntodo++] = type;
        }
    }
    while (ntodo && valid) {
        const tc_sem *type = todo[--ntodo];
        if (!type || type->kind == TCS_ANY || type->kind == TCS_ERROR || type->kind == TCS_NAMED) {
            valid = 0; break;
        }
        if (type->kind < TCS_PRIM_COUNT) continue;
        if (!seen_cap || (nseen + 1) * 2 >= seen_cap) {
            size_t cap = seen_cap ? seen_cap * 2 : 16;
            if (cap < seen_cap) abort();
            const tc_sem **next = instance_alloc(cap, sizeof(*next));
            for (size_t i = 0; i < seen_cap; i++) if (seen[i]) {
                size_t slot = instance_pointer_hash(seen[i]) & (cap - 1);
                while (next[slot]) slot = (slot + 1) & (cap - 1);
                next[slot] = seen[i];
            }
            free(seen); seen = next; seen_cap = cap;
        }
        size_t slot = instance_pointer_hash(type) & (seen_cap - 1);
        while (seen[slot] && seen[slot] != type) slot = (slot + 1) & (seen_cap - 1);
        if (seen[slot]) continue;
        seen[slot] = type; nseen++;
        if (type->kind == TCS_NOMINAL) {
            const tc_decl *decl = type->decl;
            if (!decl || (decl->ngenerics > 0 && decl->ngenerics != type->nmembers)) { valid = 0; break; }
        }
        size_t added = (size_t)type->nmembers + (type->elem ? 1u : 0u);
        if (added > SIZE_MAX - ntodo) abort();
        if (ntodo + added > todo_cap) {
            size_t cap = todo_cap ? todo_cap : 16;
            while (cap < ntodo + added) { if (cap > SIZE_MAX / 2) abort(); cap *= 2; }
            const tc_sem **next = instance_alloc(cap, sizeof(*next));
            if (ntodo) memcpy(next, todo, ntodo * sizeof(*todo));
            free(todo); todo = next; todo_cap = cap;
        }
        if (type->elem) todo[ntodo++] = type->elem;
        for (int i = 0; i < type->nmembers; i++) todo[ntodo++] = type->members[i];
    }
    free(todo); free(seen);
    return valid;
}

static size_t instance_key_hash(const tc_decl *original, const tc_method *method, tc_sem *const *args, int nargs) {
    size_t hash = instance_pointer_hash(original) * 33u + instance_pointer_hash(method);
    for (int i = 0; i < nargs; i++) hash = hash * 33u + instance_pointer_hash(args[i]);
    return hash;
}

static instance_job *instance_find_job(const struct tc_instance_registry *registry, const tc_decl *original,
                                        const tc_method *method, tc_sem *const *args, int nargs) {
    if (!registry || !registry->table_cap || nargs < 0 || (nargs && !args)) return NULL;
    size_t slot = instance_key_hash(original, method, args, nargs) & (registry->table_cap - 1);
    while (registry->table[slot]) {
        instance_job *job = registry->table[slot];
        if (job->original == original && job->method == method && job->nargs == nargs &&
            (!nargs || memcmp(job->args, args, (size_t)nargs * sizeof(*args)) == 0)) return job;
        slot = (slot + 1) & (registry->table_cap - 1);
    }
    return NULL;
}

static void instance_grow_table(struct tc_instance_registry *registry) {
    size_t cap = registry->table_cap ? registry->table_cap * 2 : 16;
    if (cap < registry->table_cap) abort();
    instance_job **table = instance_alloc(cap, sizeof(*table));
    for (size_t i = 0; i < registry->njobs; i++) {
        instance_job *job = registry->jobs[i];
        size_t slot = instance_key_hash(job->original, job->method, job->args, job->nargs) & (cap - 1);
        while (table[slot]) slot = (slot + 1) & (cap - 1);
        table[slot] = job;
    }
    free(registry->table); registry->table = table; registry->table_cap = cap;
}

static size_t instance_root_hash(const instance_job *job, const char *path, uint32_t line, uint32_t col) {
    size_t hash = instance_pointer_hash(job);
    hash = hash * 33u + line;
    hash = hash * 33u + col;
    hash = hash * 33u + (path != NULL);
    for (const unsigned char *p = (const unsigned char *)path; p && *p; p++) hash = hash * 33u + *p;
    return hash;
}

static size_t instance_root_slot(const struct tc_instance_registry *registry, const instance_job *job,
                                  const char *path, uint32_t line, uint32_t col, size_t hash) {
    size_t slot = hash & (registry->root_table_cap - 1);
    while (registry->root_table[slot]) {
        const instance_root *root = &registry->roots[registry->root_table[slot] - 1];
        if (root->job == job && root->line == line && root->col == col &&
            (root->path == path || (root->path && path && strcmp(root->path, path) == 0))) break;
        slot = (slot + 1) & (registry->root_table_cap - 1);
    }
    return slot;
}

static void instance_grow_root_table(struct tc_instance_registry *registry) {
    size_t cap = registry->root_table_cap ? registry->root_table_cap * 2 : 16;
    if (cap < registry->root_table_cap) abort();
    size_t *table = instance_alloc(cap, sizeof(*table));
    for (size_t i = 0; i < registry->nroots; i++) {
        const instance_root *root = &registry->roots[i];
        size_t slot = instance_root_hash(root->job, root->path, root->line, root->col) & (cap - 1);
        while (table[slot]) slot = (slot + 1) & (cap - 1);
        table[slot] = i + 1;
    }
    free(registry->root_table); registry->root_table = table; registry->root_table_cap = cap;
}

static struct tc_instance_registry *instance_registry(tc_check *cc) {
    if (!cc->instances) {
        cc->instances = instance_alloc(1, sizeof(*cc->instances));
        cc->instances->owner = cc;
    }
    return cc->instances->owner == cc ? cc->instances : NULL;
}

/* A NULL `method` refuses every instance of `original`. */
void tc_check_instance_refuse(tc_check *cc, const tc_decl *original, const tc_method *method) {
    struct tc_instance_registry *registry = instance_registry(cc);
    if (!registry) return;
    if (registry->nrefused == registry->refused_cap) {
        size_t cap = registry->refused_cap ? registry->refused_cap * 2 : 8;
        instance_refusal *next = instance_alloc(cap, sizeof(*next));
        if (registry->nrefused) memcpy(next, registry->refused, registry->nrefused * sizeof(*next));
        free(registry->refused); registry->refused = next; registry->refused_cap = cap;
    }
    registry->refused[registry->nrefused++] = (instance_refusal){original, method};
}

static int instance_refused(const struct tc_instance_registry *registry, const tc_decl *original, const tc_method *method) {
    if (original->is_nested && original->nested_home) original = original->nested_home->source;
    for (size_t i = 0; i < registry->nrefused; i++)
        if (registry->refused[i].original == original && (!registry->refused[i].method || registry->refused[i].method == method)) return 1;
    return 0;
}

static instance_job *instance_job_get(tc_check *cc, const tc_decl *original, const tc_method *method,
                                      tc_sem *const *args, int nargs) {
    struct tc_instance_registry *registry = instance_registry(cc);
    if (!registry) return NULL;
    instance_job *job = instance_find_job(registry, original, method, args, nargs);
    if (job) return job;
    if (registry->njobs >= INSTANCE_LIMIT || instance_refused(registry, original, method)) return NULL;
    if (!registry->table_cap || (registry->njobs + 1) * 2 >= registry->table_cap) instance_grow_table(registry);
    job = instance_alloc(1, sizeof(*job));
    job->original = original; job->method = method; job->nargs = nargs; job->status = INSTANCE_QUEUED;
    tc_arena_init(&job->arena, 4096);
    job->args = tc_arena_alloc(&job->arena, sizeof(*job->args) * (size_t)(nargs ? nargs : 1));
    if (nargs) memcpy(job->args, args, sizeof(*args) * (size_t)nargs);
    if (registry->njobs == registry->job_cap) {
        size_t cap = registry->job_cap ? registry->job_cap * 2 : 16;
        if (cap < registry->job_cap) abort();
        instance_job **jobs = instance_alloc(cap, sizeof(*jobs));
        if (registry->njobs) memcpy(jobs, registry->jobs, registry->njobs * sizeof(*jobs));
        free(registry->jobs); registry->jobs = jobs; registry->job_cap = cap;
    }
    registry->jobs[registry->njobs++] = job;
    size_t slot = instance_key_hash(original, method, args, nargs) & (registry->table_cap - 1);
    while (registry->table[slot]) slot = (slot + 1) & (registry->table_cap - 1);
    registry->table[slot] = job;
    return job;
}

static void instance_add_root(tc_check *cc, instance_job *job, const char *path, uint32_t line, uint32_t col) {
    struct tc_instance_registry *registry = cc->instances;
    const char *source = path ? path : cc->path;
    if (!registry->root_table_cap) instance_grow_root_table(registry);
    size_t hash = instance_root_hash(job, source, line, col);
    size_t slot = instance_root_slot(registry, job, source, line, col, hash);
    if (registry->root_table[slot]) return;
    if (registry->nroots + 1 >= registry->root_table_cap / 2) {
        instance_grow_root_table(registry);
        slot = instance_root_slot(registry, job, source, line, col, hash);
    }
    if (registry->nroots == registry->root_cap) {
        size_t cap = registry->root_cap ? registry->root_cap * 2 : 16;
        if (cap < registry->root_cap) abort();
        instance_root *roots = instance_alloc(cap, sizeof(*roots));
        if (registry->nroots) memcpy(roots, registry->roots, registry->nroots * sizeof(*roots));
        free(registry->roots); registry->roots = roots; registry->root_cap = cap;
    }
    registry->roots[registry->nroots++] = (instance_root){job, source, line, col, 0};
    registry->root_table[slot] = registry->nroots;
}

int tc_check_instance_request(tc_check *cc, const tc_decl *original, tc_sem *const *args, int nargs,
                              const char *path, uint32_t line, uint32_t col) {
    if (!cc || !original || original->kind != TC_D_FN || original->is_nested ||
        original->ngenerics <= 0 || nargs != original->ngenerics || !args || !instance_concrete(args, nargs)) return 0;
    instance_job *job = instance_job_get(cc, original, NULL, args, nargs);
    if (!job) return 0;
    instance_add_root(cc, job, path, line, col);
    return 1;
}

/* One body being walked for the instances it creates: a root call site, or an edge from `from`.
 * With `edge`, a generic body is walked for its symbolic uses instead (tc_check_instances_edges). */
typedef struct {
    tc_check *cc;
    instance_job *from;
    const char *path;
    tc_instance_edge edge;
    void *ctx;
    const tc_decl *caller;
    const tc_method *caller_method;
} instance_scan;

static void scan_use(instance_scan *x, const tc_expr *e, const tc_decl *original, const tc_method *method,
                     tc_sem *const *args, int nargs) {
    if (x->edge) {
        if (x->caller) x->edge(x->ctx, x->caller, x->caller_method, e->line, e->col, original, method, args, nargs);
        return;
    }
    if (!instance_concrete(args, nargs)) return;
    instance_job *job = instance_job_get(x->cc, original, method, args, nargs);
    if (!job) return;
    if (!x->from) { instance_add_root(x->cc, job, x->path, e->line, e->col); return; }
    instance_job *from = x->from;
    for (int i = 0; i < from->ndeps; i++) if (from->deps[i] == job) return;
    if (from->ndeps == from->deps_cap) {
        int cap = from->deps_cap ? from->deps_cap * 2 : 8;
        instance_job **deps = instance_alloc((size_t)cap, sizeof(*deps));
        if (from->ndeps) memcpy(deps, from->deps, (size_t)from->ndeps * sizeof(*deps));
        free(from->deps); from->deps = deps; from->deps_cap = cap;
    }
    from->deps[from->ndeps++] = job;
}

static int class_declares(const tc_decl *cls, const tc_method *m) {
    if (!cls || cls->kind != TC_D_TYPE || !cls->aliased || cls->aliased->kind != TC_T_CLASS) return 0;
    return m->lexical_owner == cls;
}

static int struct_prototype_declares(tc_check *cc, const tc_decl *cls, const tc_method *m) {
    if (!cls || cls->kind != TC_D_TYPE || !cls->aliased) return 0;
    const tc_decl *owner = m->lexical_owner;
    return owner && owner->kind == TC_D_PROTOTYPE && owner->namelen == cls->namelen &&
           memcmp(owner->name, cls->name, (size_t)cls->namelen) == 0 && proto_target_decl(cc, (tc_decl *)owner) == cls;
}

static void scan_class_use(instance_scan *x, const tc_expr *e, tc_sem *t);

static void scan_method_use(instance_scan *x, const tc_expr *e, tc_sem *recv, const tc_method *m) {
    if (recv && recv->kind == TCS_NULLABLE) recv = recv->elem;
    if (!recv || (recv->kind != TCS_NOMINAL && recv->kind != TCS_STRUCT) || (!m->body_expr && !m->body_block)) return;
    const tc_decl *cls = recv->decl;
    if (!cls || cls->kind != TC_D_TYPE || (!m->ngenerics && !cls->ngenerics)) return;
    if (!m->is_static && cls->ngenerics && cls->aliased && cls->aliased->kind == TC_T_CLASS) {
        scan_class_use(x, e, recv);
        if (!m->ngenerics) return;
    }
    if (!class_declares(cls, m) && !struct_prototype_declares(x->cc, cls, m)) return;
    int nclass = instance_owner_arity(cls, m);
    if ((recv->kind == TCS_NOMINAL ? recv->nmembers : 0) != nclass || e->ntargs != m->ngenerics) return;
    int nargs = nclass + m->ngenerics;
    if (!nargs) return;
    tc_sem **args = instance_alloc((size_t)nargs, sizeof(*args));
    for (int i = 0; i < nclass; i++) args[i] = recv->members[i];
    for (int i = 0; i < m->ngenerics; i++) args[nclass + i] = e->targs[i];
    scan_use(x, e, cls, m, args, nargs);
    free(args);
}

static void scan_struct_use(instance_scan *x, const tc_expr *e, tc_sem *recv, const char *nm, int nl) {
    if (recv && recv->kind == TCS_NULLABLE) recv = recv->elem;
    if (!recv || (recv->kind != TCS_NOMINAL && recv->kind != TCS_STRUCT) || !x->cc->module) return;
    const tc_decl *cls = recv->decl;
    if (!cls || cls->kind != TC_D_TYPE || (!cls->ngenerics && !e->ntargs) || !cls->aliased ||
        (cls->aliased->kind != TC_T_STRUCT && cls->aliased->kind != TC_T_NAME)) return;
    const tc_module *mod = x->cc->module;
    for (int i = 0; i < mod->ndecls; i++) {
        const tc_decl *d = mod->decls[i];
        if (!d || d->kind != TC_D_PROTOTYPE || d->namelen != cls->namelen || memcmp(d->name, cls->name, (size_t)cls->namelen) ||
            proto_target_decl(x->cc, (tc_decl *)d) != cls) continue;
        for (int k = 0; k < d->nmethods; k++)
            if (tc_method_answers_to(&d->methods[k], nm, nl)) scan_method_use(x, e, recv, &d->methods[k]);
    }
}

static void scan_adoptions(instance_scan *x, const tc_expr *use, const tc_decl *cls, tc_sem *host) {
    const tc_type *b = cls->aliased;
    if (!b->n_impl_supers || b->n_impl_supers > b->nsupers) return;
    tc_gbind binds[TC_MAX_GENERICS];
    int nb = host ? nominal_arg_binds(host, binds) : 0;
    for (int i = b->nsupers - b->n_impl_supers; i < b->nsupers; i++) {
        tc_type *sup = b->supers[i];
        if (!sup) continue;
        tc_sem *t = lower_decl_type(x->cc, (tc_decl *)cls, sup);
        if (nb) t = tc_subst(x->cc->sem, t, binds, nb);
        const tc_decl *impl = t && t->kind == TCS_NOMINAL ? t->decl : NULL;
        if (!impl || !impl->aliased || impl->aliased->kind != TC_T_IMPL || !impl->ngenerics || impl->ngenerics != t->nmembers) continue;
        tc_expr site = { .line = sup->line, .col = sup->col };
        for (int j = 0; j < impl->aliased->nmethods; j++) {
            const tc_method *m = &impl->aliased->methods[j];
            if (cls->ngenerics && m->is_static != (host == NULL)) continue;
            if (!m->ngenerics && (m->body_expr || m->body_block))
                scan_use(x, use ? use : &site, impl, m, t->members, t->nmembers);
        }
    }
}

static void scan_class_use(instance_scan *x, const tc_expr *e, tc_sem *t) {
    if (!t || t->kind != TCS_NOMINAL || !t->nmembers) return;
    const tc_decl *cls = t->decl;
    if (!cls || cls->kind != TC_D_TYPE || !cls->aliased || cls->aliased->kind != TC_T_CLASS ||
        t->nmembers != cls->ngenerics) return;
    scan_use(x, e, cls, NULL, t->members, t->nmembers);
    if (x->edge) scan_adoptions(x, e, cls, t);
}

static void scan_class_bodies(instance_scan *x, const instance_job *job) {
    const tc_decl *cls = job->original;
    tc_expr site = { .line = cls->line, .col = cls->col };
    if (cls->aliased->n_impl_supers) {
        tc_sem *t = tc_sem_nominal_g(x->cc->sem, (tc_decl *)cls, cls->name, cls->namelen, job->args, job->nargs);
        scan_adoptions(x, &site, cls, t);
    }
    for (int i = 0; i < cls->aliased->nmethods; i++) {
        const tc_method *m = &cls->aliased->methods[i];
        if (!m->is_static && !m->ngenerics && (m->body_expr || m->body_block)) scan_use(x, &site, cls, m, job->args, job->nargs);
    }
}

static void scan_stmt(instance_scan *x, const tc_stmt *s);
static void scan_params(instance_scan *x, const tc_param *params, int n);

static void scan_expr(instance_scan *x, const tc_expr *e) {
    if (!e) return;
    if ((e->kind == TC_E_CALL || e->kind == TC_E_IDENT || e->kind == TC_E_MEMBER) && e->rdecl && e->ntargs > 0) {
        const tc_decl *d = e->rdecl;
        if (d->kind == TC_D_FN && (!d->is_nested || d->nested_home) && d->ngenerics == e->ntargs)
            scan_use(x, e, d, NULL, (tc_sem *const *)e->targs, e->ntargs);
    }
    const tc_method *method = e->kind == TC_E_WHEN || e->kind == TC_E_MEMBER ? NULL : e->rmethod;
    if (!method && e->kind == TC_E_CALL && e->a && e->a->kind == TC_E_MEMBER) method = e->a->rmethod;
    if (method) {
        const tc_expr *recv = method_receiver(e);
        if (e->kind == TC_E_ASSIGN && recv && recv->kind == TC_E_INDEX) recv = recv->a;
        if (recv) scan_method_use(x, e, recv->sem, method);
    }
    if (e->rstore && e->rstore->rmethod && e->a && e->a->a)
        scan_method_use(x, e->rstore, e->a->a->sem, e->rstore->rmethod);
    if (e->kind == TC_E_NEW) scan_class_use(x, e, e->sem);
    if (e->kind == TC_E_CALL && !method && e->a && e->a->kind == TC_E_MEMBER && e->a->a)
        scan_struct_use(x, e, e->a->a->sem, e->a->name, e->a->namelen);
    if (e->kind == TC_E_INDEX && e->a && !e->rmethod) scan_struct_use(x, e, e->a->sem, "[]", 2);
    if (e->kind == TC_E_BINARY && e->a && !e->rmethod) {
        int nl; const char *nm = tc_op_method_name(e->op, &nl);
        if (nm) scan_struct_use(x, e, e->a->sem, nm, nl);
    }
    if (e->kind == TC_E_ASSIGN && e->c) {
        scan_expr(x, e->c);
    } else {
        scan_expr(x, e->a);
        scan_expr(x, e->b);
        if (e->kind != TC_E_WHEN) scan_expr(x, e->c);
    }
    for (int i = 0; i < e->nlist; i++) scan_expr(x, e->list[i]);
    scan_params(x, e->params, e->nparams);
    scan_stmt(x, e->block);
    for (int i = 0; i < e->ncases; i++) {
        if (e->kind == TC_E_SELECT) scan_expr(x, e->cases[i].pat);
        scan_expr(x, e->cases[i].guard);
        for (int j = 0; j < e->cases[i].nalts; j++) scan_expr(x, e->cases[i].alts[j]);
        scan_expr(x, e->cases[i].body);
    }
}

static void scan_params(instance_scan *x, const tc_param *params, int n) {
    for (int i = 0; i < n; i++) scan_expr(x, params[i].def);
}

static void scan_stmt(instance_scan *x, const tc_stmt *s) {
    if (!s) return;
    for (int i = 0; i < s->nstmts; i++) scan_stmt(x, s->stmts[i]);
    for (int i = 0; i < s->nvars; i++) scan_expr(x, s->vars[i].init);
    scan_expr(x, s->expr); scan_expr(x, s->cond); scan_expr(x, s->update);
    if (s->iter && !s->is_range && s->iterator_sem) {
        tc_sem *coll = s->iter->sem;
        if (coll && coll->kind == TCS_NULLABLE) coll = coll->elem;
        scan_class_use(x, s->iter, coll);
        if (s->iterator_sem != coll) scan_class_use(x, s->iter, s->iterator_sem);
    }
    scan_expr(x, s->iter); scan_expr(x, s->iter_end); scan_expr(x, s->iter_step);
    scan_stmt(x, s->then_s); scan_stmt(x, s->else_s); scan_stmt(x, s->init);
    if (s->fndecl && (!s->fndecl->ngenerics || x->edge)) {
        instance_scan child = *x;
        if (s->fndecl->ngenerics) {
            child.caller = s->fndecl;
            child.caller_method = NULL;
        }
        scan_params(&child, s->fndecl->params, s->fndecl->nparams);
        scan_expr(&child, s->fndecl->body_expr);
        scan_stmt(&child, s->fndecl->body_block);
    }
    for (int i = 0; i < s->nscases; i++) {
        if (s->kind == TC_S_SELECT) scan_expr(x, s->scases[i].pat);
        scan_expr(x, s->scases[i].guard);
        for (int j = 0; j < s->scases[i].nalts; j++) scan_expr(x, s->scases[i].alts[j]);
        scan_expr(x, s->scases[i].body_expr);
        scan_stmt(x, s->scases[i].body_block);
    }
}

static void scan_method(instance_scan *x, const tc_method *m) {
    scan_params(x, m->params, m->nparams);
    scan_expr(x, m->body_expr);
    scan_stmt(x, m->body_block);
}

static void scan_decl(instance_scan *x, const tc_decl *d) {
    if (!d) return;
    x->path = d->src_path ? d->src_path : x->cc->path;
    switch (d->kind) {
        case TC_D_FN:
            if (d->ngenerics) return;
            scan_params(x, d->params, d->nparams);
            scan_expr(x, d->body_expr);
            scan_stmt(x, d->body_block);
            break;
        case TC_D_LET:
            for (int i = 0; i < d->nvars; i++) scan_expr(x, d->vars[i].init);
            break;
        case TC_D_NAMESPACE:
            for (int i = 0; i < d->nsubdecls; i++) scan_decl(x, d->subdecls[i]);
            break;
        case TC_D_PROTOTYPE:
            for (int i = 0; i < d->nmethods; i++) if (!d->methods[i].ngenerics) scan_method(x, &d->methods[i]);
            break;
        case TC_D_TYPE: {
            const tc_type *b = d->aliased;
            if (!b || (b->kind != TC_T_CLASS && b->kind != TC_T_IMPL)) return;
            if (b->kind == TC_T_CLASS) scan_adoptions(x, NULL, d, NULL);
            for (int i = 0; i < b->nattrs; i++)
                if (!d->ngenerics || b->attrs[i].is_static) scan_expr(x, b->attrs[i].init);
            for (int i = 0; i < b->nmethods; i++) {
                const tc_method *m = &b->methods[i];
                if ((!d->ngenerics || (m->is_static && b->kind == TC_T_CLASS)) && !m->ngenerics) scan_method(x, m);
            }
            for (int i = 0; i < b->n_static_blocks; i++) scan_stmt(x, b->static_blocks[i]);
            break;
        }
        default: break;
    }
}

void tc_check_instances_scan(tc_check *cc, const tc_module *m) {
    instance_scan x = { cc, NULL, cc->path, NULL, NULL, NULL, NULL };
    for (int i = 0; i < m->ndecls; i++) scan_decl(&x, m->decls[i]);
}

static void edges_method(instance_scan *x, const tc_decl *cls, const tc_method *m) {
    if (!m->body_expr && !m->body_block) return;
    x->caller = cls->ngenerics || m->ngenerics ? cls : NULL;
    x->caller_method = m;
    scan_method(x, m);
}

static void edges_decl(instance_scan *x, const tc_decl *d) {
    if (!d) return;
    x->path = d->src_path ? d->src_path : x->cc->path;
    switch (d->kind) {
        case TC_D_FN:
            x->caller = d->ngenerics ? d : NULL;
            x->caller_method = NULL;
            scan_params(x, d->params, d->nparams);
            scan_expr(x, d->body_expr);
            scan_stmt(x, d->body_block);
            break;
        case TC_D_NAMESPACE:
            for (int i = 0; i < d->nsubdecls; i++) edges_decl(x, d->subdecls[i]);
            break;
        case TC_D_PROTOTYPE: {
            const tc_decl *target = proto_target_decl(x->cc, (tc_decl *)d);
            if (!target || target->kind != TC_D_TYPE) return;
            for (int i = 0; i < d->nmethods; i++) edges_method(x, target, &d->methods[i]);
            break;
        }
        case TC_D_TYPE:
            if (!d->aliased || (d->aliased->kind != TC_T_CLASS && d->aliased->kind != TC_T_IMPL)) return;
            if (d->ngenerics) {
                x->caller = d; x->caller_method = NULL;
                for (int i = 0; i < d->aliased->nattrs; i++)
                    if (!d->aliased->attrs[i].is_static) scan_expr(x, d->aliased->attrs[i].init);
            }
            for (int i = 0; i < d->aliased->nmethods; i++) edges_method(x, d, &d->aliased->methods[i]);
            break;
        default: break;
    }
}

/* The instances generic bodies create, with their symbolic type arguments: the edges the drain
 * follows, given to the expanding-instantiation pass (check_expanding_chains). */
void tc_check_instances_edges(tc_check *cc, const tc_module *m, tc_instance_edge edge, void *ctx) {
    instance_scan x = { cc, NULL, cc->path, edge, ctx, NULL, NULL };
    for (int i = 0; i < m->ndecls; i++) edges_decl(&x, m->decls[i]);
}

static int body_reported(const tc_check *cc, const tc_diag *inner) {
    for (int i = 0; i < cc->ndiags; i++) {
        const tc_diag *d = &cc->diags[i];
        if (!d->warn && d->line == inner->line && d->col == inner->col &&
            (d->path == inner->path || (d->path && inner->path && strcmp(d->path, inner->path) == 0))) return 1;
    }
    return 0;
}

static tc_diag *void_on_line(tc_check *cc, const instance_root *root) {
    for (int i = 0; i < cc->ndiags; i++) {
        tc_diag *d = &cc->diags[i];
        if (d->rule == TC_RULE_EXPR_VOID_VALUE && d->line == root->line &&
            (d->path == root->path || (d->path && root->path && strcmp(d->path, root->path) == 0))) return d;
    }
    return NULL;
}

static void instance_report_job(tc_check *cc, const instance_root *root, const instance_job *job) {
    const char *name = job->method ? job->method->name : job->original->name;
    int namelen = job->method ? job->method->namelen : job->original->namelen;
    for (int i = 0; i < job->ndiags; i++) {
        const tc_diag *inner = &job->diags[i];
        if (inner->warn || inner->rule == TC_RULE_MUTABILITY_CONST_ESCAPE || body_reported(cc, inner)) continue;
        int read = inner->rule == TC_RULE_EXPR_VOID_VALUE;
        if (read || inner->rule == TC_RULE_TYPE_NULLABLE_VOID) {
            tc_diag *same = read ? void_on_line(cc, root) : NULL;
            if (same && strncmp(same->msg, "instance ", 9) != 0)
                snprintf(same->msg, sizeof same->msg, "instance '%.*s': %.150s (line %u)", namelen, name, inner->msg, inner->line);
            else if (!same)
                diag_at(cc, root->line, root->col, inner->rule, "instance '%.*s': %.150s (line %u)", namelen, name, inner->msg, inner->line);
            continue;
        }
        int before = cc->ndiags;
        diag_at(cc, root->line, root->col, inner->rule, "instance '%.*s': %s", namelen, name, inner->msg);
        if (cc->ndiags == before) continue;
        const char *path = inner->path ? inner->path : "<unknown>";
        const char *detail = inner->detail ? inner->detail : "";
        size_t size = strlen(path) + strlen(inner->msg) + strlen(detail) + 96;
        char *context = instance_alloc(size, 1);
        snprintf(context, size, "  in generic body at %s:%u:%u: %s: %s\n%s",
                 path, inner->line, inner->col, inner->code, inner->msg, detail);
        cc->last_diag->detail = context;
    }
}

static void instance_report(tc_check *cc, const instance_root *root) {
    struct tc_instance_registry *registry = cc->instances;
    const char *saved_source = tc_scope_cur_src();
    const tc_module *saved_module = tc_scope_cur_module();
    void *saved_decl = cc->cur_decl;
    cc->cur_decl = NULL;
    tc_scope_prefer_src(root->path, cc->module);
    unsigned mark = ++registry->mark;
    size_t cap = 16, n = 0;
    instance_job **todo = instance_alloc(cap, sizeof(*todo));
    root->job->mark = mark;
    todo[n++] = root->job;
    while (n) {
        instance_job *job = todo[--n];
        instance_report_job(cc, root, job);
        for (int i = 0; i < job->ndeps; i++) {
            if (job->deps[i]->mark == mark) continue;
            job->deps[i]->mark = mark;
            if (n == cap) {
                instance_job **next = instance_alloc(cap * 2, sizeof(*next));
                memcpy(next, todo, cap * sizeof(*next));
                free(todo); todo = next; cap *= 2;
            }
            todo[n++] = job->deps[i];
        }
    }
    free(todo);
    cc->cur_decl = saved_decl;
    tc_scope_prefer_src(saved_source, saved_module);
}

void tc_check_instances_drain(tc_check *cc) {
    struct tc_instance_registry *registry = cc ? cc->instances : NULL;
    if (!registry) return;
    if (registry->owner != cc || registry->draining) abort();
    registry->draining = 1;
    for (size_t i = 0; i < registry->njobs; i++) {
        instance_job *job = registry->jobs[i];
        if (job->status != INSTANCE_QUEUED) continue;
        job->status = INSTANCE_CHECKING;
        tc_check isolated;
        tc_check_init(&isolated, cc->sem, cc->global_scope ? cc->global_scope : cc->scope, cc->path);
        isolated.scratch = &job->arena;
        isolated.module = cc->module; isolated.builtins = cc->builtins;
        isolated.writes = cc->writes;
        if (job->method) job->method_body = tc_check_method_instance(&isolated, job->original, job->method, job->args, job->nargs);
        else if (job->original->kind == TC_D_TYPE) job->body = check_field_instance(&isolated, job->original, job->args);
        else job->body = tc_check_fn_instance(&isolated, job->original, job->args, job->nargs);
        job->diags = isolated.diags; job->ndiags = isolated.ndiags;
        job->status = isolated.errors ? INSTANCE_FAILED : INSTANCE_CHECKED;
        isolated.diags = NULL; isolated.ndiags = isolated.diag_cap = 0;
        isolated.writes = NULL;
        tc_check_dispose(&isolated);
        instance_scan x = { cc, job, cc->path, NULL, NULL, NULL, NULL };
        if (job->method) scan_method(&x, job->method_body);
        else if (job->original->kind == TC_D_TYPE) {
            scan_class_bodies(&x, job);
            tc_type *b = job->body->aliased;
            for (int k = 0; k < b->nattrs; k++) scan_expr(&x, b->attrs[k].init);
        } else { scan_params(&x, job->body->params, job->body->nparams); scan_expr(&x, job->body->body_expr); scan_stmt(&x, job->body->body_block); }
    }
    for (size_t i = 0; i < registry->nroots; i++) {
        instance_root *root = &registry->roots[i];
        if (root->reported) continue;
        if (root->job->status != INSTANCE_CHECKED && root->job->status != INSTANCE_FAILED) abort();
        instance_report(cc, root);
        root->reported = 1;
    }
    registry->draining = 0;
}

tc_decl *tc_check_instance_body(const tc_check *cc, const tc_decl *original, tc_sem *const *args, int nargs) {
    instance_job *job = instance_find_job(cc ? cc->instances : NULL, original, NULL, args, nargs);
    return job && job->status == INSTANCE_CHECKED ? job->body : NULL;
}

tc_method *tc_check_instance_method_body(const tc_check *cc, const tc_decl *cls, const tc_method *method, tc_sem *const *args, int nargs) {
    instance_job *job = instance_find_job(cc ? cc->instances : NULL, cls, method, args, nargs);
    return job && job->status == INSTANCE_CHECKED ? job->method_body : NULL;
}

int tc_check_instance_count(const tc_check *cc) {
    return cc && cc->instances ? (int)cc->instances->njobs : 0;
}

int tc_check_instance_at(const tc_check *cc, int i, tc_instance_view *out) {
    const instance_job *job = cc->instances->jobs[i];
    *out = (tc_instance_view){ job->original, job->method, job->args, job->nargs, job->body, job->method_body };
    return job->status == INSTANCE_CHECKED;
}

void tc_check_instances_dispose(tc_check *cc) {
    struct tc_instance_registry *registry = cc ? cc->instances : NULL;
    if (!registry) return;
    cc->instances = NULL;
    if (registry->owner != cc) return;
    if (registry->draining) abort();
    for (size_t i = 0; i < registry->njobs; i++) {
        instance_job *job = registry->jobs[i];
        for (int d = 0; d < job->ndiags; d++) free(job->diags[d].detail);
        free(job->diags);
        free(job->deps);
        tc_arena_destroy(&job->arena);
        free(job);
    }
    free(registry->jobs); free(registry->table); free(registry->roots); free(registry->root_table);
    free(registry->refused); free(registry);
}
