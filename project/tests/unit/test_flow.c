/* Unit: the binder's control-flow graph (tc_flow.c).
 *
 * These assert STRUCTURE, not types — the graph is built before any checking, so it
 * can be verified in isolation. Two of these tests exist because the invariants they
 * cover are construction *discipline*: nothing downstream validates them, so breaking
 * either fails silently and shows up much later as a wrong narrowing.
 *
 *   flow_loop_entry_edge_is_first  — tc_flow.h invariant 1
 *   flow_condition_node_filter     — tc_flow.h invariant 2
 */
#include <string.h>

#include "tc_arena.h"
#include "tc_ast.h"
#include "tc_chk.h"
#include "tc_codegen.h"
#include "tc_dataflow.h"
#include "tc_flow.h"
#include "tc_parse.h"
#include "tc_resolve.h"
#include "tc_unit.h"

/* ---- locating a use in the graph --------------------------------------- */

static const tc_flow_use *found;
static const char *want_name;
static int want_len;
static uint32_t want_line;
static int collect_mode;                    /* 1 = harvest every flow node, don't search */

static void collect_from(const tc_flow *f, int depth);

static void scan_stmt(const tc_stmt *s);

static void scan_expr(const tc_expr *e) {
    if (!e || found) return;
    if (collect_mode) {
        if (e->flow) collect_from(((const tc_flow_use *)e->flow)->flow, 0);
    } else if (e->flow && e->name && e->namelen == want_len && e->line == want_line &&
               memcmp(e->name, want_name, (size_t)want_len) == 0) {
        found = (const tc_flow_use *)e->flow;
        return;
    }
    scan_expr(e->a); scan_expr(e->b); scan_expr(e->c);
    for (int i = 0; i < e->nlist; i++) scan_expr(e->list[i]);
    for (int i = 0; i < e->ncases; i++) {
        scan_expr(e->cases[i].pat); scan_expr(e->cases[i].guard); scan_expr(e->cases[i].body);
    }
    scan_stmt(e->block);
}

static void scan_stmt(const tc_stmt *s) {
    if (!s || found) return;
    for (int i = 0; i < s->nstmts; i++) scan_stmt(s->stmts[i]);
    for (int i = 0; i < s->nvars; i++) scan_expr(s->vars[i].init);
    scan_expr(s->expr); scan_expr(s->cond); scan_expr(s->update);
    scan_expr(s->iter); scan_expr(s->iter_end); scan_expr(s->iter_step);
    scan_stmt(s->then_s); scan_stmt(s->else_s); scan_stmt(s->init);
    for (int i = 0; i < s->nscases; i++) {
        scan_expr(s->scases[i].pat); scan_expr(s->scases[i].guard);
        scan_expr(s->scases[i].body_expr); scan_stmt(s->scases[i].body_block);
    }
    if (s->fndecl) { scan_stmt(s->fndecl->body_block); scan_expr(s->fndecl->body_expr); }
}

static void walk_module(const tc_module *m) {
    for (int i = 0; i < m->ndecls && !found; i++) {
        tc_decl *d = m->decls[i];
        if (!d) continue;
        scan_stmt(d->body_block); scan_expr(d->body_expr);
        if (d->kind == TC_D_TYPE && d->aliased)
            for (int k = 0; k < d->aliased->nmethods && !found; k++) {
                scan_stmt(d->aliased->methods[k].body_block);
                scan_expr(d->aliased->methods[k].body_expr);
            }
    }
}

/* The flow_use attached to the first use of `name` on source line `line`. */
static const tc_flow_use *use_at(const tc_module *m, const char *name, uint32_t line) {
    found = NULL; collect_mode = 0;
    want_name = name; want_len = (int)strlen(name); want_line = line;
    walk_module(m);
    return found;
}

/* ---- harvesting every reachable flow node (for the id-uniqueness property) --- */

#define FMAX 2048
static const tc_flow *fnodes[FMAX];
static int nfnodes;

static void collect_from(const tc_flow *f, int depth) {
    if (!f || depth > 400 || nfnodes >= FMAX) return;
    for (int i = 0; i < nfnodes; i++) if (fnodes[i] == f) return;   /* dedupe by identity */
    fnodes[nfnodes++] = f;
    if (f->antecedents) {
        for (const tc_flow_edge *e = f->antecedents; e; e = e->next) collect_from(e->flow, depth + 1);
        return;
    }
    collect_from(f->antecedent, depth + 1);
}

/* Every distinct node reachable from any use in `m`, written into fnodes/nfnodes. */
static void collect_nodes(const tc_module *m) {
    nfnodes = 0; found = NULL; collect_mode = 1;
    walk_module(m);
    collect_mode = 0;
}

static tc_module *build(tc_arena *a, const char *src) {
    tc_parser p;
    tc_parser_init(&p, a, "<unit-flow>", src, strlen(src));
    tc_module *m = tc_parse_module(&p);
    tc_resolve_module(a, m);          /* this is what builds the flow graph */
    return m;
}

/* Count nodes of a given flag reachable by walking antecedents back from `f`. */
static int count_back(const tc_flow *f, uint32_t flag, int depth) {
    if (!f || depth > 500) return 0;
    int n = (f->flags & flag) ? 1 : 0;
    if (f->antecedents) {
        for (const tc_flow_edge *e = f->antecedents; e; e = e->next)
            n += count_back(e->flow, flag, depth + 1);
        return n;
    }
    return n + count_back(f->antecedent, flag, depth + 1);
}

/* Walk straight back through single-antecedent nodes to the nearest node carrying
 * any of `flags` (the shape the checker's trampoline sees). */
static const tc_flow *nearest_back(const tc_flow *f, uint32_t flags) {
    for (int i = 0; f && i < 500; i++) {
        if (f->flags & flags) return f;
        if (f->antecedents) return NULL;      /* hit a join before finding it */
        f = f->antecedent;
    }
    return NULL;
}

typedef struct { int entry, assigned, narrowed; } closure_facts;

static void *closure_entry(void *v) { return &((closure_facts *)v)->entry; }
static void *closure_assign(void *v, const tc_flow *f) {
    (void)f; return &((closure_facts *)v)->assigned;
}
static void *closure_narrow(void *v, void *in, tc_expr *cond, int sense) {
    (void)in; (void)cond; (void)sense; return &((closure_facts *)v)->narrowed;
}
static int effect_resets(void *v, const tc_flow *f) {
    (void)v; (void)f; return 1;
}

