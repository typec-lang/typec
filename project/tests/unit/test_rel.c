/* Unit: assignability EXPLANATION chains (tc_sem_explain).
 *
 * `tc_sem_assignable` stays a pure yes/no; the chain is built only when a diagnostic is
 * being reported. These assert that the chain names the position that actually failed
 * rather than only the outermost pair — a deep structural mismatch used to collapse into
 * one flat sentence. */
#include <string.h>

#include "tc_arena.h"
#include "tc_ast.h"
#include "tc_lower.h"
#include "tc_rel.h"
#include "tc_resolve.h"
#include "tc_sem.h"
#include "tc_unit.h"

static tc_sem *mk_struct(tc_sem_ctx *c, const char *n1, tc_sem *t1, const char *n2, tc_sem *t2) {
    const char *fn[2]; int fl[2]; tc_sem *m[2];
    fn[0] = n1; fl[0] = (int)strlen(n1); m[0] = t1;
    fn[1] = n2; fl[1] = (int)strlen(n2); m[1] = t2;
    return tc_sem_struct(c, fn, fl, m, 2);
}

typedef struct {
    const tc_decl *source, *target;
    int calls, allow;
} nominal_test_proof;

static int test_nominal_fit(void *user, tc_sem *from, tc_sem *to) {
    nominal_test_proof *proof = user;
    proof->calls++;
    T_ASSERT(from->kind == TCS_NOMINAL && to->kind == TCS_NOMINAL);
    T_ASSERT(!tc_sem_is_const(from) || tc_sem_is_const(to));
    return proof->allow && from->decl == proof->source && to->decl == proof->target;
}

typedef struct {
    tc_sem *from, *to;
    tc_relation_proof_kind kind;
    int calls, allow;
} symbolic_test_proof;

static int test_symbolic_fit(void *user, tc_sem *from, tc_sem *to, tc_relation_proof_kind kind) {
    symbolic_test_proof *proof = user;
    proof->calls++;
    T_ASSERT(from == proof->from);
    T_ASSERT(to == proof->to);
    T_ASSERT_EQ_I(kind, proof->kind);
    return proof->allow;
}

static tc_sem *terminal_function(tc_sem_ctx *c, tc_sem *param, tc_sem *result, int coroutine) {
    return tc_sem_function(c, &param, 1, result, coroutine);
}

static int terminal_nominal_fit(void *user, tc_sem *from, tc_sem *to) {
    symbolic_test_proof *proof = user;
    proof->calls++;
    T_ASSERT(from == proof->from);
    T_ASSERT(to == proof->to);
    return proof->allow;
}

static void terminal_contract_relations(void) {
    tc_arena arena; tc_arena_init(&arena, 0);
    tc_sem_ctx sem; tc_sem_ctx_init(&sem, &arena);
    tc_sem_ctx *c = &sem;
    tc_sem *integer = tc_sem_prim(c, TCS_INT), *boolean = tc_sem_prim(c, TCS_BOOL);
    tc_sem *string = tc_sem_prim(c, TCS_STRING), *array = tc_sem_array(c, integer);
    tc_sem *u = tc_sem_named(c, "TerminalU", 9), *v = tc_sem_named(c, "TerminalV", 9);
    /* A deferred call check cannot choose a common result on behalf of every instantiation. */
    tc_sem *unknown_pairs[][2] = {
        {u, v}, {u, integer}, {tc_sem_array(c, u), tc_sem_array(c, v)},
        {tc_sem_nullable(c, u), tc_sem_nullable(c, v)},
        {terminal_function(c, integer, u, 0), terminal_function(c, integer, v, 0)}
    };
    for (size_t i = 0; i < sizeof unknown_pairs / sizeof unknown_pairs[0]; i++) {
        tc_sem *left = unknown_pairs[i][0], *right = unknown_pairs[i][1];
        T_ASSERT(tc_sem_common(c, left, right)->kind == TCS_ERROR);
        T_ASSERT(tc_sem_common(c, right, left)->kind == TCS_ERROR);
        T_ASSERT(tc_sem_common(c, left, left) == left);
        T_ASSERT(tc_sem_common(c, right, right) == right);
    }
    symbolic_test_proof expected = {0};
    tc_relation_proof proof = { .symbolic = test_symbolic_fit, .user = &expected };
    for (int coroutine = 0; coroutine < 2; coroutine++) {
        tc_sem *fu = terminal_function(c, u, integer, coroutine);
        tc_sem *fv = terminal_function(c, v, integer, coroutine);
        T_ASSERT(tc_sem_assignable(c, fu, fv));
        T_ASSERT(!tc_sem_prove(c, fu, fv, TC_REL_CONVERSION_FREE, NULL));
        for (int allow = 0; allow < 2; allow++) {
            expected = (symbolic_test_proof){v, u, TC_REL_CONVERSION_FREE, 0, allow};
            T_ASSERT_EQ_I(tc_sem_prove(c, fu, fv, TC_REL_CONVERSION_FREE, &proof), allow);
            T_ASSERT_EQ_I(expected.calls, 1);
        }
        tc_sem *nested_u = terminal_function(c, fu, integer, coroutine);
        tc_sem *nested_v = terminal_function(c, fv, integer, coroutine);
        expected = (symbolic_test_proof){u, v, TC_REL_CONVERSION_FREE, 0, 1};
        T_ASSERT(tc_sem_prove(c, nested_u, nested_v, TC_REL_CONVERSION_FREE, &proof));
        T_ASSERT_EQ_I(expected.calls, 1);
        tc_sem *twice_u[] = {u, u}, *twice_v[] = {v, v};
        expected = (symbolic_test_proof){v, u, TC_REL_CONVERSION_FREE, 0, 1};
        T_ASSERT(tc_sem_prove(c, tc_sem_function(c, twice_u, 2, integer, coroutine),
                            tc_sem_function(c, twice_v, 2, integer, coroutine), TC_REL_CONVERSION_FREE, &proof));
        T_ASSERT_EQ_I(expected.calls, 1);
        uint8_t mut[] = {1};
        tc_sem *plain = terminal_function(c, array, boolean, coroutine);
        tc_sem *write = tc_sem_function_contract(c, &array, 1, boolean, coroutine, mut, -1, NULL);
        T_ASSERT(tc_sem_prove(c, plain, write, TC_REL_CONVERSION_FREE, NULL));
        T_ASSERT(!tc_sem_prove(c, write, plain, TC_REL_CONVERSION_FREE, NULL));
        tc_sem *params[] = {array, array};
        tc_sem *guard0 = tc_sem_function_contract(c, params, 2, boolean, coroutine, NULL, 0, array);
        tc_sem *guard1 = tc_sem_function_contract(c, params, 2, boolean, coroutine, NULL, 1, array);
        tc_sem *bool_fn = tc_sem_function(c, params, 2, boolean, coroutine);
        T_ASSERT(tc_sem_prove(c, guard0, guard0, TC_REL_CONVERSION_FREE, NULL));
        T_ASSERT(!tc_sem_prove(c, guard0, guard1, TC_REL_CONVERSION_FREE, NULL));
        T_ASSERT(tc_sem_prove(c, guard0, bool_fn, TC_REL_CONVERSION_FREE, NULL));
        T_ASSERT(!tc_sem_prove(c, bool_fn, guard0, TC_REL_CONVERSION_FREE, NULL));
        tc_sem *guard_u = tc_sem_function_contract(c, params, 2, boolean, coroutine, NULL, 0, u);
        tc_sem *guard_v = tc_sem_function_contract(c, params, 2, boolean, coroutine, NULL, 0, v);
        for (int allow = 0; allow < 2; allow++) {
            expected = (symbolic_test_proof){u, v, TC_REL_GUARD_CLAIM, 0, allow};
            T_ASSERT_EQ_I(tc_sem_prove(c, guard_u, guard_v, TC_REL_CONVERSION_FREE, &proof), allow);
            T_ASSERT_EQ_I(expected.calls, 1);
        }
        tc_sem *guard_string = tc_sem_function_contract(c, params, 2, boolean, coroutine, NULL, 0, string);
        tc_sem *guard_nullable = tc_sem_function_contract(c, params, 2, boolean, coroutine, NULL, 0, tc_sem_nullable(c, string));
        T_ASSERT(tc_sem_prove(c, guard_string, guard_nullable, TC_REL_CONVERSION_FREE, NULL));
        T_ASSERT(!tc_sem_prove(c, guard_nullable, guard_string, TC_REL_CONVERSION_FREE, NULL));
        tc_sem *readonly = tc_sem_const(c, array);
        tc_sem *mutable_result = terminal_function(c, integer, array, coroutine);
        tc_sem *readonly_result = terminal_function(c, integer, readonly, coroutine);
        T_ASSERT(tc_sem_prove(c, mutable_result, readonly_result, TC_REL_CONVERSION_FREE, NULL));
        T_ASSERT(!tc_sem_prove(c, readonly_result, mutable_result, TC_REL_CONVERSION_FREE, NULL));
        T_ASSERT(!tc_sem_prove(c, terminal_function(c, integer, integer, coroutine),
                             terminal_function(c, integer, tc_sem_nullable(c, integer), coroutine), TC_REL_CONVERSION_FREE, NULL));
        T_ASSERT(!tc_sem_prove(c, terminal_function(c, integer, tc_sem_const(c, u), coroutine),
                             terminal_function(c, integer, u, coroutine), TC_REL_CONVERSION_FREE, &proof));
    }
    tc_sem_kind primitives[] = {TCS_INT, TCS_UINT, TCS_BYTE, TCS_F32, TCS_F64, TCS_BOOL, TCS_VOID};
    for (int from = 0; from < 7; from++) for (int to = 0; to < 7; to++)
        T_ASSERT_EQ_I(tc_sem_prove(c, terminal_function(c, integer, tc_sem_prim(c, primitives[from]), 0),
                                  terminal_function(c, integer, tc_sem_prim(c, primitives[to]), 0),
                                  TC_REL_CONVERSION_FREE, NULL), from == to);
    tc_type class_body = { .kind = TC_T_CLASS }, interface_body = { .kind = TC_T_INTERFACE };
    tc_decl class_decl = { .kind = TC_D_TYPE, .aliased = &class_body };
    tc_decl interface_decl = { .kind = TC_D_TYPE, .aliased = &interface_body };
    tc_sem *class_type = tc_sem_nominal(c, &class_decl, "TerminalClass", 13);
    tc_sem *interface_type = tc_sem_nominal(c, &interface_decl, "TerminalInterface", 17);
    proof.nominal = terminal_nominal_fit; proof.symbolic = NULL;
    for (int allow = 0; allow < 2; allow++) {
        expected = (symbolic_test_proof){class_type, interface_type, TC_REL_CONVERSION_FREE, 0, allow};
        T_ASSERT_EQ_I(tc_sem_prove(c, terminal_function(c, integer, class_type, 0),
                                  terminal_function(c, integer, interface_type, 0), TC_REL_CONVERSION_FREE, &proof), allow);
        T_ASSERT_EQ_I(expected.calls, 1);
        expected.calls = 0;
        T_ASSERT_EQ_I(tc_sem_prove(c, terminal_function(c, interface_type, integer, 0),
                                  terminal_function(c, class_type, integer, 0), TC_REL_CONVERSION_FREE, &proof), allow);
        T_ASSERT_EQ_I(expected.calls, 1);
    }
    T_ASSERT(!tc_sem_prove(c, terminal_function(c, integer, integer, 0),
                         terminal_function(c, integer, integer, 1), TC_REL_CONVERSION_FREE, NULL));
    tc_sem_ctx_destroy(&sem); tc_arena_destroy(&arena);
}

