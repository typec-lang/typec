/**
 * tc_resolve.c - Scopes, symbol tables, name resolution. See tc_resolve.h.
 */

#include "tc_resolve.h"

#include <stdio.h>
#include <string.h>

#include "tc_flow.h"
#include "tc_sync.h"

/* ----- scopes ---------------------------------------------------------- */

/* Multi-file builds merge every file's declarations into ONE module scope, so two files may bind
 * the same name (`local type Packet` in producer.tc and in consumer.tc; a user's `Comparable`
 * beside std's `Comparable<T>`). Resolution is per FILE (see tc_resolve.h): a symbol declared in the
 * current file wins; else the one the current file imports the name from; else the first one another
 * file may export (never a `local` of another file — visibility proper is name_visible in the
 * checker). Thread-local: bodies are checked and lowered by several worker threads at once. */
static TC_TLS const char *tl_prefer_src;
static TC_TLS const tc_module *tl_prefer_mod;
void tc_scope_prefer_src(const char *src, const tc_module *m) { tl_prefer_src = src; tl_prefer_mod = m; }
const char *tc_scope_cur_src(void) { return tl_prefer_src; }
const tc_module *tc_scope_cur_module(void) { return tl_prefer_mod; }

/* Does the current file import `name` (or everything) from the module whose file is `from`? */
static int imported_from(const char *name, int len, const char *from) {
    const tc_module *m = tl_prefer_mod;
    if (!m || !from) return 0;
    int found = 0;                     /* every import that supplies the name is used: a `*` beside a named one */
    for (int i = 0; i < m->ndecls; i++) {
        tc_decl *d = m->decls[i];
        if (!d || d->kind != TC_D_IMPORT || d->src_path != tl_prefer_src || d->import_src != from) continue;
        if (d->import_implicit) continue;          /* the parser's import serves `shared` and `when`, not a written name */
        if (d->import_all) { atomic_store_explicit(&d->import_all_used, 1, memory_order_relaxed); found = 1; continue; }
        for (int k = 0; k < d->nimports; k++) {
            const char *bn = d->imports[k].alias ? d->imports[k].alias : d->imports[k].name;
            int bnl = d->imports[k].alias ? d->imports[k].aliaslen : d->imports[k].namelen;
            if (bnl == len && memcmp(bn, name, (size_t)len) == 0) {
                atomic_store_explicit(&d->imports[k].used, 1, memory_order_relaxed);
                found = 1;
            }
        }
    }
    return found;
}

tc_scope *tc_scope_new(tc_arena *a, tc_scope *parent) {
    tc_scope *s = tc_arena_alloc(a, sizeof(tc_scope));
    memset(s, 0, sizeof(*s));
    s->arena = a;
    s->parent = parent;
    return s;
}

int tc_sym_is_local(const tc_sym *y) {
    if (y->kind == TC_SYM_FN && y->noverloads > 0) {
        for (int o = 0; o < y->noverloads; o++) if (!y->overloads[o]->is_local) return 0;
        return 1;
    }
    return y->is_local || (y->decl && y->decl->is_local);
}

int tc_sym_in_reach(const tc_sym *y) {
    const char *use = tl_prefer_src; const tc_module *m = tl_prefer_mod;
    if (!y || !y->decl || !y->decl->src_path || !use || !m) return 1;
    const char *def = y->decl->src_path;
    if (y->home == use || def == use) return 1;
    if (tc_sym_is_local(y)) return 0;
    for (int i = 0; i < m->ndecls; i++) {
        const tc_decl *d = m->decls[i];
        if (!d || d->kind != TC_D_IMPORT || d->src_path != use) continue;
        if (d->import_implicit) { if (d->import_src == def && y->decl->std_mark) return 1; continue; }
        if (d->import_all) { if (d->import_src == def) return 1; continue; }
        for (int k = 0; k < d->nimports; k++) {
            const char *bn = d->imports[k].alias ? d->imports[k].alias : d->imports[k].name;
            int bnl = d->imports[k].alias ? d->imports[k].aliaslen : d->imports[k].namelen;
            if (bnl == y->namelen && memcmp(bn, y->name, (size_t)bnl) == 0) return 1;
        }
    }
    return 0;
}