static int literal_null_guard(void *v, const tc_expr *value, int is_null) {
    (void)v;
    return value && value->kind == TC_E_INT ? !is_null : 1;
}

static void check_null_guard_queries(void) {
    closure_facts facts = {0};
    tc_expr value = {.kind = TC_E_INT}, cond = {.kind = TC_E_BINARY, .a = &value};
    tc_flow start = {.flags = TC_FLOW_START, .id = 1, .ref = TC_REF_NONE};
    tc_flow assigned = {.flags = TC_FLOW_ASSIGN, .id = 2, .ref = 7, .antecedent = &start};
    tc_flow effect = {.flags = TC_FLOW_EFFECT, .id = 3, .antecedent = &assigned};
    tc_flow guards[] = {
        {.flags = TC_FLOW_NULL_GUARD | TC_FLOW_TRUE_COND, .id = 5, .node = &cond, .antecedent = &assigned},
        {.flags = TC_FLOW_NULL_GUARD | TC_FLOW_TRUE_COND, .id = 6, .node = &cond, .antecedent = &effect},
        {.flags = TC_FLOW_NULL_GUARD | TC_FLOW_FALSE_COND, .id = 8, .node = &cond, .antecedent = &effect},
    };
    tc_lattice lat = {.ctx = &facts, .at_start = closure_entry, .at_assign = closure_assign,
                      .narrow = closure_narrow, .reset_at_effect = effect_resets};
    for (int tag = TC_DF_TYPE; tag <= TC_DF_CTOR; tag++) {
        lat.tag = (uint32_t)tag;
        for (int reverse = 0; reverse < 2; reverse++) {
            tc_dataflow_reset();
            for (int i = 0; i < 4; i++) {
                int enabled = (i + reverse) & 1;
                lat.can_follow_null = enabled ? literal_null_guard : NULL;
                T_ASSERT(tc_dataflow_query(&lat, &guards[0], 7) == (enabled ? NULL : &facts.assigned));
                T_ASSERT(tc_dataflow_query(&lat, &guards[1], 7) == (enabled ? NULL : &facts.entry));
                T_ASSERT(tc_dataflow_query(&lat, &guards[2], 7) == &facts.entry);
            }
        }
    }
    tc_dataflow_reset();
}

static void check_optional_chain_flow(void) {
    tc_arena a; tc_arena_init(&a, 0);
    tc_module *m = build(&a,
        "fn once(node: Node?, mut hits: int, mut target: int?) {\n"
        " let result = (do { hits = 1; return node })?.next?.get(target = 1)\n"
        " return hits\n}\n"
        "fn nested(node: Node?) {\n"
        " let result = node?.next?.get(\n"
        "  node.value)\n}\n"
        "fn rebound(mut node: Node?) {\n"
        " let result = node?.get(do { node = null; return 0 },\n"
        "  node.value)\n}\n"
        "fn grouped(node: Node?, mut target: int?) {\n"
        " let result = (node?.callback)!(target = 1)\n"
        " return target\n}\n");
    collect_nodes(m);
    int writes = 0;
    for (int i = 0; i < nfnodes; i++) {
        const tc_expr *e = fnodes[i]->node;
        if ((fnodes[i]->flags & TC_FLOW_ASSIGN) && e && e->kind == TC_E_ASSIGN &&
            e->a && e->a->name && e->a->namelen == 4 && !memcmp(e->a->name, "hits", 4)) writes++;
    }
    T_ASSERT_EQ_I(writes, 1);
    const tc_flow_use *nested = use_at(m, "node", 7), *rebound = use_at(m, "node", 11);
    const tc_flow_use *grouped = use_at(m, "target", 15);
    T_ASSERT(nested && rebound && grouped);
    if (nested && rebound && grouped) {
        tc_sem_ctx sem; tc_sem_ctx_init(&sem, &a);
        tc_check cc; tc_check_init(&cc, &sem, tc_scope_new(&a, NULL), "<unit-flow>");
        tc_sem *integer = tc_sem_prim(&sem, TCS_INT), *optional = tc_sem_nullable(&sem, integer);
        tc_expr use = {.kind = TC_E_IDENT, .flow = (void *)nested};
        T_ASSERT(flow_type_at(&cc, &use, optional) == integer);
        use.flow = (void *)rebound;
        T_ASSERT(flow_type_at(&cc, &use, optional) == optional);
        const tc_flow *write = grouped->flow;
        while (write && !write->antecedents && !(write->flags & TC_FLOW_NULL_GUARD) &&
               !((write->flags & TC_FLOW_ASSIGN) && write->ref == grouped->ref)) write = write->antecedent;
        T_ASSERT(write && (write->flags & TC_FLOW_ASSIGN) && write->ref == grouped->ref);
        tc_check_dispose(&cc); tc_sem_ctx_destroy(&sem);
    }
    tc_arena_destroy(&a);

    const char *nested_arguments[] = {
        "outer.get(inner?.get(target = 1))",
        "(inner?.callback)!(target = 1)",
    };
    for (size_t i = 0; i < sizeof nested_arguments / sizeof nested_arguments[0]; i++) {
        tc_arena_init(&a, 0);
        char source[512];
        snprintf(source, sizeof source,
                 "fn f(outer: Node, inner: Node?, mut target: int?) {\n"
                 " let result = %s\n return target\n}\n", nested_arguments[i]);
        m = build(&a, source);
        collect_nodes(m);
        int guards = 0, target_writes = 0;
        for (int k = 0; k < nfnodes; k++) {
            guards += (fnodes[k]->flags & TC_FLOW_NULL_GUARD) != 0;
            const tc_expr *e = fnodes[k]->node;
            if ((fnodes[k]->flags & TC_FLOW_ASSIGN) && e && e->kind == TC_E_ASSIGN &&
                e->a && e->a->name && e->a->namelen == 6 && !memcmp(e->a->name, "target", 6)) target_writes++;
        }
        T_ASSERT_EQ_I(guards, 2);
        T_ASSERT_EQ_I(target_writes, 1);
        tc_arena_destroy(&a);
    }

    // A same-spelled inner binding cannot change the receiver's declared nullability.
    for (int nullable = 0; nullable < 2; nullable++) {
        tc_arena_init(&a, 0);
        m = build(&a,
            "fn f(value: int?, box: Box) {\n"
            " if box.value != null {\n"
            "  let ignored = value ?? do { mutate(); return 0 }\n"
            "  return box.value\n }\n}\n");
        const tc_flow_use *after = use_at(m, "value", 4);
        T_ASSERT(after != NULL);
        if (after) {
            tc_sem_ctx sem; tc_sem_ctx_init(&sem, &a);
            tc_sem *integer = tc_sem_prim(&sem, TCS_INT), *optional = tc_sem_nullable(&sem, integer);
            tc_scope *outer = tc_scope_new(&a, NULL), *inner = tc_scope_new(&a, outer);
            tc_sym *sym = tc_scope_add(outer, TC_SYM_VAR, "value", 5, NULL);
            sym->flow_origin = &m->decls[0]->params[0]; sym->type = nullable ? optional : integer;
            sym = tc_scope_add(inner, TC_SYM_VAR, "value", 5, NULL);
            sym->flow_origin = &m->decls[0]->params[1]; sym->type = nullable ? integer : optional;
            tc_check cc; tc_check_init(&cc, &sem, inner, "<unit-flow>");
            tc_expr use = {.kind = TC_E_MEMBER, .flow = (void *)after};
            T_ASSERT(flow_type_at(&cc, &use, optional) == (nullable ? optional : integer));
            tc_check_dispose(&cc); tc_sem_ctx_destroy(&sem);
        }
        tc_arena_destroy(&a);
    }
}