static void strict_symbolic_relations(tc_sem_ctx *c) {
    tc_sem *u = tc_sem_named(c, "ProofU", 6), *v = tc_sem_named(c, "ProofV", 6);
    tc_sem *integer = tc_sem_prim(c, TCS_INT), *boolean = tc_sem_prim(c, TCS_BOOL);
    tc_sem *any = tc_sem_prim(c, TCS_ANY), *error = tc_sem_prim(c, TCS_ERROR);
    tc_type box_body = { .kind = TC_T_CLASS };
    tc_decl box_decl = { .kind = TC_D_TYPE, .aliased = &box_body };
    tc_sem *box_u = tc_sem_nominal_g(c, &box_decl, "ProofBox", 8, &u, 1);
    tc_sem *box_int = tc_sem_nominal_g(c, &box_decl, "ProofBox", 8, &integer, 1);
    tc_sem *array_u = tc_sem_array(c, u), *array_int = tc_sem_array(c, integer);
    tc_sem *nullable_u = tc_sem_nullable(c, u);
    tc_sem *field_u = mk_struct(c, "value", u, "tag", integer);
    tc_sem *field_int = mk_struct(c, "value", integer, "tag", integer);
    tc_sem *from[] = { u, box_u, array_u, field_u };
    tc_sem *to[] = { integer, box_int, array_int, field_int };
    for (int kind = TC_REL_IDENTITY; kind <= TC_REL_GUARD_CLAIM; kind++) {
        T_ASSERT(tc_sem_prove(c, u, u, kind, NULL));
        T_ASSERT(!tc_sem_prove(c, u, v, kind, NULL));
        T_ASSERT(!tc_sem_prove(c, any, integer, kind, NULL));
        T_ASSERT(!tc_sem_prove(c, integer, any, kind, NULL));
        T_ASSERT(!tc_sem_prove(c, error, integer, kind, NULL));
        T_ASSERT(!tc_sem_prove(c, integer, error, kind, NULL));
        for (int i = 0; i < 4; i++) {
            T_ASSERT(tc_sem_assignable(c, from[i], to[i]));
            T_ASSERT(!tc_sem_prove(c, from[i], to[i], kind, NULL));
        }
    }
    T_ASSERT(tc_sem_assignable(c, any, integer));
    T_ASSERT(tc_sem_assignable(c, error, integer));
    T_ASSERT(tc_sem_prove(c, u, nullable_u, TC_REL_GUARD_CLAIM, NULL));
    T_ASSERT(!tc_sem_prove(c, nullable_u, u, TC_REL_GUARD_CLAIM, NULL));
    T_ASSERT(!tc_sem_prove(c, u, nullable_u, TC_REL_CONVERSION_FREE, NULL));
    T_ASSERT(!tc_sem_prove(c, u, nullable_u, TC_REL_IDENTITY, NULL));

    tc_sem *payloads[] = { integer, any, error, u };
    tc_type channel_type = { .kind = TC_T_NAME, .name = "channel", .namelen = 7 };
    tc_sem *channel = tc_lower_type(c, &channel_type);
    T_ASSERT(channel->decl == &tc_b_channel);
    tc_sem *channels[4];
    for (int i = 0; i < 4; i++)
        channels[i] = tc_sem_nominal_g(c, channel->decl, "channel", 7, &payloads[i], 1);
    const tc_decl *ends[] = { &tc_b_sender, &tc_b_receiver };
    const char *end_names[] = { "sender", "receiver" };
    for (int e = 0; e < 2; e++) {
        tc_type end_type = { .kind = TC_T_NAME, .name = end_names[e], .namelen = (int)strlen(end_names[e]) };
        tc_sem *bare = tc_lower_type(c, &end_type);
        T_ASSERT(bare->decl == ends[e]);
        tc_sem *end = tc_sem_nominal_g(c, bare->decl, end_names[e], (int)strlen(end_names[e]), &integer, 1);
        T_ASSERT(tc_sem_prove(c, channels[0], end, TC_REL_CONVERSION_FREE, NULL));
        T_ASSERT(!tc_sem_prove(c, channels[0], bare, TC_REL_CONVERSION_FREE, NULL));
        for (int i = 1; i < 4; i++)
            T_ASSERT(!tc_sem_prove(c, channels[i], end, TC_REL_CONVERSION_FREE, NULL));
        T_ASSERT(tc_sem_assignable(c, channels[1], end));
        T_ASSERT(tc_sem_assignable(c, channels[2], end));
    }
    for (int i = 1; i < 4; i++)
        T_ASSERT(!tc_sem_prove(c, channels[i], channels[0], TC_REL_CONVERSION_FREE, NULL));
    T_ASSERT(tc_sem_prove(c, channels[0], channels[0], TC_REL_CONVERSION_FREE, NULL));
    tc_type field_type = { .kind = TC_T_NAME, .name = "T", .namelen = 1 };
    tc_field field = { .name = "value", .namelen = 5, .type = &field_type };
    tc_type node_body = { .kind = TC_T_STRUCT, .fields = &field, .nfields = 1 };
    tc_generic generic = { .name = "T", .namelen = 1 };
    tc_decl node_decl = { .kind = TC_D_TYPE, .aliased = &node_body, .generics = &generic, .ngenerics = 1 };
    const char *field_name = "value"; int field_length = 5;
    tc_sem *string = tc_sem_prim(c, TCS_STRING);
    tc_sem *backedge = tc_sem_nominal_g(c, &node_decl, "Node", 4, &integer, 1);
    tc_sem *expanded = tc_sem_struct_named(c, &node_decl, "Node", 4, &field_name, &field_length, &string, 1);
    tc_sem *matching = tc_sem_struct_named(c, &node_decl, "Node", 4, &field_name, &field_length, &integer, 1);
    T_ASSERT(!tc_sem_prove(c, backedge, matching, TC_REL_CONVERSION_FREE, NULL));
    void *saved_scope = c->global_scope;
    c->global_scope = tc_scope_new(c->arena, NULL);
    T_ASSERT(tc_sem_prove(c, backedge, matching, TC_REL_CONVERSION_FREE, NULL));
    T_ASSERT(tc_sem_prove(c, matching, backedge, TC_REL_CONVERSION_FREE, NULL));
    T_ASSERT(tc_sem_assignable(c, backedge, expanded));
    T_ASSERT(!tc_sem_prove(c, backedge, expanded, TC_REL_CONVERSION_FREE, NULL));
    T_ASSERT(!tc_sem_prove(c, expanded, backedge, TC_REL_CONVERSION_FREE, NULL));
    T_ASSERT(tc_sem_prove(c, backedge, backedge, TC_REL_IDENTITY, NULL));
    T_ASSERT(tc_sem_prove(c, expanded, expanded, TC_REL_IDENTITY, NULL));
    c->global_scope = saved_scope;

    symbolic_test_proof state = { u, integer, TC_REL_IDENTITY, 0, 1 };
    tc_relation_proof proof = { .symbolic = test_symbolic_fit, .user = &state };
    for (int i = 0; i < 4; i++) {
        state.calls = 0;
        T_ASSERT(tc_sem_prove(c, from[i], to[i], TC_REL_IDENTITY, &proof));
        T_ASSERT_EQ_I(state.calls, 1);
        state.allow = 0; state.calls = 0;
        T_ASSERT(!tc_sem_prove(c, from[i], to[i], TC_REL_IDENTITY, &proof));
        T_ASSERT_EQ_I(state.calls, 1);
        state.allow = 1;
    }
    state.calls = 0;
    T_ASSERT(!tc_sem_prove(c, any, integer, TC_REL_IDENTITY, &proof));
    T_ASSERT(!tc_sem_prove(c, error, integer, TC_REL_CONVERSION_FREE, &proof));
    T_ASSERT_EQ_I(state.calls, 0);
    for (int coroutine = 0; coroutine < 2; coroutine++) {
        tc_sem *provider = tc_sem_function(c, &u, 1, integer, coroutine);
        tc_sem *expected = tc_sem_function(c, &integer, 1, integer, coroutine);
        state.from = integer; state.to = u; state.kind = TC_REL_CONVERSION_FREE; state.calls = 0;
        T_ASSERT(tc_sem_prove(c, provider, expected, TC_REL_CONVERSION_FREE, &proof));
        T_ASSERT_EQ_I(state.calls, 1);
        state.allow = 0;
        T_ASSERT(!tc_sem_prove(c, provider, expected, TC_REL_CONVERSION_FREE, &proof));
        state.allow = 1;
        provider = tc_sem_function(c, NULL, 0, u, coroutine);
        expected = tc_sem_function(c, NULL, 0, integer, coroutine);
        state.from = u; state.to = integer; state.calls = 0;
        T_ASSERT(tc_sem_prove(c, provider, expected, TC_REL_CONVERSION_FREE, &proof));
        T_ASSERT_EQ_I(state.calls, 1);
        provider = tc_sem_function_contract(c, &integer, 1, boolean, coroutine, NULL, 0, u);
        expected = tc_sem_function_contract(c, &integer, 1, boolean, coroutine, NULL, 0, integer);
        state.kind = TC_REL_GUARD_CLAIM; state.calls = 0;
        T_ASSERT(tc_sem_prove(c, provider, expected, TC_REL_CONVERSION_FREE, &proof));
        T_ASSERT_EQ_I(state.calls, 1);
        state.kind = TC_REL_IDENTITY; state.calls = 0;
        T_ASSERT(tc_sem_prove(c, tc_sem_array(c, provider), tc_sem_array(c, expected),
                             TC_REL_CONVERSION_FREE, &proof));
        T_ASSERT_EQ_I(state.calls, 1);
    }
}