int tc_ns_member_hidden(const tc_decl *ns, const tc_decl *member, const tc_vardecl *var) {
    if (!(var ? var->is_local : member->is_local)) return 0;
    while (ns->parent_ns) ns = ns->parent_ns;
    const char *use = tc_scope_cur_src();
    return ns->src_path && use && ns->src_path != use;
}

/* `shared<T>` and `shared spawn` name the standard library's declarations whatever the file declares. */
static tc_sym *lookup_std_marked(tc_scope *s, const char *name, int len, int mark) {
    for (int i = 0; i < s->nsyms; i++) {
        tc_sym *y = &s->syms[i];
        if (y->is_alias || !y->decl || y->decl->std_mark != mark || y->namelen != len || memcmp(y->name, name, (size_t)len) != 0) continue;
        return y;
    }
    return NULL;
}

static tc_sym *lookup_local_kind(tc_scope *s, const char *name, int len, int decl_kind) {
    if (name == tc_kw_shared_type) return lookup_std_marked(s, name, len, TC_STD_SHARED);
    if (name == tc_kw_shared_spawn) return lookup_std_marked(s, name, len, TC_STD_SHARED_SPAWN);
    tc_sym *first = NULL, *exported = NULL, *imported = NULL;
    int own_other = 0;
    for (int i = 0; i < s->nsyms; i++) {
        tc_sym *y = &s->syms[i];
        if (y->namelen != len || memcmp(y->name, name, (size_t)len) != 0) continue;
        if (decl_kind >= 0 && (!y->decl || (int)y->decl->kind != decl_kind || (y->kind == TC_SYM_VAR && decl_kind != TC_D_LET))) {
            own_other |= y->home == tl_prefer_src;
            continue;
        }
        const char *src = y->home;
        if (src == tl_prefer_src) {                             /* declared (or aliased) in the file being resolved: wins outright */
            if (y->import_item) atomic_store_explicit(&y->import_item->used, 1, memory_order_relaxed);
            return y;
        }
        if (y->is_alias) continue;                              /* another file's import alias: not re-exported */
        if (!first) first = y;
        if (tc_sym_is_local(y)) continue;                       /* another file's `local`: never */
        if (!exported) exported = y;
        if (!imported && imported_from(name, len, src)) imported = y;   /* the file this one imports it from */
    }
    if (own_other) return NULL;
    return imported ? imported : exported ? exported : first;
}

tc_sym *tc_scope_lookup_local(tc_scope *s, const char *name, int len) { return lookup_local_kind(s, name, len, -1); }

tc_sym *tc_scope_lookup(tc_scope *s, const char *name, int len) {
    for (; s; s = s->parent) {
        tc_sym *sym = tc_scope_lookup_local(s, name, len);
        if (sym) return sym;
    }
    return NULL;
}

tc_sym *tc_scope_lookup_decl_kind(tc_scope *s, const char *name, int len, int decl_kind) {
    for (; s; s = s->parent) {
        tc_sym *sym = lookup_local_kind(s, name, len, decl_kind);
        if (sym) return sym;
    }
    return NULL;
}

static void sym_add_overload(tc_scope *s, tc_sym *ex, tc_decl *decl) {
    tc_decl **no = tc_arena_alloc(s->arena, sizeof(tc_decl *) * (ex->noverloads + 1));
    memcpy(no, ex->overloads, sizeof(tc_decl *) * ex->noverloads);
    no[ex->noverloads++] = decl;
    ex->overloads = no;
}

static uint32_t binding_hash(const char *name) {
    return (uint32_t)(((uint64_t)(uintptr_t)name * 0x9E3779B97F4A7C15ull) >> 32);
}

static void binding_put(tc_scope *b, tc_scope_binding e) {
    uint32_t mask = (uint32_t)b->bindingcap - 1, h = binding_hash(e.name) & mask;
    while (b->bindings[h].name && b->bindings[h].name != e.name) h = (h + 1) & mask;
    if (!b->bindings[h].name) b->nbindings++;
    b->bindings[h] = e;
}

