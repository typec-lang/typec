/**
 * tc_chk_perm.c - Which method a receiver answers with, and can a call's result alias a const
 * source. The second reads the AST only, so it is safe from any body-checking job.
 */
#include "tc_chk.h"

tc_method *method_of(tc_check *cc, tc_sem *recv, const char *nm, int nl) {
    while (recv && recv->kind == TCS_NULLABLE) recv = recv->elem;
    if (!recv) return NULL;
    if (recv->kind == TCS_ARRAY) return builtin_proto_decl(cc, "array", 5, nm, nl);
    if (recv->kind == TCS_STRUCT)
        return recv->name && recv->namelen ? proto_method_decl(cc, recv, nm, nl, -1) : NULL;
    tc_method *m = NULL;
    member_method(cc, recv, nm, nl, &m);
    return m;
}

tc_expr *method_receiver(const tc_expr *e) {
    tc_expr *c = e->a;
    if (e->kind != TC_E_CALL) return c;
    if (c && c->kind == TC_E_MEMBER && (c->rmethod || !e->rmethod)) return c->a;
    return e->rmethod ? c : NULL;
}

/* ---- can a result alias a source? ---------------------------------------------------------- */

typedef struct {
    const char *root; int rootlen;     /* a parameter's name; NULL is `this` */
    int root_copies;                   /* the root is an array whose elements are copied values */
    const char *name[32]; int len[32]; int n;
    int unknown;
} alias_walk;

static int mentions_stmt(alias_walk *w, const tc_stmt *s);

static int tainted(alias_walk *w, const char *nm, int nl) {
    if (w->root && name_eq(w->root, w->rootlen, nm, nl)) return 1;
    for (int i = 0; i < w->n; i++) if (name_eq(w->name[i], w->len[i], nm, nl)) return 1;
    return 0;
}

static int is_root(const alias_walk *w, const tc_expr *e) {
    if (!e) return 0;
    if (e->kind == TC_E_THIS) return !w->root;
    return e->kind == TC_E_IDENT && w->root && name_eq(w->root, w->rootlen, e->name, e->namelen);
}

/* An element or the length read out of the root array: a copied value, never the array. */
static int copies_out(const alias_walk *w, const tc_expr *e) {
    if (!w->root_copies || !is_root(w, e->a)) return 0;
    return e->kind == TC_E_INDEX || (e->kind == TC_E_MEMBER && name_eq(e->name, e->namelen, "length", 6));
}

static int mentions(alias_walk *w, const tc_expr *e) {
    if (!e) return 0;
    if (e->kind == TC_E_THIS) return !w->root;
    if (e->kind == TC_E_IDENT) return tainted(w, e->name, e->namelen);
    if (!copies_out(w, e) && mentions(w, e->a)) return 1;
    if (mentions(w, e->b) || mentions(w, e->c) || mentions_stmt(w, e->block)) return 1;
    for (int i = 0; i < e->nlist; i++) if (mentions(w, e->list[i])) return 1;
    for (int i = 0; i < e->ncases; i++) if (mentions(w, e->cases[i].body)) return 1;
    return 0;
}

static int mentions_stmt(alias_walk *w, const tc_stmt *s) {
    if (!s) return 0;
    for (int i = 0; i < s->nvars; i++) if (mentions(w, s->vars[i].init)) return 1;
    for (int i = 0; i < s->nstmts; i++) if (mentions_stmt(w, s->stmts[i])) return 1;
    if (mentions(w, s->expr) || mentions(w, s->cond) || mentions(w, s->iter) ||
        mentions_stmt(w, s->then_s) || mentions_stmt(w, s->else_s) || mentions_stmt(w, s->init)) return 1;
    for (int i = 0; i < s->nscases; i++)
        if (mentions_stmt(w, s->scases[i].body_block) || mentions(w, s->scases[i].body_expr)) return 1;
    return 0;
}

static void taint(alias_walk *w, const char *nm, int nl) {
    if (!nm || tainted(w, nm, nl)) return;
    if (w->n >= 32) { w->unknown = 1; return; }
    w->name[w->n] = nm; w->len[w->n++] = nl;
}

static int taint_expr(alias_walk *w, const tc_expr *e);

static int taint_stmt(alias_walk *w, const tc_stmt *s) {
    if (!s) return 0;
    for (int i = 0; i < s->nvars; i++) {
        const tc_vardecl *v = &s->vars[i];
        if (taint_expr(w, v->init)) return 1;
        if (!mentions(w, v->init)) continue;
        if (v->dkind) for (int k = 0; k < v->ndelems; k++) taint(w, v->delems[k], v->delemlens[k]);
        else taint(w, v->name, v->namelen);
    }
    if (s->kind == TC_S_FOREACH && mentions(w, s->iter)) taint(w, s->var1, s->var1len);
    if (s->kind == TC_S_MATCH && mentions(w, s->cond)) return 1;
    if (s->kind == TC_S_RETURN && mentions(w, s->expr)) return 1;
    if (taint_expr(w, s->expr) || taint_expr(w, s->cond)) return 1;
    for (int i = 0; i < s->nstmts; i++) if (taint_stmt(w, s->stmts[i])) return 1;
    if (taint_stmt(w, s->then_s) || taint_stmt(w, s->else_s) || taint_stmt(w, s->init)) return 1;
    for (int i = 0; i < s->nscases; i++)
        if (taint_stmt(w, s->scases[i].body_block) || mentions(w, s->scases[i].body_expr)) return 1;
    return 0;
}

static int taint_expr(alias_walk *w, const tc_expr *e) {
    if (!e || e->kind == TC_E_LAMBDA) return 0;
    if (e->kind == TC_E_ASSIGN && e->a && e->a->kind == TC_E_IDENT && mentions(w, e->b)) taint(w, e->a->name, e->a->namelen);
    if (e->kind == TC_E_MATCH && mentions(w, e->a)) return 1;
    if (taint_expr(w, e->a) || taint_expr(w, e->b) || taint_expr(w, e->c) || taint_stmt(w, e->block)) return 1;
    for (int i = 0; i < e->nlist; i++) if (taint_expr(w, e->list[i])) return 1;
    return 0;
}

static int array_of_copied(tc_check *cc, tc_sem *t) {
    while (t && t->kind == TCS_NULLABLE) t = t->elem;
    return t && t->kind == TCS_ARRAY && tc_sem_const(cc->sem, t->elem) == t->elem;
}

int body_may_return(tc_check *cc, const tc_expr *body_expr, const tc_stmt *body_block, const char *root, int rootlen, tc_sem *root_sem) {
    alias_walk w = { .root = root, .rootlen = rootlen, .root_copies = root && array_of_copied(cc, root_sem) };
    if (body_expr) return mentions(&w, body_expr);
    for (int pass = 0; pass < 3; pass++) {
        if (taint_stmt(&w, body_block) || w.unknown) return 1;
    }
    return 0;
}
