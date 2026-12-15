/**
 * tc_flow.c - Control-flow graph construction.
 *
 * A purely syntactic pass: it never consults symbols, sem types, or the checker.
 * That is deliberate — it means the graph can be built once, before checking, and
 * then read concurrently by every checker thread with no synchronisation.
 *
 * References are matched by BINDING, not by name: the builder keeps its own lexical
 * stack and hands each binding a dense id, so a shadowed `x` can never be confused
 * with the outer one. `this.<field>` gets ids from a per-function table (move
 * analysis tracks those too), and NESTED PATHS (`o.inner.s`) are interned by
 * (parent ref, field name) so every prefix has its own id.
 *
 * What a call or a field write does to a path is NOT decided here: it takes types and effect
 * summaries, so the query answers it (tc_chk_flow.c). The graph only records where they happen.
 *
 * See tc_flow.h for the two construction invariants. They are load-bearing.
 */

#include "tc_flow.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "tc_sync.h"

typedef struct { const char *name; int len; int32_t ref; const void *origin; tc_vardecl *var; } fbind;
/* A nested access path, interned by (parent reference, field name), so `o.inner.s` is
 * (( o )-> inner )-> s and each prefix has its own dense id. Rooting on the parent's REF
 * rather than on a name keeps shadowing exact, exactly as plain bindings do. */
typedef struct { int32_t parent; const char *name; int len; int32_t ref; } fpath;
typedef struct { tc_flow *brk, *cont; } floop;

typedef struct {
    tc_arena *arena;
    tc_flow  *cur;
    tc_flow  *unreachable;      /* one shared sentinel per module */
    /* node ids come from next_flow_id() — process-global, not per-builder */
    int32_t   next_ref;

    fbind    *binds; int nbinds, bindcap;      /* lexical stack of live bindings */
    fbind    *fields; int nfields, fieldcap;   /* this.<field> refs, per function */
    fbind    *outer; int nouter, outercap;     /* names bound outside the function, per function */
    fpath    *paths; int npaths, pathcap;      /* nested `a.b.c` refs, per function */
    /* Every function-level `return` merges here, as does the fall-through off the end, so
     * one node represents "the state on exit". Nothing points at it from the AST — it is the
     * query point for definite assignment. (typescript-go calls this the ReturnFlowNode.) */
    tc_flow  *retlabel;
    floop    *loops; int nloops, loopcap;      /* break/continue targets */
    /* Enclosing `do { … }` expressions. A `return` inside one YIELDS THE DO'S VALUE and
     * control continues after it — it does not leave the function. Without this the do's
     * return marked the rest of the function unreachable, which silently disabled
     * narrowing (and every other flow fact) for everything downstream. */
    tc_flow **doexit; int ndo, docap;
    tc_expr *prebound_expr, *optional_done, *checked_expr;
    /* `init` bodies only: `this` and lambdas carry their flow node under this reference, and
     * `new` of the enclosing class writes it. Nothing else does. */
    int32_t  this_ref;
    const char *self_name; int self_len;     /* the class being bound */
} fbuild;

/* ---- small growable vectors (builder scratch — malloc, not the arena) ---- */

#define VPUSH(vec, n, cap, val)                                                    \
    do {                                                                           \
        if ((n) == (cap)) {                                                        \
            (cap) = (cap) ? (cap) * 2 : 16;                                        \
            (vec) = realloc((vec), sizeof *(vec) * (size_t)(cap));                 \
            if (!(vec)) { fprintf(stderr, "typec: out of memory\n"); abort(); }     \
        }                                                                          \
        (vec)[(n)++] = (val);                                                      \
    } while (0)

/* ---- node construction ------------------------------------------------- */

/* Node ids are PROCESS-GLOBAL and monotonic, not per-module.
 *
 * The dataflow caches are keyed on (node id, reference, lattice). With per-module ids
 * restarting at 0, a cache entry from an already-compiled file aliased a later file's
 * nodes — and its cached fact pointed into an arena that had since been destroyed. Making
 * ids unique means a stale entry can never be *found*: it becomes unreachable garbage
 * instead of a wrong answer, and no reset discipline is load-bearing for correctness.
 * (This is also what typescript-go does — an atomic counter per AST node.) */
static uint32_t next_flow_id(void) {
    static tc_static_mutex id_lock = TC_STATIC_MUTEX_INIT;   /* the first build is NOT always single-threaded:
                                                                * typec-dev's conformance runner builds on every pool thread */
    static uint32_t counter = 1;          /* 0 is never a valid node id */
    tc_static_mutex_lock(&id_lock);
    uint32_t v = counter++;
    tc_static_mutex_unlock(&id_lock);
    return v;
}

static tc_flow *fnode(fbuild *b, uint32_t flags) {
    tc_flow *f = tc_arena_alloc(b->arena, sizeof *f);
    memset(f, 0, sizeof *f);
    f->flags = flags;
    f->id    = next_flow_id();
    f->ref   = TC_REF_NONE;
    return f;
}

static tc_flow *flow_label(fbuild *b, int loop) {
    return fnode(b, loop ? (uint32_t)TC_FLOW_LOOP_LABEL : (uint32_t)TC_FLOW_BRANCH_LABEL);
}

/* Wire an edge. Unreachable antecedents are pruned and duplicates dropped, so a
 * label's antecedent count is a meaningful "how many paths reach here". Appends,
 * so the list stays in SOURCE ORDER — invariant 1 depends on that. */
static void flow_add_ante(fbuild *b, tc_flow *label, tc_flow *ante) {
    if (!label || !ante) return;
    if (ante->flags & TC_FLOW_UNREACHABLE) return;
    for (tc_flow_edge *e = label->antecedents; e; e = e->next)
        if (e->flow == ante) return;
    tc_flow_edge *e = tc_arena_alloc(b->arena, sizeof *e);
    e->flow = ante; e->next = NULL;
    if (!label->antecedents) label->antecedents = e;
    else {
        tc_flow_edge *t = label->antecedents;
        while (t->next) t = t->next;
        t->next = e;
    }
    if (++label->nantecedents > 1) label->flags |= TC_FLOW_SHARED;
}

/* 0 antecedents -> unreachable; 1 -> return it (the label vanishes); n -> the label.
 * The elision is why straight-line code becomes a long single-antecedent chain the
 * query walks with a loop instead of recursion. Loop labels are never elided: their
 * identity is what makes a back-edge recognisable. */
static tc_flow *flow_finish_label(fbuild *b, tc_flow *label) {
    if (!label || label->nantecedents == 0) return b->unreachable;
    if (label->nantecedents == 1 && !(label->flags & TC_FLOW_LOOP_LABEL))
        return label->antecedents->flow;
    return label;
}

/* ---- the narrowing filter (invariant 2) -------------------------------- */

/* A reference we can track: a plain identifier, `this.<field>`, or a nested access path
 * built from those (`o.inner.s`, `this.a.b`). The whole prefix must be trackable — `f().x`
 * and `a[i].x` are not, because their root is not a stable location. */
static int is_narrowable_ref(const tc_expr *e) {
    if (!e) return 0;
    if (e->kind == TC_E_IDENT) return 1;
    if (e->kind == TC_E_MEMBER && e->name) {
        if (e->a && e->a->kind == TC_E_THIS) return 1;
        return is_narrowable_ref(e->a);
    }
    return 0;
}

/* A call narrows only if it could be a type guard applied to something trackable —
 * i.e. it has at least one narrowable argument. Without this filter every `if (f())`
 * would allocate a condition node the checker can never use. */
static int has_narrowable_arg(const tc_expr *e) {
    for (int i = 0; i < e->nlist; i++)
        if (is_narrowable_ref(e->list[i])) return 1;
    return 0;
}

