/* Unit: tc_sem hash-consing — the pointer-equality invariant everything above it
 * assumes (tc_types_equal is pointer compare; assignability/TCW010 rely on it). */
#include "tc_arena.h"
#include "tc_ast.h"
#include "tc_lower.h"
#include "tc_parse.h"
#include "tc_pool.h"
#include "tc_rel.h"
#include "tc_sem.h"
#include "tc_subtype.h"
#include "tc_unit.h"

/* The reverse view is canonical, not the mutable input most recently qualified.
 * Exercise both first-construction orders with independent interning contexts. */
static void const_array_order(int readonly_elements_first) {
    tc_arena a; tc_arena_init(&a, 0);
    tc_sem_ctx c; tc_sem_ctx_init(&c, &a);
    const char *names[] = { "x" }; int lengths[] = { 1 };
    tc_sem *fields[] = { tc_sem_prim(&c, TCS_INT) };
    tc_sem *point = tc_sem_struct(&c, names, lengths, fields, 1);
    tc_sem *ro_point = tc_sem_const(&c, point);
    tc_sem *plain = tc_sem_array(&c, point);
    tc_sem *elements = tc_sem_array(&c, ro_point);
    tc_sem *first = tc_sem_const(&c, readonly_elements_first ? elements : plain);
    tc_sem *second = tc_sem_const(&c, readonly_elements_first ? plain : elements);
    T_ASSERT(plain != elements);
    T_ASSERT(!tc_sem_is_const(plain) && !tc_sem_is_const(elements));
    T_ASSERT(first == second && first != plain && first != elements);
    T_ASSERT(tc_sem_is_const(first));
    T_ASSERT(tc_sem_unqual(&c, first) == plain);
    T_ASSERT(tc_sem_unqual(&c, elements) == elements); /* no writable-slot stripping */
    T_ASSERT(tc_sem_const(&c, first) == first);
    T_ASSERT(!plain->contains_const && elements->contains_const);
    T_ASSERT(first->contains_const && !first->elem->contains_const);
    T_ASSERT(!tc_sem_unqual(&c, first)->contains_const);
    tc_sem_ctx_destroy(&c);
    tc_arena_destroy(&a);
}

typedef struct {
    tc_sem_ctx *ctx;
    tc_sem *plain, *elements, *point;
    tc_sem *results[16];
    int valid[16];
} const_jobs;

static void const_worker(void *opaque, int job) {
    const_jobs *jobs = opaque;
    tc_sem *first = NULL;
    int valid = 1;
    for (int n = 0; n < 256; n++) {
        tc_sem *view = tc_sem_const(jobs->ctx, (job + n) % 2 ? jobs->elements : jobs->plain);
        if (!first) first = view;
        if (view != first || view->kind != TCS_ARRAY || !tc_sem_is_const(view) ||
            !view->contains_const || view->elem->contains_const ||
            view->elem != jobs->point || tc_sem_unqual(jobs->ctx, view) != jobs->plain ||
            tc_sem_unqual(jobs->ctx, view)->contains_const)
            valid = 0;
    }
    /* Each job owns its result slot; the pool joins before assertions read it. */
    jobs->results[job] = first;
    jobs->valid[job] = valid;
}

