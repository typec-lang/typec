/*
 * tc_chk_globals.c - The global read graph (spec 2.4.2). An initializer reads the globals it names
 * and every global read by the functions it names, transitively. From that graph: the cycle and
 * order diagnostics, and the order codegen initializes globals in. Runs after the bodies are
 * typed, because the names it follows are the ones the checker resolved.
 */
#include "tc_chk.h"
#include <stdlib.h>

typedef struct { int *v; int n, cap; } ilist;

typedef struct {
    tc_vardecl *var; tc_attr *attr;
    tc_stmt *block; int block_at;        /* a static block of `cls`, and its index there */
    tc_decl *cls;                        /* a static attribute or block: its class */
    tc_decl *d;
    tc_expr *init;
    ilist vars, fns, reads;
    char color, in_cycle, done;
    int prev, before;                    /* `before`: the class's item written before this one, which runs first */
} gnode;

typedef struct {
    const tc_decl *decl; const tc_method *method;
    const tc_type *cls;                  /* the attribute initializers every `new` of this class runs */
    ilist vars, fns;
    int mark;
} gfn;

typedef struct { const void *key; int value; } gslot;
typedef struct { gslot *slots; size_t count, cap; } gmap;

typedef struct {
    tc_check *cc;
    gnode *nodes; int nnodes, node_cap;
    gfn *fns; int nfns, fn_cap;
    gmap var_map, fn_map;
    ilist *cur_vars, *cur_fns;
    int mark;
    int *path; int npath;
} greads;

static void il_push(ilist *l, int x) {
    if (l->n == l->cap) {
        l->cap = l->cap ? l->cap * 2 : 8;
        l->v = realloc(l->v, sizeof(int) * (size_t)l->cap);
        if (!l->v) abort();
    }
    l->v[l->n++] = x;
}

static size_t ptr_hash(const void *p) {
    size_t h = (size_t)((uintptr_t)p >> 3);
    return h ^ (h >> 17);
}

static int gm_get(const gmap *m, const void *key) {
    if (!m->cap) return -1;
    for (size_t k = ptr_hash(key) & (m->cap - 1); m->slots[k].key; k = (k + 1) & (m->cap - 1))
        if (m->slots[k].key == key) return m->slots[k].value;
    return -1;
}

static void gm_put(gmap *m, const void *key, int value) {
    if ((m->count + 1) * 2 > m->cap) {
        gmap g = { NULL, m->count, m->cap ? m->cap * 2 : 64 };
        g.slots = calloc(g.cap, sizeof(gslot));
        if (!g.slots) abort();
        for (size_t i = 0; i < m->cap; i++) {
            if (!m->slots[i].key) continue;
            size_t k = ptr_hash(m->slots[i].key) & (g.cap - 1);
            while (g.slots[k].key) k = (k + 1) & (g.cap - 1);
            g.slots[k] = m->slots[i];
        }
        free(m->slots);
        *m = g;
    }
    size_t k = ptr_hash(key) & (m->cap - 1);
    while (m->slots[k].key) k = (k + 1) & (m->cap - 1);
    m->slots[k].key = key; m->slots[k].value = value;
    m->count++;
}

static int fn_index(greads *r, const tc_decl *d, const tc_method *me) {
    const void *key = d ? (const void *)d : (const void *)me;
    int i = gm_get(&r->fn_map, key);
    if (i >= 0) return i;
    if (r->nfns == r->fn_cap) {
        r->fn_cap = r->fn_cap ? r->fn_cap * 2 : 64;
        r->fns = realloc(r->fns, sizeof(gfn) * (size_t)r->fn_cap);
        if (!r->fns) abort();
    }
    i = r->nfns++;
    memset(&r->fns[i], 0, sizeof(gfn));
    r->fns[i].decl = d; r->fns[i].method = me;
    gm_put(&r->fn_map, key, i);
    return i;
}

static int cls_index(greads *r, const tc_type *b) {
    int i = gm_get(&r->fn_map, b);
    if (i >= 0) return i;
    i = fn_index(r, NULL, (const tc_method *)(const void *)b);
    r->fns[i].method = NULL; r->fns[i].cls = b;
    return i;
}

static void add_var(greads *r, const void *v) {
    int n = gm_get(&r->var_map, v);
    if (n >= 0) il_push(r->cur_vars, n);
}

