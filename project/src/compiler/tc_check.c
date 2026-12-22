/**
 * tc_check.c - The checker's lifecycle and the order its phases run in: init / dispose, the serial module
 * pass (pre-pass, then every declaration's body) and the parallel body phase. Owns nothing else.
 *
 * Write summaries need typed bodies, and a precise flow fact needs summaries. So a body is checked
 * first with no summaries, where a call or user operator ends every path fact. That is stricter than
 * the language, never looser: a body that passes is done, and a valid program pays nothing. A body
 * that fails, where such a reset may be why, is checked again with summaries of the bodies that are
 * final; one that then passes can make another's summary precise, so this repeats while it helps.
 * The unit is one function or method: a sibling that passed keeps its stamps and its summary.
 * A declaration's result type is never revisited: other bodies were checked against it.
 */
#include "tc_chk.h"
#include "tc_an.h"

typedef struct {
    tc_check *root; tc_module *m; tc_scope *g;
    tc_check *ccs; tc_arena *arenas; tc_scope *gclones;
} chk_par;

void tc_check_reset_scratch(void) { tl_ninprog = 0; tl_ninfer = 0; tl_provisional = 0; tl_nprov = 0; tl_body_unit = NULL; prov_unstamp(0); }

void tc_check_init(tc_check *cc, tc_sem_ctx *sem, tc_scope *scope, const char *path) {
    tc_check_diag_lock_init();   /* codegen workers share this cc's diag buffer */
    /* Zero FIRST, then set what matters. The field-by-field list below has been missing
     * entries before — `n_moved_fields` once looped over garbage, and `in_init` was never
     * initialised at all, which silently disabled the TCE191 const-attribute check the
     * moment an unrelated change shifted the stack contents. A memset makes the whole
     * class of bug impossible and costs nothing once per file. */
    memset(cc, 0, sizeof *cc);
    atomic_init(&cc->gcall_decls_head, NULL);
    cc->gcall_decls = &cc->gcall_decls_head;
    cc->sem = sem; cc->scope = scope; cc->global_scope = scope; cc->path = path;
    sem->global_scope = scope;
    cc->errors = cc->warnings = tl_ninprog = 0;
    cc->diags = NULL; cc->ndiags = cc->diag_cap = 0;
    cc->loopdepth = 0;
    cc->trecs = NULL; cc->ntrecs = cc->trec_cap = 0;
    tl_ninfer = 0; cc->collecting = 0; cc->collected = NULL; cc->collected_empty = NULL; cc->yield_empty = NULL;
    cc->this_type = NULL; cc->module = NULL; cc->builtins = NULL;
    cc->in_static = 0; cc->cur_ret = NULL; cc->cur_decl = NULL; cc->yield_lub = NULL;
    /* move + narrowing state are derived from the flow graph; nothing to init here. */
    cc->scratch = sem->arena;                                 /* per-thread override during parallel body checking */
    cc->trec_base = 0; tl_provisional = 0; cc->in_cfn = 0;
    cc->ann_mgens = NULL; cc->ann_nmgens = 0; cc->in_callee = 0;
    cc->asgn = NULL; cc->nasgn = cc->asgn_cap = 0; cc->census_valid = 0;
}

void tc_check_dispose(tc_check *cc) {
    if (cc->gcall_decls == &cc->gcall_decls_head) release_generic_calls(cc);
    for (int i = 0; i < cc->ndiags; i++) free(cc->diags[i].detail);   /* explanation chains */
    free(cc->diags);
    free(cc->trecs);
    free(cc->asgn);
    cc->asgn = NULL; cc->nasgn = cc->asgn_cap = 0;
    free(cc->reset_units);
    cc->reset_units = NULL; cc->nreset_units = cc->reset_units_cap = 0;
    tc_check_instances_dispose(cc);
    tc_writes_free(cc);
    /* AFTER the diags and trecs that point into them — see tc_check.h */
    for (int i = 0; i < cc->njob_arenas; i++) tc_arena_destroy(&cc->job_arenas[i]);
    free(cc->job_arenas);
    cc->job_arenas = NULL; cc->njob_arenas = 0;
    cc->diags = NULL; cc->ndiags = cc->diag_cap = 0;
    cc->trecs = NULL; cc->ntrecs = cc->trec_cap = 0;
    cc->last_diag = NULL;
    tc_dataflow_release();               /* this thread's flow-query caches */
}