int tc_flow_is_narrowing(const tc_expr *e) {
    if (!e) return 0;
    switch (e->kind) {
        case TC_E_IDENT:  return 1;
        case TC_E_MEMBER: return is_narrowable_ref(e);
        case TC_E_DENULL: return tc_flow_is_narrowing(e->a);
        case TC_E_IS:     return is_narrowable_ref(e->a);
        case TC_E_CALL:   return has_narrowable_arg(e);
        case TC_E_CAST:   return tc_flow_is_narrowing(e->a);
        case TC_E_ASSIGN: return is_narrowable_ref(e->a);
        case TC_E_UNARY:  return e->op == TC_TOK_BANG && tc_flow_is_narrowing(e->a);
        case TC_E_BINARY:
            if (e->op == TC_TOK_ANDAND || e->op == TC_TOK_OROR)
                return tc_flow_is_narrowing(e->a) || tc_flow_is_narrowing(e->b);
            if (e->op == TC_TOK_EQ || e->op == TC_TOK_NE)
                return is_narrowable_ref(e->a) || is_narrowable_ref(e->b);
            return 0;
        default: return 0;
    }
}

static tc_flow *flow_condition(fbuild *b, tc_flow *ante, tc_expr *cond, int true_sense) {
    if (!cond || !ante) return ante;
    if (ante->flags & TC_FLOW_UNREACHABLE) return ante;
    if (cond->kind == TC_E_BOOL) cond->const_truth = cond->tok.len == 4 ? 1 : 2;
    else if (!tc_flow_is_narrowing(cond)) return ante;
    tc_flow *f = fnode(b, true_sense ? (uint32_t)TC_FLOW_TRUE_COND : (uint32_t)TC_FLOW_FALSE_COND);
    f->node = cond; f->antecedent = ante;
    f->line = cond->line; f->col = cond->col;
    return f;
}

/* ---- bindings ----------------------------------------------------------- */

static int32_t new_ref(fbuild *b, int path) { return b->next_ref++ * 2 + path; }

static int32_t bind_declare_origin(fbuild *b, const char *name, int len, const void *origin) {
    if (!name || len <= 0) return TC_REF_NONE;
    fbind nb = { name, len, new_ref(b, 0), origin, NULL };
    VPUSH(b->binds, b->nbinds, b->bindcap, nb);
    return nb.ref;
}

static int32_t bind_declare(fbuild *b, const char *name, int len) {
    return bind_declare_origin(b, name, len, NULL);
}

static int32_t bind_lookup(fbuild *b, const char *name, int len) {
    for (int i = b->nbinds - 1; i >= 0; i--)          /* innermost wins */
        if (b->binds[i].len == len && memcmp(b->binds[i].name, name, (size_t)len) == 0)
            return b->binds[i].ref;
    return TC_REF_NONE;
}

/* Lookup only — never mints a new id. Used for the bare-identifier fallback, where minting
 * would invent references for ordinary globals that merely share an attribute's name. */
static int32_t field_lookup(fbuild *b, const char *name, int len) {
    for (int i = 0; i < b->nfields; i++)
        if (b->fields[i].len == len && memcmp(b->fields[i].name, name, (size_t)len) == 0)
            return b->fields[i].ref;
    return TC_REF_NONE;
}

static int32_t field_ref(fbuild *b, const char *name, int len) {
    for (int i = 0; i < b->nfields; i++)
        if (b->fields[i].len == len && memcmp(b->fields[i].name, name, (size_t)len) == 0)
            return b->fields[i].ref;
    fbind nf = { name, len, new_ref(b, 1), NULL, NULL };
    VPUSH(b->fields, b->nfields, b->fieldcap, nf);
    return nf.ref;
}

static int32_t outer_ref(fbuild *b, const char *name, int len) {
    for (int i = 0; i < b->nouter; i++)
        if (b->outer[i].len == len && memcmp(b->outer[i].name, name, (size_t)len) == 0)
            return b->outer[i].ref;
    fbind nf = { name, len, new_ref(b, 1), NULL, NULL };
    VPUSH(b->outer, b->nouter, b->outercap, nf);
    return nf.ref;
}

static int32_t path_ref(fbuild *b, int32_t parent, const char *name, int len) {
    if (parent == TC_REF_NONE || !name || len <= 0) return TC_REF_NONE;
    for (int i = 0; i < b->npaths; i++)
        if (b->paths[i].parent == parent && b->paths[i].len == len &&
            memcmp(b->paths[i].name, name, (size_t)len) == 0)
            return b->paths[i].ref;
    fpath np = { parent, name, len, new_ref(b, 1) };
    VPUSH(b->paths, b->npaths, b->pathcap, np);
    return np.ref;
}

/* The reference an expression denotes, or TC_REF_NONE.
 *
 * Plain bindings, `this.<field>`, and now arbitrary nested paths (`o.inner.s`,
 * `this.a.b`). A path is only trackable while its whole prefix is: `f().x` and `a[i].x`
 * yield TC_REF_NONE because the root is not a stable location. */
static int32_t ref_of(fbuild *b, tc_expr *e) {
    if (!e) return TC_REF_NONE;
    if (e->kind == TC_E_IDENT) {
        int32_t r = bind_lookup(b, e->name, e->namelen);
        /* Inside a method, a bare name that is not a local or parameter refers to the
         * enclosing class's attribute — `value = v` means `this.value = v`. The reference
         * supports this and runs it correctly; typec's CODEGEN does not yet (TCE900, tracked
         * separately), but the flow graph has to model it or definite assignment reports
         * fields that the body plainly assigns. Lookup-only: attributes are pre-registered,
         * so an ordinary global never accidentally mints one. */
        if (r == TC_REF_NONE) r = field_lookup(b, e->name, e->namelen);
        if (r == TC_REF_NONE) r = outer_ref(b, e->name, e->namelen);
        return r;
    }
    if (e->kind == TC_E_MEMBER && e->name) {
        if (e->a && e->a->kind == TC_E_THIS) return field_ref(b, e->name, e->namelen);
        return path_ref(b, ref_of(b, e->a), e->name, e->namelen);
    }
    return TC_REF_NONE;
}

static void attach_use(fbuild *b, tc_expr *e, int32_t ref) {
    if (ref == TC_REF_NONE) return;                  /* nothing trackable — no allocation */
    tc_flow_use *u = tc_arena_alloc(b->arena, sizeof *u);
    u->flow = b->cur; u->ref = ref;
    u->binding_origin = NULL; u->binding_name = NULL; u->saved = NULL;
    if (e->kind == TC_E_IDENT)
        for (int i = b->nbinds - 1; i >= 0; i--)
            if (b->binds[i].ref == ref) {
                u->binding_origin = b->binds[i].origin; u->binding_name = b->binds[i].name; u->saved = b->binds[i].var;
                break;
            }
    u->flags = e->kind == TC_E_MEMBER ||
               (e->kind == TC_E_IDENT && bind_lookup(b, e->name, e->namelen) == TC_REF_NONE)
                   ? TC_FLOW_USE_PATH : 0;
    e->flow = u;
    if (b->cur) {
        /* Two-state counter: the first use marks the node referenced, a later one
         * marks it shared — a hint that caching a result there pays off. */
        if (b->cur->flags & TC_FLOW_REFERENCED) b->cur->flags |= TC_FLOW_SHARED;
        else b->cur->flags |= TC_FLOW_REFERENCED;
    }
}

static void emit_assign(fbuild *b, tc_expr *at, int32_t ref) {
    if (ref == TC_REF_NONE) return;
    tc_flow *f = fnode(b, TC_FLOW_ASSIGN);
    f->node = at; f->ref = ref; f->antecedent = b->cur;
    if (at) { f->line = at->line; f->col = at->col; }
    b->cur = f;
}