static void binding_add(tc_scope *s, int idx) {
    tc_scope *b = s;
    while (b && !b->fn_boundary) b = b->parent;
    if (!b || !b->arena || !s->syms[idx].name) return;
    if ((b->nbindings + 1) * 2 > b->bindingcap) {
        tc_scope_binding *old = b->bindings;
        int oldcap = b->bindingcap, nc = oldcap ? oldcap * 2 : 16;
        b->bindings = tc_arena_alloc(b->arena, sizeof *old * (size_t)nc);
        memset(b->bindings, 0, sizeof *old * (size_t)nc);
        b->bindingcap = nc; b->nbindings = 0;
        for (int i = 0; i < oldcap; i++) if (old[i].name) binding_put(b, old[i]);
    }
    binding_put(b, (tc_scope_binding){ s->syms[idx].name, s, idx });
}

tc_sym *tc_scope_find_binding(tc_scope *s, const char *name) {
    for (; s && name; s = s->parent) {
        if (!s->fn_boundary || !s->bindingcap) continue;
        uint32_t mask = (uint32_t)s->bindingcap - 1;
        for (uint32_t h = binding_hash(name) & mask; s->bindings[h].name; h = (h + 1) & mask) {
            if (s->bindings[h].name != name) continue;
            tc_sym *y = &s->bindings[h].scope->syms[s->bindings[h].idx];
            if (y->name == name && (y->kind == TC_SYM_VAR || y->kind == TC_SYM_PARAM)) return y;
            break;
        }
    }
    return NULL;
}

/* Append a symbol without merging; `home` is the file the binding belongs to. */
static tc_sym *scope_push(tc_scope *s, tc_sym_kind k, const char *name, int len, tc_decl *decl, const char *home) {
    if (s->nsyms == s->cap) {
        int nc = s->cap ? s->cap * 2 : 16;
        tc_sym *ns = tc_arena_alloc(s->arena, sizeof(tc_sym) * nc);
        if (s->nsyms) memcpy(ns, s->syms, sizeof(tc_sym) * s->nsyms);
        s->syms = ns; s->cap = nc;
    }
    tc_sym *sym = &s->syms[s->nsyms++];
    memset(sym, 0, sizeof(*sym));
    sym->kind = k; sym->name = name; sym->namelen = len; sym->decl = decl; sym->home = home;
    if (k == TC_SYM_FN && decl) {
        sym->overloads = tc_arena_alloc(s->arena, sizeof(tc_decl *));
        sym->overloads[0] = decl; sym->noverloads = 1;
    }
    if (k == TC_SYM_VAR || k == TC_SYM_PARAM) binding_add(s, s->nsyms - 1);
    return sym;
}

tc_sym *tc_scope_add(tc_scope *s, tc_sym_kind k, const char *name, int len, tc_decl *decl) {
    const char *home = decl ? decl->src_path : NULL;
    if (k == TC_SYM_FN) {                       /* merge into the existing overload set OF THIS FILE (spec: an
                                                 * overload set lives in one file; same-name fns from other files
                                                 * are separate symbols the per-file lookup chooses between) */
        for (int i = 0; i < s->nsyms; i++) {
            tc_sym *ex = &s->syms[i];
            if (ex->kind != TC_SYM_FN || ex->is_alias || ex->namelen != len || memcmp(ex->name, name, (size_t)len) != 0) continue;
            if (ex->home != home) continue;
            sym_add_overload(s, ex, decl);
            return ex;
        }
    }
    return scope_push(s, k, name, len, decl, home);
}

static int namespace_chain_matches(const tc_scope *scope, const tc_scope *global, const tc_decl *ns) {
    for (; ns; ns = ns->parent_ns) {
        if (!scope || scope == global || scope->namespace_decl != ns) return 0;
        scope = scope->parent;
    }
    return scope == global;
}