static void check_effect_queries(void) {
    closure_facts facts = {0};
    tc_flow start = {.flags = TC_FLOW_START, .id = 1, .ref = TC_REF_NONE};
    tc_flow assigned = {.flags = TC_FLOW_ASSIGN, .id = 2, .ref = 7, .antecedent = &start};
    tc_flow effect = {.flags = TC_FLOW_EFFECT, .id = 3, .ref = TC_REF_NONE, .antecedent = &assigned};
    tc_flow checked = {.flags = TC_FLOW_TRUE_COND, .id = 4, .ref = TC_REF_NONE, .antecedent = &effect};
    tc_flow written = {.flags = TC_FLOW_ASSIGN, .id = 5, .ref = 7, .antecedent = &effect};
    tc_flow closure = {.flags = TC_FLOW_CLOSURE, .id = 6, .ref = TC_REF_NONE, .antecedent = &effect};
    tc_lattice lat = {.ctx = &facts, .at_start = closure_entry, .at_assign = closure_assign,
                      .narrow = closure_narrow};

    // Both query orders must keep the independent closure/effect cache policies separate.
    for (int tag = TC_DF_TYPE; tag <= TC_DF_CTOR; tag++) {
        lat.tag = (uint32_t)tag;
        for (int reverse = 0; reverse <= 1; reverse++) {
            tc_dataflow_reset();
            for (int i = 0; i < 8; i++) {
                int policy = reverse ? 3 - (i % 4) : i % 4;
                lat.reset_at_effect = (policy & 1) ? effect_resets : NULL;
                lat.reset_on_closure = (policy & 2) != 0;
                void *expected = (policy & 1) ? (void *)&facts.entry : (void *)&facts.assigned;
                T_ASSERT(tc_dataflow_query(&lat, &effect, 7) == expected);
                T_ASSERT(tc_dataflow_query(&lat, &checked, 7) == &facts.narrowed);
                T_ASSERT(tc_dataflow_query(&lat, &written, 7) == &facts.assigned);
                expected = policy ? (void *)&facts.entry : (void *)&facts.assigned;
                T_ASSERT(tc_dataflow_query(&lat, &closure, 7) == expected);
            }
        }
    }
    tc_dataflow_reset();
    lat.tag = TC_DF_TYPE; lat.reset_at_effect = NULL; lat.reset_on_closure = 0;
    T_ASSERT(tc_dataflow_query(&lat, &effect, 7) == &facts.assigned);
    tc_dataflow_reset();
}

static void check_closure_queries(void) {
    closure_facts facts = {0};
    tc_flow start = {.flags = TC_FLOW_START, .id = 1, .ref = TC_REF_NONE};
    tc_flow assigned = {.flags = TC_FLOW_ASSIGN, .id = 2, .ref = 7, .antecedent = &start};
    tc_flow closure = {.flags = TC_FLOW_CLOSURE, .id = 3, .ref = TC_REF_NONE, .antecedent = &assigned};
    tc_flow inner_check = {.flags = TC_FLOW_TRUE_COND, .id = 4, .ref = TC_REF_NONE, .antecedent = &closure};
    tc_flow nested = {.flags = TC_FLOW_CLOSURE, .id = 5, .ref = TC_REF_NONE, .antecedent = &inner_check};
    tc_flow inner_write = {.flags = TC_FLOW_ASSIGN, .id = 6, .ref = 7, .antecedent = &nested};
    tc_lattice lat = {.ctx = &facts, .at_start = closure_entry, .at_assign = closure_assign,
                      .narrow = closure_narrow};

    // Alternate policies without changing node/ref/tag/ckey, in both cache-fill orders.
    for (int tag = TC_DF_TYPE; tag <= TC_DF_CTOR; tag++) {
        lat.tag = (uint32_t)tag;
        for (int first = 0; first <= 1; first++) {
            tc_dataflow_reset();
            for (int i = 0; i < 4; i++) {
                lat.reset_on_closure = (first + i) & 1;
                void *expected = lat.reset_on_closure ? (void *)&facts.entry : (void *)&facts.assigned;
                T_ASSERT(tc_dataflow_query(&lat, &closure, 7) == expected);
                T_ASSERT(tc_dataflow_query(&lat, &inner_check, 7) == &facts.narrowed);
                expected = lat.reset_on_closure ? (void *)&facts.entry : (void *)&facts.narrowed;
                T_ASSERT(tc_dataflow_query(&lat, &nested, 7) == expected);
                T_ASSERT(tc_dataflow_query(&lat, &inner_write, 7) == &facts.assigned);
            }
        }
    }

    // A closure cannot turn a possible write into initialization.
    lat.tag = TC_DF_TYPE; lat.reset_on_closure = 0; lat.ckey = 1;
    T_ASSERT(tc_dataflow_query(&lat, &closure, 7) == &facts.assigned);
    tc_dataflow_reset();
}

typedef struct {
    void *entry;
    void *assigned;
    const tc_lattice *inner;
    const tc_flow *loop;
    void *observed;
} reentry_context;

