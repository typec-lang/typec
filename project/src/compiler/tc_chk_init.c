/**
 * tc_chk_init.c - Instance field initialization inside `init` (spec 3.1.17.1, 3.1.17.2).
 *
 * Runs after the body is checked. Each read of a required field, each use of `this` and each
 * method call on `this` asks the flow graph which fields are assigned at that point. A required
 * field is a per-instance attribute with no declaration initializer and a non-nullable type.
 * A call never counts as an assignment.
 *
 * A closure is checked where it is created: its body's flow continues from that point, and its
 * own writes stay in its own flow.
 */
#include "tc_chk.h"

typedef struct { int32_t ref; const char *name; int len; } init_field;

typedef struct {
    tc_check   *cc;
    tc_type    *cls;
    init_field *fields; int nfields;
    tc_expr    *lambda;                 /* the innermost closure being walked */
} init_walk;

static void walk_expr(init_walk *w, tc_expr *e);
static void walk_stmt(init_walk *w, tc_stmt *s);

static init_field *field_by_ref(init_walk *w, int32_t ref) {
    for (int i = 0; ref != TC_REF_NONE && i < w->nfields; i++)
        if (w->fields[i].ref == ref) return &w->fields[i];
    return NULL;
}

static init_field *field_by_name(init_walk *w, const char *name, int len) {
    for (int i = 0; i < w->nfields; i++)
        if (name_eq(w->fields[i].name, w->fields[i].len, name, len)) return &w->fields[i];
    return NULL;
}

static int is_attr(const tc_type *cls, const char *name, int len) {
    for (int i = 0; i < cls->nattrs; i++)
        if (name_eq(cls->attrs[i].name, cls->attrs[i].namelen, name, len)) return 1;
    return 0;
}

static int is_method(const tc_type *cls, const char *name, int len) {
    for (int i = 0; i < cls->nmethods; i++)
        if (tc_method_answers_to(&cls->methods[i], name, len)) return 1;
    return 0;
}

static int unassigned(init_walk *w, tc_flow *at, const init_field *f) {
    return at && flow_assigned_at(w->cc, at, f->ref) == FLOW_UNASSIGNED;
}

static const init_field *first_unassigned(init_walk *w, tc_flow *at) {
    for (int i = 0; i < w->nfields; i++)
        if (unassigned(w, at, &w->fields[i])) return &w->fields[i];
    return NULL;
}

static void check_read(init_walk *w, tc_expr *e, tc_flow *at, const init_field *f) {
    if (unassigned(w, at, f))
        diag(w->cc, e, TC_RULE_CLASS_USED_BEFORE_ASSIGNED, "attribute '%.*s' is read before it is assigned", f->len, f->name);
}

static void check_method_call(init_walk *w, tc_expr *e, tc_flow *at) {
    const init_field *f = first_unassigned(w, at);
    if (f) diag(w->cc, e, TC_RULE_CLASS_USED_BEFORE_ASSIGNED, "method '%.*s' may read attribute '%.*s' before it is assigned",
                e->namelen, e->name, f->len, f->name);
}

static void check_escape(init_walk *w, tc_expr *e, tc_flow *at) {
    const init_field *f = first_unassigned(w, at);
    if (f) diag(w->cc, e, TC_RULE_CLASS_ESCAPE_BEFORE_INITIALIZED, "'this' escapes before attribute '%.*s' is assigned", f->len, f->name);
}

/* `this.name`. A method may read any field, so its call needs all of them. */
static void walk_this_member(init_walk *w, tc_expr *e) {
    tc_flow *at = tc_flow_at(e->a);
    const init_field *f = field_by_name(w, e->name, e->namelen);
    if (f) { check_read(w, e, at, f); return; }
    if (is_attr(w->cls, e->name, e->namelen)) return;
    check_method_call(w, e, at);
}

/* A plain `=`: its target is written, not read. Storing `this` in its own field is the cycle
 * the spec allows; only the rest of the target and the value are uses. */
static void walk_assign(init_walk *w, tc_expr *e) {
    tc_expr *t = e->a;
    int own_field = t && ((t->kind == TC_E_MEMBER && t->a && t->a->kind == TC_E_THIS) ||
                          (t->kind == TC_E_IDENT && field_by_ref(w, tc_flow_ref_of(e))));
    if (own_field) {
        if (w->lambda) check_escape(w, e, tc_flow_at(w->lambda));
        if (e->b && e->b->kind == TC_E_THIS && !w->lambda) return;
    } else if (t && t->kind == TC_E_MEMBER) walk_expr(w, t->a);
    else if (t && t->kind == TC_E_INDEX) {
        walk_expr(w, t->a);
        for (int i = 0; i < t->nlist; i++) walk_expr(w, t->list[i]);
    } else if (t && t->kind != TC_E_IDENT) walk_expr(w, t);
    walk_expr(w, e->b);
}