static tc_scope *namespace_home(tc_arena *scratch, tc_scope *global, tc_scope *hint, const tc_decl *ns) {
    for (tc_scope *candidate = hint; candidate && candidate != global; candidate = candidate->parent)
        if (candidate->namespace_decl == ns && namespace_chain_matches(candidate, global, ns)) return candidate;
    tc_scope *parent = ns->parent_ns ? namespace_home(scratch, global, hint, ns->parent_ns) : global;
    tc_scope *scope = tc_scope_new(scratch, parent);
    for (int i = 0; i < ns->nsubdecls; i++) {
        tc_decl *d = ns->subdecls[i];
        if (!d) continue;
        if (d->kind == TC_D_LET) {
            for (int j = 0; j < d->nvars; j++) {
                tc_vardecl *v = &d->vars[j];
                if (!v->name || v->dkind) continue;
                tc_sym *sym = tc_scope_add(scope, TC_SYM_VAR, v->name, v->namelen, d);
                sym->var = v;
                sym->fixed = v->is_const;
            }
        } else if (d->name) {
            switch (d->kind) {
                case TC_D_TYPE: {
                    int len; const char *name = tc_decl_basename(d, &len);
                    tc_scope_add(scope, TC_SYM_TYPE, name, len, d);
                    break;
                }
                case TC_D_FN: tc_scope_add(scope, TC_SYM_FN, d->name, d->namelen, d); break;
                case TC_D_NAMESPACE:
                case TC_D_EXTERN: tc_scope_add(scope, TC_SYM_NAMESPACE, d->name, d->namelen, d); break;
                default: break;
            }
        }
    }
    scope->namespace_decl = ns;
    return scope;
}

tc_scope *tc_scope_decl_home(tc_arena *scratch, tc_scope *global, tc_scope *hint, const tc_decl *decl) {
    return decl && decl->parent_ns ? namespace_home(scratch, global, hint, decl->parent_ns) : global;
}

/* An `import X as Y` binding of file `home`: its own symbol, never merged with a declaration
 * named Y (the exporting module's, or another importer's). A function alias collects the
 * module's overloads one by one through `prev`. */
static tc_sym *scope_add_alias(tc_scope *s, tc_sym *prev, tc_sym_kind k, const char *name, int len, tc_decl *decl, const char *home,
                               tc_import_item *item) {
    if (prev && k == TC_SYM_FN) { sym_add_overload(s, prev, decl); return prev; }
    tc_sym *sym = scope_push(s, k, name, len, decl, home);
    sym->is_alias = 1;
    sym->import_item = item;
    return sym;
}

/* The nested namespace a dotted import item names in the module whose file is `from`:
 * `graphics.shapes` is the member `shapes` of the exported namespace `graphics`. The walk stops at
 * the first segment that is not a namespace. */
tc_decl *tc_import_path_namespace(const tc_module *m, const char *from, const tc_import_item *it, const char **stop, int *stoplen) {
    const char *p = it->path, *end = it->path + it->pathlen;
    const char *seg = p; int sl = 0;
    while (p < end && *p != '.') p++;
    sl = (int)(p - seg);
    tc_decl *cur = NULL;
    for (int j = 0; j < m->ndecls; j++) {
        tc_decl *t = m->decls[j];
        if (!t || t->kind != TC_D_NAMESPACE || !t->name || t->parent_ns) continue;
        if (from && t->src_path != from) continue;
        if (t->namelen == sl && memcmp(t->name, seg, (size_t)sl) == 0) { cur = t; break; }
    }
    if (stop) { *stop = seg; *stoplen = sl; }
    if (!cur) return NULL;
    while (p < end) {
        p++;
        seg = p;
        while (p < end && *p != '.') p++;
        sl = (int)(p - seg);
        if (stop) { *stop = seg; *stoplen = sl; }
        tc_decl *next = tc_namespace_child(cur, seg, sl, NULL);
        if (!next || next->kind != TC_D_NAMESPACE) return NULL;
        cur = next;
    }
    return cur;
}

/* ----- builtin type names (always resolvable) -------------------------- */