static void const_semantics(void) {
    const_array_order(0);
    const_array_order(1);
    tc_arena a; tc_arena_init(&a, 0);
    tc_sem_ctx c; tc_sem_ctx_init(&c, &a);
    tc_sem *integer = tc_sem_prim(&c, TCS_INT);
    const char *names[] = { "x" }; int lengths[] = { 1 };
    tc_sem *fields[] = { integer };
    tc_sem *point = tc_sem_struct(&c, names, lengths, fields, 1);
    tc_sem *ro_point = tc_sem_const(&c, point);
    T_ASSERT(ro_point != point && tc_sem_is_const(ro_point));
    T_ASSERT(!tc_sem_is_const(point));
    T_ASSERT(tc_sem_unqual(&c, ro_point) == point);
    T_ASSERT(tc_sem_const(&c, ro_point) == ro_point);

    /* Generic qualification erases itself for copied kinds. Explicit source
     * spelling remains a separate checker diagnostic, not an interner rule. */
    for (int k = 0; k < TCS_PRIM_COUNT; k++)
        T_ASSERT(tc_sem_const(&c, tc_sem_prim(&c, (tc_sem_kind)k)) == tc_sem_prim(&c, (tc_sem_kind)k));
    tc_sem *signature = tc_sem_function(&c, &point, 1, ro_point, 0);
    tc_sem *cfn = tc_sem_function(&c, &point, 1, ro_point, 1);
    T_ASSERT(tc_sem_const(&c, signature) == signature);
    T_ASSERT(tc_sem_const(&c, cfn) == cfn);
    const tc_decl *handles[] = { &tc_b_process, &tc_b_channel, &tc_b_sender,
                                &tc_b_receiver, &tc_b_inbox, &tc_b_coroutine };
    for (size_t k = 0; k < sizeof handles / sizeof handles[0]; k++) {
        tc_sem *handle = tc_sem_nominal_g(&c, (void *)handles[k], "handle", 6, &point, 1);
        T_ASSERT(tc_sem_const(&c, handle) == handle);
    }
    tc_type_kind_ast copied[] = { TC_T_ENUM, TC_T_STRENUM, TC_T_OPAQUE };
    tc_type bodies[3] = {0}; tc_decl decls[3] = {0};
    for (int k = 0; k < 3; k++) {
        bodies[k].kind = copied[k];
        decls[k].kind = TC_D_TYPE; decls[k].aliased = &bodies[k];
        tc_sem *value = tc_sem_nominal(&c, &decls[k], "Copied", 6);
        T_ASSERT(tc_sem_const(&c, value) == value);
    }

    tc_sem *optional = tc_sem_nullable(&c, point);
    tc_sem *ro_optional = tc_sem_nullable(&c, ro_point);
    T_ASSERT(tc_sem_const(&c, optional) == ro_optional);
    T_ASSERT(tc_sem_const(&c, ro_optional) == ro_optional);
    tc_sem *parts[] = { integer, point, optional };
    tc_sem *ro_parts[] = { integer, ro_point, ro_optional };
    tc_sem *tuple = tc_sem_tuple(&c, parts, 3);
    T_ASSERT(tc_sem_const(&c, tuple) == tc_sem_tuple(&c, ro_parts, 3));
    T_ASSERT(tc_sem_const(&c, tc_sem_tuple(&c, &integer, 1)) == tc_sem_tuple(&c, &integer, 1));

    /* Outer const restricts access, never the nominal's generic contract. */
    tc_type box_body = { .kind = TC_T_CLASS };
    tc_decl box_decl = { .kind = TC_D_TYPE, .aliased = &box_body };
    tc_sem *box = tc_sem_nominal_g(&c, &box_decl, "Box", 3, &point, 1);
    tc_sem *box_of_ro = tc_sem_nominal_g(&c, &box_decl, "Box", 3, &ro_point, 1);
    tc_sem *ro_box = tc_sem_const(&c, box);
    T_ASSERT(ro_box->members[0] == point);
    T_ASSERT(tc_sem_const(&c, box_of_ro)->members[0] == ro_point);
    T_ASSERT(ro_box != tc_sem_const(&c, box_of_ro));
    T_ASSERT(tc_sem_unqual(&c, ro_box) == box);

    /* Deep array normalization stops at stored fields, nominal arguments and callable contracts. */
    tc_sem *plain_array = tc_sem_array(&c, point);
    tc_sem *element_array = tc_sem_array(&c, ro_point);
    tc_sem *matrix = tc_sem_array(&c, plain_array);
    tc_sem *ro_matrix = tc_sem_const(&c, matrix);
    T_ASSERT(ro_matrix == tc_sem_const(&c, tc_sem_array(&c, element_array)));
    T_ASSERT(ro_matrix == tc_sem_const(&c, tc_sem_array(&c, tc_sem_const(&c, plain_array))));
    T_ASSERT(tc_sem_unqual(&c, ro_matrix) == matrix);
    T_ASSERT(tc_sem_unqual(&c, tc_sem_array(&c, element_array)) == tc_sem_array(&c, element_array));
    tc_sem *field_plain = tc_sem_struct(&c, names, lengths, &point, 1);
    tc_sem *field_ro = tc_sem_struct(&c, names, lengths, &ro_point, 1);
    T_ASSERT(tc_sem_const(&c, tc_sem_array(&c, field_plain)) != tc_sem_const(&c, tc_sem_array(&c, field_ro)));
    T_ASSERT(tc_sem_const(&c, field_ro)->members[0] == ro_point);
    T_ASSERT(tc_sem_const(&c, field_plain)->members[0] == point);
    T_ASSERT(tc_sem_const(&c, tc_sem_array(&c, box)) != tc_sem_const(&c, tc_sem_array(&c, box_of_ro)));
    tc_sem *other_contract = tc_sem_function(&c, &ro_point, 1, point, 0);
    T_ASSERT(tc_sem_const(&c, tc_sem_array(&c, signature))->elem == signature);
    T_ASSERT(tc_sem_const(&c, tc_sem_array(&c, signature)) != tc_sem_const(&c, tc_sem_array(&c, other_contract)));

    tc_sem *param = tc_sem_named(&c, "T", 1);
    tc_sem *ro_param = tc_sem_const(&c, param);
    T_ASSERT(ro_param != param && tc_sem_const(&c, tc_sem_named(&c, "T", 1)) == ro_param);
    tc_sem *other_param = tc_sem_named(&c, "U", 1);
    T_ASSERT(ro_param != tc_sem_const(&c, other_param));
    T_ASSERT(tc_sem_unqual(&c, ro_param) == param);
    T_ASSERT(tc_sem_unqual(&c, tc_sem_const(&c, other_param)) == other_param);

    /* Grow the shared table, then enter an existing readonly node from an uncached equivalent view. */
    tc_sem *growth_element = tc_sem_tuple(&c, &point, 1);
    tc_sem *growth_array = tc_sem_array(&c, growth_element);
    tc_sem *growth_view = tc_sem_const(&c, growth_array);
    size_t old_buckets = c.nbuckets;
    char generic_names[300][24];
    for (int k = 0; k < 300; k++) {
        int len = snprintf(generic_names[k], sizeof generic_names[k], "Growth%d", k);
        tc_sem *named = tc_sem_named(&c, generic_names[k], len);
        T_ASSERT(tc_sem_const(&c, named) != ro_param);
    }
    T_ASSERT(c.nbuckets > old_buckets);
    T_ASSERT(tc_sem_const(&c, tc_sem_array(&c, tc_sem_const(&c, growth_element))) == growth_view);
    T_ASSERT(tc_sem_unqual(&c, growth_view) == growth_array);
    tc_gbind bind = { "T", 1, point };
    T_ASSERT(tc_subst(&c, ro_param, &bind, 1) == ro_point);
    bind.type = ro_point;
    T_ASSERT(tc_subst(&c, ro_param, &bind, 1) == ro_point);
    bind.type = integer;
    T_ASSERT(tc_subst(&c, ro_param, &bind, 1) == integer);
    tc_gbind inferred = { "T", 1, NULL };
    tc_unify(param, ro_point, &inferred, 1);
    T_ASSERT(inferred.type == ro_point); /* inference must not discard an actual restriction */

    bind.type = point;
    tc_sem *generic_array = tc_sem_const(&c, tc_sem_array(&c, param));
    T_ASSERT(tc_subst(&c, generic_array, &bind, 1) == tc_sem_const(&c, tc_sem_array(&c, point)));
    tc_sem *generic_box = tc_sem_const(&c, tc_sem_nominal_g(&c, &box_decl, "Box", 3, &param, 1));
    T_ASSERT(tc_subst(&c, generic_box, &bind, 1) == ro_box);
    tc_sem *generic_struct = tc_sem_const(&c, tc_sem_struct(&c, names, lengths, &param, 1));
    T_ASSERT(tc_subst(&c, generic_struct, &bind, 1) == tc_sem_const(&c, tc_sem_struct(&c, names, lengths, &point, 1)));
    tc_sem *generic_fn = tc_sem_function(&c, &ro_param, 1, ro_param, 0);
    T_ASSERT(tc_subst(&c, generic_fn, &bind, 1) == tc_sem_function(&c, &ro_point, 1, ro_point, 0));
    tc_type variant_body = { .kind = TC_T_VARIANT };
    tc_decl variant_decl = { .kind = TC_D_TYPE, .aliased = &variant_body };
    tc_sem *ctor = tc_sem_const(&c, tc_sem_vctor(&c, &variant_decl, "Option", 6, &param, 1, "Some", 4));
    tc_sem *concrete_ctor = tc_sem_const(&c, tc_sem_vctor(&c, &variant_decl, "Option", 6, &point, 1, "Some", 4));
    T_ASSERT(tc_subst(&c, ctor, &bind, 1) == concrete_ctor);
    T_ASSERT(tc_subst(&c, ctor, NULL, 0) == ctor);

    /* Composite substitution must retain restrictions and constructor identity. */
    tc_sem *union_parts[] = { ro_param, integer };
    tc_sem *union_expected[] = { ro_point, integer };
    tc_sem *generic_union = tc_sem_union(&c, union_parts, 2);
    T_ASSERT(tc_subst(&c, generic_union, &bind, 1) == tc_sem_union(&c, union_expected, 2));
    T_ASSERT(tc_subst(&c, generic_union, NULL, 0) == generic_union);
    tc_type iface_body = { .kind = TC_T_INTERFACE };
    tc_decl iface_decl = { .kind = TC_D_TYPE, .aliased = &iface_body };
    tc_sem *iface = tc_sem_nominal(&c, &iface_decl, "I", 1);
    tc_sem *join_parts[] = { param, iface };
    tc_sem *join_expected[] = { point, iface };
    tc_sem *generic_join = tc_sem_const(&c, tc_sem_join(&c, join_parts, 2));
    T_ASSERT(tc_subst(&c, generic_join, &bind, 1) == tc_sem_const(&c, tc_sem_join(&c, join_expected, 2)));
    tc_type join_body = { .kind = TC_T_JOIN };
    tc_decl join_decl = { .kind = TC_D_TYPE, .aliased = &join_body };
    tc_sem *named_join = tc_sem_const(&c, tc_sem_join_named(&c, &join_decl, "Joined", 6, join_parts, 2));
    tc_sem *named_expected = tc_sem_const(&c, tc_sem_join_named(&c, &join_decl, "Joined", 6, join_expected, 2));
    T_ASSERT(tc_subst(&c, named_join, &bind, 1) == named_expected);
    tc_sem *tag_parts[] = { ctor, integer };
    tc_sem *tag_expected[] = { concrete_ctor, integer };
    T_ASSERT(tc_subst(&c, tc_sem_union(&c, tag_parts, 2), &bind, 1) == tc_sem_union(&c, tag_expected, 2));

    /* Presence follows stored contracts, including children opaque to array normalization. */
    T_ASSERT(!integer->contains_const && !point->contains_const);
    T_ASSERT(ro_point->contains_const && !tc_sem_unqual(&c, ro_point)->contains_const);
    T_ASSERT(!optional->contains_const && ro_optional->contains_const);
    T_ASSERT(!tuple->contains_const && tc_sem_const(&c, tuple)->contains_const);
    T_ASSERT(!box->contains_const && box_of_ro->contains_const);
    T_ASSERT(ro_box->contains_const && !tc_sem_unqual(&c, ro_box)->contains_const);
    T_ASSERT(tc_sem_unqual(&c, tc_sem_const(&c, box_of_ro))->contains_const);
    T_ASSERT(signature->contains_const && cfn->contains_const && other_contract->contains_const);
    T_ASSERT(!tc_sem_function(&c, &point, 1, point, 0)->contains_const);
    T_ASSERT(!field_plain->contains_const && field_ro->contains_const);
    tc_sem *opaque_children[] = { field_ro, box_of_ro, signature, other_contract };
    for (size_t k = 0; k < sizeof opaque_children / sizeof opaque_children[0]; k++) {
        tc_sem *view = tc_sem_const(&c, tc_sem_array(&c, opaque_children[k]));
        T_ASSERT(view->contains_const && view->elem->contains_const);
        T_ASSERT(tc_sem_unqual(&c, view)->contains_const);
    }
    T_ASSERT(!param->contains_const && ro_param->contains_const);
    T_ASSERT(!tc_sem_unqual(&c, ro_param)->contains_const);
    T_ASSERT(generic_union->contains_const && generic_join->contains_const && named_join->contains_const);
    T_ASSERT(!tc_sem_join(&c, join_parts, 2)->contains_const);
    tc_sem *plain_generic_fn = tc_sem_function(&c, &param, 1, param, 0);
    T_ASSERT(!plain_generic_fn->contains_const);
    bind.type = ro_point;
    T_ASSERT(tc_subst(&c, plain_generic_fn, &bind, 1)->contains_const);
    T_ASSERT(!plain_generic_fn->contains_const && !param->contains_const);
    bind.type = integer;
    T_ASSERT(!tc_subst(&c, generic_fn, &bind, 1)->contains_const);
    T_ASSERT(generic_fn->contains_const && ro_param->contains_const);
    T_ASSERT(tc_subst(&c, ctor, &bind, 1)->contains_const);
    tc_sem *handle_contract = tc_sem_nominal_g(&c, (void *)&tc_b_channel, "channel", 7, &ro_point, 1);
    T_ASSERT(handle_contract->contains_const && tc_sem_const(&c, handle_contract) == handle_contract);

    /* A new shape makes the first readonly-array cache publication concurrent. */
    tc_sem *pair_fields[] = { integer, point };
    const char *pair_names[] = { "id", "point" }; int pair_lengths[] = { 2, 5 };
    tc_sem *pair = tc_sem_struct(&c, pair_names, pair_lengths, pair_fields, 2);
    const_jobs jobs = { .ctx = &c, .point = pair };
    jobs.plain = tc_sem_array(&c, pair);
    jobs.elements = tc_sem_array(&c, tc_sem_const(&c, pair));
    tc_pool_parallel_for(8, 16, const_worker, &jobs);
    for (int k = 0; k < 16; k++) {
        T_ASSERT(jobs.valid[k]);
        T_ASSERT(jobs.results[k] == jobs.results[0]);
    }
    tc_sem_ctx_destroy(&c);
    tc_arena_destroy(&a);
}