static void walk_expr(init_walk *w, tc_expr *e) {
    if (!e) return;
    switch (e->kind) {
        case TC_E_THIS:
            check_escape(w, e, tc_flow_at(e));
            return;
        case TC_E_IDENT: {
            const init_field *f = field_by_ref(w, tc_flow_ref_of(e));
            if (f) check_read(w, e, tc_flow_at(e), f);
            else if (e->flow && (((const tc_flow_use *)e->flow)->flags & TC_FLOW_USE_PATH) &&
                     is_method(w->cls, e->name, e->namelen)) check_method_call(w, e, tc_flow_at(e));
            return;
        }
        case TC_E_MEMBER:
            if (e->a && e->a->kind == TC_E_THIS && e->name) { walk_this_member(w, e); return; }
            break;
        case TC_E_ASSIGN:
            if (e->op == TC_TOK_ASSIGN) { walk_assign(w, e); return; }
            break;
        case TC_E_LAMBDA: {
            tc_expr *saved = w->lambda;
            w->lambda = e;
            walk_expr(w, e->a);
            walk_stmt(w, e->block);
            w->lambda = saved;
            return;
        }
        default: break;
    }
    walk_expr(w, e->a); walk_expr(w, e->b); walk_expr(w, e->c);
    for (int i = 0; i < e->nlist; i++) walk_expr(w, e->list[i]);
    for (int i = 0; i < e->ncases; i++) { walk_expr(w, e->cases[i].guard); walk_expr(w, e->cases[i].body); }
    walk_stmt(w, e->block);
}

static void walk_stmt(init_walk *w, tc_stmt *s) {
    if (!s || s->kind == TC_S_FNDECL) return;
    for (int i = 0; i < s->nstmts; i++) walk_stmt(w, s->stmts[i]);
    for (int i = 0; i < s->nvars; i++) walk_expr(w, s->vars[i].init);
    walk_expr(w, s->expr); walk_expr(w, s->cond); walk_stmt(w, s->init); walk_expr(w, s->update);
    walk_expr(w, s->iter); walk_expr(w, s->iter_end); walk_expr(w, s->iter_step);
    walk_stmt(w, s->then_s); walk_stmt(w, s->else_s);
    for (int i = 0; i < s->nscases; i++) {
        walk_expr(w, s->scases[i].guard);
        walk_expr(w, s->scases[i].body_expr);
        walk_stmt(w, s->scases[i].body_block);
    }
}

void check_init_flow(tc_check *cc, tc_decl *cls, tc_method *m, tc_scope *ms) {
    tc_type *t = cls->aliased;
    if (!m->exit_flow) return;
    if (m->this_ref != TC_REF_NONE &&
        flow_assigned_at(cc, (tc_flow *)m->exit_flow, m->this_ref) == FLOW_ASSIGNED)
        diag_at(cc, m->line, m->col, TC_RULE_CLASS_UNCONDITIONAL_RECURSION,
                "every path through 'init' creates a new '%.*s', so it never finishes", cls->namelen, cls->name);
    if (!m->field_refs) return;
    init_field *fields = tc_arena_alloc(cc->scratch, sizeof *fields * (size_t)m->nfield_refs);
    int n = 0;
    for (int i = 0; i < m->nfield_refs; i++) {
        tc_attr *at = NULL;
        for (int a = 0; a < t->nattrs && !at; a++)
            if (name_eq(t->attrs[a].name, t->attrs[a].namelen, m->field_refs[i].name, m->field_refs[i].namelen))
                at = &t->attrs[a];
        if (!at || at->init || at->is_static) continue;
        tc_sem *ft = at->type ? tc_lower_type_scoped(cc->sem, ms, at->type) : NULL;
        if (!ft || ft->kind == TCS_NULLABLE) continue;
        fields[n++] = (init_field){ m->field_refs[i].ref, at->name, at->namelen };
    }
    init_walk w = { cc, t, fields, n, NULL };
    if (t->kind == TC_T_CLASS && n > 0) {
        walk_stmt(&w, m->body_block);
        walk_expr(&w, m->body_expr);
    }
    for (int i = 0; i < n; i++)
        if (unassigned(&w, (tc_flow *)m->exit_flow, &fields[i]))
            diag_at(cc, m->line, m->col, TC_RULE_CLASS_UNINITIALIZED_FIELD, "attribute '%.*s' is not assigned on every path through 'init'",
                    fields[i].len, fields[i].name);
}