int tc_is_builtin_type(const char *n, int len) {
    static const char *names[] = {
        "int", "uint", "byte", "f32", "f64", "bool", "string",
        "void", "never", "null", "any", "Self",
        "channel", "sender", "receiver", "process", "inbox",
        "promise", "lock", "thread",
    };
    for (size_t i = 0; i < sizeof(names) / sizeof(names[0]); i++)
        if ((int)strlen(names[i]) == len && memcmp(names[i], n, (size_t)len) == 0) return 1;
    return 0;
}

/* ----- build the module scope ------------------------------------------ */

static void empty_bodies(tc_arena *a, tc_method *ms, int n) {
    for (int i = 0; i < n; i++) {
        tc_method *m = &ms[i];
        if (m->body_expr || m->body_block || m->is_property) continue;
        tc_stmt *b = tc_arena_alloc(a, sizeof *b);
        memset(b, 0, sizeof *b);
        b->kind = TC_S_BLOCK; b->line = m->line; b->col = m->col;
        m->body_block = b;
    }
}

static void give_empty_bodies(tc_arena *a, tc_decl *d) {
    if (!d) return;
    if (d->kind == TC_D_NAMESPACE)
        for (int i = 0; i < d->nsubdecls; i++) give_empty_bodies(a, d->subdecls[i]);
    else if (d->kind == TC_D_PROTOTYPE)
        empty_bodies(a, d->methods, d->nmethods);
    else if (d->kind == TC_D_TYPE && d->aliased && (d->aliased->kind == TC_T_CLASS || d->aliased->kind == TC_T_IMPL))
        empty_bodies(a, d->aliased->methods, d->aliased->nmethods);
}