static void emit_effect(fbuild *b, tc_expr *at) {
    if (b->cur->flags & TC_FLOW_UNREACHABLE) return;
    tc_flow *f = fnode(b, TC_FLOW_EFFECT);
    f->node = at; f->antecedent = b->cur;
    if (at) { f->line = at->line; f->col = at->col; }
    b->cur = f;
}

/* A foreach over an object calls into it, before the first element and again on every turn. */
static void emit_iterate(fbuild *b, tc_stmt *s) {
    if (s->is_range || (b->cur->flags & TC_FLOW_UNREACHABLE)) return;
    emit_effect(b, s->iter);
    b->cur->flags |= TC_FLOW_ITERATE;
}

static void emit_call(fbuild *b, tc_expr *call) {
    if (b->cur->flags & TC_FLOW_UNREACHABLE) return;
    tc_flow *f = fnode(b, TC_FLOW_CALL);
    f->node = call; f->antecedent = b->cur;
    f->line = call->line; f->col = call->col;
    b->cur = f;
}

static void emit_part_assign(fbuild *b, tc_expr *at, int32_t ref) {
    tc_flow *before = b->cur;
    emit_assign(b, at, ref);
    if (b->cur != before) b->cur->flags |= TC_FLOW_PART;
}

static void add_match_bypass(fbuild *b, tc_flow *post, tc_flow *entry, const int *covered) {
    if (entry->flags & TC_FLOW_UNREACHABLE) return;
    tc_flow *f = fnode(b, TC_FLOW_MATCH_BYPASS);
    f->antecedent = entry; f->covered = covered;
    flow_add_ante(b, post, f);
}

/* An assignment names this binding: it can no longer hold a saved condition. */
static void mark_reassigned(fbuild *b, const tc_expr *t) {
    if (!t || t->kind != TC_E_IDENT) return;
    int32_t r = bind_lookup(b, t->name, t->namelen);
    for (int i = b->nbinds - 1; r != TC_REF_NONE && i >= 0; i--)
        if (b->binds[i].ref == r) { if (b->binds[i].var) b->binds[i].var->reassigned = 1; return; }
}

/* A write of this target may reach other paths through an alias: a field, or a bare name that is
 * not a local. It comes before the target's ASSIGN, so the target itself stops at the ASSIGN. */
static int target_aliases(fbuild *b, const tc_expr *t) {
    if (!t) return 0;
    return t->kind == TC_E_MEMBER || (t->kind == TC_E_IDENT && bind_lookup(b, t->name, t->namelen) == TC_REF_NONE);
}

/* ---- the walk ----------------------------------------------------------- */

static void bind_expr(fbuild *b, tc_expr *e);
static void bind_stmt(fbuild *b, tc_stmt *s);

static tc_expr *null_condition(fbuild *b, tc_expr *value) {
    tc_expr *cond = tc_arena_alloc(b->arena, sizeof *cond);
    tc_expr *nil = tc_arena_alloc(b->arena, sizeof *nil);
    memset(cond, 0, sizeof *cond); memset(nil, 0, sizeof *nil);
    nil->kind = TC_E_NULL;
    cond->kind = TC_E_BINARY; cond->op = TC_TOK_EQ;
    cond->a = value; cond->b = nil;
    if (value) { cond->line = value->line; cond->col = value->col; }
    return cond;
}

static tc_flow *null_guard(fbuild *b, tc_flow *ante, tc_expr *cond, int is_null) {
    if (ante->flags & TC_FLOW_UNREACHABLE) return ante;
    tc_flow *f = fnode(b, TC_FLOW_NULL_GUARD |
                         (is_null ? (uint32_t)TC_FLOW_TRUE_COND : (uint32_t)TC_FLOW_FALSE_COND));
    f->node = cond; f->antecedent = ante;
    f->line = cond->line; f->col = cond->col;
    return f;
}

static int literal_nullness(const tc_expr *e) {
    if (!e) return 0;
    switch (e->kind) {
        case TC_E_NULL: return 1;
        case TC_E_INT: case TC_E_FLOAT: case TC_E_DOUBLE:
        case TC_E_STR: case TC_E_BINSTR: case TC_E_BOOL: return -1;
        default: return 0;
    }
}

static tc_expr *optional_link(fbuild *b, tc_expr *e) {
    tc_expr *link = NULL;
    for (tc_expr *x = e; x && x != b->prebound_expr; x = x->a) {
        if (x != e && x->paren) break;
        if (x->kind == TC_E_MEMBER) {
            if (x->op == TC_TOK_QDOT && x != b->optional_done) link = x;
        } else if (x->kind == TC_E_CALL) {
            if (x->op == TC_TOK_QUESTION && x != b->optional_done) link = x;
        } else if (x->kind != TC_E_INDEX && x->kind != TC_E_DENULL) break;
    }
    return link;
}

static void bind_optional(fbuild *b, tc_expr *e, tc_expr *link) {
    bind_expr(b, link->a);
    tc_expr *cond = null_condition(b, link->a);
    tc_flow *entry = b->cur, *post = flow_label(b, 0);
    flow_add_ante(b, post, null_guard(b, flow_condition(b, entry, cond, 1), cond, 1));
    b->cur = flow_condition(b, entry, cond, 0);
    tc_expr *saved_expr = b->prebound_expr, *saved_done = b->optional_done;
    b->prebound_expr = link->a; b->optional_done = link;
    bind_expr(b, e);
    b->prebound_expr = saved_expr; b->optional_done = saved_done;
    flow_add_ante(b, post, null_guard(b, b->cur, cond, 0));
    b->cur = flow_finish_label(b, post);
}

static void bind_condition(fbuild *b, tc_expr *cond, tc_flow *tl, tc_flow *fl) {
    if (!cond) { flow_add_ante(b, tl, b->cur); flow_add_ante(b, fl, b->cur); return; }
    if (cond->kind == TC_E_BINARY && cond->op == TC_TOK_ANDAND) {
        tc_flow *mid = flow_label(b, 0);
        bind_condition(b, cond->a, mid, fl);          /* false short-circuits straight out */
        b->cur = flow_finish_label(b, mid);
        bind_condition(b, cond->b, tl, fl);
        return;
    }
    if (cond->kind == TC_E_BINARY && cond->op == TC_TOK_OROR) {
        tc_flow *mid = flow_label(b, 0);
        bind_condition(b, cond->a, tl, mid);          /* true short-circuits straight out */
        b->cur = flow_finish_label(b, mid);
        bind_condition(b, cond->b, tl, fl);
        return;
    }
    if (cond->kind == TC_E_UNARY && cond->op == TC_TOK_BANG && cond->a &&
        (cond->a->kind == TC_E_BOOL || cond->a->kind == TC_E_IS ||
         (cond->a->kind == TC_E_BINARY &&
          (cond->a->op == TC_TOK_ANDAND || cond->a->op == TC_TOK_OROR)))) {
        bind_condition(b, cond->a, fl, tl);           /* these operands produce bool without operator dispatch */
        return;
    }
    bind_expr(b, cond);
    flow_add_ante(b, tl, flow_condition(b, b->cur, cond, 1));
    flow_add_ante(b, fl, flow_condition(b, b->cur, cond, 0));
}

/* Declare the capture variables a match pattern introduces, so uses inside the arm are
 * trackable and can be narrowed (`Option.Some(value) { if value != null { … } }`).
 *
 * Only NESTED identifiers capture. A bare top-level identifier pattern is ambiguous —
 * `match x { Animal { … } }` matches a TYPE and must not shadow it as a variable — and
 * the checker's bind_pattern makes the same distinction by looking the name up. Leaving
 * the top level alone keeps the two agreeing without the binder needing a symbol table. */