static void add_decl(greads *r, const tc_decl *d) {
    if (d && d->kind == TC_D_FN) il_push(r->cur_fns, fn_index(r, d, NULL));
}

static void add_method(greads *r, const tc_method *me) {
    if (me->body_expr || me->body_block) il_push(r->cur_fns, fn_index(r, NULL, me));
}

static void walk_stmt(greads *r, const tc_stmt *s);

static void walk_params(greads *r, const tc_param *params, int n);

static void walk_new(greads *r, const tc_expr *e) {
    const tc_sem *t = e->sem;
    if (!t || t->kind != TCS_NOMINAL || !t->decl) return;
    const tc_decl *cls = t->decl;
    if (cls->kind != TC_D_TYPE || !cls->aliased || cls->aliased->kind != TC_T_CLASS) return;
    const tc_type *b = cls->aliased;
    for (int i = 0; i < b->nattrs; i++)
        if (!b->attrs[i].is_static && b->attrs[i].init) { il_push(r->cur_fns, cls_index(r, b)); break; }
    for (int i = 0; i < b->nmethods; i++) {
        const tc_method *me = &b->methods[i];
        if (me->namelen != 4 || memcmp(me->name, "init", 4) != 0) continue;
        int required = 0;
        for (int k = 0; k < me->nparams; k++) if (!me->params[k].def) required++;
        if (e->nlist >= required && e->nlist <= me->nparams) add_method(r, me);
    }
}

static void walk_expr(greads *r, const tc_expr *e);

static void walk_callee(greads *r, const tc_expr *e) {
    if (e->a && e->rdecl && e->a->rfn) { add_decl(r, e->rdecl); walk_expr(r, e->a->a); }
    else walk_expr(r, e->a);
}

/* `C.x` with `x` a static attribute of class `C`. */
static const tc_attr *static_attr_read(const tc_expr *e) {
    const tc_sem *t = e->a ? e->a->sem : NULL;
    const tc_decl *c = t && t->kind == TCS_NOMINAL ? t->decl : NULL;
    if (!c || c->kind != TC_D_TYPE || !c->aliased || c->aliased->kind != TC_T_CLASS) return NULL;
    for (int i = 0; i < c->aliased->nattrs; i++) {
        const tc_attr *at = &c->aliased->attrs[i];
        if (at->is_static && name_eq(at->name, at->namelen, e->name, e->namelen)) return at;
    }
    return NULL;
}

static void walk_expr(greads *r, const tc_expr *e) {
    if (!e) return;
    if (e->rvar) add_var(r, e->rvar);
    if (e->kind == TC_E_MEMBER) { const tc_attr *at = static_attr_read(e); if (at) add_var(r, at); }
    if (e->rfn) {
        if (e->nrfns > 0) for (int i = 0; i < e->nrfns; i++) add_decl(r, e->rfns[i]);
        else add_decl(r, e->rfn);
    }
    if (e->rmethod && e->kind != TC_E_WHEN) {
        const tc_expr *recv = method_receiver(e);
        if (!recv || !recv->sem || !is_iface_nominal(recv->sem)) add_method(r, e->rmethod);
    }
    if (e->kind == TC_E_NEW) walk_new(r, e);
    if (e->kind == TC_E_CALL) walk_callee(r, e); else walk_expr(r, e->a);
    walk_expr(r, e->b);
    if (e->kind != TC_E_ASSIGN && e->kind != TC_E_WHEN) walk_expr(r, e->c);
    for (int i = 0; i < e->nlist; i++) walk_expr(r, e->list[i]);
    walk_params(r, e->params, e->nparams);
    walk_stmt(r, e->block);
    for (int i = 0; i < e->ncases; i++) {
        walk_expr(r, e->cases[i].pat);
        walk_expr(r, e->cases[i].guard);
        for (int j = 0; j < e->cases[i].nalts; j++) walk_expr(r, e->cases[i].alts[j]);
        walk_expr(r, e->cases[i].body);
    }
}

static void walk_params(greads *r, const tc_param *params, int n) {
    for (int i = 0; i < n; i++) walk_expr(r, params[i].def);
}