static void nominal_callback_relations(void) {
    tc_arena arena; tc_arena_init(&arena, 4096);
    tc_sem_ctx c; tc_sem_ctx_init(&c, &arena);
    tc_type class_body = { .kind = TC_T_CLASS }, iface_body = { .kind = TC_T_INTERFACE };
    tc_decl dog_decl = { .kind = TC_D_TYPE, .aliased = &class_body };
    tc_decl named_decl = { .kind = TC_D_TYPE, .aliased = &iface_body };
    tc_decl other_decl = { .kind = TC_D_TYPE, .aliased = &class_body };
    tc_decl sub_decl = { .kind = TC_D_TYPE, .aliased = &iface_body };
    tc_sem *dog = tc_sem_nominal(&c, &dog_decl, "Dog", 3);
    tc_sem *named = tc_sem_nominal(&c, &named_decl, "Named", 5);
    tc_sem *other = tc_sem_nominal(&c, &other_decl, "Other", 5);
    tc_sem *sub = tc_sem_nominal(&c, &sub_decl, "Sub", 3);
    tc_sem *integer = tc_sem_prim(&c, TCS_INT), *boolean = tc_sem_prim(&c, TCS_BOOL);
    nominal_test_proof proof = { &dog_decl, &named_decl, 0, 1 };
    for (int coroutine = 0; coroutine < 2; coroutine++) {
        tc_sem *provider = tc_sem_function(&c, &named, 1, dog, coroutine);
        tc_sem *expected = tc_sem_function(&c, &dog, 1, named, coroutine);
        T_ASSERT(!tc_sem_conversion_free(&c, provider, expected, NULL, NULL));
        proof.calls = 0;
        T_ASSERT(tc_sem_conversion_free(&c, provider, expected, test_nominal_fit, &proof));
        T_ASSERT_EQ_I(proof.calls, 1);
        proof.allow = 0;
        T_ASSERT(!tc_sem_conversion_free(&c, provider, expected, test_nominal_fit, &proof));
        proof.allow = 1; proof.calls = 0;
        T_ASSERT(!tc_sem_conversion_free(&c, expected, provider, test_nominal_fit, &proof));
        T_ASSERT_EQ_I(proof.calls, 0);

        tc_sem *nullable = tc_sem_nullable(&c, named);
        tc_sem *guard = tc_sem_function_contract(&c, &nullable, 1, boolean, coroutine, NULL, 0, dog);
        tc_sem *guard_view = tc_sem_function_contract(&c, &nullable, 1, boolean, coroutine, NULL, 0, named);
        proof.calls = 0;
        T_ASSERT(tc_sem_conversion_free(&c, guard, guard_view, test_nominal_fit, &proof));
        T_ASSERT_EQ_I(proof.calls, 1);
        tc_sem *plain = tc_sem_function(&c, &nullable, 1, boolean, coroutine);
        proof.calls = 0;
        T_ASSERT(!tc_sem_conversion_free(&c, plain, guard_view, test_nominal_fit, &proof));
        T_ASSERT_EQ_I(proof.calls, 0);
        uint8_t mutable = 1;
        tc_sem *mut_guard = tc_sem_function_contract(&c, &nullable, 1, boolean, coroutine, &mutable, 0, dog);
        T_ASSERT(!tc_sem_conversion_free(&c, mut_guard, guard_view, test_nominal_fit, &proof));
        T_ASSERT_EQ_I(proof.calls, 0);

        tc_sem *left = guard, *right = guard_view;
        for (int level = 0; level < 24; level++) {
            tc_sem *left_children[] = { left, left }, *right_children[] = { right, right };
            left = tc_sem_tuple(&c, left_children, 2);
            right = tc_sem_tuple(&c, right_children, 2);
        }
        proof.calls = 0;
        T_ASSERT(tc_sem_conversion_free(&c, left, right, test_nominal_fit, &proof));
        T_ASSERT_EQ_I(proof.calls, 1);
    }

    tc_sem *readonly_dog = tc_sem_const(&c, dog), *readonly_named = tc_sem_const(&c, named);
    proof.calls = 0;
    T_ASSERT(!tc_sem_conversion_free(&c, readonly_dog, named, test_nominal_fit, &proof));
    T_ASSERT_EQ_I(proof.calls, 0);
    T_ASSERT(tc_sem_conversion_free(&c, dog, readonly_named, test_nominal_fit, &proof));
    T_ASSERT(tc_sem_conversion_free(&c, readonly_dog, readonly_named, test_nominal_fit, &proof));
    T_ASSERT_EQ_I(proof.calls, 2);
    proof.calls = 0;
    T_ASSERT(!tc_sem_conversion_free(&c, dog, other, test_nominal_fit, &proof));
    T_ASSERT(!tc_sem_conversion_free(&c, integer, named, test_nominal_fit, &proof));
    T_ASSERT(!tc_sem_conversion_free(&c, integer, tc_sem_nullable(&c, integer), test_nominal_fit, &proof));
    T_ASSERT(!tc_sem_conversion_free(&c, tc_sem_array(&c, dog), tc_sem_array(&c, named), test_nominal_fit, &proof));
    tc_sem *dog_field = mk_struct(&c, "value", dog, "n", integer);
    tc_sem *named_field = mk_struct(&c, "value", named, "n", integer);
    T_ASSERT(!tc_sem_conversion_free(&c, dog_field, named_field, test_nominal_fit, &proof));
    T_ASSERT_EQ_I(proof.calls, 0);
    proof.source = &sub_decl;
    T_ASSERT(tc_sem_conversion_free(&c, sub, named, test_nominal_fit, &proof));
    T_ASSERT_EQ_I(proof.calls, 1);

    tc_sem cycle_a = { .kind = TCS_FUNCTION }, cycle_b = { .kind = TCS_FUNCTION };
    cycle_a.elem = &cycle_a; cycle_b.elem = &cycle_b;
    proof.calls = 0;
    T_ASSERT(!tc_sem_conversion_free(&c, &cycle_a, &cycle_b, test_nominal_fit, &proof));
    T_ASSERT_EQ_I(proof.calls, 0);
    T_ASSERT(!tc_sem_conversion_free(&c, NULL, NULL, test_nominal_fit, &proof));
    tc_sem_ctx_destroy(&c);
    tc_arena_destroy(&arena);
}

static void function_contract_relations(tc_sem_ctx *c) {
    tc_sem *integer = tc_sem_prim(c, TCS_INT);
    const char *names[] = { "x" }; int lengths[] = { 1 };
    tc_sem *small = tc_sem_struct(c, names, lengths, &integer, 1);
    tc_sem *big = mk_struct(c, "x", integer, "y", integer);
    tc_sem *optional = tc_sem_nullable(c, small);
    tc_type enum_body = { .kind = TC_T_ENUM };
    tc_decl enum_decl = { .kind = TC_D_TYPE, .aliased = &enum_body };
    tc_sem *copied[] = { integer, tc_sem_prim(c, TCS_BOOL),
                        tc_sem_nominal(c, &enum_decl, "Mode", 4) };
    for (int coroutine = 0; coroutine < 2; coroutine++) {
        /* Inputs vary contravariantly; outputs vary covariantly without adapters. */
        tc_sem *broad_input = tc_sem_function(c, &small, 1, big, coroutine);
        tc_sem *narrow_input = tc_sem_function(c, &big, 1, small, coroutine);
        T_ASSERT(tc_sem_assignable(c, broad_input, narrow_input));
        T_ASSERT(!tc_sem_assignable(c, narrow_input, broad_input));
        tc_sem *higher_broad = tc_sem_function(c, &broad_input, 1, integer, coroutine);
        tc_sem *higher_narrow = tc_sem_function(c, &narrow_input, 1, integer, coroutine);
        T_ASSERT(tc_sem_assignable(c, higher_narrow, higher_broad));
        T_ASSERT(!tc_sem_assignable(c, higher_broad, higher_narrow));

        /* Reference nullability needs no runtime conversion. */
        tc_sem *takes_optional = tc_sem_function(c, &optional, 1, integer, coroutine);
        tc_sem *takes_reference = tc_sem_function(c, &small, 1, integer, coroutine);
        T_ASSERT(tc_sem_assignable(c, takes_optional, takes_reference));
        T_ASSERT(!tc_sem_assignable(c, takes_reference, takes_optional));
        tc_sem *returns_reference = tc_sem_function(c, NULL, 0, small, coroutine);
        tc_sem *returns_optional = tc_sem_function(c, NULL, 0, optional, coroutine);
        T_ASSERT(tc_sem_assignable(c, returns_reference, returns_optional));
        T_ASSERT(!tc_sem_assignable(c, returns_optional, returns_reference));
        T_ASSERT(tc_sem_assignable(c, tc_sem_function(c, NULL, 0,
                                    tc_sem_prim(c, TCS_NEVER), coroutine), returns_reference));

        /* Nullable copied values need boxing, which a function fit cannot insert. */
        for (size_t i = 0; i < sizeof copied / sizeof copied[0]; i++) {
            tc_sem *boxed = tc_sem_nullable(c, copied[i]);
            tc_sem *returns_value = tc_sem_function(c, NULL, 0, copied[i], coroutine);
            tc_sem *returns_box = tc_sem_function(c, NULL, 0, boxed, coroutine);
            T_ASSERT(!tc_sem_assignable(c, returns_value, returns_box));
            T_ASSERT(!tc_sem_assignable(c, returns_box, returns_value));
            tc_sem *takes_value = tc_sem_function(c, &copied[i], 1, integer, coroutine);
            tc_sem *takes_box = tc_sem_function(c, &boxed, 1, integer, coroutine);
            T_ASSERT(!tc_sem_assignable(c, takes_box, takes_value));
            T_ASSERT(!tc_sem_assignable(c, takes_value, takes_box));
        }

        tc_sem *floating = tc_sem_prim(c, TCS_F64);
        tc_sem *returns_int = tc_sem_function(c, NULL, 0, integer, coroutine);
        tc_sem *returns_float = tc_sem_function(c, NULL, 0, floating, coroutine);
        T_ASSERT(!tc_sem_assignable(c, returns_int, returns_float));
        T_ASSERT(!tc_sem_assignable(c, returns_float, returns_int));
        T_ASSERT(!tc_sem_assignable(c, tc_sem_function(c, &integer, 1, integer, coroutine),
                                    tc_sem_function(c, &floating, 1, integer, coroutine)));
        T_ASSERT(!tc_sem_assignable(c, tc_sem_function(c, &floating, 1, integer, coroutine),
                                    tc_sem_function(c, &integer, 1, integer, coroutine)));
    }
    T_ASSERT(!tc_sem_assignable(c, tc_sem_function(c, &small, 1, integer, 0),
                                tc_sem_function(c, &small, 1, integer, 1)));
    T_ASSERT(!tc_sem_assignable(c, tc_sem_function(c, &small, 1, integer, 1),
                                tc_sem_function(c, &small, 1, integer, 0)));
}