static void bind_pattern_decls(fbuild *b, tc_expr *pat, int top) {
    if (!pat) return;
    switch (pat->kind) {
        case TC_E_IDENT:
            if (!top) emit_part_assign(b, pat, bind_declare(b, pat->name, pat->namelen));
            return;
        case TC_E_CALL:                          /* `Ok(x)` — callee is the ctor, args capture */
        case TC_E_ARRAY:                         /* `[first, second]` */
        case TC_E_TUPLE:                         /* `(a, b)` */
        case TC_E_STRUCT:                        /* `{animal: a, box: b}` */
            for (int i = 0; i < pat->nlist; i++) bind_pattern_decls(b, pat->list[i], 0);
            return;
        case TC_E_UNARY:                         /* `...rest` */
            bind_pattern_decls(b, pat->a, 0);
            return;
        default: return;
    }
}

/* A match/select arm guard: the arm body runs only when the guard HELD, so bind it as a
 * condition and continue on the true edge (`_ if a is Dog { … }` narrows inside the arm).
 * The false edge is discarded: a later arm starts from the previous arm's patterns. */
static void bind_arm_guard(fbuild *b, tc_expr *guard) {
    if (!guard) return;
    tc_flow *tl = flow_label(b, 0), *fl = flow_label(b, 0);
    bind_condition(b, guard, tl, fl);
    b->cur = flow_finish_label(b, tl);
}

static tc_flow *flow_pattern(fbuild *b, tc_flow *ante, tc_expr *pat, int32_t ref, int sense) {
    if (ante->flags & TC_FLOW_UNREACHABLE) return ante;
    tc_flow *f = fnode(b, (sense ? (uint32_t)TC_FLOW_TRUE_COND : (uint32_t)TC_FLOW_FALSE_COND) | TC_FLOW_PATTERN);
    f->node = pat; f->ref = ref; f->antecedent = ante;
    f->line = pat->line; f->col = pat->col;
    return f;
}

static int pattern_excludes(const tc_expr *pat) {
    return pat->kind == TC_E_NULL || pat->kind == TC_E_CALL || pat->kind == TC_E_MEMBER || pat->kind == TC_E_IDENT;
}

/* The flow entering an arm: its patterns' true edges. `next` is the path to the following arm;
 * the arm's false edges extend it, unless a guard may still send matched values on. */
static tc_flow *bind_arm_entry(fbuild *b, tc_flow **next, tc_expr *pat, tc_expr **alts, int nalts, int guarded, int32_t ref) {
    if (ref == TC_REF_NONE || !pat) return *next;
    tc_flow *rest = *next;
    tc_flow *in = flow_pattern(b, rest, pat, ref, 1);
    if (pattern_excludes(pat)) rest = flow_pattern(b, rest, pat, ref, 0);
    if (nalts > 0) {
        tc_flow *tl = flow_label(b, 0);
        flow_add_ante(b, tl, in);
        for (int i = 0; i < nalts; i++) {
            flow_add_ante(b, tl, flow_pattern(b, rest, alts[i], ref, 1));
            if (pattern_excludes(alts[i])) rest = flow_pattern(b, rest, alts[i], ref, 0);
        }
        in = flow_finish_label(b, tl);
    }
    if (!guarded) *next = rest;
    return in;
}

static int bind_select_offer(fbuild *b, tc_expr *pat) {
    if (!pat) return 0;
    if (pat->kind == TC_E_WILDCARD) return 1;
    if (pat->kind == TC_E_BINARY && pat->op == TC_TOK_SHL) {
        bind_expr(b, pat->b);                       /* the receive name is not an evaluated operand */
        emit_call(b, pat);                          /* an offer is a receive attempt */
    } else if (pat->kind == TC_E_BINARY && pat->op == TC_OP_SHR) {
        bind_expr(b, pat->a); bind_expr(b, pat->b);
    } else bind_expr(b, pat);
    return 0;
}

static void bind_select_receive(fbuild *b, tc_expr *pat) {
    if (!pat || pat->kind != TC_E_BINARY || pat->op != TC_TOK_SHL ||
        !pat->a || pat->a->kind != TC_E_IDENT) return;
    int32_t ref = bind_declare(b, pat->a->name, pat->a->namelen);
    emit_assign(b, NULL, ref);
}

static void bind_expr_body(fbuild *b, tc_expr *e);

static void bind_expr(fbuild *b, tc_expr *e) {
    if (!e || e == b->prebound_expr) return;
    tc_expr *saved = b->checked_expr;
    tc_expr *link = e == saved ? NULL : optional_link(b, e);
    if (link && link->a) { bind_optional(b, e, link); return; }
    b->checked_expr = NULL;
    if ((e->kind == TC_E_MEMBER || e->kind == TC_E_CALL ||
         e->kind == TC_E_INDEX || e->kind == TC_E_DENULL) && e->a && !e->a->paren)
        b->checked_expr = e->a;
    bind_expr_body(b, e);
    b->checked_expr = saved;
}