static void walk_stmt(greads *r, const tc_stmt *s) {
    if (!s) return;
    for (int i = 0; i < s->nstmts; i++) walk_stmt(r, s->stmts[i]);
    for (int i = 0; i < s->nvars; i++) walk_expr(r, s->vars[i].init);
    walk_expr(r, s->expr); walk_expr(r, s->cond); walk_expr(r, s->update);
    walk_expr(r, s->iter); walk_expr(r, s->iter_end); walk_expr(r, s->iter_step);
    walk_stmt(r, s->then_s); walk_stmt(r, s->else_s); walk_stmt(r, s->init);
    for (int i = 0; i < s->nscases; i++) {
        walk_expr(r, s->scases[i].pat);
        walk_expr(r, s->scases[i].guard);
        for (int j = 0; j < s->scases[i].nalts; j++) walk_expr(r, s->scases[i].alts[j]);
        walk_expr(r, s->scases[i].body_expr);
        walk_stmt(r, s->scases[i].body_block);
    }
}

static int add_node(greads *r, tc_decl *d, tc_vardecl *v, tc_attr *at);

/* The static attributes and static blocks of a class, as it writes them: each runs after the one
 * before it (spec 3.1.17). An attribute without an initializer has the value its class's first
 * static block gives it, so a read of it is a read of that block. */
static void collect_statics(greads *r, tc_decl *top, tc_decl *d) {
    tc_type *b = d->aliased;
    int n = 0, before = -1, first_block = -1;
    struct { uint32_t line, col; int attr, block; } items[72], x;
    for (int i = 0; i < b->nattrs && n < 64; i++)
        if (b->attrs[i].is_static) { items[n].line = b->attrs[i].line; items[n].col = b->attrs[i].col; items[n].attr = i; items[n].block = -1; n++; }
    for (int i = 0; i < b->n_static_blocks; i++)
        if (b->static_blocks[i]) { items[n].line = b->static_blocks[i]->line; items[n].col = b->static_blocks[i]->col; items[n].attr = -1; items[n].block = i; n++; }
    for (int i = 1; i < n; i++) {
        int j = i;
        for (x = items[i]; j > 0 && (items[j - 1].line > x.line || (items[j - 1].line == x.line && items[j - 1].col > x.col)); j--) items[j] = items[j - 1];
        items[j] = x;
    }
    int at_node[72];
    for (int i = 0; i < n; i++) {
        int node = at_node[i] = add_node(r, top, NULL, items[i].attr >= 0 ? &b->attrs[items[i].attr] : NULL);
        gnode *g = &r->nodes[node];
        g->cls = d;
        if (items[i].block >= 0) { g->block = b->static_blocks[items[i].block]; g->block_at = items[i].block; if (first_block < 0) first_block = node; }
        if (g->block || g->init) { g->before = before; before = node; }
    }
    for (int i = 0; i < n; i++) {
        if (items[i].attr < 0) continue;
        tc_attr *at = &b->attrs[items[i].attr];
        gm_put(&r->var_map, at, at->init || first_block < 0 ? at_node[i] : first_block);
    }
}

static int add_node(greads *r, tc_decl *d, tc_vardecl *v, tc_attr *at) {
    if (r->nnodes == r->node_cap) {
        r->node_cap = r->node_cap ? r->node_cap * 2 : 64;
        r->nodes = realloc(r->nodes, sizeof(gnode) * (size_t)r->node_cap);
        if (!r->nodes) abort();
    }
    gnode *n = &r->nodes[r->nnodes];
    memset(n, 0, sizeof(*n));
    n->d = d; n->var = v; n->attr = at; n->prev = -1; n->before = -1;
    n->init = v ? (v->dsource ? v->dsource->init : v->init) : at ? at->init : NULL;
    if (v) gm_put(&r->var_map, v, r->nnodes);
    return r->nnodes++;
}

static void collect_decl(greads *r, tc_decl *top, tc_decl *d) {
    if (!d) return;
    if (d->kind == TC_D_NAMESPACE) {
        for (int i = 0; i < d->nsubdecls; i++) collect_decl(r, top, d->subdecls[i]);
    } else if (d->kind == TC_D_LET) {
        for (int i = 0; i < d->nvars; i++) {
            tc_vardecl *v = &d->vars[i];
            if (!v->dkind) { if (v->name) add_node(r, top, v, NULL); continue; }
            int node = -1;                                /* one initializer, so one node for all its names */
            for (int k = 0; k < v->ndelems; k++) {
                if (!v->dvars[k].name) continue;
                if (node < 0) { node = r->nnodes; add_node(r, top, &v->dvars[k], NULL); }
                else gm_put(&r->var_map, &v->dvars[k], node);
            }
        }
    } else if (d->kind == TC_D_TYPE && !d->ngenerics && d->aliased && d->aliased->kind == TC_T_CLASS &&
               (top != d || !d->parent_ns)) {
        collect_statics(r, top, d);
    }
}