/* ---- checking a body again --------------------------------------------------------------------- */

static void clear_stmt(tc_stmt *s);

/* Drop the stamps a check leaves, as tc_chk_instance.c drops them in a copy. The flow graph stays. */
static void clear_expr(tc_expr *e) {
    if (!e) return;
    clear_expr(e->a); clear_expr(e->b);
    if (e->kind != TC_E_ASSIGN && e->kind != TC_E_WHEN) clear_expr(e->c);
    for (int i = 0; i < e->nlist; i++) clear_expr(e->list[i]);
    for (int i = 0; i < e->nparams; i++) { clear_expr(e->params[i].def); e->params[i].sem = NULL; }
    clear_stmt(e->block);
    for (int i = 0; i < e->ncases; i++) {
        tc_case *c = &e->cases[i];
        clear_expr(c->pat); clear_expr(c->guard); clear_expr(c->body);
        for (int k = 0; k < c->nalts; k++) clear_expr(c->alts[k]);
    }
    e->sem = NULL; e->nctor = NULL; e->nctorlen = 0;
    e->rdecl = NULL; e->rmethod = NULL; e->rstore = NULL; e->targs = NULL; e->ntargs = 0;
    e->is_callee = 0; e->exhaustive = 0; e->writes_local = 0; e->lit_ok = 0;
    if (e->kind == TC_E_ASSIGN || e->kind == TC_E_WHEN) e->c = NULL;
}

static void clear_fn(tc_decl *d) {
    for (int i = 0; i < d->nparams; i++) clear_expr(d->params[i].def);
    clear_expr(d->body_expr); clear_stmt(d->body_block);
}

static void clear_stmt(tc_stmt *s) {
    if (!s) return;
    for (int i = 0; i < s->nstmts; i++) clear_stmt(s->stmts[i]);
    for (int i = 0; i < s->nvars; i++) clear_expr(s->vars[i].init);
    clear_expr(s->expr); clear_expr(s->cond); clear_expr(s->update);
    clear_expr(s->iter); clear_expr(s->iter_end); clear_expr(s->iter_step);
    clear_stmt(s->then_s); clear_stmt(s->else_s); clear_stmt(s->init);
    for (int i = 0; i < s->nscases; i++) {
        tc_scase *c = &s->scases[i];
        clear_expr(c->pat); clear_expr(c->guard); clear_expr(c->body_expr); clear_stmt(c->body_block);
        for (int k = 0; k < c->nalts; k++) clear_expr(c->alts[k]);
    }
    if (s->fndecl) { clear_fn(s->fndecl); s->fndecl->sem_ret = NULL; }
    s->coro_inst = s->range_sem = NULL; s->direct_iter = s->exhaustive = 0;
}

static void clear_method(tc_method *m) {
    for (int i = 0; i < m->nparams; i++) clear_expr(m->params[i].def);
    clear_expr(m->body_expr); clear_stmt(m->body_block);
}

/* One function or method body. */
typedef struct {
    int decl;                  /* the module declaration whose check reaches it */
    tc_decl *fn; tc_method *m;
    const tc_decl *home;       /* the file it is in */
} body_unit;

typedef struct { body_unit *at; int n, cap; } unit_list;

static void add_unit(unit_list *l, int decl, const tc_decl *home, tc_decl *fn, tc_method *m) {
    if (l->n == l->cap) {
        l->cap = l->cap ? l->cap * 2 : 32;
        l->at = realloc(l->at, sizeof *l->at * (size_t)l->cap);
    }
    body_unit u = { decl, fn, m, home };
    l->at[l->n++] = u;
}