static void bind_expr_body(fbuild *b, tc_expr *e) {
    switch (e->kind) {
        case TC_E_IDENT:
            /* ref_of, not bind_lookup: a bare name that is not a local is the enclosing
             * class's attribute, and it must get that field's reference id or narrowing
             * never reaches it — `if m != null { m.length() }` reported TCE070 while the
             * identical `this.m` form worked. */
            attach_use(b, e, ref_of(b, e));
            return;

        case TC_E_THIS:
            attach_use(b, e, b->this_ref);
            return;

        case TC_E_MEMBER:
            bind_expr(b, e->a);
            /* `this.<field>` and any nested path off a trackable root. ref_of returns
             * TC_REF_NONE for the rest (`f().x`, `a[i].x`), and attach_use ignores that,
             * so nothing is allocated for untrackable receivers. */
            if (e->name) attach_use(b, e, ref_of(b, e));
            return;

        case TC_E_BINARY:
            if (e->op == TC_TOK_COALESCE) {
                bind_expr(b, e->a);
                tc_flow *entry = b->cur;
                int nullness = literal_nullness(e->a);
                if (nullness > 0) { bind_expr(b, e->b); return; }
                if (nullness < 0) {
                    b->cur = b->unreachable;
                    bind_expr(b, e->b);
                    b->cur = entry;
                    return;
                }
                tc_expr *cond = null_condition(b, e->a);
                tc_flow *post = flow_label(b, 0);
                flow_add_ante(b, post, null_guard(b, flow_condition(b, entry, cond, 0), cond, 0));
                b->cur = flow_condition(b, entry, cond, 1);
                bind_expr(b, e->b);
                flow_add_ante(b, post, null_guard(b, b->cur, cond, 1));
                b->cur = flow_finish_label(b, post);
                return;
            }
            if (e->op == TC_TOK_ANDAND || e->op == TC_TOK_OROR) {
                /* Short-circuit: the RHS runs only on one side of the LHS test, so the
                 * value expression is bound exactly like a condition and then rejoined. */
                tc_flow *tl = flow_label(b, 0), *fl = flow_label(b, 0), *post = flow_label(b, 0);
                bind_condition(b, e, tl, fl);
                flow_add_ante(b, post, flow_finish_label(b, tl));
                flow_add_ante(b, post, flow_finish_label(b, fl));
                b->cur = flow_finish_label(b, post);
                return;
            }
            bind_expr(b, e->a); bind_expr(b, e->b);
            if (e->op != TC_TOK_EQ && e->op != TC_TOK_NE && e->op != TC_TOK_COALESCE)
                emit_effect(b, e);
            return;

        case TC_E_ASSIGN: {
            /* A plain `=` target is WRITE-ONLY, so it gets no use. A compound form (`x += 1`)
             * does read, and needs the use so it sees the narrowed type inside a null check. */
            int writes_only = e->op == TC_TOK_ASSIGN;
            /* `this.<field>` is written exactly as a local is: the receiver still gets
             * bound, only the field use is suppressed. */
            int plain_target = e->a && (e->a->kind == TC_E_IDENT || e->a->kind == TC_E_MEMBER);
            int index_target = e->a && e->a->kind == TC_E_INDEX;
            if (writes_only && index_target) {
                bind_expr(b, e->a->a);
                for (int i = 0; i < e->a->nlist; i++) bind_expr(b, e->a->list[i]);
            } else if (!writes_only || !plain_target) bind_expr(b, e->a);
            else if (e->a->kind == TC_E_MEMBER) bind_expr(b, e->a->a);
            bind_expr(b, e->b);
            /* A compound index has already run its getter. The operator and setter follow
             * the RHS with no intervening source expression, so one tail effect covers both. */
            if (!writes_only || index_target || target_aliases(b, e->a)) emit_effect(b, e);
            mark_reassigned(b, e->a);
            int32_t tref = ref_of(b, e->a);
            if (writes_only && b->this_ref != TC_REF_NONE && e->a && e->a->kind == TC_E_IDENT)
                attach_use(b, e, tref);
            emit_assign(b, e, tref);
            return;
        }

        case TC_E_POSTOP:
        case TC_E_UNARY:
            bind_expr(b, e->a);
            emit_effect(b, e);
            if ((e->op == TC_TOK_INC || e->op == TC_TOK_DEC)) {
                mark_reassigned(b, e->a);
                emit_assign(b, e, ref_of(b, e->a));
            }
            return;

        case TC_E_INDEX:
            bind_expr(b, e->a);
            for (int i = 0; i < e->nlist; i++) bind_expr(b, e->list[i]);
            emit_effect(b, e);
            return;

        case TC_E_IF: {                                  /* ternary / if-expression */
            tc_flow *tl = flow_label(b, 0), *fl = flow_label(b, 0), *post = flow_label(b, 0);
            bind_condition(b, e->a, tl, fl);
            b->cur = flow_finish_label(b, tl); bind_expr(b, e->b);
            flow_add_ante(b, post, b->cur);
            b->cur = flow_finish_label(b, fl); bind_expr(b, e->c);
            flow_add_ante(b, post, b->cur);
            b->cur = flow_finish_label(b, post);
            return;
        }

        case TC_E_MATCH: {
            bind_expr(b, e->a);
            tc_flow *next = b->cur, *post = flow_label(b, 0);
            int32_t subject = ref_of(b, e->a);
            for (int i = 0; i < e->ncases; i++) {
                int nb = b->nbinds;
                b->cur = bind_arm_entry(b, &next, e->cases[i].pat, e->cases[i].alts, e->cases[i].nalts,
                                        e->cases[i].guard != NULL, subject);
                if (e->cases[i].pat) {
                    /* A top-level pattern identifier naming a live binding is a REBIND. */
                    emit_part_assign(b, e->cases[i].pat, ref_of(b, e->cases[i].pat));
                    bind_pattern_decls(b, e->cases[i].pat, 1);
                }
                bind_arm_guard(b, e->cases[i].guard);
                bind_expr(b, e->cases[i].body);
                flow_add_ante(b, post, b->cur);
                b->nbinds = nb;
            }
            if (e->ncases) add_match_bypass(b, post, next, &e->exhaustive);
            b->cur = e->ncases ? flow_finish_label(b, post) : next;
            return;
        }

        case TC_E_SELECT: {
            int has_default = 0;
            for (int i = 0; i < e->ncases; i++)
                has_default |= bind_select_offer(b, e->cases[i].pat);
            if (!has_default) emit_effect(b, e);
            tc_flow *entry = b->cur, *post = flow_label(b, 0);
            for (int i = 0; i < e->ncases; i++) {
                int nb = b->nbinds;
                b->cur = entry;
                bind_select_receive(b, e->cases[i].pat);
                bind_arm_guard(b, e->cases[i].guard);
                bind_expr(b, e->cases[i].body);
                flow_add_ante(b, post, b->cur);
                b->nbinds = nb;
            }
            b->cur = e->ncases ? flow_finish_label(b, post) : entry;
            return;
        }

        case TC_E_LAMBDA: {
            /* Value captures keep local refinements; mutable paths start unrefined.
             * The closure's internal flow must not disturb the enclosing body. */
            attach_use(b, e, b->this_ref);
            tc_flow *saved = b->cur, *saved_ret = b->retlabel;
            int nb = b->nbinds, ndo = b->ndo, nl = b->nloops;
            b->cur = fnode(b, TC_FLOW_CLOSURE);
            b->cur->antecedent = saved;
            b->cur->line = e->line; b->cur->col = e->col;
            b->ndo = 0; b->nloops = 0;      /* a `return`/`break` in here targets the lambda */
            b->retlabel = flow_label(b, 0); /* …its OWN exit: a `return` in the body used to feed the ENCLOSING
                                             * function's exit, so `this.f = fn(c) { return … }` in `init` left a
                                             * path from before the assignment and TCE33001 fired (layered
                                             * parse_regex_charclass, mix_http_router_mock) */
            for (int i = 0; i < e->nparams; i++)
                bind_declare_origin(b, e->params[i].name, e->params[i].namelen, &e->params[i]);
            if (e->a) bind_expr(b, e->a);
            if (e->block) bind_stmt(b, e->block);
            e->end_flow = b->cur;
            b->nbinds = nb; b->ndo = ndo; b->nloops = nl;
            b->retlabel = saved_ret;
            b->cur = saved;
            return;
        }

        case TC_E_DO: {
            int nb = b->nbinds;
            tc_flow *exit = flow_label(b, 0);
            VPUSH(b->doexit, b->ndo, b->docap, exit);
            if (b->cur->flags & TC_FLOW_UNREACHABLE) {   /* a do block after a `return` still gets a graph of its own, */
                tc_flow *entry = fnode(b, 0);              /* so the checker can judge its body from this entry */
                entry->antecedent = b->cur;
                entry->line = e->line; entry->col = e->col;
                b->cur = entry;
            }
            bind_stmt(b, e->block);
            e->end_flow = b->cur;
            flow_add_ante(b, exit, b->cur);       /* falling off the end also exits */
            b->ndo--;
            b->cur = flow_finish_label(b, exit);
            b->nbinds = nb;
            return;
        }

        case TC_E_THROW:
        case TC_E_UNREACHABLE:
            /* Control does not continue past these, so everything after is pruned from
             * the join — which is what makes `if x == null { throw … }` narrow the rest
             * of the enclosing block. */
            bind_expr(b, e->a);
            b->cur = b->unreachable;
            return;

        case TC_E_NEW:
            for (int i = 0; i < e->nlist; i++) bind_expr(b, e->list[i]);
            emit_effect(b, e);
            if (b->this_ref != TC_REF_NONE && e->type && e->type->kind == TC_T_NAME && e->type->name &&
                ((e->type->namelen == 4 && memcmp(e->type->name, "Self", 4) == 0) ||
                 (b->self_name && e->type->namelen == b->self_len &&
                  memcmp(e->type->name, b->self_name, (size_t)b->self_len) == 0)))
                emit_assign(b, e, b->this_ref);
            return;

        case TC_E_YIELD:
            bind_expr(b, e->a);
            emit_effect(b, e);                    /* the continuation runs after suspension */
            return;

        case TC_E_WHEN:
            bind_expr(b, e->a); bind_expr(b, e->b);
            emit_effect(b, e);                    /* the owner body remains a separate closure region */
            return;

        case TC_E_CALL:
            /* The callee of `recv.method()` is a METHOD, never a narrowable location, so it
             * gets no reference of its own — but the receiver is one and still does. Without
             * this every call site interned a junk path (`….method`) and paid a query for it. */
            if (e->a && e->a != b->prebound_expr && !e->a->paren &&
                e->a->kind == TC_E_MEMBER && e->a->a) bind_expr(b, e->a->a);
            else bind_expr(b, e->a);
            for (int i = 0; i < e->nlist; i++) bind_expr(b, e->list[i]);
            emit_call(b, e);
            return;

        default: break;
    }
    /* generic structural walk */
    bind_expr(b, e->a); bind_expr(b, e->b); bind_expr(b, e->c);
    for (int i = 0; i < e->nlist; i++) bind_expr(b, e->list[i]);
    for (int i = 0; i < e->ncases; i++) {
        bind_expr(b, e->cases[i].pat); bind_expr(b, e->cases[i].guard); bind_expr(b, e->cases[i].body);
    }
    if (e->block) { int nb = b->nbinds; bind_stmt(b, e->block); b->nbinds = nb; }
}