static void function_permission_relations(void) {
    tc_arena arena; tc_arena_init(&arena, 0);
    tc_sem_ctx ctx; tc_sem_ctx_init(&ctx, &arena);
    tc_sem_ctx *c = &ctx;
    tc_sem *integer = tc_sem_prim(c, TCS_INT), *boolean = tc_sem_prim(c, TCS_BOOL);
    tc_sem *error = tc_sem_prim(c, TCS_ERROR);
    const char *names[] = { "x" }; int lengths[] = { 1 };
    tc_sem *small = tc_sem_struct(c, names, lengths, &integer, 1);
    tc_sem *big = mk_struct(c, "x", integer, "y", integer);
    tc_sem *optional = tc_sem_nullable(c, small);
    tc_sem *params[] = { optional, optional };
    uint8_t first[] = { 1, 0 }, second[] = { 0, 1 }, both[] = { 1, 1 };
    tc_sem *generic = tc_sem_named(c, "ContractT", 9);
    tc_type box_body = { .kind = TC_T_CLASS };
    tc_decl box_decl = { .kind = TC_D_TYPE, .aliased = &box_body };
    tc_type enum_body = { .kind = TC_T_ENUM };
    tc_decl enum_decl = { .kind = TC_D_TYPE, .aliased = &enum_body };
    tc_sem *enumeration = tc_sem_nominal(c, &enum_decl, "Choice", 6);
    tc_type claim_body = { .kind = TC_T_STRUCT };
    tc_decl claim_decl = { .kind = TC_D_TYPE, .aliased = &claim_body };
    const char *claim_names[] = { "x", "y" }; int claim_lengths[] = { 1, 1 };
    tc_sem *claim_fields[] = { integer, integer };
    tc_sem *named_claim = tc_sem_struct_named(c, &claim_decl, "Point", 5,
                                             claim_names, claim_lengths, claim_fields, 2);
    tc_sem *swapped_claim = mk_struct(c, "y", integer, "x", integer);
    for (int coroutine = 0; coroutine < 2; coroutine++) {
        tc_sem *plain = tc_sem_function(c, params, 2, boolean, coroutine);
        tc_sem *mut_first = tc_sem_function_contract(c, params, 2, boolean, coroutine, first, -1, NULL);
        tc_sem *mut_second = tc_sem_function_contract(c, params, 2, boolean, coroutine, second, -1, NULL);
        tc_sem *mut_both = tc_sem_function_contract(c, params, 2, boolean, coroutine, both, -1, NULL);
        T_ASSERT(tc_sem_assignable(c, plain, mut_first));
        T_ASSERT(!tc_sem_assignable(c, mut_first, plain));
        T_ASSERT(!tc_sem_assignable(c, mut_first, mut_second));
        T_ASSERT(tc_sem_assignable(c, mut_first, mut_both));
        T_ASSERT(!tc_sem_assignable(c, mut_both, mut_first));
        T_ASSERT(tc_sem_common(c, plain, mut_first) == mut_first);
        T_ASSERT(tc_sem_common(c, mut_first, plain) == mut_first);
        T_ASSERT(tc_sem_common(c, mut_first, mut_second) == mut_both);
        T_ASSERT(tc_sem_common(c, mut_second, mut_first) == mut_both);

        tc_sem *guard_small = tc_sem_function_contract(c, params, 2, boolean, coroutine, NULL, 0, small);
        tc_sem *guard_big = tc_sem_function_contract(c, params, 2, boolean, coroutine, NULL, 0, big);
        tc_sem *guard_second = tc_sem_function_contract(c, params, 2, boolean, coroutine, NULL, 1, small);
        T_ASSERT(tc_sem_assignable(c, guard_small, plain));
        T_ASSERT(!tc_sem_assignable(c, plain, guard_small));
        T_ASSERT(tc_sem_assignable(c, guard_big, guard_small));
        T_ASSERT(!tc_sem_assignable(c, guard_small, guard_big));
        T_ASSERT(!tc_sem_assignable(c, guard_small, guard_second));
        T_ASSERT(!tc_sem_assignable(c, guard_second, guard_small));
        T_ASSERT(tc_sem_common(c, guard_big, guard_small) == guard_small);
        T_ASSERT(tc_sem_common(c, guard_small, guard_big) == guard_small);
        T_ASSERT(tc_sem_common(c, guard_small, plain) == plain);
        T_ASSERT(tc_sem_common(c, plain, guard_small) == plain);
        T_ASSERT(tc_sem_common(c, guard_small, guard_second) == plain);
        T_ASSERT(tc_sem_common(c, guard_second, guard_small) == plain);
        tc_sem *mut_guard = tc_sem_function_contract(c, params, 2, boolean, coroutine, first, 0, small);
        T_ASSERT(!tc_sem_assignable(c, mut_guard, plain));
        T_ASSERT(tc_sem_assignable(c, guard_small, mut_guard));
        T_ASSERT(tc_sem_common(c, mut_guard, plain) == mut_first);
        T_ASSERT(tc_sem_common(c, plain, mut_guard) == mut_first);

        /* Unknown value types cannot erase a known permission or guard in writable storage. */
        tc_sem *generic_plain = tc_sem_function(c, &generic, 1, boolean, coroutine);
        tc_sem *generic_mut = tc_sem_function_contract(c, &generic, 1, boolean, coroutine, first, -1, NULL);
        tc_sem *generic_guard = tc_sem_function_contract(c, &generic, 1, boolean, coroutine, NULL, 0, small);
        tc_sem *restricted[] = { generic_mut, generic_guard };
        for (int k = 0; k < 2; k++) {
            T_ASSERT(!tc_sem_assignable(c, tc_sem_array(c, generic_plain), tc_sem_array(c, restricted[k])));
            T_ASSERT(!tc_sem_assignable(c, tc_sem_array(c, restricted[k]), tc_sem_array(c, generic_plain)));
            tc_sem *plain_box = tc_sem_nominal_g(c, &box_decl, "Box", 3, &generic_plain, 1);
            tc_sem *restricted_box = tc_sem_nominal_g(c, &box_decl, "Box", 3, &restricted[k], 1);
            T_ASSERT(!tc_sem_assignable(c, plain_box, restricted_box));
            T_ASSERT(!tc_sem_assignable(c, restricted_box, plain_box));
            T_ASSERT(tc_sem_common(c, plain_box, restricted_box) == error);
            T_ASSERT(tc_sem_common(c, restricted_box, plain_box) == error);
        }
        tc_sem *takes_plain = tc_sem_function(c, &generic_plain, 1, integer, coroutine);
        tc_sem *takes_mut = tc_sem_function(c, &generic_mut, 1, integer, coroutine);
        tc_sem *takes_guard = tc_sem_function(c, &generic_guard, 1, integer, coroutine);
        T_ASSERT(tc_sem_assignable(c, takes_mut, takes_plain));
        T_ASSERT(!tc_sem_assignable(c, takes_plain, takes_mut));
        T_ASSERT(tc_sem_assignable(c, takes_plain, takes_guard));
        T_ASSERT(!tc_sem_assignable(c, takes_guard, takes_plain));

        tc_sem *nullable_integer = tc_sem_nullable(c, integer);
        tc_sem *returns_int = tc_sem_function(c, NULL, 0, integer, coroutine);
        tc_sem *returns_optional = tc_sem_function(c, NULL, 0, nullable_integer, coroutine);
        T_ASSERT(tc_sem_common(c, returns_int, returns_optional) == error);
        T_ASSERT(tc_sem_common(c, returns_optional, returns_int) == error);
        tc_sem *returns_float = tc_sem_function(c, NULL, 0, tc_sem_prim(c, TCS_F64), coroutine);
        T_ASSERT(tc_sem_common(c, returns_int, returns_float) == error);
        T_ASSERT(tc_sem_common(c, returns_float, returns_int) == error);

        /* Value conversions remain legal where defined, but signatures cannot add them. */
        tc_sem *returns_enum = tc_sem_function(c, NULL, 0, enumeration, coroutine);
        T_ASSERT(!tc_sem_assignable(c, returns_enum, returns_int));
        T_ASSERT(!tc_sem_assignable(c, tc_sem_function(c, &integer, 1, boolean, coroutine),
                                    tc_sem_function(c, &enumeration, 1, boolean, coroutine)));
        tc_sem *null_type = tc_sem_prim(c, TCS_NULL);
        tc_sem *returns_null = tc_sem_function(c, NULL, 0, null_type, coroutine);
        T_ASSERT(tc_sem_assignable(c, null_type, nullable_integer));
        T_ASSERT(tc_sem_assignable(c, returns_null, tc_sem_function(c, NULL, 0, optional, coroutine)));
        T_ASSERT(!tc_sem_assignable(c, returns_null, returns_optional));

        tc_sem *tuple_members[] = { small, integer };
        tc_sem *tuple_references[] = { optional, integer };
        tc_sem *tuple_basics[] = { small, nullable_integer };
        tc_sem *tuple_numbers[] = { small, tc_sem_prim(c, TCS_F64) };
        tc_sem *tuple = tc_sem_tuple(c, tuple_members, 2);
        tc_sem *tuple_fn = tc_sem_function(c, NULL, 0, tuple, coroutine);
        T_ASSERT(tc_sem_assignable(c, tuple_fn,
                 tc_sem_function(c, NULL, 0, tc_sem_tuple(c, tuple_references, 2), coroutine)));
        T_ASSERT(!tc_sem_assignable(c, tuple_fn,
                 tc_sem_function(c, NULL, 0, tc_sem_tuple(c, tuple_basics, 2), coroutine)));
        T_ASSERT(!tc_sem_assignable(c, tuple_fn,
                 tc_sem_function(c, NULL, 0, tc_sem_tuple(c, tuple_numbers, 2), coroutine)));
        T_ASSERT(!tc_sem_assignable(c, tuple_fn,
                 tc_sem_function(c, NULL, 0, tc_sem_tuple(c, tuple_members, 1), coroutine)));

        /* Guard identity in writable storage respects ordered structural identity. */
        tc_sem *ordered_guard = tc_sem_function_contract(c, &generic, 1, boolean, coroutine, NULL, 0, big);
        tc_sem *named_guard = tc_sem_function_contract(c, &generic, 1, boolean, coroutine, NULL, 0, named_claim);
        tc_sem *swapped_guard = tc_sem_function_contract(c, &generic, 1, boolean, coroutine, NULL, 0, swapped_claim);
        tc_sem *ordered_array = tc_sem_array(c, ordered_guard), *swapped_array = tc_sem_array(c, swapped_guard);
        T_ASSERT(tc_sem_assignable(c, ordered_array, tc_sem_array(c, named_guard)));
        T_ASSERT(tc_sem_assignable(c, tc_sem_array(c, named_guard), ordered_array));
        T_ASSERT(!tc_sem_assignable(c, ordered_array, swapped_array));
        T_ASSERT(!tc_sem_assignable(c, swapped_array, ordered_array));
        tc_sem *readonly_guard = tc_sem_function_contract(c, &generic, 1, boolean, coroutine,
                                                         NULL, 0, tc_sem_const(c, big));
        T_ASSERT(!tc_sem_assignable(c, ordered_array, tc_sem_array(c, readonly_guard)));
        T_ASSERT(!tc_sem_assignable(c, tc_sem_array(c, readonly_guard), ordered_array));
    }

    tc_type string_body = { .kind = TC_T_STRENUM };
    tc_type pointer_body = { .kind = TC_T_OPAQUE, .is_ptr = 1 };
    tc_type integer_body = { .kind = TC_T_OPAQUE };
    tc_decl string_decl = { .kind = TC_D_TYPE, .aliased = &string_body };
    tc_decl pointer_decl = { .kind = TC_D_TYPE, .aliased = &pointer_body };
    tc_decl integer_decl = { .kind = TC_D_TYPE, .aliased = &integer_body };
    tc_sem *references[] = {
        tc_sem_prim(c, TCS_STRING), tc_sem_function(c, NULL, 0, integer, 0),
        tc_sem_nominal(c, &string_decl, "Text", 4),
        tc_sem_nominal(c, &pointer_decl, "Pointer", 7),
        tc_sem_nominal(c, (void *)&tc_b_process, "process", 7),
        tc_sem_nominal_g(c, (void *)&tc_b_channel, "channel", 7, &integer, 1),
        tc_sem_nominal_g(c, (void *)&tc_b_sender, "sender", 6, &integer, 1),
        tc_sem_nominal_g(c, (void *)&tc_b_receiver, "receiver", 8, &integer, 1),
        tc_sem_nominal_g(c, (void *)&tc_b_inbox, "inbox", 5, &integer, 1),
        tc_sem_nominal(c, (void *)&tc_b_coroutine, "coro", 4)
    };
    for (int coroutine = 0; coroutine < 2; coroutine++) {
        for (size_t k = 0; k < sizeof references / sizeof references[0]; k++) {
            tc_sem *reference = references[k], *nullable = tc_sem_nullable(c, reference);
            tc_sem *takes_reference = tc_sem_function(c, &reference, 1, integer, coroutine);
            tc_sem *takes_nullable = tc_sem_function(c, &nullable, 1, integer, coroutine);
            T_ASSERT(tc_sem_assignable(c, takes_nullable, takes_reference));
            T_ASSERT(!tc_sem_assignable(c, takes_reference, takes_nullable));
            tc_sem *returns_reference = tc_sem_function(c, NULL, 0, reference, coroutine);
            tc_sem *returns_nullable = tc_sem_function(c, NULL, 0, nullable, coroutine);
            T_ASSERT(tc_sem_assignable(c, returns_reference, returns_nullable));
            T_ASSERT(!tc_sem_assignable(c, returns_nullable, returns_reference));
        }
        tc_sem *opaque = tc_sem_nominal(c, &integer_decl, "Handle", 6);
        tc_sem *nullable = tc_sem_nullable(c, opaque);
        T_ASSERT(!tc_sem_assignable(c, tc_sem_function(c, NULL, 0, opaque, coroutine),
                                    tc_sem_function(c, NULL, 0, nullable, coroutine)));
        T_ASSERT(!tc_sem_assignable(c, tc_sem_function(c, &nullable, 1, integer, coroutine),
                                    tc_sem_function(c, &opaque, 1, integer, coroutine)));
    }
    tc_sem_ctx_destroy(c);
    tc_arena_destroy(&arena);
}