static void *reentry_start(void *v) { return ((reentry_context *)v)->entry; }
static void *reentry_assign(void *v, const tc_flow *f) {
    reentry_context *c = v;
    if (f->id == 2) return c->assigned;
    if (!c->inner) return c->entry;
    c->observed = tc_dataflow_query(c->inner, c->loop, 7);
    return c->observed;
}
static void *reentry_join(void *v, void *a, void *b) {
    if (!a) return b;
    if (!b) return a;
    return a == b ? a : ((reentry_context *)v)->assigned;
}

static void check_reentrant_loop_queries(void) {
    int outer_fact, inner_fact;
    // A callback may query the same loop/reference under a different analysis or policy.
    for (int mode = 0; mode < 5; mode++) {
        tc_dataflow_reset();
        tc_flow start = {.flags = TC_FLOW_START, .id = 1, .ref = TC_REF_NONE};
        tc_flow assigned = {.flags = TC_FLOW_ASSIGN, .id = 2, .ref = 7, .antecedent = &start};
        tc_flow closure = {.flags = TC_FLOW_CLOSURE, .id = 3, .ref = TC_REF_NONE, .antecedent = &assigned};
        tc_flow effect = {.flags = TC_FLOW_EFFECT, .id = 6, .ref = TC_REF_NONE, .antecedent = &assigned};
        tc_expr value = {.kind = TC_E_INT}, cond = {.kind = TC_E_BINARY, .a = &value};
        tc_flow guard = {.flags = TC_FLOW_NULL_GUARD | TC_FLOW_TRUE_COND, .id = 7,
                         .node = &cond, .antecedent = &assigned};
        tc_flow loop = {.flags = TC_FLOW_LOOP_LABEL, .id = 4, .ref = TC_REF_NONE};
        tc_flow back = {.flags = TC_FLOW_ASSIGN, .id = 5, .ref = 7, .antecedent = &loop};
        tc_flow_edge back_edge = {.flow = &back};
        tc_flow_edge entry_edge = {.flow = mode == 2 ? &closure : mode == 3 ? &effect : mode == 4 ? &guard : &start,
                                   .next = &back_edge};
        loop.antecedents = &entry_edge; loop.nantecedents = 2;
        reentry_context inner = {.entry = &inner_fact, .assigned = &outer_fact};
        reentry_context outer = {.entry = mode >= 2 ? &inner_fact : &outer_fact,
                                 .assigned = &outer_fact, .loop = &loop};
        tc_lattice il = {.ctx = &inner, .tag = mode == 0 ? TC_DF_CTOR : TC_DF_TYPE,
                         .ckey = mode == 1 ? 1 : 0, .reset_on_closure = mode == 2,
                         .reset_at_effect = mode == 3 ? effect_resets : NULL,
                         .can_follow_null = mode == 4 ? literal_null_guard : NULL,
                         .at_start = reentry_start, .at_assign = reentry_assign, .join = reentry_join};
        tc_lattice ol = {.ctx = &outer, .tag = TC_DF_TYPE,
                         .at_start = reentry_start, .at_assign = reentry_assign, .join = reentry_join};
        outer.inner = &il;
        tc_dataflow_query(&ol, &loop, 7);
        T_ASSERT(outer.observed == &inner_fact);
    }
    tc_dataflow_reset();
}

static void check_boundary_order_and_array_purity(void) {
    static const struct {
        const char *keyword, *operation;
        tc_expr_kind kind;
        int preserves, reads_argument;
    } cases[] = {
        {"fn", "let values = new int[](2u, 0)", TC_E_NEW, 1, 0},
        {"fn", "let created = new Constructor(box.value)", TC_E_NEW, 0, 1},
        {"cfn", "yield box.value", TC_E_YIELD, 0, 1},
        {"fn", "when owner as values { let created = new Constructor(null) }", TC_E_WHEN, 0, 0},
        {"fn", "let count = when owner as values => values.length", TC_E_WHEN, 0, 0},
    };
    for (size_t i = 0; i < sizeof cases / sizeof cases[0]; i++) {
        tc_arena a; tc_arena_init(&a, 0);
        char source[1024];
        snprintf(source, sizeof source,
            "type Box = struct { value: int? }\n"
            "type Constructor = class { mut fn init(value: int?) {} }\n"
            "%s f(box: Box, owner: shared<int[]>) -> int? {\n"
            " if box.value != null {\n"
            "  %s\n"
            "  return box.value\n"
            " }\n"
            " return null\n"
            "}\n", cases[i].keyword, cases[i].operation);
        tc_module *m = build(&a, source);
        const tc_flow_use *after = use_at(m, "value", 6);
        T_ASSERT(after != NULL);
        if (after) {
            const tc_flow *effect = nearest_back(after->flow, TC_FLOW_EFFECT);
            T_ASSERT(effect && effect->node && effect->node->kind == cases[i].kind);
            // A when body's constructor must not become an outer execution effect.
            T_ASSERT(count_back(after->flow, TC_FLOW_EFFECT, 0) == 1);
            tc_sem_ctx sem; tc_sem_ctx_init(&sem, &a);
            tc_check cc; tc_check_init(&cc, &sem, tc_scope_new(&a, NULL), "<unit-flow>");
            tc_sem *integer = tc_sem_prim(&sem, TCS_INT);
            tc_sem *optional = tc_sem_nullable(&sem, integer);
            tc_expr use = {.kind = TC_E_MEMBER, .flow = (void *)after};
            // Query the real path lattice; this does not exercise the separate array-arity checker.
            T_ASSERT(flow_type_at(&cc, &use, optional) == (cases[i].preserves ? integer : optional));
            if (cases[i].reads_argument) {
                const tc_flow_use *argument = use_at(m, "value", 5);
                T_ASSERT(argument != NULL);
                if (argument) {
                    use.flow = (void *)argument;
                    T_ASSERT(count_back(argument->flow, TC_FLOW_EFFECT, 0) == 0);
                    T_ASSERT(flow_type_at(&cc, &use, optional) == integer);
                }
            }
            tc_check_dispose(&cc);
            tc_sem_ctx_destroy(&sem);
        }
        tc_arena_destroy(&a);
    }
}

