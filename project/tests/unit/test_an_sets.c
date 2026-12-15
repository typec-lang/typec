#include "tc_an_in.h"
#include "tc_unit.h"

static int compare_ref(const void *a, const void *b) {
    an_ref x = *(const an_ref *)a, y = *(const an_ref *)b;
    return (x > y) - (x < y);
}

static void check_set(an_walk *w, const an_ref *input, uint32_t n) {
    an_ref expected[128];
    memcpy(expected, input, n * sizeof *input);
    qsort(expected, n, sizeof *expected, compare_ref);
    uint32_t count = 0;
    for (uint32_t i = 0; i < n; i++)
        if (!count || expected[count - 1] != expected[i]) expected[count++] = expected[i];
    uint32_t mark = w->tmp.n;
    for (uint32_t i = 0; i < n; i++) AN_PUSH(w->tmp, input[i]);
    an_set result = an_seal(w, mark);
    T_ASSERT_EQ_I(result.n, count);
    T_ASSERT_EQ_I(w->tmp.n, mark);
    T_ASSERT(!count || !memcmp(w->refs.at + result.at, expected, count * sizeof *expected));
}

static void check_access_events(void) {
    an_walk w = { 0 };
    an_retention narrow = { .mode = RETAIN_STORE, .type = TC_OPS_NONE };
    narrow.objects = an_one(&w, an_mk(1, 0));
    narrow.targets = an_one(&w, an_mk(4, 0));
    narrow.access = an_one(&w, an_mk(2, 0));
    an_retention broad = narrow;
    broad.access = an_union(&w, narrow.access, an_one(&w, an_mk(3, 0)));
    an_retention_event(&w, narrow);
    an_retention_event(&w, broad);
    T_ASSERT_EQ_I(w.retention.n, 1);
    T_ASSERT_EQ_I(w.retention.at[0].access.n, 2);
    an_retention_event(&w, narrow);
    T_ASSERT_EQ_I(w.retention.n, 1);
    an_retention exempt = broad;
    exempt.protected = an_one(&w, an_mk(4, 0));
    an_retention_event(&w, exempt);
    T_ASSERT_EQ_I(w.retention.n, 2);
    an_walk_free(&w);

    narrow.objects = an_one(&w, an_mk(1, 0));
    narrow.targets = an_one(&w, an_mk(4, 0));
    narrow.access = an_one(&w, an_mk(2, 0));
    broad = narrow;
    broad.access = an_union(&w, narrow.access, an_one(&w, an_mk(2, AN_CONST)));
    an_retention_event(&w, narrow);
    an_retention_event(&w, broad);
    T_ASSERT_EQ_I(w.retention.n, 2);
    an_walk_free(&w);
}

static void check_retention_slices(void) {
    an_walk w = { 0 };
    an_retention e = { .mode = RETAIN_STORE, .type = TC_OPS_NONE };
    e.objects = an_one(&w, an_mk(1, 0));
    e.targets = an_one(&w, an_mk(2, AN_DIRECT));
    an_one(&w, an_mk(2, AN_CONST | AN_KEPT));
    an_one(&w, an_mk(3, AN_LOOSE));
    e.targets.n = 2;
    an_retention_event(&w, e);
    an_retention_event(&w, e);
    T_ASSERT_EQ_I(w.retention.n, 1);
    e.targets.n = 3;
    e.type = 1;
    an_retention_event(&w, e);
    T_ASSERT_EQ_I(w.retention.n, 2);
    an_set targets = w.retention.at[1].targets;
    T_ASSERT_EQ_I(targets.n, 3);
    T_ASSERT_EQ_I(w.refs.at[targets.at], an_mk(2, 0));
    T_ASSERT_EQ_I(w.refs.at[targets.at + 1], an_mk(2, AN_CONST));
    T_ASSERT_EQ_I(w.refs.at[targets.at + 2], an_mk(3, 0));
    an_walk_free(&w);
}

static void check_callback_stores(void) {
    an_walk w = { 0 };
    for (uint32_t i = 0; i < 3; i++) AN_PUSH(w.runs, ((an_run){ 0 }));
    an_set plain = an_one(&w, an_mk(1, 0));
    an_set view = an_one(&w, an_mk(1, AN_CONST));
    for (uint32_t i = 0; i < 300; i++) {
        an_edge e = { i / 2, AN_P_FIELD + i % 2, plain, 0, AN_E_SURE };
        an_run_store(&w, &w.runs.at[0], e);
        e.to = view;
        an_run_store(&w, &w.runs.at[1], e);
    }
    an_run_store(&w, &w.runs.at[0], (an_edge){ 0, AN_P_FIELD, view, 0, AN_E_OPEN });
    T_ASSERT_EQ_I(w.runstores.n, 600);
    T_ASSERT_EQ_I(w.runs.at[0].nstores, 300);
    T_ASSERT_EQ_I(w.runs.at[1].nstores, 300);
    T_ASSERT_EQ_I(w.runs.at[2].nstores, 0);
    T_ASSERT_EQ_I(w.runstores.at[0].edge.flags, AN_E_OPEN);
    T_ASSERT_EQ_I(w.runstores.at[0].edge.to.n, 2);
    T_ASSERT_EQ_I(w.runstores.at[1].edge.to.n, 1);
    T_ASSERT_EQ_I(w.refs.at[w.runstores.at[1].edge.to.at], an_mk(1, AN_CONST));
    an_walk_free(&w);
}