static void push_loop(fbuild *b, tc_flow *brk, tc_flow *cont) {
    floop l = { brk, cont };
    VPUSH(b->loops, b->nloops, b->loopcap, l);
}

static void bind_vardecl(fbuild *b, tc_vardecl *v, tc_stmt *at) {
    (void)at;
    v->init_flow = b->cur;
    if (v->init) bind_expr(b, v->init);              /* the initializer sees the OUTER binding */
    if (v->dkind) {
        for (int i = 0; i < v->ndelems; i++) {
            int32_t r = bind_declare_origin(b, v->delems[i], v->delemlens[i], &v->delems[i]);
            emit_part_assign(b, v->init, r);
        }
    } else {
        int32_t r = bind_declare_origin(b, v->name, v->namelen, v);
        if (r != TC_REF_NONE && v->init) b->binds[b->nbinds - 1].var = v;
        emit_assign(b, v->init, r);
    }
}

static void bind_stmt(fbuild *b, tc_stmt *s) {
    if (!s) return;
    s->flow = b->cur;
    switch (s->kind) {
        case TC_S_BLOCK: {
            int nb = b->nbinds;
            for (int i = 0; i < s->nstmts; i++) bind_stmt(b, s->stmts[i]);
            b->nbinds = nb;
            return;
        }

        case TC_S_LET:
            for (int i = 0; i < s->nvars; i++) bind_vardecl(b, &s->vars[i], s);
            return;

        case TC_S_EXPR:   bind_expr(b, s->expr); return;

        case TC_S_RETURN:
            bind_expr(b, s->expr);
            /* Inside a `do { … }` this is the do-expression's VALUE, not a function exit. */
            if (b->ndo) flow_add_ante(b, b->doexit[b->ndo - 1], b->cur);
            else flow_add_ante(b, b->retlabel, b->cur);
            b->cur = b->unreachable;
            return;

        case TC_S_BREAK:
            if (b->nloops) flow_add_ante(b, b->loops[b->nloops - 1].brk, b->cur);
            b->cur = b->unreachable;
            return;

        case TC_S_CONTINUE:
            if (b->nloops) flow_add_ante(b, b->loops[b->nloops - 1].cont, b->cur);
            b->cur = b->unreachable;
            return;

        case TC_S_IF: {
            tc_flow *tl = flow_label(b, 0), *fl = flow_label(b, 0), *post = flow_label(b, 0);
            bind_condition(b, s->cond, tl, fl);
            b->cur = flow_finish_label(b, tl);
            bind_stmt(b, s->then_s);
            flow_add_ante(b, post, b->cur);
            b->cur = flow_finish_label(b, fl);
            bind_stmt(b, s->else_s);
            flow_add_ante(b, post, b->cur);
            b->cur = flow_finish_label(b, post);
            return;
        }

        case TC_S_WHILE: {
            tc_flow *top = flow_label(b, 1), *body = flow_label(b, 0), *post = flow_label(b, 0);
            flow_add_ante(b, top, b->cur);               /* INVARIANT 1: entry edge first */
            b->cur = top;
            bind_condition(b, s->cond, body, post);
            b->cur = flow_finish_label(b, body);
            push_loop(b, post, top);
            bind_stmt(b, s->then_s);
            b->nloops--;
            flow_add_ante(b, top, b->cur);               /* back edge */
            b->cur = flow_finish_label(b, post);
            s->end_flow = b->cur;
            return;
        }

        case TC_S_DOWHILE: {
            tc_flow *top = flow_label(b, 1), *cont = flow_label(b, 0), *post = flow_label(b, 0);
            flow_add_ante(b, top, b->cur);               /* INVARIANT 1 */
            b->cur = top;
            push_loop(b, post, cont);
            bind_stmt(b, s->then_s);
            b->nloops--;
            flow_add_ante(b, cont, b->cur);
            b->cur = flow_finish_label(b, cont);
            bind_condition(b, s->cond, top, post);       /* true loops back */
            b->cur = flow_finish_label(b, post);
            s->end_flow = b->cur;
            return;
        }

        case TC_S_FOR: {
            int nb = b->nbinds;
            if (s->init && (s->init->kind == TC_S_LET || s->init->kind == TC_S_EXPR)) bind_stmt(b, s->init);
            tc_flow *top  = flow_label(b, 1), *body = flow_label(b, 0);
            tc_flow *cont = flow_label(b, 0), *post = flow_label(b, 0);
            flow_add_ante(b, top, b->cur);               /* INVARIANT 1 */
            b->cur = top;
            if (s->cond) bind_condition(b, s->cond, body, post);
            else flow_add_ante(b, body, b->cur);         /* no condition: always true */
            b->cur = flow_finish_label(b, body);
            push_loop(b, post, cont);
            bind_stmt(b, s->then_s);
            b->nloops--;
            flow_add_ante(b, cont, b->cur);
            b->cur = flow_finish_label(b, cont);
            bind_expr(b, s->update);                     /* `continue` reaches the update */
            flow_add_ante(b, top, b->cur);               /* back edge */
            b->cur = flow_finish_label(b, post);
            s->end_flow = b->cur;
            b->nbinds = nb;
            return;
        }

        case TC_S_FOREACH: {
            int nb = b->nbinds;
            bind_expr(b, s->iter); bind_expr(b, s->iter_end); bind_expr(b, s->iter_step);
            emit_iterate(b, s);
            tc_flow *top = flow_label(b, 1), *cont = flow_label(b, 0), *post = flow_label(b, 0);
            flow_add_ante(b, top, b->cur);               /* INVARIANT 1 */
            b->cur = top;
            /* The exit edge. A foreach has no condition expression, so unlike while/for
             * nothing else wires this — and without it `post` has no antecedents, making
             * every statement after ANY foreach unreachable. */
            flow_add_ante(b, post, top);
            /* The iteration variables are re-assigned on every pass. */
            int32_t r1 = bind_declare_origin(b, s->var1, s->var1len, &s->var1);
            int32_t r2 = bind_declare_origin(b, s->var2, s->var2len, &s->var2);
            emit_assign(b, NULL, r1); emit_assign(b, NULL, r2);
            for (int i = 0; i < s->ntnames; i++) emit_assign(b, NULL, bind_declare(b, s->tnames[i], s->tlens[i]));
            push_loop(b, post, cont);
            bind_stmt(b, s->then_s);
            b->nloops--;
            flow_add_ante(b, cont, b->cur);
            b->cur = flow_finish_label(b, cont);
            emit_iterate(b, s);
            flow_add_ante(b, top, b->cur);               /* back edge */
            b->cur = flow_finish_label(b, post);
            b->nbinds = nb;
            return;
        }

        case TC_S_MATCH: {
            bind_expr(b, s->cond);
            tc_flow *next = b->cur, *post = flow_label(b, 0);
            int32_t subject = ref_of(b, s->cond);
            for (int i = 0; i < s->nscases; i++) {
                int nb = b->nbinds;
                b->cur = bind_arm_entry(b, &next, s->scases[i].pat, s->scases[i].alts, s->scases[i].nalts,
                                        s->scases[i].guard != NULL, subject);
                if (s->scases[i].pat) {
                    emit_part_assign(b, s->scases[i].pat, ref_of(b, s->scases[i].pat));
                    bind_pattern_decls(b, s->scases[i].pat, 1);
                }
                bind_arm_guard(b, s->scases[i].guard);
                bind_expr(b, s->scases[i].body_expr);
                bind_stmt(b, s->scases[i].body_block);
                flow_add_ante(b, post, b->cur);
                b->nbinds = nb;
            }
            if (s->nscases) add_match_bypass(b, post, next, &s->exhaustive);
            b->cur = s->nscases ? flow_finish_label(b, post) : next;
            return;
        }

        case TC_S_SELECT: {
            int has_default = 0;
            for (int i = 0; i < s->nscases; i++)
                has_default |= bind_select_offer(b, s->scases[i].pat);
            if (!has_default) {
                emit_effect(b, NULL);              /* channel readiness can suspend before any body */
                if (b->cur->flags & TC_FLOW_EFFECT) {
                    b->cur->line = s->line; b->cur->col = s->col;
                }
            }
            tc_flow *entry = b->cur, *post = flow_label(b, 0);
            if (!has_default) flow_add_ante(b, post, entry); /* all endpoints closed: no arm executes */
            for (int i = 0; i < s->nscases; i++) {
                int nb = b->nbinds;
                b->cur = entry;
                bind_select_receive(b, s->scases[i].pat);
                bind_arm_guard(b, s->scases[i].guard);
                bind_expr(b, s->scases[i].body_expr);
                bind_stmt(b, s->scases[i].body_block);
                flow_add_ante(b, post, b->cur);
                b->nbinds = nb;
            }
            b->cur = s->nscases ? flow_finish_label(b, post) : entry;
            return;
        }

        case TC_S_FNDECL:
            /* A nested function is its own flow region; handled by the module walk. */
            return;

        default:
            bind_expr(b, s->expr); bind_expr(b, s->cond); bind_expr(b, s->update);
            return;
    }
}