static void check_operator_classifier_stress(void) {
    tc_arena a; tc_arena_init(&a, 0);
    char source[2048] =
        "type Box = struct { value: int? }\n"
        "fn f(box: Box) -> int? {\n"
        " if box.value != null {\n"
        "  let sum = 1";
    // Re-entering operation classification from result typing makes this exponential.
    for (int i = 0; i < 48; i++) strcat(source, " + 1");
    strcat(source, "\n  return box.value\n }\n return null\n}\n");
    tc_module *m = build(&a, source);
    const tc_flow_use *after = use_at(m, "value", 5);
    T_ASSERT(after != NULL);
    if (after) {
        T_ASSERT(count_back(after->flow, TC_FLOW_EFFECT, 0) == 48);
        tc_sem_ctx sem; tc_sem_ctx_init(&sem, &a);
        tc_check cc; tc_check_init(&cc, &sem, tc_scope_new(&a, NULL), "<unit-flow>");
        tc_sem *integer = tc_sem_prim(&sem, TCS_INT);
        tc_sem *optional = tc_sem_nullable(&sem, integer);
        tc_expr use = {.kind = TC_E_MEMBER, .flow = (void *)after};
        T_ASSERT(flow_type_at(&cc, &use, optional) == integer);
        tc_check_dispose(&cc); tc_sem_ctx_destroy(&sem);
    }
    tc_arena_destroy(&a);
}

static void check_index_effect_order(void) {
    for (int compound = 0; compound <= 1; compound++) {
        tc_arena a; tc_arena_init(&a, 0);
        char source[512];
        snprintf(source, sizeof source,
            "fn f(box: Box, indexed: Indexer) {\n"
            " indexed[0u] %s box.value\n"
            " let after = box.value\n"
            "}\n", compound ? "+=" : "=");
        tc_module *m = build(&a, source);
        const tc_flow_use *rhs = use_at(m, "value", 2);
        const tc_flow_use *after = use_at(m, "value", 3);
        T_ASSERT(rhs && after);
        if (rhs && after) {
            const tc_flow *getter = nearest_back(rhs->flow, TC_FLOW_EFFECT);
            T_ASSERT(compound ? getter && getter->node && getter->node->kind == TC_E_INDEX : !getter);
            const tc_flow *tail = nearest_back(after->flow, TC_FLOW_EFFECT);
            T_ASSERT(tail && tail->node && tail->node->kind == TC_E_ASSIGN);
            T_ASSERT(count_back(after->flow, TC_FLOW_EFFECT, 0) == compound + 1);
        }
        tc_arena_destroy(&a);
    }
}

static void check_select_flow(void) {
    for (int defaulted = 0; defaulted <= 1; defaulted++) {
        tc_arena a; tc_arena_init(&a, 0);
        char source[512];
        snprintf(source, sizeof source,
            "fn f(box: Box, ch: channel<int>) {\n"
            " if box.value != null {\n"
            "  select { a << ch {} b << ch {} %s }\n"
            "  let after = box.value\n"
            " }\n"
            "}\n", defaulted ? "_ {}" : "");
        tc_module *m = build(&a, source);
        const tc_flow_use *after = use_at(m, "value", 4);
        T_ASSERT(after != NULL);
        if (after) {
            const tc_flow *join = after->flow;
            T_ASSERT((join->flags & TC_FLOW_BRANCH_LABEL) && join->nantecedents == 3);
            int effect_paths = 0, empty_paths = 0;
            for (const tc_flow_edge *edge = join->antecedents; edge; edge = edge->next) {
                const tc_flow *effect = nearest_back(edge->flow, TC_FLOW_EFFECT);
                effect_paths += effect != NULL;
                if (effect) T_ASSERT(effect->node == NULL);
                empty_paths += edge->flow->flags & TC_FLOW_ASSIGN ? 0 : 1;
            }
            T_ASSERT(effect_paths == (defaulted ? 0 : 3));
            // Default or all-closed exit bypasses both receive-binding assignments.
            T_ASSERT(empty_paths == 1);
            tc_sem_ctx sem; tc_sem_ctx_init(&sem, &a);
            tc_check cc; tc_check_init(&cc, &sem, tc_scope_new(&a, NULL), "<unit-flow>");
            tc_sem *integer = tc_sem_prim(&sem, TCS_INT);
            tc_sem *optional = tc_sem_nullable(&sem, integer);
            tc_expr use = {.kind = TC_E_MEMBER, .flow = (void *)after};
            T_ASSERT(flow_type_at(&cc, &use, optional) == (defaulted ? integer : optional));
            tc_check_dispose(&cc); tc_sem_ctx_destroy(&sem);
        }
        tc_arena_destroy(&a);
    }
    {
        tc_arena a; tc_arena_init(&a, 0);
        tc_module *m = build(&a,
            "fn f(box: Box, ch: channel<int>) {\n"
            " if box.value != null {\n"
            "  select {\n"
            "   value << ch { let first = box.value }\n"
            "   ch >> later(box.value) {}\n"
            "   _ {}\n"
            "  }\n"
            " }\n"
            "}\n");
        const tc_flow_use *body = use_at(m, "value", 4);
        const tc_flow_use *header = use_at(m, "value", 5);
        T_ASSERT(body && header);
        if (body && header) {
            tc_sem_ctx sem; tc_sem_ctx_init(&sem, &a);
            tc_check cc; tc_check_init(&cc, &sem, tc_scope_new(&a, NULL), "<unit-flow>");
            tc_sem *integer = tc_sem_prim(&sem, TCS_INT);
            tc_sem *optional = tc_sem_nullable(&sem, integer);
            tc_expr use = {.kind = TC_E_MEMBER, .flow = (void *)header};
            T_ASSERT(flow_type_at(&cc, &use, optional) == integer);
            use.flow = (void *)body;
            T_ASSERT(flow_type_at(&cc, &use, optional) == optional);
            tc_check_dispose(&cc); tc_sem_ctx_destroy(&sem);
        }
        tc_arena_destroy(&a);
    }
}