static void const_relation_dags(tc_sem_ctx *c) {
    tc_sem *integer = tc_sem_prim(c, TCS_INT);
    tc_sem *left = tc_sem_const(c, tc_sem_named(c, "DAGT", 4));
    tc_sem *right = tc_sem_const(c, tc_sem_named(c, "DAGU", 4));
    tc_sem *unrestricted = tc_sem_named(c, "DAGU", 4);
    for (int depth = 0; depth < 32; depth++) {
        if (depth % 2 == 0) {
            tc_sem *lp[] = { left, left }, *rp[] = { right, right };
            tc_sem *up[] = { unrestricted, unrestricted };
            left = tc_sem_function(c, lp, 2, integer, 0);
            right = tc_sem_function(c, rp, 2, integer, 0);
            unrestricted = tc_sem_function(c, up, 2, integer, 0);
        } else {
            left = mk_struct(c, "a", left, "b", left);
            right = mk_struct(c, "a", right, "b", right);
            unrestricted = mk_struct(c, "a", unrestricted, "b", unrestricted);
            tc_sem *lf = tc_sem_function(c, &left, 1, integer, 0);
            tc_sem *rf = tc_sem_function(c, &right, 1, integer, 0);
            tc_sem *uf = tc_sem_function(c, &unrestricted, 1, integer, 0);
            T_ASSERT(tc_sem_assignable(c, lf, rf));
            T_ASSERT(tc_sem_assignable(c, rf, lf));
            T_ASSERT(!tc_sem_assignable(c, lf, uf));
            T_ASSERT(!tc_sem_assignable(c, uf, lf));
        }
    }

    /* Each callback parameter reverses the readonly conversion direction. */
    tc_sem *point = mk_struct(c, "x", integer, "y", integer);
    for (int coroutine = 0; coroutine < 2; coroutine++) {
        tc_sem *mutable = point, *readonly = tc_sem_const(c, point);
        for (int depth = 1; depth <= 32; depth++) {
            mutable = tc_sem_function(c, &mutable, 1, integer, coroutine);
            readonly = tc_sem_function(c, &readonly, 1, integer, coroutine);
            T_ASSERT(tc_sem_assignable(c, mutable, readonly) == (depth % 2 == 0));
            T_ASSERT(tc_sem_assignable(c, readonly, mutable) == (depth % 2 != 0));
        }
    }
}