static void add_units(unit_list *l, int decl, tc_decl *d) {
    if (!d) return;
    switch (d->kind) {
        case TC_D_FN: add_unit(l, decl, d, d, NULL); break;
        case TC_D_NAMESPACE:
            for (int i = 0; i < d->nsubdecls; i++)
                if (d->subdecls[i] && d->subdecls[i]->kind != TC_D_TYPE && d->subdecls[i]->kind != TC_D_PROTOTYPE) add_units(l, decl, d->subdecls[i]);
            break;
        case TC_D_PROTOTYPE:
            for (int i = 0; i < d->nmethods; i++) add_unit(l, decl, d, NULL, &d->methods[i]);
            break;
        case TC_D_TYPE: {
            tc_type *b = d->aliased;
            if (!b || (b->kind != TC_T_CLASS && b->kind != TC_T_IMPL)) break;
            for (int i = 0; i < b->nmethods; i++) add_unit(l, decl, d, NULL, &b->methods[i]);
            break;
        }
        default: break;
    }
}

/* A diagnostic or a type record belongs to the body whose check made it, not to the lines the body
 * covers: an attribute initializer or another declaration may share a line with it, and a function's
 * own signature is recorded before any body is checked. */
static int made_by_unit(const void *unit, const body_unit *u) {
    return unit && unit == (u->fn ? (const void *)u->fn : (const void *)u->m);
}

static int diag_of_unit(const tc_diag *g, const body_unit *u) { return made_by_unit(g->unit, u); }

static void drop_body_results(tc_check *cc, const body_unit *u, int first) {
    int kept = first;
    for (int i = first; i < cc->ndiags; i++) {
        tc_diag *g = &cc->diags[i];
        if (!diag_of_unit(g, u)) { cc->diags[kept++] = *g; continue; }
        free(g->detail);
        if (g->warn) cc->warnings--; else cc->errors--;
    }
    cc->ndiags = kept;
    cc->last_diag = NULL;
    kept = 0;
    for (int i = 0; i < cc->ntrecs; i++)
        if (!made_by_unit(cc->trecs[i].unit, u)) cc->trecs[kept++] = cc->trecs[i];
    cc->ntrecs = kept;
}

static void set_stale(body_unit *u, int stale) {
    if (u->fn) u->fn->body_stale = stale; else u->m->body_stale = stale;
}

static int is_stale(const body_unit *u) { return u->fn ? u->fn->body_stale : u->m->body_stale; }

static int was_reset(const tc_check *cc, const body_unit *u) {
    for (int i = 0; i < cc->nreset_units; i++) if (made_by_unit(cc->reset_units[i], u)) return 1;
    return 0;
}

static void check_bodies_again(tc_check *cc, tc_module *m, tc_scope *g, int first) {
    if (!cc->flow_stale) return;
    unit_list l = { NULL, 0, 0 };
    for (int i = 0; i < m->ndecls; i++) add_units(&l, i, m->decls[i]);
    char *again = calloc((size_t)m->ndecls + 1, 1);
    cc->checking_again = 1;
    for (int round = 0, before = 0; round < 8; round++) {
        int count = 0;
        memset(again, 0, (size_t)m->ndecls);
        int reset = 0;
        for (int i = 0; i < l.n; i++) {
            int stale = 0;
            for (int k = first; !stale && k < cc->ndiags; k++)
                stale = !cc->diags[k].warn && diag_of_unit(&cc->diags[k], &l.at[i]);
            set_stale(&l.at[i], stale);
            count += stale;
            if (stale) again[l.at[i].decl] = 1;
            else if (!round && was_reset(cc, &l.at[i])) { reset = 1; again[l.at[i].decl] = 1; }
        }
        if ((!count && !reset) || (round && count >= before)) break;
        before = count;
        tc_writes_build(cc, m);
        for (int i = 0; !round && i < l.n; i++)
            if (!is_stale(&l.at[i]) && was_reset(cc, &l.at[i])) set_stale(&l.at[i], 1);
        for (int i = 0; i < l.n; i++) {
            body_unit *u = &l.at[i];
            if (!is_stale(u)) continue;
            if (u->fn) clear_fn(u->fn); else clear_method(u->m);
            drop_body_results(cc, u, first);
        }
        for (int i = 0; i < m->ndecls; i++) if (again[i]) tc_check_decl_bodies(cc, m, g, i);
    }
    for (int i = 0; i < l.n; i++) set_stale(&l.at[i], 0);
    cc->checking_again = 0;
    cc->scope = g;
    tc_writes_free(cc);
    free(l.at); free(again);
}