tc_scope *tc_resolve_module(tc_arena *a, const tc_module *m) {
    tc_scope *s = tc_scope_new(a, NULL);
    for (int i = 0; i < m->ndecls; i++) {
        tc_decl *d = m->decls[i];
        if (!d) continue;
        switch (d->kind) {
            case TC_D_TYPE:      if (d->name) tc_scope_add(s, TC_SYM_TYPE, d->name, d->namelen, d); break;
            case TC_D_FN:        if (d->name) tc_scope_add(s, TC_SYM_FN, d->name, d->namelen, d); break;
            case TC_D_NAMESPACE: if (d->name) tc_scope_add(s, TC_SYM_NAMESPACE, d->name, d->namelen, d); break;
            case TC_D_EXTERN:    if (d->name) tc_scope_add(s, TC_SYM_NAMESPACE, d->name, d->namelen, d); break;
            case TC_D_LET:
                for (int j = 0; j < d->nvars; j++) {
                    tc_vardecl *v = &d->vars[j];
                    if (v->dkind)
                        for (int e = 0; e < v->ndelems; e++) {
                            tc_vardecl *ev = &v->dvars[e];
                            ev->dsource = v; ev->is_const = v->is_const; ev->is_local = v->is_local;
                            if (v->delemlens[e] == 1 && v->delems[e][0] == '_') continue;
                            ev->name = v->delems[e]; ev->namelen = v->delemlens[e];
                            tc_sym *y = tc_scope_add(s, TC_SYM_VAR, ev->name, ev->namelen, d);
                            if (y) { y->var = ev; y->fixed = v->is_const; y->is_local = v->is_local; }
                        }
                    else if (v->name) {
                        tc_sym *y = tc_scope_add(s, TC_SYM_VAR, v->name, v->namelen, d);
                        if (y) { y->var = v; y->fixed = v->is_const; y->is_local = v->is_local; }
                    }
                }
                break;
            default: break;   /* IMPORT / PROTOTYPE: TODO */
        }
    }
    for (int i = 0; i < m->ndecls; i++) {          /* `import X as Y` — bind the alias to X's decl in the module the import names */
        tc_decl *d = m->decls[i];
        if (!d || d->kind != TC_D_IMPORT || !d->import_src) continue;   /* unresolved module: the loader reported it */
        const char *from = d->import_src;
        for (int k = 0; k < d->nimports; k++) {
            tc_import_item *it = &d->imports[k];
            if (it->pathlen != it->namelen) {        /* `ns.inner`: the nested namespace itself is the binding */
                tc_decl *nsd = tc_import_path_namespace(m, from, it, NULL, NULL);
                if (nsd) scope_add_alias(s, NULL, TC_SYM_NAMESPACE, it->alias ? it->alias : it->name,
                                         it->alias ? it->aliaslen : it->namelen, nsd, d->src_path, it);
                continue;
            }
            if (!d->imports[k].alias) continue;
            tc_decl *best = NULL; tc_sym *fsym = NULL;
            for (int j = 0; j < m->ndecls; j++) {
                tc_decl *t = m->decls[j];
                if (!t || t->src_path != from || t->is_local || !t->name ||
                    t->namelen != d->imports[k].namelen ||
                    memcmp(t->name, d->imports[k].name, (size_t)t->namelen) != 0) continue;
                if (t->kind == TC_D_FN) {      /* every exported overload of that module joins the alias symbol */
                    fsym = scope_add_alias(s, fsym, TC_SYM_FN, d->imports[k].alias, d->imports[k].aliaslen, t, d->src_path, it);
                    best = t;
                    continue;
                }
                if (t->kind != TC_D_TYPE && t->kind != TC_D_EXTERN && t->kind != TC_D_NAMESPACE) continue;
                /* on a name tie the extern wins: `import fs as fsFFI` renames the FFI away
                 * precisely so a wrapper `namespace fs` can take the plain name */
                if (!best || (t->kind == TC_D_EXTERN && best->kind == TC_D_NAMESPACE)) best = t;
                if (best->kind != TC_D_NAMESPACE) break;
            }
            if (!best) {                       /* a global `let`: the name lives on the vardecl, not on
                                                * the decl, so the scan above never matched it — the alias
                                                * was left UNBOUND and fell back to `any`, which assigns
                                                * anywhere and lowers to a pointer */
                for (int j = 0; j < m->ndecls && !best; j++) {
                    tc_decl *t = m->decls[j];
                    if (!t || t->kind != TC_D_LET || t->src_path != from) continue;
                    for (int vj = 0; vj < t->nvars; vj++) {
                        tc_vardecl *v = &t->vars[vj];
                        for (int de = 0; !best && de < (v->dkind ? v->ndelems : 1); de++) {
                            tc_vardecl *x = v->dkind ? &v->dvars[de] : v;
                            if (!x->name || x->is_local) continue;
                            if (x->namelen != d->imports[k].namelen ||
                                memcmp(x->name, d->imports[k].name, (size_t)x->namelen) != 0) continue;
                            tc_sym *y = scope_add_alias(s, NULL, TC_SYM_VAR, d->imports[k].alias, d->imports[k].aliaslen, t, d->src_path, it);
                            y->fixed = x->is_const; y->var = x;         /* the alias types through the same variable */
                            best = t;
                        }
                        if (best) break;
                    }
                }
                continue;
            }
            if (best->kind == TC_D_TYPE)         scope_add_alias(s, NULL, TC_SYM_TYPE, d->imports[k].alias, d->imports[k].aliaslen, best, d->src_path, it);
            else if (best->kind != TC_D_FN)      scope_add_alias(s, NULL, TC_SYM_NAMESPACE, d->imports[k].alias, d->imports[k].aliaslen, best, d->src_path, it);
        }
    }
    /* The other half of the binder: the control-flow graph every flow-sensitive
     * analysis queries. Built here so all entry points (check, e2e, conform, mt)
     * get it without each having to remember; immutable afterwards, hence safe to
     * share across checker threads. */
    for (int i = 0; i < m->ndecls; i++) give_empty_bodies(a, m->decls[i]);
    tc_flow_build_module(a, (tc_module *)m);
    return s;
}

/* ----- resolution walk over type references ---------------------------- */

typedef struct { tc_arena *arena; const char *path; int unresolved; } rcheck;

static tc_scope *with_generics(tc_arena *a, tc_scope *parent, tc_generic *g, int ng) {
    if (ng == 0) return parent;
    tc_scope *s = tc_scope_new(a, parent);
    for (int i = 0; i < ng; i++) tc_scope_add(s, TC_SYM_GENERIC, g[i].name, g[i].namelen, NULL);
    return s;
}