typedef struct {
    tc_sem_ctx *ctx;
    tc_sem *param, *claim, *boolean;
    tc_sem *results[16];
    int valid[16];
} contract_jobs;

static void contract_worker(void *opaque, int job) {
    contract_jobs *jobs = opaque;
    tc_sem *params[] = { jobs->param, jobs->param };
    uint8_t permissions[] = { 0, 1 };
    tc_sem *first = NULL;
    int valid = 1;
    for (int k = 0; k < 128; k++) {
        tc_sem *fn = tc_sem_function_contract(jobs->ctx, params, 2, jobs->boolean,
                                              0, permissions, 1, jobs->claim);
        if (!first) first = fn;
        if (fn != first || tc_sem_param_mut(fn, 0) || !tc_sem_param_mut(fn, 1) ||
            tc_sem_guard_param(fn) != 1 || tc_sem_guard_type(fn) != jobs->claim ||
            !fn->contains_const || !fn->contains_function)
            valid = 0;
    }
    jobs->results[job] = first;
    jobs->valid[job] = valid;
}

static void function_contract_semantics(void) {
    tc_arena a; tc_arena_init(&a, 0);
    tc_sem_ctx c; tc_sem_ctx_init(&c, &a);
    tc_sem *integer = tc_sem_prim(&c, TCS_INT);
    tc_sem *boolean = tc_sem_prim(&c, TCS_BOOL);
    const char *names[] = { "x" }; int lengths[] = { 1 };
    tc_sem *point = tc_sem_struct(&c, names, lengths, &integer, 1);
    tc_sem *optional = tc_sem_nullable(&c, point);
    tc_sem *params[] = { optional, optional };
    uint8_t zero[] = { 0, 0 }, first[] = { 1, 0 }, second[] = { 0, 1 };

    for (int cfn = 0; cfn < 2; cfn++) {
        tc_sem *plain = tc_sem_function(&c, params, 2, boolean, cfn);
        T_ASSERT(plain == tc_sem_function_contract(&c, params, 2, boolean, cfn, NULL, -1, NULL));
        T_ASSERT(plain == tc_sem_function_contract(&c, params, 2, boolean, cfn, zero, -1, NULL));
        T_ASSERT(!tc_sem_param_mut(plain, 0) && !tc_sem_param_mut(plain, 1));
        T_ASSERT(tc_sem_guard_param(plain) == -1 && tc_sem_guard_type(plain) == NULL);
        tc_sem *mut_first = tc_sem_function_contract(&c, params, 2, boolean, cfn, first, -1, NULL);
        tc_sem *mut_second = tc_sem_function_contract(&c, params, 2, boolean, cfn, second, -1, NULL);
        T_ASSERT(mut_first != plain && mut_second != plain && mut_first != mut_second);
        T_ASSERT(tc_sem_param_mut(mut_first, 0) && !tc_sem_param_mut(mut_first, 1));
        uint8_t owned[] = { 1, 0 };
        T_ASSERT(tc_sem_function_contract(&c, params, 2, boolean, cfn, owned, -1, NULL) == mut_first);
        owned[0] = 0; owned[1] = 1;
        T_ASSERT(tc_sem_param_mut(mut_first, 0) && !tc_sem_param_mut(mut_first, 1));

        tc_sem *guard = tc_sem_function_contract(&c, params, 2, boolean, cfn, first, 0, point);
        tc_sem *other_position = tc_sem_function_contract(&c, params, 2, boolean, cfn, first, 1, point);
        tc_sem *other_claim = tc_sem_function_contract(&c, params, 2, boolean, cfn, first, 0, optional);
        T_ASSERT(guard != mut_first && guard != other_position && guard != other_claim);
        T_ASSERT(guard == tc_sem_function_contract(&c, params, 2, boolean, cfn, first, 0, point));
        T_ASSERT(guard->elem == boolean && tc_sem_guard_param(guard) == 0);
        T_ASSERT(tc_sem_guard_type(guard) == point);
        T_ASSERT(guard != tc_sem_function_contract(&c, params, 2, boolean, !cfn, first, 0, point));
        T_ASSERT(tc_sem_const(&c, guard) == guard && tc_sem_unqual(&c, guard) == guard);
        T_ASSERT(tc_sem_const(&c, tc_sem_array(&c, guard))->elem == guard);
        T_ASSERT(tc_sem_function_rebuild(&c, guard, params, boolean, cfn) == guard);
        tc_sem *changed_params[] = { point, optional };
        T_ASSERT(tc_sem_function_rebuild(&c, guard, changed_params, boolean, !cfn) ==
                 tc_sem_function_contract(&c, changed_params, 2, boolean, !cfn, first, 0, point));
        T_ASSERT(tc_sem_function_rebuild(&c, mut_first, params, integer, cfn) ==
                 tc_sem_function_contract(&c, params, 2, integer, cfn, first, -1, NULL));

        tc_sem *generic = tc_sem_named(&c, "T", 1);
        uint8_t outward[] = { 2, 3 };
        tc_sem *inputs[] = { generic, point };
        tc_sem *projection = tc_sem_function_effects(&c, inputs, 2, point, cfn, outward, -1, NULL, 1);
        tc_gbind scalar = { "T", 1, integer };
        tc_sem *inst = tc_subst(&c, projection, &scalar, 1);
        T_ASSERT(tc_sem_returns_new(inst) && tc_sem_param_flow(projection, 0));
        T_ASSERT(!tc_sem_param_flow(inst, 0) && tc_sem_param_flow(inst, 1) && tc_sem_param_mut(inst, 1));
        T_ASSERT(tc_sem_function_contract(&c, &integer, 1, integer, cfn, outward, -1, NULL) ==
                 tc_sem_function(&c, &integer, 1, integer, cfn));
        tc_sem *generic_params[] = { tc_sem_nullable(&c, generic), optional };
        tc_sem *generic_guard = tc_sem_function_contract(&c, generic_params, 2, boolean, cfn,
                                                        first, 0, tc_sem_const(&c, generic));
        tc_gbind bind = { "T", 1, point };
        tc_sem *expected = tc_sem_function_contract(&c, params, 2, boolean, cfn,
                                                   first, 0, tc_sem_const(&c, point));
        T_ASSERT(generic_guard->contains_const && expected->contains_const);
        T_ASSERT(tc_subst(&c, generic_guard, &bind, 1) == expected);
        T_ASSERT(tc_subst(&c, generic_guard, NULL, 0) == generic_guard);
        tc_sem *generic_result = tc_sem_function_contract(&c, params, 2, generic, cfn, second, -1, NULL);
        T_ASSERT(tc_subst(&c, generic_result, &bind, 1) ==
                 tc_sem_function_contract(&c, params, 2, point, cfn, second, -1, NULL));
        tc_sem *claim_only = tc_sem_function_contract(&c, params, 2, boolean, cfn, zero, 0, generic);
        T_ASSERT(tc_subst(&c, claim_only, &bind, 1) ==
                 tc_sem_function_contract(&c, params, 2, boolean, cfn, NULL, 0, point));
        tc_sem *returns_point = tc_sem_function_contract(&c, params, 2, point, cfn, first, -1, NULL);
        tc_sem *returns_optional = tc_sem_function_contract(&c, params, 2, optional, cfn, first, -1, NULL);
        T_ASSERT(tc_sem_common(&c, returns_point, returns_optional) == returns_optional);
        T_ASSERT(tc_sem_common(&c, returns_optional, returns_point) == returns_optional);
    }

    /* Dynamic permissions retain indices on both sides of machine-word boundaries. */
    tc_sem *many_params[65]; uint8_t many_permissions[65] = {0};
    for (int k = 0; k < 65; k++) many_params[k] = optional;
    many_permissions[31] = many_permissions[32] = many_permissions[63] = many_permissions[64] = 1;
    tc_sem *many = tc_sem_function_contract(&c, many_params, 65, boolean, 0, many_permissions, 64, point);
    for (int k = 0; k < 65; k++)
        T_ASSERT(tc_sem_param_mut(many, k) == (k == 31 || k == 32 || k == 63 || k == 64));
    T_ASSERT(tc_sem_guard_param(many) == 64 && tc_sem_guard_type(many) == point);
    many_permissions[64] = 0;
    T_ASSERT(many != tc_sem_function_contract(&c, many_params, 65, boolean, 0, many_permissions, 64, point));
    T_ASSERT(tc_sem_param_mut(many, 64));
    many_permissions[64] = 1;

    size_t old_buckets = c.nbuckets;
    char generic_names[300][24];
    for (int k = 0; k < 300; k++) {
        int len = snprintf(generic_names[k], sizeof generic_names[k], "Contract%d", k);
        tc_sem *claim = tc_sem_named(&c, generic_names[k], len);
        tc_sem_function_contract(&c, params, 2, boolean, 0, second, 1, claim);
    }
    T_ASSERT(c.nbuckets > old_buckets);
    T_ASSERT(many == tc_sem_function_contract(&c, many_params, 65, boolean, 0, many_permissions, 64, point));
    T_ASSERT(point == tc_sem_struct(&c, names, lengths, &integer, 1));

    contract_jobs jobs = { .ctx = &c, .param = optional,
                           .claim = tc_sem_const(&c, point), .boolean = boolean };
    tc_pool_parallel_for(8, 16, contract_worker, &jobs);
    for (int k = 0; k < 16; k++) {
        T_ASSERT(jobs.valid[k]);
        T_ASSERT(jobs.results[k] == jobs.results[0]);
    }
    tc_sem_ctx_destroy(&c);
    tc_arena_destroy(&a);
}