/* ---- per-function entry ------------------------------------------------- */

static tc_flow *build_body(fbuild *b, tc_param *params, int nparams,
                           tc_expr *body_expr, tc_stmt *body_block, tc_method *owner_m,
                           tc_type *owner_t, void **end_flow) {
    if (!body_expr && !body_block) return NULL;
    b->nbinds = 0; b->nfields = 0; b->nouter = 0; b->npaths = 0; b->nloops = 0; b->ndo = 0;
    b->cur = fnode(b, TC_FLOW_START);
    b->retlabel = flow_label(b, 0);
    b->this_ref = owner_m && owner_m->namelen == 4 && memcmp(owner_m->name, "init", 4) == 0
                      ? new_ref(b, 0) : TC_REF_NONE;
    if (owner_m) owner_m->this_ref = b->this_ref;
    /* Register every attribute BEFORE binding, so a mention inside the body reuses the same
     * id and a field the body never touches still has one. Purely syntactic — the names come
     * from the AST. The table is handed to the checker because these ids are builder-local. */
    if (owner_m && owner_t && owner_t->nattrs > 0) {
        tc_fieldref *fr = tc_arena_alloc(b->arena, sizeof *fr * (size_t)owner_t->nattrs);
        int n = 0;
        for (int a = 0; a < owner_t->nattrs; a++) {
            if (!owner_t->attrs[a].name) continue;
            fr[n].name = owner_t->attrs[a].name; fr[n].namelen = owner_t->attrs[a].namelen;
            fr[n].ref  = field_ref(b, fr[n].name, fr[n].namelen);
            n++;
        }
        owner_m->field_refs = fr; owner_m->nfield_refs = n;
    }
    for (int i = 0; i < nparams; i++) {
        int32_t r = bind_declare_origin(b, params[i].name, params[i].namelen, &params[i]);
        if (params[i].def) bind_expr(b, params[i].def);
        emit_assign(b, NULL, r);
    }
    if (body_expr) bind_expr(b, body_expr);
    if (body_block) bind_stmt(b, body_block);
    if (end_flow) *end_flow = b->cur;
    b->this_ref = TC_REF_NONE;
    flow_add_ante(b, b->retlabel, b->cur);      /* the fall-through off the end is an exit too */
    return flow_finish_label(b, b->retlabel);
}

static void build_stmt_fns(fbuild *b, tc_stmt *s);

static void build_expr_fns(fbuild *b, tc_expr *e) {
    if (!e) return;
    build_expr_fns(b, e->a); build_expr_fns(b, e->b); build_expr_fns(b, e->c);
    for (int i = 0; i < e->nlist; i++) build_expr_fns(b, e->list[i]);
    for (int i = 0; i < e->ncases; i++) {
        build_expr_fns(b, e->cases[i].pat); build_expr_fns(b, e->cases[i].guard);
        build_expr_fns(b, e->cases[i].body);
    }
    build_stmt_fns(b, e->block);
}

/* Nested `fn` declarations get their own flow region. */
static void build_stmt_fns(fbuild *b, tc_stmt *s) {
    if (!s) return;
    if (s->kind == TC_S_FNDECL && s->fndecl) {
        tc_decl *d = s->fndecl;
        fbuild sub = *b;
        sub.binds = NULL; sub.nbinds = sub.bindcap = 0;
        sub.fields = NULL; sub.nfields = sub.fieldcap = 0;
        sub.outer = NULL; sub.nouter = sub.outercap = 0;
        sub.paths = NULL; sub.npaths = sub.pathcap = 0;
        sub.loops = NULL; sub.nloops = sub.loopcap = 0;
        sub.doexit = NULL; sub.ndo = sub.docap = 0;
        build_body(&sub, d->params, d->nparams, d->body_expr, d->body_block, NULL, NULL, &d->end_flow);
        build_stmt_fns(&sub, d->body_block);
        b->next_ref = sub.next_ref;
        free(sub.binds); free(sub.fields); free(sub.outer); free(sub.paths); free(sub.loops); free(sub.doexit);
        return;
    }
    for (int i = 0; i < s->nstmts; i++) build_stmt_fns(b, s->stmts[i]);
    for (int i = 0; i < s->nvars; i++) build_expr_fns(b, s->vars[i].init);
    build_expr_fns(b, s->expr); build_expr_fns(b, s->cond); build_expr_fns(b, s->update);
    build_expr_fns(b, s->iter); build_expr_fns(b, s->iter_end); build_expr_fns(b, s->iter_step);
    build_stmt_fns(b, s->then_s); build_stmt_fns(b, s->else_s); build_stmt_fns(b, s->init);
    for (int i = 0; i < s->nscases; i++) {
        build_expr_fns(b, s->scases[i].pat); build_expr_fns(b, s->scases[i].guard);
        build_expr_fns(b, s->scases[i].body_expr); build_stmt_fns(b, s->scases[i].body_block);
    }
}