static void const_relations(tc_sem_ctx *c) {
    tc_sem *integer = tc_sem_prim(c, TCS_INT);
    const char *names[] = { "x" }; int lengths[] = { 1 };
    tc_sem *point = tc_sem_struct(c, names, lengths, &integer, 1);
    tc_sem *ro_point = tc_sem_const(c, point);
    tc_sem *big = mk_struct(c, "x", integer, "y", integer);
    tc_sem *ro_big = tc_sem_const(c, big);
    tc_sem *error = tc_sem_prim(c, TCS_ERROR);
    T_ASSERT(tc_sem_assignable(c, point, ro_point));
    T_ASSERT(!tc_sem_assignable(c, ro_point, point));
    T_ASSERT(tc_sem_assignable(c, ro_big, ro_point));
    T_ASSERT(!tc_sem_assignable(c, ro_point, ro_big));
    T_ASSERT(!tc_sem_assignable(c, ro_big, point));
    T_ASSERT(tc_sem_assignable(c, point, tc_sem_nullable(c, ro_point)));
    T_ASSERT(tc_sem_assignable(c, ro_point, tc_sem_nullable(c, ro_point)));
    T_ASSERT(tc_sem_assignable(c, tc_sem_nullable(c, point), tc_sem_nullable(c, ro_point)));
    T_ASSERT(!tc_sem_assignable(c, tc_sem_nullable(c, ro_point), tc_sem_nullable(c, point)));
    T_ASSERT(!tc_sem_assignable(c, tc_sem_nullable(c, ro_point), ro_point));
    T_ASSERT(tc_sem_common(c, point, ro_point) == ro_point);
    T_ASSERT(tc_sem_common(c, ro_point, point) == ro_point);
    T_ASSERT(tc_sem_common(c, tc_sem_nullable(c, point), ro_point) == tc_sem_nullable(c, ro_point));

    /* Writable slots retain their declared qualification; readonly array views normalize it. */
    tc_sem *array = tc_sem_array(c, point);
    tc_sem *elements = tc_sem_array(c, ro_point);
    tc_sem *ro_array = tc_sem_const(c, array);
    T_ASSERT(!tc_sem_assignable(c, array, elements));
    T_ASSERT(!tc_sem_assignable(c, elements, array));
    T_ASSERT(tc_sem_assignable(c, array, ro_array));
    T_ASSERT(tc_sem_assignable(c, elements, ro_array));
    T_ASSERT(!tc_sem_assignable(c, ro_array, array));
    T_ASSERT(!tc_sem_assignable(c, ro_array, elements));
    T_ASSERT(!tc_sem_assignable(c, tc_sem_array(c, big), ro_array));
    T_ASSERT(tc_sem_common(c, array, ro_array) == ro_array);
    T_ASSERT(tc_sem_common(c, ro_array, elements) == ro_array);
    T_ASSERT(!tc_sem_assignable(c, tc_sem_array(c, array), tc_sem_array(c, elements)));
    T_ASSERT(!tc_sem_assignable(c, tc_sem_array(c, elements), tc_sem_array(c, array)));
    T_ASSERT(!tc_sem_assignable(c, tc_sem_array(c, array), tc_sem_array(c, ro_array)));
    T_ASSERT(tc_sem_assignable(c, tc_sem_array(c, elements), tc_sem_const(c, tc_sem_array(c, array))));
    tc_sem *field = mk_struct(c, "point", point, "tag", integer);
    tc_sem *ro_field = mk_struct(c, "point", ro_point, "tag", integer);
    T_ASSERT(!tc_sem_assignable(c, field, ro_field));
    T_ASSERT(!tc_sem_assignable(c, ro_field, field));
    T_ASSERT(tc_sem_assignable(c, field, tc_sem_const(c, field)));
    T_ASSERT(!tc_sem_assignable(c, tc_sem_const(c, field), tc_sem_const(c, ro_field)));
    T_ASSERT(!tc_sem_assignable(c, tc_sem_const(c, ro_field), tc_sem_const(c, field)));

    /* Generic placeholders must not bypass a known qualification mismatch in storage. */
    tc_sem *param = tc_sem_named(c, "T", 1);
    tc_sem *ro_param = tc_sem_const(c, param);
    T_ASSERT(tc_sem_assignable(c, param, ro_param));
    T_ASSERT(!tc_sem_assignable(c, ro_param, param));
    T_ASSERT(!tc_sem_assignable(c, tc_sem_array(c, param), tc_sem_array(c, ro_param)));
    T_ASSERT(!tc_sem_assignable(c, tc_sem_array(c, ro_param), tc_sem_array(c, param)));
    T_ASSERT(!tc_sem_assignable(c, mk_struct(c, "item", param, "tag", integer),
                                    mk_struct(c, "item", ro_param, "tag", integer)));
    tc_sem *wide_generic = mk_struct(c, "x", param, "tag", integer);
    tc_sem *narrow_readonly = tc_sem_struct(c, names, lengths, &ro_param, 1);
    T_ASSERT(!tc_sem_assignable(c, tc_sem_array(c, wide_generic), tc_sem_array(c, narrow_readonly)));
    T_ASSERT(!tc_sem_assignable(c, tc_sem_array(c, narrow_readonly), tc_sem_array(c, wide_generic)));
    const char *wide_names[] = { "x", "tag", "extra" }; int wide_lengths[] = { 1, 3, 5 };
    tc_sem *wide_fields[] = { param, integer, integer };
    tc_sem *three_fields = tc_sem_struct(c, wide_names, wide_lengths, wide_fields, 3);
    tc_sem *reordered_fields = mk_struct(c, "tag", integer, "x", ro_param);
    T_ASSERT(!tc_sem_assignable(c, tc_sem_array(c, three_fields), tc_sem_array(c, reordered_fields)));
    T_ASSERT(!tc_sem_assignable(c, tc_sem_array(c, reordered_fields), tc_sem_array(c, three_fields)));
    T_ASSERT(!tc_sem_assignable(c, mk_struct(c, "item", three_fields, "tag", integer),
                                    mk_struct(c, "item", reordered_fields, "tag", integer)));
    T_ASSERT(!tc_sem_assignable(c, mk_struct(c, "item", reordered_fields, "tag", integer),
                                    mk_struct(c, "item", three_fields, "tag", integer)));
    tc_type box_body = { .kind = TC_T_CLASS };
    tc_decl box_decl = { .kind = TC_D_TYPE, .aliased = &box_body };
    tc_sem *box = tc_sem_nominal_g(c, &box_decl, "Box", 3, &point, 1);
    tc_sem *box_elements = tc_sem_nominal_g(c, &box_decl, "Box", 3, &ro_point, 1);
    tc_sem *ro_box = tc_sem_const(c, box);
    T_ASSERT(tc_sem_assignable(c, box, ro_box));
    T_ASSERT(!tc_sem_assignable(c, ro_box, box));
    T_ASSERT(!tc_sem_assignable(c, box, box_elements));
    T_ASSERT(!tc_sem_assignable(c, box_elements, box));
    T_ASSERT(!tc_sem_assignable(c, box_elements, ro_box));
    T_ASSERT(!tc_sem_assignable(c, ro_box, tc_sem_const(c, box_elements)));
    T_ASSERT(tc_sem_common(c, box, box_elements) == error);
    T_ASSERT(tc_sem_common(c, tc_sem_const(c, box_elements), ro_box) == error);
    tc_sem *generic_box = tc_sem_nominal_g(c, &box_decl, "Box", 3, &param, 1);
    tc_sem *generic_ro_elements = tc_sem_nominal_g(c, &box_decl, "Box", 3, &ro_param, 1);
    T_ASSERT(!tc_sem_assignable(c, generic_box, generic_ro_elements));
    T_ASSERT(!tc_sem_assignable(c, generic_ro_elements, generic_box));

    /* Callable contracts add read restrictions on results and accept broader inputs, never vice versa. */
    for (int coroutine = 0; coroutine < 2; coroutine++) {
        tc_sem *read_arg = tc_sem_function(c, &ro_point, 1, integer, coroutine);
        tc_sem *mutable_arg = tc_sem_function(c, &point, 1, integer, coroutine);
        T_ASSERT(tc_sem_assignable(c, read_arg, mutable_arg));
        T_ASSERT(!tc_sem_assignable(c, mutable_arg, read_arg));
        tc_sem *mutable_result = tc_sem_function(c, NULL, 0, point, coroutine);
        tc_sem *read_result = tc_sem_function(c, NULL, 0, ro_point, coroutine);
        T_ASSERT(tc_sem_assignable(c, mutable_result, read_result));
        T_ASSERT(!tc_sem_assignable(c, read_result, mutable_result));
        T_ASSERT(!tc_sem_assignable(c, tc_sem_function(c, &elements, 1, integer, coroutine),
                                        tc_sem_function(c, &array, 1, integer, coroutine)));
        tc_sem *optional_point = tc_sem_nullable(c, point);
        tc_sem *optional_readonly = tc_sem_nullable(c, ro_point);
        tc_sem *read_optional_arg = tc_sem_function(c, &optional_readonly, 1, integer, coroutine);
        tc_sem *mutable_optional_arg = tc_sem_function(c, &optional_point, 1, integer, coroutine);
        T_ASSERT(tc_sem_assignable(c, read_optional_arg, mutable_arg));
        T_ASSERT(!tc_sem_assignable(c, mutable_arg, read_optional_arg));
        T_ASSERT(tc_sem_assignable(c, read_optional_arg, mutable_optional_arg));
        T_ASSERT(!tc_sem_assignable(c, read_arg, mutable_optional_arg));
        T_ASSERT(!tc_sem_assignable(c, mutable_optional_arg, read_arg));
        tc_sem *optional_integer = tc_sem_nullable(c, integer);
        T_ASSERT(!tc_sem_assignable(c, tc_sem_function(c, &optional_integer, 1, integer, coroutine),
                                        tc_sem_function(c, &integer, 1, integer, coroutine)));

        /* Nested callable inputs reverse the direction again, including symbolic contracts. */
        tc_sem *takes_read_callback = tc_sem_function(c, &read_arg, 1, integer, coroutine);
        tc_sem *takes_mutable_callback = tc_sem_function(c, &mutable_arg, 1, integer, coroutine);
        T_ASSERT(!tc_sem_assignable(c, takes_read_callback, takes_mutable_callback));
        T_ASSERT(tc_sem_assignable(c, takes_mutable_callback, takes_read_callback));
        tc_sem *generic_read_arg = tc_sem_function(c, &ro_param, 1, integer, coroutine);
        tc_sem *generic_mutable_arg = tc_sem_function(c, &param, 1, integer, coroutine);
        tc_sem *takes_generic_read = tc_sem_function(c, &generic_read_arg, 1, integer, coroutine);
        tc_sem *takes_generic_mutable = tc_sem_function(c, &generic_mutable_arg, 1, integer, coroutine);
        T_ASSERT(!tc_sem_assignable(c, takes_generic_read, takes_generic_mutable));
        T_ASSERT(tc_sem_assignable(c, takes_generic_mutable, takes_generic_read));
    }

    /* Constructor widening and common results retain the qualification of every possible branch. */
    tc_type variant_body = { .kind = TC_T_VARIANT };
    tc_decl variant_decl = { .kind = TC_D_TYPE, .aliased = &variant_body };
    tc_sem *variant = tc_sem_nominal_g(c, &variant_decl, "Choice", 6, &point, 1);
    tc_sem *some = tc_sem_vctor(c, &variant_decl, "Choice", 6, &point, 1, "Some", 4);
    tc_sem *none = tc_sem_vctor(c, &variant_decl, "Choice", 6, &point, 1, "None", 4);
    tc_sem *ro_variant = tc_sem_const(c, variant);
    tc_sem *ro_some = tc_sem_const(c, some);
    T_ASSERT(tc_sem_assignable(c, some, ro_variant));
    T_ASSERT(tc_sem_assignable(c, ro_some, ro_variant));
    T_ASSERT(!tc_sem_assignable(c, ro_some, variant));
    T_ASSERT(!tc_sem_assignable(c, ro_variant, some));
    T_ASSERT(!tc_sem_assignable(c, ro_some, tc_sem_const(c, none)));
    T_ASSERT(tc_sem_common(c, ro_some, none) == ro_variant);
    T_ASSERT(tc_sem_common(c, none, ro_some) == ro_variant);

    /* An unused constructor argument is bottom; an existing array is writable storage. */
    tc_sem *never = tc_sem_prim(c, TCS_NEVER);
    tc_sem *empty = tc_sem_vctor(c, &variant_decl, "Choice", 6, &never, 1, "None", 4);
    tc_sem *readonly_payload = tc_sem_nominal_g(c, &variant_decl, "Choice", 6, &ro_param, 1);
    T_ASSERT(tc_sem_assignable(c, empty, readonly_payload));
    T_ASSERT(tc_sem_assignable(c, empty, tc_sem_const(c, readonly_payload)));
    T_ASSERT(!tc_sem_assignable(c, tc_sem_array(c, never), elements));
    T_ASSERT(!tc_sem_assignable(c, tc_sem_array(c, never), tc_sem_array(c, ro_param)));

    /* Every source alternative must fit some target alternative after readonly distribution. */
    tc_type class_body = { .kind = TC_T_CLASS };
    tc_decl a_decl = { .kind = TC_D_TYPE, .aliased = &class_body };
    tc_decl b_decl = { .kind = TC_D_TYPE, .aliased = &class_body };
    tc_sem *a_type = tc_sem_nominal(c, &a_decl, "A", 1);
    tc_sem *b_type = tc_sem_nominal(c, &b_decl, "B", 1);
    tc_sem *alternatives[] = { a_type, b_type };
    tc_sem *either = tc_sem_union(c, alternatives, 2);
    tc_sem *readonly_either = tc_sem_const(c, either);
    T_ASSERT(tc_sem_assignable(c, either, readonly_either));
    T_ASSERT(!tc_sem_assignable(c, readonly_either, either));
    T_ASSERT(tc_sem_common(c, either, readonly_either) == readonly_either);
    T_ASSERT(tc_sem_common(c, readonly_either, either) == readonly_either);
    tc_sem *optional_either = tc_sem_nullable(c, either);
    tc_sem *optional_readonly_either = tc_sem_nullable(c, readonly_either);
    T_ASSERT(tc_sem_assignable(c, optional_either, optional_readonly_either));
    T_ASSERT(!tc_sem_assignable(c, optional_readonly_either, optional_either));
    T_ASSERT(tc_sem_common(c, optional_either, optional_readonly_either) == optional_readonly_either);
    T_ASSERT(tc_sem_common(c, optional_readonly_either, optional_either) == optional_readonly_either);
    T_ASSERT(tc_sem_assignable(c, a_type, readonly_either));
    T_ASSERT(!tc_sem_assignable(c, either, tc_sem_const(c, a_type)));
    T_ASSERT(!tc_sem_assignable(c, tc_sem_const(c, a_type), either));
}