static void function_contract_lowering(void) {
    tc_arena a; tc_arena_init(&a, 0);
    tc_sem_ctx c; tc_sem_ctx_init(&c, &a);
    const char *source =
        "type Point = struct { x: int }\n"
        "type G = fn(mut value: Point?) -> value is Point\n"
        "type Renamed = fn(mut other: Point?) -> other is Point\n"
        "type C = cfn(mut value: Point?) -> value is Point\n"
        "type Bad = fn(value: Point?) -> missing is Point\n"
        "type Duplicate = fn(value: Point?, value: Point?) -> value is Point\n"
        "type Node = struct { next: Node?, check: fn(n: Node?) -> n is Node }\n"
        "type Resume = coro(mut value: Point?) -> value is Point\n";
    tc_parser p; tc_parser_init(&p, &a, "<contracts>", source, strlen(source));
    tc_module *m = tc_parse_module(&p);
    T_ASSERT_EQ_I(p.errors, 0);
    T_ASSERT_EQ_I(m->ndecls, 8);
    tc_scope_prefer_src(NULL, NULL);
    tc_scope *scope = tc_resolve_module(&a, m);
    tc_sem *g = tc_lower_type_scoped(&c, scope, m->decls[1]->aliased);
    tc_sem *renamed = tc_lower_type_scoped(&c, scope, m->decls[2]->aliased);
    tc_sem *co = tc_lower_type_scoped(&c, scope, m->decls[3]->aliased);
    T_ASSERT_EQ_I(g->kind, TCS_FUNCTION);
    T_ASSERT(g == renamed && g != co);
    T_ASSERT_EQ_I(tc_sem_guard_param(g), 0);
    T_ASSERT(tc_sem_param_mut(g, 0));
    T_ASSERT(g->elem == tc_sem_prim(&c, TCS_BOOL));
    tc_type point_ref = { .kind = TC_T_NAME, .name = "Point", .namelen = 5 };
    T_ASSERT(tc_sem_guard_type(g) == tc_lower_type_scoped(&c, scope, &point_ref));
    T_ASSERT_EQ_I(co->flag, 1);
    T_ASSERT(tc_sem_guard_type(co) == tc_sem_guard_type(g));
    T_ASSERT(tc_sem_param_mut(co, 0));
    T_ASSERT_EQ_I(tc_lower_type_scoped(&c, scope, m->decls[4]->aliased)->kind, TCS_ERROR);
    T_ASSERT_EQ_I(tc_lower_type_scoped(&c, scope, m->decls[5]->aliased)->kind, TCS_ERROR);
    tc_type *g_ast = m->decls[1]->aliased;
    T_ASSERT(tc_lower_function_scoped(&c, scope, g_ast->fn_params, g->members, g->nmembers,
                                      g_ast->ret, g->elem, 0) == g);
    tc_type broken = *g_ast->ret; broken.of = NULL;
    T_ASSERT_EQ_I(tc_lower_function_scoped(&c, scope, g_ast->fn_params, g->members, g->nmembers,
                                           &broken, g->elem, 0)->kind, TCS_ERROR);
    T_ASSERT_EQ_I(tc_lower_function_scoped(&c, scope, NULL, g->members, g->nmembers,
                                           g_ast->ret, g->elem, 0)->kind, TCS_ERROR);
    tc_sem *resume = tc_lower_type_scoped(&c, scope, m->decls[7]->aliased);
    T_ASSERT_EQ_I(resume->kind, TCS_NOMINAL);
    T_ASSERT_EQ_I(resume->nmembers, 1);
    if (resume->nmembers == 1) T_ASSERT(resume->members[0] == g);

    tc_type node_ref = { .kind = TC_T_NAME, .name = "Node", .namelen = 4 };
    tc_sem *node = tc_lower_type_scoped(&c, scope, &node_ref);
    T_ASSERT_EQ_I(node->kind, TCS_STRUCT);
    T_ASSERT_EQ_I(node->nmembers, 2);
    if (node->kind == TCS_STRUCT && node->nmembers == 2) {
        tc_sem *next = node->members[0], *check = node->members[1];
        T_ASSERT_EQ_I(next->kind, TCS_NULLABLE);
        T_ASSERT_EQ_I(check->kind, TCS_FUNCTION);
        if (next->kind == TCS_NULLABLE && check->kind == TCS_FUNCTION) {
            T_ASSERT_EQ_I(next->elem->kind, TCS_NOMINAL);
            T_ASSERT(next->elem->decl == m->decls[6]);
            T_ASSERT(tc_sem_guard_type(check) == next->elem);
            T_ASSERT_EQ_I(check->nmembers, 1);
            if (check->nmembers == 1) T_ASSERT(check->members[0] == next);
        }
    }

    char long_source[4096];
    size_t used = (size_t)snprintf(long_source, sizeof long_source, "type Long = fn(");
    for (int i = 0; i < 65; i++)
        used += (size_t)snprintf(long_source + used, sizeof long_source - used,
            "%s%sp%d: %s", i ? ", " : "", i == 32 || i == 64 ? "mut " : "", i,
            i == 64 ? "Point?" : "int");
    used += (size_t)snprintf(long_source + used, sizeof long_source - used, ") -> p64 is Point\n");
    T_ASSERT(used < sizeof long_source);
    tc_parser_init(&p, &a, "<long-contract>", long_source, strlen(long_source));
    tc_module *lm = tc_parse_module(&p);
    T_ASSERT_EQ_I(p.errors, 0);
    tc_sem *lf = tc_lower_type_scoped(&c, scope, lm->decls[0]->aliased);
    T_ASSERT_EQ_I(lf->kind, TCS_FUNCTION);
    T_ASSERT_EQ_I(lf->nmembers, 65);
    T_ASSERT_EQ_I(tc_sem_guard_param(lf), 64);
    T_ASSERT(tc_sem_guard_type(lf) == tc_sem_guard_type(g));
    for (int i = 0; i < 65; i++) T_ASSERT_EQ_I(tc_sem_param_mut(lf, i), i == 32 || i == 64);
    tc_scope_prefer_src(NULL, NULL);
    tc_sem_ctx_destroy(&c);
    tc_arena_destroy(&a);
}