static void build_type_members(fbuild *b, tc_type *t) {
    if (!t) return;
    for (int i = 0; i < t->nmethods; i++) {
        tc_method *m = &t->methods[i];
        m->exit_flow = build_body(b, m->params, m->nparams, m->body_expr, m->body_block, m, t, &m->end_flow);
        build_stmt_fns(b, m->body_block);
    }
    for (int i = 0; i < t->nattrs; i++)
        if (t->attrs[i].init) { b->cur = fnode(b, TC_FLOW_START); bind_expr(b, t->attrs[i].init); }
    for (int i = 0; i < t->n_static_blocks; i++) {
        b->nbinds = 0; b->nfields = 0; b->nouter = 0; b->npaths = 0; b->nloops = 0; b->ndo = 0;
        b->cur = fnode(b, TC_FLOW_START);
        bind_stmt(b, t->static_blocks[i]);
    }
}

static void build_decl(fbuild *b, tc_decl *d) {
    if (!d) return;
    switch (d->kind) {
        case TC_D_FN:
            build_body(b, d->params, d->nparams, d->body_expr, d->body_block, NULL, NULL, &d->end_flow);
            build_stmt_fns(b, d->body_block);
            break;
        case TC_D_TYPE:
            b->self_name = d->name; b->self_len = d->namelen;
            build_type_members(b, d->aliased);
            b->self_name = NULL;
            break;
        case TC_D_PROTOTYPE:
            for (int i = 0; i < d->nmethods; i++) {
                tc_method *m = &d->methods[i];
                build_body(b, m->params, m->nparams, m->body_expr, m->body_block, NULL, NULL, &m->end_flow);
                build_stmt_fns(b, m->body_block);
            }
            break;
        case TC_D_LET:
            b->nbinds = 0; b->nfields = 0; b->nouter = 0; b->npaths = 0; b->nloops = 0; b->ndo = 0;
            b->cur = fnode(b, TC_FLOW_START);
            for (int i = 0; i < d->nvars; i++) if (d->vars[i].init) bind_expr(b, d->vars[i].init);
            break;
        case TC_D_NAMESPACE:
            for (int i = 0; i < d->nsubdecls; i++) build_decl(b, d->subdecls[i]);
            break;
        default: break;
    }
}

void tc_flow_build_module(tc_arena *a, tc_module *m) {
    if (!a || !m) return;
    fbuild b;
    memset(&b, 0, sizeof b);
    b.arena = a;
    b.unreachable = fnode(&b, TC_FLOW_UNREACHABLE);
    b.this_ref = TC_REF_NONE;
    for (int i = 0; i < m->ndecls; i++) build_decl(&b, m->decls[i]);
    free(b.binds); free(b.fields); free(b.outer); free(b.paths); free(b.loops); free(b.doexit);
}

/* ---- debug dump --------------------------------------------------------- */

static const char *flow_kind_name(const tc_flow *f) {
    if (f->flags & TC_FLOW_UNREACHABLE)  return "unreachable";
    if (f->flags & TC_FLOW_START)        return "start";
    if (f->flags & TC_FLOW_CLOSURE)      return "closure";
    if (f->flags & TC_FLOW_EFFECT)       return "effect";
    if (f->flags & TC_FLOW_LOOP_LABEL)   return "loop";
    if (f->flags & TC_FLOW_BRANCH_LABEL) return "branch";
    if (f->flags & TC_FLOW_ASSIGN)       return "assign";
    if (f->flags & TC_FLOW_NULL_GUARD)   return (f->flags & TC_FLOW_TRUE_COND) ? "null-guard" : "value-guard";
    if (f->flags & TC_FLOW_TRUE_COND)    return "true";
    if (f->flags & TC_FLOW_FALSE_COND)   return "false";
    if (f->flags & TC_FLOW_CALL)         return "call";
    if (f->flags & TC_FLOW_MATCH_BYPASS) return "match-bypass";
    return "?";
}

static void dump_node(const tc_flow *f, int depth) {
    if (!f || depth > 40) return;
    printf("    #%u %-11s ref=%-3d line=%u%s%s\n", f->id, flow_kind_name(f), f->ref, f->line,
           (f->flags & TC_FLOW_REFERENCED) ? " referenced" : "",
           (f->flags & TC_FLOW_SHARED) ? " shared" : "");
}

static void dump_expr_uses(const tc_expr *e, int depth);
static void dump_stmt_uses(const tc_stmt *s, int depth);

static void dump_expr_uses(const tc_expr *e, int depth) {
    if (!e || depth > 200) return;
    if (e->flow) {
        const tc_flow_use *u = (const tc_flow_use *)e->flow;
        printf("    use %.*s ref=%d at flow #%u (%s) line=%u\n",
               e->namelen, e->name ? e->name : "", u->ref,
               u->flow ? u->flow->id : 0u, u->flow ? flow_kind_name(u->flow) : "-", e->line);
    }
    dump_expr_uses(e->a, depth + 1); dump_expr_uses(e->b, depth + 1); dump_expr_uses(e->c, depth + 1);
    for (int i = 0; i < e->nlist; i++) dump_expr_uses(e->list[i], depth + 1);
    for (int i = 0; i < e->ncases; i++) {
        dump_expr_uses(e->cases[i].pat, depth + 1); dump_expr_uses(e->cases[i].guard, depth + 1);
        dump_expr_uses(e->cases[i].body, depth + 1);
    }
    dump_stmt_uses(e->block, depth + 1);
}

static void dump_stmt_uses(const tc_stmt *s, int depth) {
    if (!s || depth > 200) return;
    for (int i = 0; i < s->nstmts; i++) dump_stmt_uses(s->stmts[i], depth + 1);
    for (int i = 0; i < s->nvars; i++) dump_expr_uses(s->vars[i].init, depth + 1);
    dump_expr_uses(s->expr, depth + 1); dump_expr_uses(s->cond, depth + 1); dump_expr_uses(s->update, depth + 1);
    dump_expr_uses(s->iter, depth + 1); dump_expr_uses(s->iter_end, depth + 1); dump_expr_uses(s->iter_step, depth + 1);
    dump_stmt_uses(s->then_s, depth + 1); dump_stmt_uses(s->else_s, depth + 1); dump_stmt_uses(s->init, depth + 1);
    for (int i = 0; i < s->nscases; i++) {
        dump_expr_uses(s->scases[i].pat, depth + 1); dump_expr_uses(s->scases[i].guard, depth + 1);
        dump_expr_uses(s->scases[i].body_expr, depth + 1); dump_stmt_uses(s->scases[i].body_block, depth + 1);
    }
    if (s->fndecl) {
        printf("  fn %.*s (nested)\n", s->fndecl->namelen, s->fndecl->name ? s->fndecl->name : "");
        dump_stmt_uses(s->fndecl->body_block, depth + 1);
        dump_expr_uses(s->fndecl->body_expr, depth + 1);
    }
}

void tc_flow_dump_module(const tc_module *m) {
    if (!m) return;
    (void)dump_node;
    for (int i = 0; i < m->ndecls; i++) {
        tc_decl *d = m->decls[i];
        if (!d) continue;
        if (d->kind == TC_D_FN && (d->body_block || d->body_expr)) {
            printf("fn %.*s\n", d->namelen, d->name ? d->name : "");
            dump_stmt_uses(d->body_block, 0);
            dump_expr_uses(d->body_expr, 0);
        } else if (d->kind == TC_D_TYPE && d->aliased) {
            for (int k = 0; k < d->aliased->nmethods; k++) {
                tc_method *me = &d->aliased->methods[k];
                if (!me->body_block && !me->body_expr) continue;
                printf("method %.*s.%.*s\n", d->namelen, d->name ? d->name : "",
                       me->namelen, me->name ? me->name : "");
                dump_stmt_uses(me->body_block, 0);
                dump_expr_uses(me->body_expr, 0);
            }
        }
    }
}