typedef struct { const char *path; const tc_diag *d; int at; } diag_ref;

static int diag_ref_cmp(const void *pa, const void *pb) {
    const diag_ref *a = pa, *b = pb;
    int c = strcmp(a->path, b->path);
    if (c) return c;
    if (a->d->line != b->d->line) return a->d->line < b->d->line ? -1 : 1;
    if (a->d->col != b->d->col) return a->d->col < b->d->col ? -1 : 1;
    c = strcmp(a->d->code, b->d->code);
    if (c) return c;
    return a->at < b->at ? -1 : a->at > b->at;
}

void tc_check_print_diags(const tc_check *cc, int first, FILE *out) {
    int n = cc->ndiags - first;
    if (n <= 0) return;
    diag_ref *refs = malloc(sizeof *refs * (size_t)n);
    if (!refs) abort();
    for (int k = 0; k < n; k++) {
        const tc_diag *dg = &cc->diags[first + k];
        refs[k] = (diag_ref){ dg->path ? dg->path : (cc->path ? cc->path : ""), dg, k };
    }
    qsort(refs, (size_t)n, sizeof *refs, diag_ref_cmp);
    for (int k = 0; k < n; k++) {
        const tc_diag *dg = refs[k].d;
        fprintf(out, "%s:%u:%u: %s: %s\n", refs[k].path, dg->line, dg->col, dg->code, dg->msg);
        if (dg->detail) fputs(dg->detail, out);   /* the explanation chain */
    }
    free(refs);
}

static int reported(const tc_check *cc, const char *path, uint32_t line, tc_rule rule) {
    for (int i = 0; i < cc->ndiags; i++) {
        const tc_diag *d = &cc->diags[i];
        if (d->line == line && d->rule == rule && (d->path == path || (d->path && path && !strcmp(d->path, path)))) return 1;
    }
    return 0;
}

static void judge(tc_check *cc, tc_module *m) {
    if (cc->no_analysis) return;
    tc_ops *ops = tc_ops_lower(cc, m, NULL);
    if (!ops) return;
    if (ops->unhandled) {
        diag_at(cc, 0, 0, TC_RULE_TCE900, "the analysis of permissions and sharing has no rule for %d form(s) of this program", ops->unhandled);
        tc_ops_free(ops);
        return;
    }
    tc_an *an = tc_an_run(ops);
    for (int i = 0, n = tc_an_count(an); i < n; i++) {
        const tc_an_diag *d = tc_an_at(an, i);
        if (reported(cc, d->path, d->line, d->rule)) continue;
        if (cc->ndiags == cc->diag_cap) {
            cc->diag_cap = cc->diag_cap ? cc->diag_cap * 2 : 32;
            cc->diags = realloc(cc->diags, sizeof(tc_diag) * (size_t)cc->diag_cap);
            if (!cc->diags) abort();
        }
        tc_diag *out = &cc->diags[cc->ndiags++];
        memset(out, 0, sizeof *out);
        out->line = d->line; out->col = d->col; out->rule = d->rule; out->code = tc_rule_code(d->rule); out->path = d->path;
        out->warn = tc_rule_is_warning(d->rule);
        snprintf(out->msg, sizeof out->msg, "%s", d->msg);
        if (out->warn) cc->warnings++; else cc->errors++;
    }
    cc->last_diag = NULL;
    tc_an_free(an);
    tc_ops_free(ops);
}