static void walk_type(tc_scope *sc, const tc_type *t, rcheck *r) {
    if (!t) return;
    switch (t->kind) {
        case TC_T_NAME: {
            int seg = t->namelen;             /* dotted `A.B`: resolve the head `A` */
            for (int i = 0; i < t->namelen; i++) if (t->name[i] == '.') { seg = i; break; }
            if (!tc_is_builtin_type(t->name, seg) && !tc_scope_lookup(sc, t->name, seg)) {
                fprintf(stderr, "%s:%u:%u: unresolved type '%.*s'\n",
                        r->path, t->line, t->col, t->namelen, t->name);
                r->unresolved++;
            }
            for (int i = 0; i < t->ngargs; i++) walk_type(sc, t->gargs[i], r);
            break;
        }
        case TC_T_ARRAY: case TC_T_NULLABLE: case TC_T_GUARD: case TC_T_CONST:
            walk_type(sc, t->of, r);
            break;
        case TC_T_TUPLE: case TC_T_UNION: case TC_T_JOIN:
            for (int i = 0; i < t->nlist; i++) walk_type(sc, t->list[i], r);
            break;
        case TC_T_FN:
            for (int i = 0; i < t->nlist; i++) walk_type(sc, t->list[i], r);
            walk_type(sc, t->ret, r);
            break;
        case TC_T_STRUCT:
            for (int i = 0; i < t->nfields; i++) walk_type(sc, t->fields[i].type, r);
            break;
        case TC_T_VARIANT:
            for (int i = 0; i < t->nctors; i++)
                for (int j = 0; j < t->ctors[i].nparams; j++) walk_type(sc, t->ctors[i].params[j].type, r);
            break;
        case TC_T_INTERFACE: case TC_T_CLASS: case TC_T_IMPL:
            for (int i = 0; i < t->nsupers; i++) walk_type(sc, t->supers[i], r);
            for (int i = 0; i < t->nattrs; i++) walk_type(sc, t->attrs[i].type, r);
            for (int i = 0; i < t->nmethods; i++) {
                tc_method *mth = &t->methods[i];
                tc_scope *ms = with_generics(r->arena, sc, mth->generics, mth->ngenerics);
                for (int j = 0; j < mth->nparams; j++) walk_type(ms, mth->params[j].type, r);
                walk_type(ms, mth->ret, r);
            }
            break;
        default: break;
    }
}

int tc_resolve_check(tc_scope *top, const tc_module *m, const char *path) {
    rcheck r = { top->arena, path, 0 };
    for (int i = 0; i < m->ndecls; i++) {
        tc_decl *d = m->decls[i];
        if (!d) continue;
        if (d->kind == TC_D_TYPE) {
            tc_scope *sc = with_generics(top->arena, top, d->generics, d->ngenerics);
            walk_type(sc, d->aliased, &r);
        } else if (d->kind == TC_D_FN) {
            tc_scope *sc = with_generics(top->arena, top, d->generics, d->ngenerics);
            for (int j = 0; j < d->nparams; j++) walk_type(sc, d->params[j].type, &r);
            walk_type(sc, d->ret, &r);
        } else if (d->kind == TC_D_LET) {
            for (int j = 0; j < d->nvars; j++) walk_type(top, d->vars[j].type, &r);
        }
    }
    return r.unresolved;
}

/* ----- debug dump ------------------------------------------------------ */

void tc_scope_print(const tc_scope *s) {
    static const char *kn[] = { "type", "fn", "var", "param", "generic", "namespace", "import" };
    printf("scope: %d symbols\n", s->nsyms);
    for (int i = 0; i < s->nsyms; i++) {
        const tc_sym *y = &s->syms[i];
        printf("  %-9s %.*s", kn[y->kind], y->namelen, y->name);
        if (y->kind == TC_SYM_FN && y->noverloads > 1) printf("  (%d overloads)", y->noverloads);
        printf("\n");
    }
}