static void walk_all(greads *r) {
    for (int i = 0; i < r->nnodes; i++) {
        ilist vars = { 0 }, fns = { 0 };
        r->cur_vars = &vars; r->cur_fns = &fns;
        walk_expr(r, r->nodes[i].init);
        walk_stmt(r, r->nodes[i].block);
        if (r->nodes[i].before >= 0) il_push(&vars, r->nodes[i].before);
        r->nodes[i].vars = vars; r->nodes[i].fns = fns;
    }
    for (int i = 0; i < r->nfns; i++) {               /* the walks below add functions as they find them */
        ilist vars = { 0 }, fns = { 0 };
        const tc_decl *d = r->fns[i].decl; const tc_method *me = r->fns[i].method; const tc_type *cls = r->fns[i].cls;
        r->cur_vars = &vars; r->cur_fns = &fns;
        if (cls) { for (int k = 0; k < cls->nattrs; k++) if (!cls->attrs[k].is_static) walk_expr(r, cls->attrs[k].init); }
        else if (d) { walk_params(r, d->params, d->nparams); walk_expr(r, d->body_expr); walk_stmt(r, d->body_block); }
        else { walk_params(r, me->params, me->nparams); walk_expr(r, me->body_expr); walk_stmt(r, me->body_block); }
        r->fns[i].vars = vars; r->fns[i].fns = fns;
    }
}

static void graph_read_through(greads *r, gnode *n, ilist *todo, int *seen) {
    for (int i = 0; i < n->vars.n; i++)
        if (seen[n->vars.v[i]] != r->mark) { seen[n->vars.v[i]] = r->mark; il_push(&n->reads, n->vars.v[i]); }
    ilist *start = &n->fns;
    for (int i = 0; i < start->n; i++) {
        int f = start->v[i];
        if (r->fns[f].mark != r->mark) { r->fns[f].mark = r->mark; il_push(todo, f); }
    }
    while (todo->n) {
        gfn *f = &r->fns[todo->v[--todo->n]];
        for (int i = 0; i < f->vars.n; i++)
            if (seen[f->vars.v[i]] != r->mark) { seen[f->vars.v[i]] = r->mark; il_push(&n->reads, f->vars.v[i]); }
        for (int i = 0; i < f->fns.n; i++) {
            int g = f->fns.v[i];
            if (r->fns[g].mark != r->mark) { r->fns[g].mark = r->mark; il_push(todo, g); }
        }
    }
}

static void close_reads(greads *r) {
    int *seen = calloc((size_t)r->nnodes + 1, sizeof(int));
    if (!seen) abort();
    ilist todo = { 0 };
    for (int i = 0; i < r->nnodes; i++) {
        r->mark = i + 1;
        graph_read_through(r, &r->nodes[i], &todo, seen);
    }
    free(todo.v); free(seen);
}

/* A cycle stands on one line, in the program's last file, at the first of its globals there. */
static void report_cycle(greads *r, int from) {
    int last = -1;
    for (int i = from; i < r->npath; i++) if (r->path[i] > last) last = r->path[i];
    const char *src = r->nodes[last].d->src_path;
    int at = -1, one_class = r->nodes[last].cls != NULL;
    for (int i = from; i < r->npath; i++) {
        int n = r->path[i];
        r->nodes[n].in_cycle = 1;
        if (r->nodes[n].cls != r->nodes[last].cls) one_class = 0;
        if (r->nodes[n].init && (at < 0 || n < at) && same_file(r->nodes[n].d->src_path, src)) at = n;
    }
    if (one_class || at < 0) return;                 /* inside one class the written order decides: the static rules report it */
    gnode *g = &r->nodes[at];
    const char *psrc = enter_decl_src(r->cc, g->d);
    if (g->var) diag(r->cc, g->init, TC_RULE_GLOBAL_INITIALIZER_CYCLE, "the initializer of '%.*s' depends on itself", g->var->namelen, g->var->name);
    else diag(r->cc, g->init, TC_RULE_GLOBAL_INITIALIZER_CYCLE, "the initializer of '%.*s' depends on itself", g->attr->namelen, g->attr->name);
    leave_decl_src(r->cc, psrc);
}