static void check_read_after_store(void) {
    tc_ops_body body = { 0 };
    an_walk w = { .b = &body };
    w.cur = calloc(2, sizeof *w.cur);
    if (!w.cur) abort();
    uint32_t a = an_made(&w, 1, 0, 0, 0), b = an_made(&w, 2, 0, 0, 0);
    uint32_t c = an_made(&w, 3, 0, 0, 0), d = an_made(&w, 4, 0, 0, 0);
    an_set roots = an_one(&w, an_mk(a, 0));
    roots = an_union(&w, roots, an_one(&w, an_mk(b, 0)));
    an_hold(&w, c, AN_P_FIELD, an_one(&w, an_mk(c, 0)), 0);
    an_hold(&w, d, AN_P_FIELD, an_one(&w, an_mk(d, 0)), 0);
    an_hold(&w, a, AN_P_FIELD, an_one(&w, an_mk(c, 0)), 0);
    for (int i = 0; i < 2; i++) {
        an_set read = an_read_value(&w, roots, AN_P_FIELD);
        T_ASSERT_EQ_I(read.n, 1);
        T_ASSERT_EQ_I(an_obj_of(w.refs.at[read.at]), c);
        T_ASSERT_EQ_I(an_far_of(&w, roots, AN_P_FIELD).held.n, 1);
    }
    an_hold(&w, b, AN_P_FIELD, an_one(&w, an_mk(d, AN_CONST)), 0);
    an_set read = an_read_value(&w, roots, AN_P_FIELD);
    T_ASSERT_EQ_I(an_far_of(&w, roots, AN_P_FIELD).held.n, 2);
    T_ASSERT_EQ_I(read.n, 2);
    T_ASSERT_EQ_I(an_obj_of(w.refs.at[read.at + 1]), d);
    T_ASSERT(w.refs.at[read.at + 1] & AN_CONST);
    an_walk_free(&w);
}

static void check_template_roots(void) {
    tc_ops_body bodies[] = {
        { .flags = TC_BODYF_GENERIC, .parent = -1, .origin = -1, .receiver = -1, .nvalues = 1 },
        { .flags = TC_BODYF_INSTANCE, .parent = -1, .origin = 0, .receiver = -1, .nvalues = 1 },
        { .flags = TC_BODYF_GENERIC, .parent = -1, .origin = -1, .receiver = -1, .nvalues = 1 }
    };
    tc_ops ops = { .bodies = bodies, .nbodies = 3 };
    tc_an *an = tc_an_run(&ops);
    T_ASSERT(!(an->facts[0].flags & AN_FACT_READY));
    T_ASSERT(an->facts[1].flags & AN_FACT_READY);
    T_ASSERT(an->facts[2].flags & AN_FACT_READY);
    tc_an_free(an);

    tc_ops_global_fn fn = { .body = 0 };
    tc_ops_global global = { .nfns = 1 };
    ops.gfns = &fn; ops.ngfns = 1;
    ops.globals = &global; ops.nglobals = 1;
    an = tc_an_run(&ops);
    T_ASSERT(an->facts[0].flags & AN_FACT_READY);
    tc_an_free(an);
}