static void ordered_struct_prefixes(tc_sem_ctx *c) {
    tc_sem *integer = tc_sem_prim(c, TCS_INT), *string = tc_sem_prim(c, TCS_STRING);
    tc_sem *error = tc_sem_prim(c, TCS_ERROR);
    const char *names[] = { "x", "y", "z" }; int lengths[] = { 1, 1, 1 };
    tc_sem *left_fields[] = { integer, string, integer };
    tc_sem *right_fields[] = { integer, integer, integer };
    tc_sem *left = tc_sem_struct(c, names, lengths, left_fields, 3);
    tc_sem *right = tc_sem_struct(c, names, lengths, right_fields, 3);
    tc_sem *prefix = tc_sem_struct_common_prefix(c, left, right);
    T_ASSERT_EQ_I(prefix->kind, TCS_STRUCT);
    T_ASSERT_EQ_I(prefix->nmembers, 1);
    T_ASSERT_EQ_S(prefix->fnames[0], "x");
    T_ASSERT(prefix->members[0] == integer);
    T_ASSERT(tc_sem_struct_common_prefix(c, left, mk_struct(c, "y", string, "z", integer)) == error);
    T_ASSERT(tc_sem_struct_common_prefix(c, left, integer) == error);
    tc_sem *readonly = tc_sem_struct_common_prefix(c, tc_sem_const(c, left), right);
    T_ASSERT(tc_sem_is_const(readonly));
    T_ASSERT_EQ_I(readonly->nmembers, 1);

    tc_decl first_decl = {0}, second_decl = {0};
    tc_sem *first = tc_sem_struct_named(c, &first_decl, "First", 5, names, lengths, right_fields, 2);
    tc_sem *second = tc_sem_struct_named(c, &second_decl, "Second", 6, names, lengths, right_fields, 2);
    T_ASSERT(first != second);
    T_ASSERT(tc_sem_struct_common_prefix(c, first, first) == first);
    tc_sem *readonly_first = tc_sem_const(c, first);
    T_ASSERT(tc_sem_struct_common_prefix(c, readonly_first, readonly_first) == readonly_first);
    T_ASSERT(tc_sem_struct_common_prefix(c, first, readonly_first) == readonly_first);
    tc_sem *nested_left = mk_struct(c, "item", first, "tail", integer);
    tc_sem *nested_right = mk_struct(c, "item", second, "tail", integer);
    T_ASSERT_EQ_I(tc_sem_struct_common_prefix(c, nested_left, nested_right)->nmembers, 2);
    tc_sem *reordered = mk_struct(c, "y", integer, "x", integer);
    T_ASSERT(tc_sem_struct_common_prefix(c, nested_left, mk_struct(c, "item", reordered, "tail", integer)) == error);
    T_ASSERT(tc_sem_struct_common_prefix(c, nested_left,
        mk_struct(c, "item", tc_sem_const(c, second), "tail", integer)) == error);
    T_ASSERT(tc_sem_is_const(tc_sem_struct_common_prefix(c, tc_sem_const(c, nested_left), nested_right)));

    tc_sem *lf = tc_sem_nullable(c, tc_sem_array(c, first));
    tc_sem *rf = tc_sem_nullable(c, tc_sem_array(c, second));
    T_ASSERT_EQ_I(tc_sem_struct_common_prefix(c, mk_struct(c, "item", lf, "tail", integer),
        mk_struct(c, "item", rf, "tail", integer))->nmembers, 2);
    lf = tc_sem_function(c, &first, 1, first, 0);
    rf = tc_sem_function(c, &second, 1, second, 0);
    T_ASSERT_EQ_I(tc_sem_struct_common_prefix(c, mk_struct(c, "item", lf, "tail", integer),
        mk_struct(c, "item", rf, "tail", integer))->nmembers, 2);
    rf = tc_sem_function(c, &second, 1, second, 1);
    T_ASSERT(tc_sem_struct_common_prefix(c, mk_struct(c, "item", lf, "tail", integer),
        mk_struct(c, "item", rf, "tail", integer)) == error);
    tc_decl class_a = {0}, class_b = {0};
    lf = tc_sem_nominal_g(c, &class_a, "A", 1, &first, 1);
    rf = tc_sem_nominal_g(c, &class_a, "A", 1, &second, 1);
    T_ASSERT_EQ_I(tc_sem_struct_common_prefix(c, mk_struct(c, "item", lf, "tail", integer),
        mk_struct(c, "item", rf, "tail", integer))->nmembers, 2);
    rf = tc_sem_nominal_g(c, &class_b, "B", 1, &second, 1);
    T_ASSERT(tc_sem_struct_common_prefix(c, mk_struct(c, "item", lf, "tail", integer),
        mk_struct(c, "item", rf, "tail", integer)) == error);

    /* Semantic sets compare alternatives, not the pointer-sorted order of alias nodes. */
    tc_sem *lm[] = { first, string }, *rm[] = { string, second };
    tc_sem *duplicates[] = { second, first, string }, *different[] = { integer, second };
    tc_sem sets[2][4] = {0};
    for (int kind = TCS_UNION; kind <= TCS_JOIN; kind++) {
        tc_sem *set = sets[kind - TCS_UNION];
        set[0] = (tc_sem){ .kind = kind, .members = lm, .nmembers = 2 };
        set[1] = (tc_sem){ .kind = kind, .members = rm, .nmembers = 2 };
        set[2] = (tc_sem){ .kind = kind, .members = duplicates, .nmembers = 3 };
        set[3] = (tc_sem){ .kind = kind, .members = different, .nmembers = 2 };
        tc_sem *wrapped = mk_struct(c, "item", &set[0], "tail", integer);
        T_ASSERT_EQ_I(tc_sem_struct_common_prefix(c, wrapped,
            mk_struct(c, "item", &set[1], "tail", integer))->nmembers, 2);
        T_ASSERT_EQ_I(tc_sem_struct_common_prefix(c, wrapped,
            mk_struct(c, "item", &set[2], "tail", integer))->nmembers, 2);
        T_ASSERT(tc_sem_struct_common_prefix(c, wrapped,
            mk_struct(c, "item", &set[3], "tail", integer)) == error);
    }

    /* Two repeated edges per level must visit each resolved pair once, not 2^32 paths. */
    tc_decl left_decl[32] = {0}, right_decl[32] = {0};
    const char *edges[] = { "a", "b" }; int edge_lengths[] = { 1, 1 };
    for (int depth = 0; depth < 32; depth++) {
        tc_sem *lm[] = { first, first }, *rm[] = { second, second };
        first = tc_sem_struct_named(c, &left_decl[depth], "Left", 4, edges, edge_lengths, lm, 2);
        second = tc_sem_struct_named(c, &right_decl[depth], "Right", 5, edges, edge_lengths, rm, 2);
    }
    T_ASSERT_EQ_I(tc_sem_struct_common_prefix(c, mk_struct(c, "item", first, "tail", integer),
        mk_struct(c, "item", second, "tail", integer))->nmembers, 2);
}

static void prefix_callable_contracts(tc_sem_ctx *c) {
    tc_sem *integer = tc_sem_prim(c, TCS_INT), *boolean = tc_sem_prim(c, TCS_BOOL);
    tc_sem *string = tc_sem_prim(c, TCS_STRING), *error = tc_sem_prim(c, TCS_ERROR);
    const char *names[] = {"x", "y"}; int lengths[] = {1, 1};
    tc_sem *fields[] = {integer, integer};
    tc_decl original_decl = {0}, alias_decl = {0};
    tc_sem *original = tc_sem_struct_named(c, &original_decl, "Original", 8, names, lengths, fields, 2);
    tc_sem *alias = tc_sem_struct_named(c, &alias_decl, "Alias", 5, names, lengths, fields, 2);
    tc_sem *params[] = {tc_sem_nullable(c, original), tc_sem_nullable(c, original)};
    tc_sem *alias_params[] = {tc_sem_nullable(c, alias), tc_sem_nullable(c, alias)};
    uint8_t first_mut[] = {1, 0}, second_mut[] = {0, 1};
    tc_sem *plain = tc_sem_function_contract(c, params, 2, boolean, 0, NULL, -1, NULL);
    tc_sem *mut_first = tc_sem_function_contract(c, params, 2, boolean, 0, first_mut, -1, NULL);
    tc_sem *mut_second = tc_sem_function_contract(c, params, 2, boolean, 0, second_mut, -1, NULL);
    tc_sem *cfn = tc_sem_function_contract(c, params, 2, boolean, 1, NULL, -1, NULL);
    tc_sem *guard = tc_sem_function_contract(c, params, 2, boolean, 0, NULL, 0, original);
    tc_sem *guard_second = tc_sem_function_contract(c, params, 2, boolean, 0, NULL, 1, original);
    tc_sem *guard_nullable = tc_sem_function_contract(c, params, 2, boolean, 0, NULL, 0, params[0]);
    tc_sem *guard_alias = tc_sem_function_contract(c, alias_params, 2, boolean, 0, NULL, 0, alias);
    tc_sem *left[] = {plain, mut_first, plain, plain, guard, guard};
    tc_sem *right[] = {mut_first, mut_second, cfn, guard, guard_second, guard_nullable};
    for (int i = 0; i < 6; i++) {
        T_ASSERT(tc_sem_struct_common_prefix(c, mk_struct(c, "callback", left[i], "tail", integer),
            mk_struct(c, "callback", right[i], "tail", integer)) == error);
        tc_sem *prefix = tc_sem_struct_common_prefix(c, mk_struct(c, "head", integer, "callback", left[i]),
            mk_struct(c, "head", integer, "callback", right[i]));
        T_ASSERT_EQ_I(prefix->kind, TCS_STRUCT);
        T_ASSERT_EQ_I(prefix->nmembers, 1);
        T_ASSERT_EQ_S(prefix->fnames[0], "head");
        T_ASSERT(tc_sem_struct_common_prefix(c, mk_struct(c, "callback", right[i], "tail", integer),
            mk_struct(c, "callback", left[i], "tail", integer)) == error);
    }
    /* Named structural aliases preserve the entire callable contract, including its claim. */
    tc_sem *alias_prefix = tc_sem_struct_common_prefix(c, mk_struct(c, "callback", guard, "tail", integer),
        mk_struct(c, "callback", guard_alias, "tail", integer));
    T_ASSERT_EQ_I(alias_prefix->kind, TCS_STRUCT);
    T_ASSERT_EQ_I(alias_prefix->nmembers, 2);
    tc_sem *readonly = tc_sem_struct_common_prefix(c,
        tc_sem_const(c, mk_struct(c, "callback", guard, "tail", integer)),
        mk_struct(c, "callback", guard_alias, "tail", integer));
    T_ASSERT(tc_sem_is_const(readonly));
    T_ASSERT_EQ_I(readonly->nmembers, 2);

    /* Sets may have different raw cardinality after structural-alias normalization. */
    tc_sem *members[] = {guard, string};
    tc_sem *permuted[] = {string, guard_alias};
    tc_sem *duplicates[] = {guard_alias, guard, string};
    tc_sem *incompatible[] = {guard_alias, guard_nullable, string};
    tc_sem sets[2][4] = {0};
    for (int kind = TCS_UNION; kind <= TCS_JOIN; kind++) {
        tc_sem *set = sets[kind - TCS_UNION];
        set[0] = (tc_sem){.kind=kind, .members=members, .nmembers=2};
        set[1] = (tc_sem){.kind=kind, .members=permuted, .nmembers=2};
        set[2] = (tc_sem){.kind=kind, .members=duplicates, .nmembers=3};
        set[3] = (tc_sem){.kind=kind, .members=incompatible, .nmembers=3};
        tc_sem *wrapped = mk_struct(c, "item", &set[0], "tail", integer);
        T_ASSERT_EQ_I(tc_sem_struct_common_prefix(c, wrapped,
            mk_struct(c, "item", &set[1], "tail", integer))->nmembers, 2);
        T_ASSERT_EQ_I(tc_sem_struct_common_prefix(c, wrapped,
            mk_struct(c, "item", &set[2], "tail", integer))->nmembers, 2);
        T_ASSERT(tc_sem_struct_common_prefix(c, wrapped,
            mk_struct(c, "item", &set[3], "tail", integer)) == error);
    }
}