void tc_check_module(tc_check *cc, tc_module *m) {
    pre_check_type_recursion(cc, m);                         /* a cyclic type lowers to the error type; the rest is checked */
    tc_writes_free(cc);
    int first = cc->ndiags;
    cc->flow_stale = 0; cc->nreset_units = 0;
    check_module_pre(cc, m);
    check_big_int_literals(cc);
    tc_scope *g = cc->scope;
    for (int i = 0; i < m->ndecls; i++)                      /* body phase (parallel unit: tc_check_decl_bodies) */
        tc_check_decl_bodies(cc, m, g, i);
    cc->scope = g;
    check_bodies_again(cc, m, g, first);
    check_unused_imports(cc, m);
    check_global_reads(cc, m);
    check_owner_effects(cc, m);
    check_expanding_chains(cc, m);                           /* over the generic call graph the bodies recorded */
    tc_writes_build(cc, m);
    tc_check_instances_scan(cc, m);
    tc_check_instances_drain(cc);
    check_big_int_literals(cc);
    judge(cc, m);
}

static void chk_job(void *vp, int i) {
    chk_par *pc = (chk_par *)vp;
    tc_check *cc = &pc->ccs[i];
    *cc = *pc->root;
    cc->diags = NULL; cc->ndiags = cc->diag_cap = 0;
    cc->trecs = NULL; cc->ntrecs = cc->trec_cap = 0;
    cc->asgn = NULL; cc->nasgn = cc->asgn_cap = 0; cc->census_valid = 0;
    cc->errors = cc->warnings = 0;
    cc->big_lits = NULL; cc->nbig_lits = cc->big_lit_cap = 0;
    tl_ninprog = 0; tl_ninfer = 0; tl_body_unit = NULL; cc->collecting = 0; cc->collected = NULL; cc->collected_empty = NULL; cc->yield_empty = NULL;
    cc->reset_units = NULL; cc->nreset_units = cc->reset_units_cap = 0;
    cc->this_type = NULL; cc->in_static = 0;
    cc->cur_ret = NULL; cc->cur_decl = NULL; cc->cur_method = NULL; cc->yield_lub = NULL; cc->lam_expected = NULL;
    /* move + narrowing state are derived from the flow graph; nothing to init here. */
    cc->scratch = &pc->arenas[i];
    tc_scope *gc = &pc->gclones[i];
    memset(gc, 0, sizeof *gc);
    gc->parent = NULL; gc->arena = cc->scratch; gc->namespace_decl = NULL; gc->fn_boundary = pc->g->fn_boundary;
    gc->bindings = NULL; gc->nbindings = gc->bindingcap = 0;
    gc->nsyms = gc->cap = pc->g->nsyms;
    gc->syms = (tc_sym *)tc_arena_alloc(cc->scratch, sizeof(tc_sym) * (size_t)(pc->g->nsyms > 0 ? pc->g->nsyms : 1));
    memcpy(gc->syms, pc->g->syms, sizeof(tc_sym) * (size_t)pc->g->nsyms);
    cc->scope = gc; cc->global_scope = gc;                  /* this job's module scope (home scopes chain to it) */
    tc_check_decl_bodies(cc, pc->m, gc, i);
    tc_dataflow_release();
}