static void check_callback_methods(void) {
    tc_decl owner = { 0 }, apart = { 0 };
    tc_ops_type type = { .kind = TC_TYPE_CLASS, .decl = &owner };
    int32_t types[] = { -1, 0 }, pool[] = { 0, 1, 1 };
    tc_op calls[] = {
        { .kind = TC_OP_MAKEFN, .part = TC_TARGET_BODY, .ref = 1, .res = 0 },
        { .kind = TC_OP_NEW, .res = 1 },
        { .kind = TC_OP_RUN, .a = 0, .args = 1, .res = -1 }
    };
    tc_ops_body bodies[] = {
        { .parent = -1, .origin = -1, .receiver = -1, .nvalues = 2, .types = types,
          .ops = calls, .nops = 3, .pool = pool, .npool = 3 },
        { .parent = -1, .origin = -1, .receiver = -1, .nvalues = 1 },
        { .parent = -1, .origin = -1, .receiver = -1, .nvalues = 1, .flags = TC_BODYF_GENERIC,
          .owner = &owner, .mname = "get", .mnamelen = 3 },
        { .parent = -1, .origin = 2, .receiver = -1, .nvalues = 1, .flags = TC_BODYF_INSTANCE },
        { .parent = -1, .origin = -1, .receiver = -1, .nvalues = 1, .flags = TC_BODYF_GENERIC,
          .owner = &apart, .mname = "get", .mnamelen = 3 },
        { .parent = -1, .origin = 4, .receiver = -1, .nvalues = 1, .flags = TC_BODYF_INSTANCE }
    };
    tc_ops ops = { .bodies = bodies, .nbodies = 6, .types = &type, .ntypes = 1 };
    tc_an *an = tc_an_run(&ops);
    T_ASSERT(an->facts[2].flags & AN_FACT_READY);
    T_ASSERT(!(an->facts[4].flags & AN_FACT_READY));
    tc_an_free(an);
}

static void check_retained_contents(void) {
    an_walk w = { 0 };
    an_retention e = { .mode = RETAIN_RUN | RETAIN_CONTENTS, .type = TC_OPS_NONE };
    for (int i = 1; i <= 256; i++) {
        e.objects = an_one(&w, an_mk(i, 0));
        an_retention_event(&w, e);
    }
    T_ASSERT_EQ_I(w.retention.n, 256);
    e.objects = an_one(&w, an_mk(1, AN_DIRECT));
    e.access = an_one(&w, an_mk(2, 0));
    an_retention_event(&w, e);
    T_ASSERT_EQ_I(w.retention.n, 256);
    T_ASSERT_EQ_I(w.retention.at[255].access.n, 1);
    e.objects = an_one(&w, an_mk(1, AN_CONST));
    an_retention_event(&w, e);
    T_ASSERT_EQ_I(w.retention.n, 257);
    an_walk_free(&w);
}

static void check_retention_buckets(void) {
    an_walk w = { 0 };
    an_retention e = { .mode = RETAIN_STORE };
    e.objects = an_one(&w, an_mk(1, 0));
    e.targets = an_one(&w, an_mk(2, 0));
    for (int i = 0; i < 160; i++) { e.type = i; an_retention_event(&w, e); }
    an_retention broad = e;
    broad.type = 7;
    broad.targets = an_union(&w, e.targets, an_one(&w, an_mk(3, 0)));
    an_retention_event(&w, broad);
    for (int i = 0; i < 160; i++) { e.type = i; an_retention_event(&w, e); }
    T_ASSERT_EQ_I(w.retention.n, 160);
    T_ASSERT_EQ_I(w.retention.at[7].type, 8);
    T_ASSERT_EQ_I(w.retention.at[159].type, 7);
    T_ASSERT_EQ_I(w.retention.at[159].targets.n, 2);
    an_walk_free(&w);
}

void suite_an_sets(void) {
    check_template_roots();
    check_callback_methods();
    check_retained_contents();
    check_retention_buckets();
    check_read_after_store();
    check_callback_stores();
    check_access_events();
    check_retention_slices();
    an_walk w = { 0 };
    an_ref refs[128];
    const uint32_t sizes[] = { 0, 1, 24, 25, 48, 49, 128 };
    for (uint32_t k = 0; k < sizeof sizes / sizeof *sizes; k++) {
        uint32_t n = sizes[k];
        for (uint32_t i = 0; i < n; i++) refs[i] = an_mk(i / 32, (i / 2) & AN_MARKS);
        check_set(&w, refs, n);
        for (uint32_t i = 0; i < n / 2; i++) {
            an_ref r = refs[i]; refs[i] = refs[n - i - 1]; refs[n - i - 1] = r;
        }
        check_set(&w, refs, n);
    }
    for (uint32_t i = 0; i < 128; i++) refs[i] = an_mk(128 - i, i & AN_MARKS);
    check_set(&w, refs, 48);
    check_set(&w, refs, 49);
    an_ref mixed[] = { an_mk(1, AN_CONST), an_mk(1, AN_DIRECT), an_mk(1, AN_KEPT) };
    for (uint32_t i = 0; i < 3; i++) AN_PUSH(w.tmp, mixed[i]);
    an_set s = an_marked(&w, an_seal(&w, 0), 0, AN_MARKS & ~AN_CONST);
    T_ASSERT_EQ_I(s.n, 2);
    T_ASSERT_EQ_I(w.refs.at[s.at], an_mk(1, 0));
    T_ASSERT_EQ_I(w.refs.at[s.at + 1], an_mk(1, AN_CONST));
    an_walk_free(&w);
}