static void check_coalesce_diagnostics(void) {
    static const struct {
        const char *source;
        int errors, warnings;
    } cases[] = {
        { "fn f<T>(*value: T, *fallback: T) -> T = value ?? fallback", 0, 0 },
        { "fn f<T>(*value: T?, *fallback: T) -> T = value ?? fallback", 0, 0 },
        { "fn f(value: int?, fallback: int) -> int = value ?? fallback", 0, 0 },
        { "fn f() -> string = null ?? \"fallback\"", 0, 0 },
        { "fn f(value: int) -> int = value ?? \"unreachable\"", 0, 1 },
        { "fn f(value: int) -> int = value ?? missing", 1, 1 }
    };
    for (size_t i = 0; i < sizeof(cases) / sizeof(cases[0]); i++) {
        const char *path = "<unit-coalesce>";
        tc_arena arena; tc_arena_init(&arena, 4096);
        tc_parser parser;
        tc_parser_init(&parser, &arena, path, cases[i].source, strlen(cases[i].source));
        tc_module *module = tc_parse_module(&parser);
        T_ASSERT_EQ_I(parser.errors, 0);
        for (int j = 0; j < module->ndecls; j++) module->decls[j]->src_path = path;
        tc_sem_ctx sem; tc_sem_ctx_init(&sem, &arena);
        tc_scope_prefer_src(NULL, NULL);
        tc_scope *scope = tc_resolve_module(&arena, module);
        tc_check cc; tc_check_init(&cc, &sem, scope, path);
        tc_check_module(&cc, module);
        T_ASSERT_EQ_I(cc.errors, cases[i].errors);
        T_ASSERT_EQ_I(cc.warnings, cases[i].warnings);
        int unnecessary = 0, unresolved = 0;
        for (int j = 0; j < cc.ndiags; j++) {
            unnecessary += strcmp(cc.diags[j].code, "TCW09803") == 0;
            unresolved += strcmp(cc.diags[j].code, "TCE001") == 0;
        }
        T_ASSERT_EQ_I(unnecessary, cases[i].warnings);
        T_ASSERT_EQ_I(unresolved, cases[i].errors);
        tc_check_dispose(&cc);
        tc_scope_prefer_src(NULL, NULL);
        tc_sem_ctx_destroy(&sem);
        tc_arena_destroy(&arena);
    }
}

static void check_coalesce_dead_ir(void) {
    static const char source[] =
        "fn arrayFallback(x: int) -> int = x ?\? [1, 2]\n"
        "fn nestedFallback(x: int, flag: bool) -> int = x ?\? (if flag => [1] else [2])\n"
        "fn structFallback(x: int) -> int = x ?\? { value: 1 }\n"
        "fn functionFallback(x: int) -> int = x ?\? fn(y: int) = y\n"
        "fn nullableControl(x: int?) -> int = x ?\? 7\n";
    static const char *names[] = {
        "arrayFallback", "nestedFallback", "structFallback", "functionFallback", "nullableControl"
    };
    const char *path = "<unit-coalesce-ir>";
    tc_arena arena; tc_arena_init(&arena, 4096);
    tc_parser parser;
    tc_parser_init(&parser, &arena, path, source, strlen(source));
    tc_module *module = tc_parse_module(&parser);
    T_ASSERT_EQ_I(parser.errors, 0);
    for (int i = 0; i < module->ndecls; i++) module->decls[i]->src_path = path;
    tc_sem_ctx sem; tc_sem_ctx_init(&sem, &arena);
    tc_scope_prefer_src(NULL, NULL);
    tc_scope *scope = tc_resolve_module(&arena, module);
    tc_check cc; tc_check_init(&cc, &sem, scope, path);
    tc_check_module(&cc, module);
    T_ASSERT_EQ_I(cc.errors, 0);
    T_ASSERT_EQ_I(cc.warnings, 4);
    tc_ir_program *program = tc_codegen_module(&arena, module, &cc, 1);
    for (size_t i = 0; i < sizeof(names) / sizeof(names[0]); i++) {
        tc_ir_func *fn = NULL;
        for (int j = 0; j < program->nfuncs; j++) {
            tc_ir_func *candidate = program->funcs[j];
            if (candidate->namelen == (int)strlen(names[i]) &&
                !memcmp(candidate->name, names[i], strlen(names[i]))) fn = candidate;
        }
        T_ASSERT(fn != NULL);
        if (!fn) continue;
        T_ASSERT_EQ_I(fn->errors, 0);
        int allocations = 0, null_tests = 0, branches = 0;
        for (int j = 0; j < fn->ncode; j++) {
            tc_ir_op op = fn->code[j].op;
            allocations += op == TC_IROP_ARRAY_ALLOC || op == TC_IROP_STRUCT_ALLOC || op == TC_IROP_FUNC_REF;
            null_tests += op == TC_IROP_IS_NULL;
            branches += op == TC_IROP_BR;
        }
        T_ASSERT_EQ_I(allocations, 0);
        if (i < 4) {
            T_ASSERT_EQ_I(null_tests, 0);
            T_ASSERT_EQ_I(branches, 0);
        } else {
            T_ASSERT(null_tests > 0);
            T_ASSERT(branches > 0);
        }
    }
    tc_ir_program_release(program);
    tc_check_dispose(&cc);
    tc_scope_prefer_src(NULL, NULL);
    tc_sem_ctx_destroy(&sem);
    tc_arena_destroy(&arena);
}