static void function_presence(void) {
    tc_arena arena; tc_arena_init(&arena, 0);
    tc_sem_ctx sem; tc_sem_ctx_init(&sem, &arena);
    T_ASSERT_EQ_I(offsetof(tc_sem, contains_function), offsetof(tc_sem, contains_contract) + 1);
    T_ASSERT(offsetof(tc_sem, contains_function) + sizeof(uint8_t) <= offsetof(tc_sem, elem));
    tc_sem *integer = tc_sem_prim(&sem, TCS_INT), *boolean = tc_sem_prim(&sem, TCS_BOOL);
    tc_sem *named = tc_sem_named(&sem, "T", 1);
    for (int k = 0; k < TCS_PRIM_COUNT; k++) T_ASSERT(!tc_sem_prim(&sem, (tc_sem_kind)k)->contains_function);
    T_ASSERT(!named->contains_function && !tc_sem_const(&sem, named)->contains_function);
    tc_sem *fn = tc_sem_function(&sem, &integer, 1, integer, 0);
    tc_sem *cfn = tc_sem_function(&sem, &integer, 1, integer, 1);
    T_ASSERT(fn->contains_function && !fn->contains_contract);
    T_ASSERT(cfn->contains_function && !cfn->contains_contract);
    T_ASSERT(tc_sem_function_rebuild(&sem, fn, &fn, cfn, 1)->contains_function);
    const char *fields[] = { "value" }; int lengths[] = { 5 };
    tc_decl declaration = { .kind = TC_D_TYPE, .name = "Box", .namelen = 3 };
    for (int callable = 0; callable < 2; callable++) {
        tc_sem *child = callable ? fn : integer;
        tc_sem *parts[] = { child, boolean };
        tc_sem *wrappers[] = {
            tc_sem_array(&sem, child), tc_sem_nullable(&sem, child),
            tc_sem_tuple(&sem, parts, 2), tc_sem_union(&sem, parts, 2),
            tc_sem_join(&sem, parts, 2), tc_sem_struct(&sem, fields, lengths, &child, 1),
            tc_sem_nominal_g(&sem, &declaration, "Box", 3, &child, 1),
            tc_sem_vctor(&sem, &declaration, "Box", 3, &child, 1, "Value", 5)
        };
        for (size_t i = 0; i < sizeof wrappers / sizeof *wrappers; i++) {
            T_ASSERT_EQ_I(wrappers[i]->contains_function, callable);
            tc_sem *view = tc_sem_const(&sem, wrappers[i]);
            T_ASSERT_EQ_I(view->contains_function, callable);
            T_ASSERT_EQ_I(tc_sem_unqual(&sem, view)->contains_function, callable);
        }
    }
    tc_sem *generic = tc_sem_array(&sem, named);
    tc_gbind binding = { "T", 1, fn };
    T_ASSERT(!generic->contains_function);
    T_ASSERT(tc_subst(&sem, generic, &binding, 1) == tc_sem_array(&sem, fn));
    T_ASSERT(tc_subst(&sem, generic, &binding, 1)->contains_function);
    binding.type = integer;
    T_ASSERT(!tc_subst(&sem, generic, &binding, 1)->contains_function);
    tc_sem *guard = tc_sem_function_contract(&sem, &named, 1, boolean, 0, NULL, 0, named);
    binding.type = fn;
    tc_sem *bound_guard = tc_subst(&sem, guard, &binding, 1);
    T_ASSERT(bound_guard->contains_function && tc_sem_guard_type(bound_guard) == fn);
    T_ASSERT(tc_sem_guard_type(bound_guard)->contains_function);
    tc_sem *plain_dag = integer, *callable_dag = fn;
    for (int depth = 0; depth < 24; depth++) {
        tc_sem *plain_pair[] = { plain_dag, plain_dag };
        tc_sem *callable_pair[] = { callable_dag, callable_dag };
        plain_dag = tc_sem_tuple(&sem, plain_pair, 2);
        callable_dag = tc_sem_tuple(&sem, callable_pair, 2);
        T_ASSERT(!plain_dag->contains_function && callable_dag->contains_function);
        T_ASSERT(tc_sem_tuple(&sem, callable_pair, 2) == callable_dag);
    }
    tc_sem_ctx_destroy(&sem);
    tc_arena_destroy(&arena);
}