void tc_check_module_mt(tc_check *cc, tc_module *m, int nthreads) {
    if (nthreads <= 1) { tc_check_module(cc, m); return; }
    pre_check_type_recursion(cc, m);                         /* a cyclic type lowers to the error type; the rest is checked */
    tc_writes_free(cc);
    int first = cc->ndiags;
    cc->flow_stale = 0; cc->nreset_units = 0;
    check_module_pre(cc, m);
    check_big_int_literals(cc);
    tc_scope *g = cc->scope;
    int n = m->ndecls;
    if (n > 0) {
        chk_par pc;
        pc.root = cc; pc.m = m; pc.g = g;
        pc.ccs = (tc_check *)malloc(sizeof(tc_check) * (size_t)n);
        pc.arenas = (tc_arena *)malloc(sizeof(tc_arena) * (size_t)n);
        pc.gclones = (tc_scope *)malloc(sizeof(tc_scope) * (size_t)n);
        for (int i = 0; i < n; i++) tc_arena_init(&pc.arenas[i], 1u << 12);
        tc_pool_parallel_for(nthreads, n, chk_job, &pc);
        for (int i = 0; i < n; i++) {                        /* deterministic merge, decl order */
            tc_check *jc = &pc.ccs[i];
            for (int k = 0; k < jc->ndiags; k++) {
                tc_diag *dg = &jc->diags[k];
                int dup = 0;                                 /* cross-job dedupe mirrors vdiag's (infer+check double-walk) */
                for (int q = 0; q < cc->ndiags; q++)
                    if (cc->diags[q].line == dg->line && cc->diags[q].col == dg->col &&
                        (cc->diags[q].path == dg->path || (cc->diags[q].path && dg->path && strcmp(cc->diags[q].path, dg->path) == 0)) &&
                        cc->diags[q].rule == dg->rule &&
                        (dg->general || cc->diags[q].general || strcmp(cc->diags[q].msg, dg->msg) == 0)) {
                        if (!dg->general && cc->diags[q].general) {      /* the cause replaces the general message */
                            char *detail = cc->diags[q].detail;
                            cc->diags[q] = *dg; dg->detail = NULL;
                            free(detail);
                        }
                        dup = 1; break;
                    }
                if (dup) { free((char *)dg->detail); continue; }
                if (cc->ndiags == cc->diag_cap) { cc->diag_cap = cc->diag_cap ? cc->diag_cap * 2 : 32; cc->diags = realloc(cc->diags, sizeof(tc_diag) * cc->diag_cap); }
                cc->diags[cc->ndiags++] = *dg;          /* shallow: `detail` ownership moves here */
                if (dg->warn) cc->warnings++; else cc->errors++;
            }
            for (int k = 0; k < jc->ntrecs; k++) {
                if (cc->ntrecs == cc->trec_cap) { cc->trec_cap = cc->trec_cap ? cc->trec_cap * 2 : 64; cc->trecs = realloc(cc->trecs, sizeof(tc_typerec) * cc->trec_cap); }
                cc->trecs[cc->ntrecs++] = jc->trecs[k];
            }
            cc->flow_stale |= jc->flow_stale;
            for (int k = 0; k < jc->nreset_units; k++) {
                if (cc->nreset_units == cc->reset_units_cap) {
                    cc->reset_units_cap = cc->reset_units_cap ? cc->reset_units_cap * 2 : 16;
                    cc->reset_units = realloc(cc->reset_units, sizeof *cc->reset_units * (size_t)cc->reset_units_cap);
                    if (!cc->reset_units) abort();
                }
                cc->reset_units[cc->nreset_units++] = jc->reset_units[k];
            }
            free(jc->diags); free(jc->trecs); free(jc->asgn); free(jc->reset_units);
        }
        free(pc.ccs); free(pc.gclones);
        /* The job arenas hold trec display strings and narrowed scopes, and the trecs merged
         * above point into them — so hand them to the parent checker, which releases them in
         * tc_check_dispose once those are done with. */
        if (cc->job_arenas) {                       /* a second check on the same cc: release the old set */
            for (int i = 0; i < cc->njob_arenas; i++) tc_arena_destroy(&cc->job_arenas[i]);
            free(cc->job_arenas);
        }
        cc->job_arenas = pc.arenas; cc->njob_arenas = n;
    }
    cc->scope = g;
    check_bodies_again(cc, m, g, first);
    check_unused_imports(cc, m);
    check_global_reads(cc, m);
    check_owner_effects(cc, m);
    check_expanding_chains(cc, m);                           /* the jobs recorded the generic call graph on the decls */
    tc_writes_build(cc, m);
    tc_check_instances_scan(cc, m);
    tc_check_instances_drain(cc);
    judge(cc, m);
}

void tc_check_decl_bodies(tc_check *cc, tc_module *m, tc_scope *g, int i) {
    /* Reset per decl: the flow graph is per-body, so nothing reusable is lost, and the
     * cache stays small. */
    tc_dataflow_reset();
    cc->trec_base = cc->ntrecs;              /* (line,name) use-updates never cross a decl boundary */
    const char *prev_src = enter_decl_src(cc, m->decls[i]);   /* names resolve as seen from THIS file */
    check_body_fn_ns_alias(cc, m, g, i);
    check_body_class(cc, m, g, i);
    check_body_prototype(cc, m, g, i);
    check_big_int_literals(cc);
    leave_decl_src(cc, prev_src);
    cc->scope = g;
}