static void find_cycles(greads *r, int n) {
    gnode *g = &r->nodes[n];
    g->color = 1;
    r->path[r->npath++] = n;
    for (int i = 0; i < g->reads.n; i++) {
        int t = g->reads.v[i];
        if (r->nodes[t].color == 0) find_cycles(r, t);
        else if (r->nodes[t].color == 1) {
            int from = r->npath - 1;
            while (r->path[from] != t) from--;
            report_cycle(r, from);
        }
    }
    r->npath--;
    g->color = 2;
}

static void check_order(greads *r) {
    for (int i = 0; i < r->nnodes; i++) {
        gnode *g = &r->nodes[i];
        if (!g->var) continue;
        for (int k = 0; k < g->reads.n; k++) {
            int t = g->reads.v[k];
            gnode *h = &r->nodes[t];
            if (t <= i || !h->var || (g->in_cycle && h->in_cycle) || !same_file(g->d->src_path, h->d->src_path)) continue;
            const char *psrc = enter_decl_src(r->cc, g->d);
            diag(r->cc, g->init, TC_RULE_GLOBAL_USED_BEFORE_DECLARATION, "the initializer of '%.*s' reads '%.*s', declared further down",
                 g->var->namelen, g->var->name, h->var->namelen, h->var->name);
            leave_decl_src(r->cc, psrc);
            break;
        }
    }
}

/* Each global after the globals it reads and, while the reads allow it, after the one written
 * before it in its file. */
static void set_rank(gnode *g, int rank) {
    if (g->var) { g->var->init_rank = rank; if (g->var->dsource) g->var->dsource->init_rank = rank; }
    else if (g->block) g->cls->aliased->static_block_rank[g->block_at] = rank + 1;
    else g->attr->init_rank = rank;
    g->done = 1;
}

static int reads_done(const greads *r, const gnode *g) {
    for (int k = 0; k < g->reads.n; k++)
        if (!r->nodes[g->reads.v[k]].done && &r->nodes[g->reads.v[k]] != g) return 0;
    return 1;
}

static void assign_ranks(greads *r) {
    int *last = NULL, nfiles = 0;
    gmap files = { 0 };
    last = malloc(sizeof(int) * (size_t)(r->nnodes + 1));
    if (!last) abort();
    for (int i = 0; i < r->nnodes; i++) {
        const char *src = r->nodes[i].d->src_path;
        const void *key = src ? (const void *)src : (const void *)r;
        int f = gm_get(&files, key);
        if (f < 0) { f = nfiles++; gm_put(&files, key, f); last[f] = -1; }
        r->nodes[i].prev = last[f];
        last[f] = i;
    }
    free(files.slots); free(last);
    int first = 0;
    for (int rank = 0; rank < r->nnodes; rank++) {
        while (r->nodes[first].done) first++;
        int pick = -1;
        for (int i = first; i < r->nnodes && pick < 0; i++) {
            gnode *g = &r->nodes[i];
            if (!g->done && (g->prev < 0 || r->nodes[g->prev].done) && reads_done(r, g)) pick = i;
        }
        for (int i = first; i < r->nnodes && pick < 0; i++)
            if (!r->nodes[i].done && reads_done(r, &r->nodes[i])) pick = i;
        set_rank(&r->nodes[pick < 0 ? first : pick], rank);
    }
}

void check_global_reads(tc_check *cc, tc_module *m) {
    greads r;
    memset(&r, 0, sizeof r);
    r.cc = cc;
    for (int i = 0; i < m->ndecls; i++) collect_decl(&r, m->decls[i], m->decls[i]);
    walk_all(&r);
    close_reads(&r);
    r.path = malloc(sizeof(int) * (size_t)(r.nnodes + 1));
    if (!r.path) abort();
    for (int i = 0; i < r.nnodes; i++) if (!r.nodes[i].color) find_cycles(&r, i);
    check_order(&r);
    assign_ranks(&r);
    for (int i = 0; i < r.nnodes; i++) { free(r.nodes[i].vars.v); free(r.nodes[i].fns.v); free(r.nodes[i].reads.v); }
    for (int i = 0; i < r.nfns; i++) { free(r.fns[i].vars.v); free(r.fns[i].fns.v); }
    free(r.nodes); free(r.fns); free(r.path); free(r.var_map.slots); free(r.fn_map.slots);
}