void suite_sem(void) {
    tc_arena a; tc_arena_init(&a, 0);
    tc_sem_ctx c; tc_sem_ctx_init(&c, &a);

    /* primitives are interned singletons */
    T_ASSERT(tc_sem_prim(&c, TCS_INT) == tc_sem_prim(&c, TCS_INT));
    T_ASSERT(tc_sem_prim(&c, TCS_INT) != tc_sem_prim(&c, TCS_UINT));

    /* composites: same shape ⇔ same pointer */
    tc_sem *i = tc_sem_prim(&c, TCS_INT);
    T_ASSERT(tc_sem_array(&c, i) == tc_sem_array(&c, i));
    T_ASSERT(tc_sem_array(&c, i) != tc_sem_array(&c, tc_sem_prim(&c, TCS_F64)));

    /* nullable flattens: (T?)? == T? — and null-of-array != array */
    tc_sem *ni = tc_sem_nullable(&c, i);
    T_ASSERT(tc_sem_nullable(&c, ni) == ni);
    T_ASSERT(tc_sem_nullable(&c, tc_sem_array(&c, i)) != tc_sem_array(&c, i));

    /* function types intern by full signature incl. the cfn flag */
    tc_sem *ps[2] = { i, tc_sem_prim(&c, TCS_BOOL) };
    tc_sem *f1 = tc_sem_function(&c, ps, 2, i, 0);
    tc_sem *f2 = tc_sem_function(&c, ps, 2, i, 0);
    tc_sem *f3 = tc_sem_function(&c, ps, 2, i, 1);   /* cfn */
    T_ASSERT(f1 == f2);
    T_ASSERT(f1 != f3);

    /* nominals intern by DECL identity, not by name */
    int d1, d2;                                     /* two distinct fake decl addresses */
    T_ASSERT(tc_sem_nominal(&c, &d1, "C", 1) == tc_sem_nominal(&c, &d1, "C", 1));
    T_ASSERT(tc_sem_nominal(&c, &d1, "C", 1) != tc_sem_nominal(&c, &d2, "C", 1));

    /* structs intern by field names + types */
    const char *fn[2] = { "x", "y" }; int fl[2] = { 1, 1 };
    tc_sem *ft[2] = { i, i };
    T_ASSERT(tc_sem_struct(&c, fn, fl, ft, 2) == tc_sem_struct(&c, fn, fl, ft, 2));
    const char *fn2[2] = { "x", "z" };
    T_ASSERT(tc_sem_struct(&c, fn, fl, ft, 2) != tc_sem_struct(&c, fn2, fl, ft, 2));

    tc_sem_ctx_destroy(&c);
    tc_arena_destroy(&a);
    const_semantics();
    function_contract_semantics();
    function_contract_lowering();
    function_presence();
}