void suite_rel(void) {
    tc_arena a; tc_arena_init(&a, 0);
    tc_sem_ctx c; tc_sem_ctx_init(&c, &a);

    tc_sem *i32  = tc_sem_prim(&c, TCS_INT);
    tc_sem *byte = tc_sem_prim(&c, TCS_BYTE);
    tc_sem *str  = tc_sem_prim(&c, TCS_STRING);
    char buf[1024];

    /* ---- a numeric field inside a container: the teaching case ------------ */
    {
        tc_sem *from = mk_struct(&c, "a", byte, "name", str);
        tc_sem *to   = mk_struct(&c, "a", i32,  "name", str);
        T_ASSERT(!tc_sem_assignable(&c, from, to));      /* numbers never convert implicitly */
        int frames = tc_sem_explain(&c, from, to, buf, sizeof buf);
        T_ASSERT(frames >= 2);
        T_ASSERT(strstr(buf, "field 'a'") != NULL);      /* names the position... */
        T_ASSERT(strstr(buf, "implicitly") != NULL);     /* ...and says why */
    }

    /* ---- NESTED: the outer pair alone tells you nothing ------------------- */
    {
        tc_sem *inner_from = mk_struct(&c, "a", byte, "name", str);
        tc_sem *inner_to   = mk_struct(&c, "a", i32,  "name", str);
        tc_sem *from = mk_struct(&c, "origin", inner_from, "tag", i32);
        tc_sem *to   = mk_struct(&c, "origin", inner_to,   "tag", i32);
        T_ASSERT(!tc_sem_assignable(&c, from, to));
        int frames = tc_sem_explain(&c, from, to, buf, sizeof buf);
        T_ASSERT(frames >= 3);
        T_ASSERT(strstr(buf, "field 'origin'") != NULL);
        T_ASSERT(strstr(buf, "field 'a'") != NULL);      /* descended into the real culprit */
    }

    /* ---- a missing field is named, not just "not assignable" ------------- */
    {
        tc_sem *from = mk_struct(&c, "a", i32, "b", i32);
        tc_sem *to   = mk_struct(&c, "a", i32, "zzz", i32);
        T_ASSERT(!tc_sem_assignable(&c, from, to));
        T_ASSERT(tc_sem_explain(&c, from, to, buf, sizeof buf) >= 1);
        T_ASSERT(strstr(buf, "'zzz'") != NULL);
        T_ASSERT(strstr(buf, "missing") != NULL);
    }

    /* ---- array element, through the covariance rule ----------------------- */
    {
        tc_sem *from = tc_sem_array(&c, byte);
        tc_sem *to   = tc_sem_array(&c, i32);
        T_ASSERT(!tc_sem_assignable(&c, from, to));      /* byte[] is NOT int[] */
        T_ASSERT(tc_sem_explain(&c, from, to, buf, sizeof buf) >= 2);
        T_ASSERT(strstr(buf, "array element") != NULL);
        T_ASSERT(strstr(buf, "implicitly") != NULL);
    }

    /* ---- nullable → non-nullable says how to fix it ----------------------- */
    {
        tc_sem *from = tc_sem_nullable(&c, i32);
        T_ASSERT(!tc_sem_assignable(&c, from, i32));
        T_ASSERT(tc_sem_explain(&c, from, i32, buf, sizeof buf) >= 1);
        T_ASSERT(strstr(buf, "null") != NULL);
        T_ASSERT(strstr(buf, "narrow") != NULL);         /* actionable, not just a verdict */
    }

    /* ---- int/uint never mix ---------------------------------------------- */
    {
        tc_sem *u = tc_sem_prim(&c, TCS_UINT);
        T_ASSERT(!tc_sem_assignable(&c, i32, u));
        T_ASSERT(tc_sem_explain(&c, i32, u, buf, sizeof buf) >= 1);
        T_ASSERT(strstr(buf, "as uint") != NULL);
    }

    /* ---- assignable types produce NO chain (nothing to explain) ---------- */
    {
        tc_sem *opt = tc_sem_nullable(&c, i32);
        T_ASSERT(tc_sem_assignable(&c, i32, opt));       /* T -> T? */
        T_ASSERT_EQ_I(tc_sem_explain(&c, i32, opt, buf, sizeof buf), 0);
        T_ASSERT_EQ_S(buf, "");
    }

    /* ---- VARIANCE, pinned by test rather than only by prose --------------
     * typec's variant type constructors are fixed by the spec, so variance is a rule, not a
     * measurement. These assert the rule so a refactor cannot quietly
     * change it, and so the one genuinely surprising case — width subtyping IS covariant
     * inside arrays, while numeric conversion is NOT — is stated executably. */
    {
        /* Structural width subtyping is INVARIANT in a MUTABLE position.
         * It was covariant, justified by field coloring — correct for reads, unsound for
         * writes, because narrowing aliases the storage. */
        tc_sem *big   = mk_struct(&c, "a", i32, "b", str);
        const char *fn1[1] = { "a" }; int fl1[1] = { 1 }; tc_sem *m1[1] = { i32 };
        tc_sem *small = tc_sem_struct(&c, fn1, fl1, m1, 1);
        T_ASSERT(tc_sem_assignable(&c, big, small));                        /* depth 0: still fine */
        T_ASSERT(!tc_sem_assignable(&c, tc_sem_array(&c, big),
                                        tc_sem_array(&c, small)));         /* array element: no */
        T_ASSERT(!tc_sem_assignable(&c, tc_sem_array(&c, small),
                                        tc_sem_array(&c, big)));           /* nor the reverse */
        T_ASSERT(!tc_sem_assignable(&c, mk_struct(&c, "f", big,   "g", i32),
                                        mk_struct(&c, "f", small, "g", i32)));  /* struct field: no */
        /* An IMMUTABLE position stays covariant: a nullable payload has no independently
         * assignable sub-location, so there is no alias to write through. */
        T_ASSERT(tc_sem_assignable(&c, tc_sem_nullable(&c, big),
                                       tc_sem_nullable(&c, small)));

        /* numbers never convert implicitly — at depth 0 or in any nested position */
        T_ASSERT(!tc_sem_assignable(&c, byte, i32));
        T_ASSERT(!tc_sem_assignable(&c, tc_sem_array(&c, byte),
                                        tc_sem_array(&c, i32)));
        T_ASSERT(!tc_sem_assignable(&c, tc_sem_nullable(&c, byte),
                                        tc_sem_nullable(&c, i32)));

        /* A function cannot require a narrower input than its target promises. */
        tc_sem *p_big[1]   = { big };
        tc_sem *p_small[1] = { small };
        tc_sem *f_big_to_big     = tc_sem_function(&c, p_big,   1, big,   0);
        tc_sem *f_small_to_big   = tc_sem_function(&c, p_small, 1, big,   0);
        tc_sem *f_big_to_small   = tc_sem_function(&c, p_big,   1, small, 0);
        T_ASSERT(!tc_sem_assignable(&c, f_big_to_big, f_small_to_big));     /* input too narrow */
        T_ASSERT(tc_sem_assignable(&c, f_big_to_big, f_big_to_small));      /* return covariant */
    }

    /* ---- a tiny buffer must say it was cut, not end mid-thought ---------- */
    {
        tc_sem *inner_from = mk_struct(&c, "a", byte, "name", str);
        tc_sem *inner_to   = mk_struct(&c, "a", i32,  "name", str);
        tc_sem *from = mk_struct(&c, "origin", inner_from, "tag", i32);
        tc_sem *to   = mk_struct(&c, "origin", inner_to,   "tag", i32);
        char tiny[48];
        int frames = tc_sem_explain(&c, from, to, tiny, sizeof tiny);
        T_ASSERT(frames >= 1);
        T_ASSERT(strlen(tiny) < sizeof tiny);            /* never overruns */
    }

    terminal_contract_relations();
    strict_symbolic_relations(&c);
    nominal_callback_relations();
    function_contract_relations(&c);
    function_permission_relations();
    const_relations(&c);
    const_relation_dags(&c);
    ordered_struct_prefixes(&c);
    prefix_callable_contracts(&c);
    tc_sem_ctx_destroy(&c);
    tc_arena_destroy(&a);
}