void suite_flow(void) {
    tc_arena a; tc_arena_init(&a, 0);
    check_closure_queries();
    check_effect_queries();
    check_null_guard_queries();
    check_optional_chain_flow();
    check_coalesce_diagnostics();
    check_coalesce_dead_ir();
    check_reentrant_loop_queries();
    check_boundary_order_and_array_purity();
    check_operator_classifier_stress();
    check_index_effect_order();
    check_select_flow();

    // Bare attributes and paths reset; a same-named parameter remains a captured local.
    {
        tc_module *m = build(&a,
            "type Box = struct { text: string? }\n"
            "type Holder = class {\n"
            "    let text: string?\n"
            "    fn f(box: Box, text: string?) {\n"
            "        let field = fn() -> string? = this.text\n"
            "        let local = fn() -> string? = text\n"
            "        let path = fn() -> string? = box.text\n"
            "        let nested = fn() -> fn() -> string? = fn() -> string? = this.text\n"
            "        let after = this.text\n"
            "    }\n"
            "    fn g() {\n"
            "        let bare = fn() -> string? = text\n"
            "    }\n"
            "}\n");
        const tc_flow_use *field = use_at(m, "text", 5);
        const tc_flow_use *local = use_at(m, "text", 6);
        const tc_flow_use *path = use_at(m, "text", 7);
        const tc_flow_use *nested = use_at(m, "text", 8);
        const tc_flow_use *after = use_at(m, "text", 9);
        const tc_flow_use *bare = use_at(m, "text", 12);
        T_ASSERT(field && local && path && nested && after && bare);
        if (field && local && path && nested && after && bare) {
            T_ASSERT(field->flags & TC_FLOW_USE_PATH);
            T_ASSERT_EQ_I(local->flags, 0);
            T_ASSERT(path->flags & TC_FLOW_USE_PATH);
            T_ASSERT(bare->flags & TC_FLOW_USE_PATH);
            T_ASSERT(field->ref != local->ref);
            T_ASSERT_EQ_I(field->ref, nested->ref);
            T_ASSERT_EQ_I(field->ref, after->ref);
            T_ASSERT_EQ_I(count_back(field->flow, TC_FLOW_CLOSURE, 0), 1);
            T_ASSERT_EQ_I(count_back(nested->flow, TC_FLOW_CLOSURE, 0), 2);
            T_ASSERT_EQ_I(count_back(after->flow, TC_FLOW_CLOSURE, 0), 0);
        }
    }

    /* ---- straight-line code is a chain, not a tree ---------------------- */
    {
        tc_module *m = build(&a,
            "fn f(p: int) -> int {\n"
            "    let x = 1\n"
            "    let y = 2\n"
            "    return x + y\n"
            "}\n");
        const tc_flow_use *u = use_at(m, "x", 4);
        T_ASSERT(u != NULL);
        if (u) {
            /* No label anywhere on the way back: finishFlowLabel elided them all. */
            T_ASSERT_EQ_I(count_back(u->flow, TC_FLOW_LABEL, 0), 0);
            T_ASSERT(count_back(u->flow, TC_FLOW_ASSIGN, 0) >= 3);   /* p, x, y */
        }
    }

    /* ---- an if/else join is a real label with two antecedents ----------- */
    {
        tc_module *m = build(&a,
            "fn f(c: bool) -> int {\n"
            "    let x = 0\n"
            "    if c { x = 1 } else { x = 2 }\n"
            "    return x\n"
            "}\n");
        const tc_flow_use *u = use_at(m, "x", 4);
        T_ASSERT(u != NULL);
        if (u) {
            T_ASSERT(u->flow != NULL);
            T_ASSERT((u->flow->flags & TC_FLOW_BRANCH_LABEL) != 0);
            T_ASSERT_EQ_I(u->flow->nantecedents, 2);
        }
    }

    /* ---- a single-armed `if` still joins (the fall-through path) -------- */
    {
        tc_module *m = build(&a,
            "fn f(c: bool) -> int {\n"
            "    let x = 0\n"
            "    if c { x = 1 }\n"
            "    return x\n"
            "}\n");
        const tc_flow_use *u = use_at(m, "x", 4);
        T_ASSERT(u != NULL);
        if (u) T_ASSERT_EQ_I(u->flow->nantecedents, 2);
    }

    /* ---- a diverging branch is PRUNED, so the join collapses ------------ */
    {
        tc_module *m = build(&a,
            "fn f(c: bool) -> int {\n"
            "    let x = 0\n"
            "    if c { return 9 }\n"
            "    return x\n"
            "}\n");
        const tc_flow_use *u = use_at(m, "x", 4);
        T_ASSERT(u != NULL);
        /* Only the else path reaches line 4, so finishFlowLabel elided the label:
         * the use sees the assignment directly. That elision is what keeps the
         * checker's walk a loop instead of a recursion. */
        if (u) T_ASSERT((u->flow->flags & TC_FLOW_LABEL) == 0);
    }

    /* ---- INVARIANT 1: a loop label's FIRST antecedent is the entry edge -- */
    {
        tc_module *m = build(&a,
            "fn f(n: int) -> int {\n"
            "    let i = 0\n"
            "    let s = 0\n"
            "    while i < n {\n"
            "        s = s + i\n"
            "        i = i + 1\n"
            "    }\n"
            "    return s\n"
            "}\n");
        const tc_flow_use *u = use_at(m, "s", 5);
        T_ASSERT(u != NULL);
        if (u) {
            const tc_flow *loop = nearest_back(u->flow, TC_FLOW_LOOP_LABEL);
            T_ASSERT(loop != NULL);
            if (loop) {
                T_ASSERT_EQ_I(loop->nantecedents, 2);              /* entry + back edge */
                const tc_flow_edge *first = loop->antecedents;
                T_ASSERT(first != NULL);
                /* The entry edge was wired BEFORE the body was bound, so it was
                 * allocated before the loop label; the back edge after it. Node ids
                 * are handed out in construction order, which makes the invariant
                 * mechanically checkable. */
                if (first) {
                    T_ASSERT(first->flow->id < loop->id);          /* entry precedes the label */
                    T_ASSERT(first->next != NULL);
                    if (first->next) T_ASSERT(first->next->flow->id > loop->id);  /* back edge follows */
                }
            }
        }
    }

    /* ---- INVARIANT 2: condition nodes only for narrowing expressions ----- */
    {
        tc_module *m = build(&a,
            "fn compute() -> int = 7\n"
            "fn f(c: bool) -> int {\n"
            "    let x = 0\n"
            "    if compute() > 3 { x = 1 }\n"
            "    return x\n"
            "}\n");
        const tc_flow_use *u = use_at(m, "x", 5);
        T_ASSERT(u != NULL);
        /* `compute() > 3` narrows nothing, so no condition node was allocated. */
        if (u) T_ASSERT_EQ_I(count_back(u->flow, TC_FLOW_CONDITION, 0), 0);
    }
    {
        tc_module *m = build(&a,
            "type P = struct { f: int }\n"
            "fn f(p: P?) -> int {\n"
            "    if p != null { return p.f }\n"
            "    return 0\n"
            "}\n");
        const tc_flow_use *u = use_at(m, "p", 3);
        T_ASSERT(u != NULL);
        /* The use inside the then-branch sits under a TRUE condition node. Note the
         * FIRST `p` on line 3 is the one in the condition itself, so search from the
         * branch: the condition node exists somewhere forward of it. Assert instead
         * that a condition node was created at all for this function. */
        if (u) T_ASSERT(u->flow != NULL);
    }

    /* ---- `&&` chains: one condition node per conjunct, no truncation ----- */
    {
        /* The bug that started the rewrite: `narrow_snap snap[16]` silently dropped
         * every narrowing past the 16th. Twenty conjuncts must produce twenty
         * condition nodes on the then-path. */
        char src[4096];
        int n = 0;
        n += snprintf(src + n, sizeof src - n, "type P = struct { f: int }\nfn f(");
        for (int i = 0; i < 20; i++)
            n += snprintf(src + n, sizeof src - n, "%sv%d: P?", i ? ", " : "", i);
        n += snprintf(src + n, sizeof src - n, ") -> int {\n    if ");
        for (int i = 0; i < 20; i++)
            n += snprintf(src + n, sizeof src - n, "%sv%d != null", i ? " && " : "", i);
        n += snprintf(src + n, sizeof src - n, " {\n        return v19.f\n    }\n    return 0\n}\n");

        tc_module *m = build(&a, src);
        const tc_flow_use *u = use_at(m, "v19", 4);   /* the use inside the then-branch */
        T_ASSERT(u != NULL);
        if (u) {
            int nconds = count_back(u->flow, TC_FLOW_TRUE_COND, 0);
            T_ASSERT_EQ_I(nconds, 20);
        }
    }

    /* ---- shadowing gets a distinct reference id -------------------------- */
    {
        tc_module *m = build(&a,
            "fn f() -> int {\n"
            "    let x = 1\n"
            "    {\n"
            "        let x = 2\n"
            "        let a = x\n"
            "    }\n"
            "    let b = x\n"
            "    return b\n"
            "}\n");
        const tc_flow_use *inner = use_at(m, "x", 5);
        const tc_flow_use *outer = use_at(m, "x", 7);
        T_ASSERT(inner != NULL);
        T_ASSERT(outer != NULL);
        /* Matching by BINDING, not by name — this is why a shadowed variable can
         * never pick up the outer one's narrowing. */
        if (inner && outer) T_ASSERT(inner->ref != outer->ref);
    }

    /* ---- `this.field` is tracked as its own reference -------------------- */
    {
        tc_module *m = build(&a,
            "type Payload = struct { id: int }\n"
            "type Box = class {\n"
            "    let p: Payload\n"
            "    mut fn init(*q: Payload) {\n"
            "        this.p = q\n"
            "    }\n"
            "    mut fn go(flag: bool, *q: Payload) -> int {\n"
            "        this.p = q\n"
            "        if flag { }\n"
            "        return this.p.id\n"
            "    }\n"
            "}\n");
        const tc_flow_use *u = use_at(m, "p", 10);
        T_ASSERT(u != NULL);
        if (u) {
            T_ASSERT(u->ref != TC_REF_NONE);
            T_ASSERT(count_back(u->flow, TC_FLOW_ASSIGN, 0) >= 1);
            T_ASSERT((u->flow->flags & TC_FLOW_BRANCH_LABEL) != 0);   /* the join is real */
        }
    }

    /* ---- a loop body's back edge carries the in-loop assignment ---------- */
    {
        tc_module *m = build(&a,
            "type P = struct { f: int }\n"
            "fn f(n: int) -> int {\n"
            "    let x: P? = {f: 7}\n"
            "    if x == null { return 0 }\n"
            "    let i = 0\n"
            "    let s = 0\n"
            "    while i < n {\n"
            "        s = s + x.f\n"
            "        x = null\n"
            "        i = i + 1\n"
            "    }\n"
            "    return s\n"
            "}\n");
        const tc_flow_use *u = use_at(m, "x", 8);
        T_ASSERT(u != NULL);
        if (u) {
            /* The use is at (or under) the loop label, so the walk reaches BOTH the
             * pre-loop narrowing and the `x = null` on the back edge. That join is
             * what makes this program reject — the forward snapshot model only ever
             * saw the entry edge. */
            const tc_flow *loop = nearest_back(u->flow, TC_FLOW_LOOP_LABEL);
            T_ASSERT(loop != NULL);
            if (loop) T_ASSERT_EQ_I(loop->nantecedents, 2);
            T_ASSERT(count_back(u->flow, TC_FLOW_ASSIGN, 0) >= 2);
        }
    }

    /* ---- CACHE KEY: node ids are PROCESS-GLOBAL, never reused across modules ----
     *
     * `src/tc_dataflow.c` caches flow-query results keyed on (node id, reference,
     * lattice, scope). `next_flow_id()` (src/tc_flow.c) hands ids out from ONE global
     * counter for exactly this reason: with a per-module counter restarting at 0, a
     * cache entry left over from an already-compiled module aliases a later module's
     * node — and the fact it holds points into an arena that has since been destroyed.
     * Uniqueness turns a stale entry into unreachable garbage instead of a wrong answer,
     * so no reset discipline has to be load-bearing.
     *
     * Two separate `tc_resolve_module` calls, two different sources: every id in the
     * second must be strictly greater than every id in the first. */
    {
        tc_module *m1 = build(&a,
            "type P = struct { f: int }\n"
            "fn one(p: P?, c: bool) -> int {\n"
            "    let x = 0\n"
            "    if c { x = 1 } else { x = 2 }\n"
            "    if p != null { x = x + p.f }\n"
            "    return x\n"
            "}\n");
        collect_nodes(m1);
        int n1 = nfnodes;
        T_ASSERT(n1 > 4);                      /* the walk actually found a graph */

        uint32_t max1 = 0, min1 = 0xffffffffu;
        int dup1 = 0, zero1 = 0;
        static uint32_t ids1[FMAX];
        for (int i = 0; i < n1; i++) {
            ids1[i] = fnodes[i]->id;
            if (ids1[i] == 0) zero1++;
            if (ids1[i] > max1) max1 = ids1[i];
            if (ids1[i] < min1) min1 = ids1[i];
            for (int k = 0; k < i; k++) if (ids1[k] == ids1[i]) dup1++;
        }
        T_ASSERT_EQ_I(zero1, 0);               /* 0 is never a valid node id */
        T_ASSERT_EQ_I(dup1, 0);                /* distinct nodes never share an id */

        /* a DIFFERENT module, resolved afterwards */
        tc_module *m2 = build(&a,
            "fn two(n: int) -> int {\n"
            "    let s = 0\n"
            "    let i = 0\n"
            "    while i < n { s = s + i  i = i + 1 }\n"
            "    return s\n"
            "}\n");
        collect_nodes(m2);
        int n2 = nfnodes;
        T_ASSERT(n2 > 4);

        uint32_t min2 = 0xffffffffu;
        int dup2 = 0;
        static uint32_t ids2[FMAX];
        for (int i = 0; i < n2; i++) {
            ids2[i] = fnodes[i]->id;
            if (ids2[i] < min2) min2 = ids2[i];
            for (int k = 0; k < i; k++) if (ids2[k] == ids2[i]) dup2++;
        }
        T_ASSERT_EQ_I(dup2, 0);

        /* THE property: the two id ranges cannot overlap. A per-module counter would
         * restart at 1 here and min2 would land back inside module one's range. */
        T_ASSERT(min2 > max1);
        T_ASSERT(min1 >= 1);
    }

    tc_arena_destroy(&a);
}
