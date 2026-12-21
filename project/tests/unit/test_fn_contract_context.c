#include "tc_chk.h"
#include "tc_cg.h"
#include "tc_pool.h"
#include "tc_unit.h"

static tc_sem *contract_type(tc_check *cc, const char *name) {
    tc_type type = { .kind = TC_T_NAME, .name = name, .namelen = (int)strlen(name) };
    return tc_lower_type_scoped(cc->sem, cc->scope, &type);
}

static void contract_names(tc_check *cc) {
    tc_sem *point = contract_type(cc, "Point"), *wide = contract_type(cc, "Wide");
    tc_sem *nullable = tc_sem_nullable(cc->sem, point);
    tc_sem *params[] = { nullable, nullable };
    tc_sem *boolean = tc_sem_prim(cc->sem, TCS_BOOL), *integer = tc_sem_prim(cc->sem, TCS_INT);
    uint8_t first_mut[] = { 1, 0 }, second_mut[] = { 0, 1 };
    tc_sem *types[12];
    types[0] = tc_sem_function(cc->sem, params, 2, boolean, 0);
    types[1] = tc_sem_function(cc->sem, params, 2, integer, 0);
    types[2] = tc_sem_function(cc->sem, params, 2, boolean, 1);
    types[3] = tc_sem_function_contract(cc->sem, params, 2, boolean, 0, first_mut, -1, NULL);
    types[4] = tc_sem_function_contract(cc->sem, params, 2, boolean, 0, second_mut, -1, NULL);
    types[5] = tc_sem_function_contract(cc->sem, params, 2, boolean, 0, NULL, 0, point);
    types[6] = tc_sem_function_contract(cc->sem, params, 2, boolean, 0, NULL, 1, point);
    types[7] = tc_sem_function_contract(cc->sem, params, 2, boolean, 0, NULL, 0, wide);
    types[8] = tc_sem_function_contract(cc->sem, params, 2, boolean, 1, first_mut, 0, point);
    types[9] = tc_sem_array(cc->sem, types[3]);
    types[10] = tc_sem_array(cc->sem, types[4]);
    tc_sem *recursive = contract_type(cc, "Recursive");
    types[11] = member_type(cc, NULL, recursive, "check", 5);
    T_ASSERT(types[11] && types[11]->kind == TCS_FUNCTION);
    T_ASSERT(tc_sem_guard_type(types[11]) == recursive);
    tc_sem *equivalent = tc_sem_function_contract(cc->sem, params, 2, boolean, 0, first_mut, -1, NULL);
    T_ASSERT(equivalent == types[3]);

    char displayed[12][512];
    for (int i = 0; i < 12; i++) {
        tc_sem_to_string(types[i], displayed[i], sizeof displayed[i]);
        for (int j = 0; j < i; j++) T_ASSERT(strcmp(displayed[i], displayed[j]) != 0);
    }
    T_ASSERT(strstr(displayed[3], "mut ") != NULL);
    T_ASSERT(strstr(displayed[5], " is ") != NULL);
    char repeated[512]; tc_sem_to_string(equivalent, repeated, sizeof repeated);
    T_ASSERT_EQ_S(repeated, displayed[3]);

    tc_decl generic = { .kind = TC_D_FN, .name = "identity", .namelen = 8 };
    atomic_init(&generic.fn_overload_ord, 0);
    const char *names[2][12], *method_names[2][12];
    int lengths[2][12], method_lengths[2][12];
    tc_decl owner = { .kind = TC_D_TYPE, .name = "Owner", .namelen = 5 };
    tc_method generic_method = { .name = "apply", .namelen = 5 };
    for (int order = 0; order < 2; order++) {
        mono_reg registry = { .arena = cc->sem->arena };
        tc_mutex_init(&registry.lock);
        cg_ctx cg = { .arena = cc->sem->arena, .cc = cc, .mono = &registry };
        for (int step = 0; step < 12; step++) {
            int i = order ? 11 - step : step;
            tc_gbind binding = { .name = "F", .len = 1, .type = types[i] };
            names[order][i] = mono_get(&cg, &generic, &binding, 1, &lengths[order][i]);
            T_ASSERT_EQ_I(lengths[order][i], strlen(names[order][i]));
            method_names[order][i] = mono_method_get(&cg, &owner, "Owner", 5, &generic_method,
                                                    NULL, 0, &binding, 1, &method_lengths[order][i]);
            T_ASSERT_EQ_I(method_lengths[order][i], strlen(method_names[order][i]));
        }
        for (int i = 0; i < 12; i++) for (int j = 0; j < i; j++) {
            T_ASSERT(strcmp(names[order][i], names[order][j]) != 0);
            T_ASSERT(strcmp(method_names[order][i], method_names[order][j]) != 0);
        }
        tc_gbind same = { .name = "F", .len = 1, .type = equivalent };
        int same_length;
        T_ASSERT_EQ_S(mono_get(&cg, &generic, &same, 1, &same_length), names[order][3]);
        T_ASSERT_EQ_I(same_length, lengths[order][3]);
        T_ASSERT_EQ_S(mono_method_get(&cg, &owner, "Owner", 5, &generic_method,
                                      NULL, 0, &same, 1, &same_length), method_names[order][3]);
        T_ASSERT_EQ_I(same_length, method_lengths[order][3]);
        T_ASSERT_EQ_I(registry.n, 24);
        free(registry.insts);
        tc_mutex_destroy(&registry.lock);
    }
    for (int i = 0; i < 12; i++) {
        T_ASSERT_EQ_S(names[0][i], names[1][i]);
        T_ASSERT_EQ_S(method_names[0][i], method_names[1][i]);
    }
    const char *overloads[] = { "consume" }; int overload_lengths[] = { 7 };
    tc_ir_program program = { .ovl_names = overloads, .ovl_lens = overload_lengths, .novl = 1 };
    const char *signatures[] = {
        "fn(a: Point?, b: Point?) -> bool",
        "fn(a: Point?, b: Point?) -> int",
        "cfn(a: Point?, b: Point?) -> bool",
        "fn(mut a: Point?, b: Point?) -> bool",
        "fn(a: Point?, mut b: Point?) -> bool",
        "fn(a: Point?, b: Point?) -> a is Point",
        "fn(a: Point?, b: Point?) -> b is Point",
        "fn(a: Point?, b: Point?) -> a is Wide",
        "cfn(mut a: Point?, b: Point?) -> a is Point",
        "fn(mut a: Point?, b: Point?) -> bool",
        "fn(a: Point?, mut b: Point?) -> bool",
        "fn(p: Recursive?) -> p is Recursive"
    };
    const char *dispatch[12];
    for (int i = 0; i < 12; i++) {
        tc_parser parser;
        tc_parser_init(&parser, cc->sem->arena, "contract-signature.tc", signatures[i], strlen(signatures[i]));
        tc_type *argument = tc_parse_type_toplevel(&parser);
        T_ASSERT_EQ_I(parser.errors, 0);
        tc_type array = { .kind = TC_T_ARRAY, .of = argument };
        if (i == 9 || i == 10) argument = &array;
        T_ASSERT(tc_lower_type_scoped(cc->sem, cc->scope, argument) == types[i]);
        tc_param parameter = { .name = "callback", .namelen = 8, .type = argument };
        tc_method method = { .name = "consume", .namelen = 7, .params = &parameter, .nparams = 1 };
        int length;
        dispatch[i] = method_key_r(&program, cc->sem->arena, cc, &method, &length);
        T_ASSERT_EQ_I(length, strlen(dispatch[i]));
        for (int j = 0; j < i; j++) T_ASSERT(strcmp(dispatch[i], dispatch[j]) != 0);
        int repeated_length;
        T_ASSERT_EQ_S(method_key_r(&program, cc->sem->arena, cc, &method, &repeated_length), dispatch[i]);
        T_ASSERT_EQ_I(length, repeated_length);
    }
}

static void contract_dispatch_limits(tc_check *cc) {
    const char *names[] = { "consume" }; int lengths[] = { 7 };
    tc_ir_program program = { .ovl_names = names, .ovl_lens = lengths, .novl = 1 };
    tc_type integer = { .kind = TC_T_NAME, .name = "int", .namelen = 3 };
    tc_type string = { .kind = TC_T_NAME, .name = "string", .namelen = 6 };
    tc_param params[65] = {0};
    for (int i = 0; i < 65; i++) params[i].type = &integer;
    tc_method method = { .name = "consume", .namelen = 7, .params = params, .nparams = 65 };
    int first_length, second_length;
    const char *first = method_key_r(&program, cc->sem->arena, cc, &method, &first_length);
    params[64].type = &string;
    const char *second = method_key_r(&program, cc->sem->arena, cc, &method, &second_length);
    T_ASSERT(strcmp(first, second) != 0);
    T_ASSERT_EQ_I(first_length, strlen(first));
    T_ASSERT_EQ_I(second_length, strlen(second));

    tc_type *argument_types[96]; tc_param argument_metadata[96] = {0};
    for (int i = 0; i < 96; i++) {
        argument_types[i] = &integer;
        argument_metadata[i].type = &integer;
    }
    tc_type callback = { .kind = TC_T_FN, .list = argument_types, .nlist = 96,
                         .fn_params = argument_metadata, .ret = &integer };
    params[0].type = &callback; method.nparams = 1;
    first = method_key_r(&program, cc->sem->arena, cc, &method, &first_length);
    argument_metadata[95].is_mut = 1;
    second = method_key_r(&program, cc->sem->arena, cc, &method, &second_length);
    T_ASSERT(strcmp(first, second) != 0);
    T_ASSERT_EQ_I(first_length, strlen(first));
    T_ASSERT_EQ_I(second_length, strlen(second));

    tc_type plain = { .kind = TC_T_FN, .ret = &integer };
    tc_type array = { .kind = TC_T_ARRAY, .of = &plain };
    params[0].type = &array;
    first = method_key_r(&program, cc->sem->arena, cc, &method, &first_length);
    tc_type integers = { .kind = TC_T_ARRAY, .of = &integer };
    tc_type returns_array = { .kind = TC_T_FN, .ret = &integers };
    params[0].type = &returns_array;
    second = method_key_r(&program, cc->sem->arena, cc, &method, &second_length);
    T_ASSERT(strcmp(first, second) != 0);

    const char *aliases[] = { "fn(p: Point) -> int", "fn(p: { x: int }) -> int" };
    const char *keys[2];
    for (int i = 0; i < 2; i++) {
        tc_parser parser;
        tc_parser_init(&parser, cc->sem->arena, "dispatch-alias.tc", aliases[i], strlen(aliases[i]));
        params[0].type = tc_parse_type_toplevel(&parser);
        T_ASSERT_EQ_I(parser.errors, 0);
        keys[i] = method_key_r(&program, cc->sem->arena, cc, &method, &first_length);
    }
    T_ASSERT_EQ_S(keys[0], keys[1]);
    T_ASSERT_EQ_I(cc->errors, 0);
}

static const char *contract_origin_name(tc_check *cc, tc_sem *type) {
    tc_decl generic = { .kind = TC_D_FN, .name = "origin", .namelen = 6 };
    atomic_init(&generic.fn_overload_ord, 0);
    mono_reg registry = { .arena = cc->sem->arena };
    tc_mutex_init(&registry.lock);
    cg_ctx cg = { .arena = cc->sem->arena, .cc = cc, .mono = &registry };
    tc_gbind binding = { .name = "T", .len = 1, .type = type };
    int length;
    const char *name = mono_get(&cg, &generic, &binding, 1, &length);
    T_ASSERT(name != NULL);
    if (name) T_ASSERT_EQ_I(length, strlen(name));
    free(registry.insts);
    tc_mutex_destroy(&registry.lock);
    return name ? name : "";
}

static const char *contract_origin_result(tc_check *cc, tc_sem *result) {
    T_ASSERT(result != NULL);
    if (!result) return "";
    return contract_origin_name(cc, tc_sem_function(cc->sem, NULL, 0, result, 0));
}

static void contract_origin_names(void) {
    const char *path = "origin-names.tc";
    const char *source =
        "type A = class { fn p()->int=1 fn q()->int=2 }\n"
        "type B = class { fn p()->int=1 fn q()->int=2 fn r()->int=3 }\n"
        "type C = class { fn p()->int=1 fn r()->int=3 }\n";
    tc_arena arenas[2]; tc_sem_ctx contexts[2];
    const char *pair_names[2] = {"", ""}, *nested_names[2] = {"", ""};
    for (int reverse = 0; reverse < 2; reverse++) {
        tc_arena *arena = &arenas[reverse]; tc_sem_ctx *sem = &contexts[reverse];
        tc_arena_init(arena, 4096);
        tc_parser parser; tc_parser_init(&parser, arena, path, source, strlen(source));
        tc_module *module = tc_parse_module(&parser);
        T_ASSERT_EQ_I(parser.errors, 0);
        for (int i = 0; i < module->ndecls; i++) module->decls[i]->src_path = path;
        tc_sem_ctx_init(sem, arena);
        tc_scope_prefer_src(NULL, NULL);
        tc_scope *scope = tc_resolve_module(arena, module);
        tc_check cc; tc_check_init(&cc, sem, scope, path);
        tc_check_module(&cc, module);
        T_ASSERT_EQ_I(cc.errors, 0);
        tc_scope_prefer_src(path, module);
        tc_sem *a = contract_type(&cc, "A"), *b = contract_type(&cc, "B"), *c = contract_type(&cc, "C");
        tc_sem *ab = class_iface_lub(&cc, reverse ? b : a, reverse ? a : b);
        T_ASSERT(ab && ab->kind == TCS_NOMINAL);
        if (!ab) { tc_check_dispose(&cc); continue; }
        pair_names[reverse] = contract_origin_result(&cc, ab);
        tc_sem *nested = class_iface_lub(&cc, reverse ? c : ab, reverse ? ab : c);
        T_ASSERT(nested && nested->kind == TCS_NOMINAL);
        nested_names[reverse] = contract_origin_result(&cc, nested);
        tc_sem *bc = class_iface_lub(&cc, b, c);
        tc_sem *different_group = class_iface_lub(&cc, a, bc);
        T_ASSERT(strcmp(nested_names[reverse], contract_origin_result(&cc, different_group)) != 0);

        tc_sem *integer = tc_sem_prim(sem, TCS_INT), *array = integer;
        for (int i = 0; i < 32; i++) array = tc_sem_array(sem, array);
        T_ASSERT(!array->contains_function);
        T_ASSERT(strstr(contract_origin_name(&cc, array), "$F") == NULL);

        /* Mid-inference joins escape without entering the pair cache. */
        tc_decl *da = a->decl, *db = b->decl;
        tc_method saved_a = da->aliased->methods[0], saved_b = db->aliased->methods[0];
        da->aliased->methods[0].ret = NULL;
        da->aliased->methods[0].sem_ret = NULL;
        da->aliased->methods[0].inferring = 1;
        db->aliased->methods[0].ret = NULL;
        db->aliased->methods[0].sem_ret = NULL;
        db->aliased->methods[0].inferring = 1;
        int saved_provisional = tl_provisional;
        sem->nifaces = 0;
        tc_sem *provisional = class_iface_lub(&cc, a, b), *opposite = class_iface_lub(&cc, b, a);
        T_ASSERT_EQ_I(sem->nifaces, 0);
        T_ASSERT(provisional && opposite);
        if (provisional && opposite) {
            T_ASSERT(((tc_decl *)provisional->decl)->common_origin != NULL);
            T_ASSERT_EQ_S(contract_origin_result(&cc, provisional), contract_origin_result(&cc, opposite));
        }
        da->aliased->methods[0] = saved_a; db->aliased->methods[0] = saved_b;
        tl_provisional = saved_provisional;

        /* Duplicated source DAG nodes must name identically to shared nodes. */
        enum { DEPTH = 256 };
        tc_decl *left = tc_arena_alloc(arena, DEPTH * sizeof(*left));
        tc_decl *right = tc_arena_alloc(arena, DEPTH * sizeof(*right));
        tc_sem_iface *lp = tc_arena_alloc(arena, DEPTH * sizeof(*lp));
        tc_sem_iface *rp = tc_arena_alloc(arena, DEPTH * sizeof(*rp));
        tc_type interface = { .kind = TC_T_INTERFACE };
        for (int i = 0; i < DEPTH; i++) {
            left[i] = (tc_decl){ .kind = TC_D_TYPE, .aliased = &interface, .name = "left display", .namelen = 12,
                                 .common_origin = &lp[i] };
            right[i] = left[i]; right[i].name = "right display"; right[i].namelen = 13; right[i].common_origin = &rp[i];
            const tc_decl *l = i ? &left[i - 1] : ab->decl;
            const tc_decl *r = i ? &right[i - 1] : ab->decl;
            lp[i] = (tc_sem_iface){ l, l, &left[i] };
            rp[i] = (tc_sem_iface){ r, r, &right[i] };
        }
        tc_sem *left_type = tc_sem_nominal(sem, &left[DEPTH - 1], "left display", 12);
        tc_sem *right_type = tc_sem_nominal(sem, &right[DEPTH - 1], "right display", 13);
        T_ASSERT_EQ_S(contract_origin_result(&cc, left_type), contract_origin_result(&cc, right_type));

        /* Equal display strings cannot certify two unrelated result declarations. */
        tc_decl fake[2] = {
            { .kind = TC_D_TYPE, .name = "common(A, B)", .namelen = 12, .src_path = "one.tc", .aliased = &interface },
            { .kind = TC_D_TYPE, .name = "common(A, B)", .namelen = 12, .src_path = "two.tc", .aliased = &interface }
        };
        tc_sem *fake_types[2]; tc_method methods[2][2]; tc_type bodies[2]; tc_decl owners[2]; tc_sem *owner_types[2];
        for (int i = 0; i < 2; i++) {
            fake_types[i] = tc_sem_nominal(sem, &fake[i], fake[i].name, fake[i].namelen);
            methods[i][0] = (tc_method){ .name = "get", .namelen = 3, .sem_ret = fake_types[i] };
            methods[i][1] = (tc_method){ .name = "tag", .namelen = 3, .sem_ret = integer };
            bodies[i] = (tc_type){ .kind = TC_T_CLASS, .methods = methods[i], .nmethods = 2 };
            owners[i] = (tc_decl){ .kind = TC_D_TYPE, .name = i ? "Right" : "Left", .namelen = i ? 5 : 4,
                                   .src_path = path, .aliased = &bodies[i] };
            owner_types[i] = tc_sem_nominal(sem, &owners[i], owners[i].name, owners[i].namelen);
        }
        T_ASSERT(strcmp(contract_origin_result(&cc, fake_types[0]), contract_origin_result(&cc, fake_types[1])) != 0);
        tc_sem *shared = class_iface_lub(&cc, owner_types[0], owner_types[1]);
        T_ASSERT(shared && shared->kind == TCS_NOMINAL);
        if (shared) {
            tc_type *body = ((tc_decl *)shared->decl)->aliased;
            T_ASSERT_EQ_I(body->nmethods, 1);
            T_ASSERT(body->nmethods && name_eq(body->methods[0].name, body->methods[0].namelen, "tag", 3));
        }
        tc_check_dispose(&cc);
        tc_scope_prefer_src(NULL, NULL);
    }
    T_ASSERT_EQ_S(pair_names[0], pair_names[1]);
    T_ASSERT_EQ_S(nested_names[0], nested_names[1]);
    for (int i = 0; i < 2; i++) { tc_sem_ctx_destroy(&contexts[i]); tc_arena_destroy(&arenas[i]); }
}

static void contract_name_graphs(void) {
    tc_arena arenas[2]; tc_sem_ctx contexts[2];
    tc_decl ns_a = { .kind = TC_D_NAMESPACE, .name = "Alpha", .namelen = 5 };
    tc_decl ns_b = { .kind = TC_D_NAMESPACE, .name = "Beta", .namelen = 4 };
    tc_type class_body = { .kind = TC_T_CLASS };
    tc_decl declarations[] = {
        { .kind = TC_D_TYPE, .name = "Thing", .namelen = 5, .src_path = "first.tc", .line = 2,
          .parent_ns = &ns_a, .aliased = &class_body },
        { .kind = TC_D_TYPE, .name = "Thing", .namelen = 5, .src_path = "first.tc", .line = 2,
          .parent_ns = &ns_b, .aliased = &class_body },
        { .kind = TC_D_TYPE, .name = "Thing", .namelen = 5, .src_path = "second.tc", .line = 2,
          .parent_ns = &ns_a, .aliased = &class_body }
    };
    tc_decl generic = { .kind = TC_D_FN, .name = "graph", .namelen = 5 };
    atomic_init(&generic.fn_overload_ord, 0);
    const char *names[2][10];
    for (int context = 0; context < 2; context++) {
        tc_arena_init(&arenas[context], 4096);
        tc_sem_ctx_init(&contexts[context], &arenas[context]);
        tc_sem_ctx *sem = &contexts[context];
        if (context) (void)tc_sem_named(sem, "Unrelated", 9);
        tc_sem *integer = tc_sem_prim(sem, TCS_INT), *boolean = tc_sem_prim(sem, TCS_BOOL);
        tc_sem *params[65]; uint8_t permissions[65] = {0};
        for (int i = 0; i < 65; i++) params[i] = integer;
        permissions[64] = 1;
        tc_sem *types[10];
        types[0] = tc_sem_function(sem, params, 65, integer, 0);
        types[1] = tc_sem_function_contract(sem, params, 65, integer, 0, permissions, -1, NULL);
        uint8_t mut = 1;
        tc_sem *plain = tc_sem_function(sem, &integer, 1, boolean, 0);
        tc_sem *mutable = tc_sem_function_contract(sem, &integer, 1, boolean, 0, &mut, -1, NULL);
        for (int layer = 0; layer < 32; layer++) {
            tc_sem *plain_pair[] = { plain, plain }, *mutable_pair[] = { mutable, mutable };
            plain = tc_sem_tuple(sem, plain_pair, 2);
            mutable = tc_sem_tuple(sem, mutable_pair, 2);
        }
        types[2] = tc_sem_function(sem, &plain, 1, boolean, 0);
        types[3] = tc_sem_function(sem, &mutable, 1, boolean, 0);
        tc_sem *nominals[3];
        for (int step = 0; step < 3; step++) {
            int i = context ? 2 - step : step;
            nominals[i] = tc_sem_nominal(sem, &declarations[i], "Thing", 5);
            types[i + 4] = tc_sem_function(sem, &nominals[i], 1, boolean, 0);
        }
        tc_sem *union_members[] = { nominals[context], nominals[1 - context] };
        tc_sem *union_type = tc_sem_union(sem, union_members, 2);
        tc_sem *union_params[] = { union_type, union_type };
        types[8] = tc_sem_function(sem, union_params, 2, union_type, 0);
        const char *field_names[] = { "left", "right" }; int field_lengths[] = { 4, 5 };
        tc_sem *structures[2], *shared_callback = tc_sem_function(sem, &integer, 1, boolean, 0);
        for (int step = 0; step < 2; step++) {
            int i = context ? 1 - step : step;
            structures[i] = tc_sem_struct(sem, &field_names[i], &field_lengths[i], &shared_callback, 1);
        }
        tc_sem *join_type = tc_sem_join(sem, structures, 2);
        tc_sem *join_params[] = { join_type, join_type };
        types[9] = tc_sem_function(sem, join_params, 2, join_type, 0);
        const char *literals[] = { context ? "b" : "a", context ? "a" : "b" };
        int lengths[] = { 1, 1 };
        tc_type string_set = { .kind = TC_T_STRENUM, .senum = literals, .senumlens = lengths, .nsenum = 2 };
        tc_sem *literal_type = tc_lower_type(sem, &string_set);
        types[7] = tc_sem_function(sem, &literal_type, 1, boolean, 0);
        mono_reg registry = { .arena = &arenas[context] };
        tc_mutex_init(&registry.lock);
        cg_ctx cg = { .arena = &arenas[context], .mono = &registry };
        for (int step = 0; step < 10; step++) {
            int i = context ? 9 - step : step;
            tc_gbind binding = { .name = "F", .len = 1, .type = types[i] };
            int length;
            names[context][i] = mono_get(&cg, &generic, &binding, 1, &length);
            T_ASSERT_EQ_I(length, strlen(names[context][i]));
        }
        for (int i = 0; i < 10; i++) for (int j = 0; j < i; j++)
            T_ASSERT(strcmp(names[context][i], names[context][j]) != 0);
        T_ASSERT_EQ_I(registry.n, 10);
        free(registry.insts);
        tc_mutex_destroy(&registry.lock);
    }
    for (int i = 0; i < 10; i++) T_ASSERT_EQ_S(names[0][i], names[1][i]);
    for (int context = 0; context < 2; context++) {
        tc_sem_ctx_destroy(&contexts[context]);
        tc_arena_destroy(&arenas[context]);
    }
}

static void contract_named_discovery(tc_check *cc) {
    tc_scope *saved = cc->scope;
    cc->scope = tc_scope_new(cc->sem->arena, saved);
    tc_sem *point = contract_type(cc, "Point");
    tc_scope_add(cc->scope, TC_SYM_GENERIC, "T", 1, NULL)->type = point;
    tc_sem *parameter = tc_sem_named(cc->sem, "T", 1);
    tc_sem *free_parameter = tc_sem_named(cc->sem, "Free", 4);
    tc_sem *input = tc_sem_nullable(cc->sem, point);
    tc_sem *boolean = tc_sem_prim(cc->sem, TCS_BOOL);
    tc_sem *guard = tc_sem_function_contract(cc->sem, &input, 1, boolean, 0, NULL, 0, parameter);
    tc_sem *free_guard = tc_sem_function_contract(cc->sem, &input, 1, boolean, 0, NULL, 0, free_parameter);
    tc_sem *deep = guard, *dag = guard, *absent = point;
    for (int i = 0; i < 64; i++) deep = tc_sem_function(cc->sem, NULL, 0, deep, 0);
    for (int i = 0; i < 20; i++) {
        tc_sem *children[] = { dag, dag }, *plain[] = { absent, absent };
        dag = tc_sem_tuple(cc->sem, children, 2);
        absent = tc_sem_tuple(cc->sem, plain, 2);
    }
    tc_sem *present[] = { guard, deep, dag };
    for (int i = 0; i < 3; i++) {
        T_ASSERT(names_scope_param(cc, present[i], 0));
        T_ASSERT(sem_mentions_named(present[i], "T", 1, 0));
        T_ASSERT(sem_mentions_named_structurally(present[i], "T", 1, 0));
        T_ASSERT(sem_has_named(present[i], 0));
        T_ASSERT(scope_param_in(cc, present[i], 0) == parameter);
        T_ASSERT(!sem_mentions_named(present[i], "Missing", 7, 0));
        T_ASSERT(!sem_mentions_named_structurally(present[i], "Missing", 7, 0));
    }
    T_ASSERT(sem_has_named(free_guard, 0));
    T_ASSERT(sem_mentions_named(free_guard, "Free", 4, 0));
    T_ASSERT(sem_mentions_named_structurally(free_guard, "Free", 4, 0));
    T_ASSERT(!names_scope_param(cc, free_guard, 0));
    T_ASSERT(scope_param_in(cc, free_guard, 0) == NULL);
    T_ASSERT(!names_scope_param(cc, absent, 0));
    T_ASSERT(!sem_mentions_named(absent, "T", 1, 0));
    T_ASSERT(!sem_mentions_named_structurally(absent, "T", 1, 0));
    T_ASSERT(!sem_has_named(absent, 0));
    T_ASSERT(scope_param_in(cc, absent, 0) == NULL);
    T_ASSERT(sem_mentions_named(parameter, "T", 1, 0));
    T_ASSERT(!sem_mentions_named_structurally(parameter, "T", 1, 0));
    T_ASSERT(sem_mentions_named_structurally(parameter, "T", 1, 1));
    cc->scope = saved;
}

typedef struct {
    tc_sem_ctx *sem;
    tc_scope *scope;
    tc_decl *readonly_owner;
} contract_proof_context;

static tc_sem *contract_proof_type(void *user, tc_decl *owner, tc_sem *self_binding, tc_type *type) {
    contract_proof_context *c = user;
    tc_scope *scope = tc_scope_new(c->sem->arena, c->scope);
    tc_scope_add(scope, TC_SYM_GENERIC, "Self", 4, NULL);
    tc_sem *result = tc_lower_type_scoped(c->sem, scope, type);
    tc_gbind self = { "Self", 4, self_binding };
    if (self_binding) result = tc_subst(c->sem, result, &self, 1);
    if (owner == c->readonly_owner && type && type->kind == TC_T_NULLABLE)
        result = tc_sem_const(c->sem, result);
    return result;
}

static tc_decl *contract_proof_decl(tc_module *module, const char *name) {
    for (int i = 0; i < module->ndecls; i++)
        if (module->decls[i]->namelen == (int)strlen(name) &&
            !memcmp(module->decls[i]->name, name, strlen(name))) return module->decls[i];
    return NULL;
}

static void contract_nominal_proofs(void) {
    static const char source[] =
        "type Generic<T> = interface { fn get() -> T, fn take(v: T) -> int }\n"
        "type Integer = interface { fn get() -> int, fn take(v: int) -> int }\n"
        "type ExactA<T> = interface { fn next() -> ExactA<T> }\n"
        "type ExactB<T> = interface { fn next() -> ExactB<T> }\n"
        "type FixedA<T> = interface { fn next() -> FixedA<int> }\n"
        "type FixedB<T> = interface { fn next() -> FixedB<int> }\n"
        "type GrowA<T> = interface { fn next() -> GrowA<T[]>, fn value() -> T }\n"
        "type GrowB<T> = interface { fn next() -> GrowB<T[]>, fn value() -> T }\n"
        "type AlphaGrow<V> = interface { fn next() -> AlphaGrow<V[]>, fn value() -> V }\n"
        "type NullableGrow<T> = interface { fn next() -> NullableGrow<T?>, fn value() -> T }\n"
        "type ConstantGrow<T> = interface { fn next() -> ConstantGrow<int[]>, fn value() -> T }\n"
        "type CoincideA<T> = interface { fn next() -> CoincideA<T[]>, fn value() -> int }\n"
        "type CoincideB<T> = interface { fn next() -> CoincideB<T[]>, fn value() -> T }\n"
        "type MutualA<T> = interface { fn next() -> MutualC<T[]>, fn value() -> T }\n"
        "type MutualC<T> = interface { fn next() -> MutualA<T[]>, fn value() -> T }\n"
        "type MutualB<T> = interface { fn next() -> MutualD<T[]>, fn value() -> T }\n"
        "type MutualD<T> = interface { fn next() -> MutualB<T[]>, fn value() -> T }\n"
        "type WrongA<T> = interface { fn next() -> WrongA<T[]>, fn value() -> string }\n"
        "type WrongB<T> = interface { fn next() -> WrongB<T[]>, fn value() -> int }\n"
        "type CloneC = class { fn clone() -> CloneD = new CloneD() }\n"
        "type CloneD = class { fn clone() -> CloneD = this }\n"
        "type CloneSelf = interface { fn clone() -> Self }\n"
        "type CloneOrdinary = interface { fn clone() -> CloneSelf }\n"
        "type HiddenGood = interface { fn clone() -> Self }\n"
        "type HiddenBad = interface { fn clone() -> HiddenBad }\n"
        "type HiddenConcrete = class { fn clone() -> Self = this }\n"
        "type HiddenNullable = interface { fn clone() -> Self? }\n"
        "type HiddenArray = interface { fn clone() -> Self[] }\n"
        "type HiddenArrayGood = interface { fn clone() -> Self[] }\n"
        "type HiddenArrayBad = interface { fn clone() -> HiddenArrayBad[] }\n"
        "type StaticCount = class { static fn count() -> int = 1 }\n"
        "type InstanceCount = class { fn count() -> int = 1 }\n"
        "type Count = interface { fn count() -> int }\n"
        "type Point = struct { x: int }\n"
        "type ReadonlyInput = interface { fn take(p: Point?) -> int }\n"
        "type WritableInput = interface { fn take(p: Point?) -> int }\n"
        "type CaptureParent<U> = impl () { fn clone() -> Self = this fn own(value: U) -> U = value }\n"
        "type CaptureHost<U> = class CaptureParent<int> { fn retain(value: U) -> U = value fn data() -> string = \"ok\" }\n"
        "type CaptureNeed<U> = interface { fn clone() -> Self, fn data() -> U }\n"
        "type CaptureSafe<V> = interface { fn clone() -> Self, fn data() -> V }\n"
        "type AcyclicA<T> = interface { fn value() -> int }\n"
        "type AcyclicB<T> = interface { fn value() -> T }\n"
        "type SettleA<T> = interface { fn value() -> int, fn next() -> SettleA<int> }\n"
        "type SettleB<T> = interface { fn value() -> T, fn next() -> SettleB<int> }\n"
        "type SettleArrayA<T> = interface { fn value() -> int[], fn next() -> SettleArrayA<int[]>, fn extra(value: T) -> T }\n"
        "type SettleArrayB<T> = interface { fn value() -> T, fn next() -> SettleArrayB<int[]> }\n"
        "type DelayA<X, Y> = interface { fn next() -> DelayA<Y, int>, fn value() -> X }\n"
        "type DelayB<X, Y> = interface { fn next() -> DelayB<Y, string>, fn value() -> X }\n"
        "type CloneGrowA<T> = class { fn clone() -> CloneGrowA<int> = new CloneGrowA<int>() fn next() -> CloneGrowA<T[]> = new CloneGrowA<T[]>() }\n"
        "type CloneGrowB<T> = interface { fn clone() -> Self, fn next() -> CloneGrowB<T[]> }\n"
        "type CacheI = interface { fn next() -> CacheI, fn bad() -> string }\n"
        "type CacheA = interface { fn next() -> CacheB, fn bad() -> int }\n"
        "type CacheB = interface { fn next() -> CacheA, fn bad() -> string }\n"
        "type CacheRoot = interface { fn left() -> CacheA, fn right() -> CacheB }\n"
        "type CacheNeed = interface { fn left | right() -> CacheI }\n"
        "type CacheGrowI<T> = interface { fn next() -> CacheGrowI<T[]>, fn bad() -> string }\n"
        "type CacheGrowA<T> = interface { fn next() -> CacheGrowB<T[]>, fn bad() -> int }\n"
        "type CacheGrowB<T> = interface { fn next() -> CacheGrowA<T[]>, fn bad() -> string }\n"
        "type CacheGrowRoot<T> = interface { fn left() -> CacheGrowA<T>, fn right() -> CacheGrowB<T> }\n"
        "type CacheGrowNeed<T> = interface { fn left | right() -> CacheGrowI<T> }\n";
    tc_arena arena; tc_arena_init(&arena, 4096);
    tc_sem_ctx sem; tc_sem_ctx_init(&sem, &arena);
    tc_parser parser;
    tc_parser_init(&parser, &arena, "nominal-contract-proof.tc", source, strlen(source));
    tc_module *module = tc_parse_module(&parser);
    T_ASSERT_EQ_I(parser.errors, 0);
    tc_scope *scope = tc_scope_new(&arena, NULL);
    for (int i = 0; i < module->ndecls; i++)
        tc_scope_add(scope, TC_SYM_TYPE, module->decls[i]->name, module->decls[i]->namelen, module->decls[i]);
    tc_gbind symbolic = { "T", 1, tc_sem_named(&sem, "U", 1) };
    tc_gbind integer = { "T", 1, tc_sem_prim(&sem, TCS_INT) };
    tc_gbind string = { "T", 1, tc_sem_prim(&sem, TCS_STRING) };
    tc_decl *generic = contract_proof_decl(module, "Generic");
    tc_decl *required = contract_proof_decl(module, "Integer");
    T_ASSERT(!tc_satisfies_iface_inst(&sem, scope, generic, &symbolic, 1, required, NULL, 0, 1));
    T_ASSERT(tc_satisfies_iface_inst(&sem, scope, generic, &integer, 1, required, NULL, 0, 1));
    T_ASSERT(tc_satisfies_iface_inst(&sem, scope, contract_proof_decl(module, "ExactA"), &integer, 1,
                                    contract_proof_decl(module, "ExactB"), &integer, 1, 1));
    T_ASSERT(tc_satisfies_iface_inst(&sem, scope, contract_proof_decl(module, "FixedA"), &string, 1,
                                    contract_proof_decl(module, "FixedB"), &string, 1, 1));

    contract_proof_context context = { &sem, scope, contract_proof_decl(module, "ReadonlyInput") };
    tc_subtype_source adapter = { .type = contract_proof_type, .user = &context };
    tc_decl *clone_c = contract_proof_decl(module, "CloneC");
    tc_decl *clone_d = contract_proof_decl(module, "CloneD");
    tc_decl *clone_self = contract_proof_decl(module, "CloneSelf");
    T_ASSERT(!tc_satisfies_iface_inst_scoped(&sem, scope, clone_c, NULL, 0, clone_self, NULL, 0, 1, &adapter));
    T_ASSERT(tc_satisfies_iface_inst_scoped(&sem, scope, clone_d, NULL, 0, clone_self, NULL, 0, 1, &adapter));
    T_ASSERT(tc_satisfies_iface_inst_scoped(&sem, scope, clone_c, NULL, 0,
                                         contract_proof_decl(module, "CloneOrdinary"), NULL, 0, 1, &adapter));
    static const struct { const char *from, *to; int expected; } hidden_self[] = {
        { "HiddenGood", "CloneSelf", 1 },
        { "HiddenBad", "CloneSelf", 0 },
        { "HiddenConcrete", "CloneSelf", 1 },
        { "HiddenGood", "CloneOrdinary", 1 },
        { "HiddenBad", "CloneOrdinary", 0 },
        { "HiddenGood", "HiddenNullable", 1 },
        { "HiddenArrayGood", "HiddenArray", 1 },
        { "HiddenArrayBad", "HiddenArray", 0 }
    };
    for (size_t i = 0; i < sizeof hidden_self / sizeof *hidden_self; i++)
        T_ASSERT_EQ_I(tc_satisfies_iface_inst_scoped(&sem, scope,
            contract_proof_decl(module, hidden_self[i].from), NULL, 0,
            contract_proof_decl(module, hidden_self[i].to), NULL, 0, 1, &adapter), hidden_self[i].expected);
    tc_decl *readonly = context.readonly_owner;
    tc_decl *writable = contract_proof_decl(module, "WritableInput");
    T_ASSERT(!tc_satisfies_iface_inst_scoped(&sem, scope, readonly, NULL, 0, writable, NULL, 0, 1, &adapter));
    T_ASSERT(!tc_satisfies_iface_inst_scoped(&sem, scope, writable, NULL, 0, readonly, NULL, 0, 1, &adapter));
    T_ASSERT(tc_satisfies_iface_inst_scoped(&sem, scope, readonly, NULL, 0, readonly, NULL, 0, 1, &adapter));

    tc_decl *count = contract_proof_decl(module, "Count");
    tc_decl *instance = contract_proof_decl(module, "InstanceCount");
    T_ASSERT(!tc_satisfies_iface_strict(&sem, scope, contract_proof_decl(module, "StaticCount"), count));
    T_ASSERT(tc_satisfies_iface_strict(&sem, scope, instance, count));
    /* An internal instance requirement cannot be implemented by a constructor. */
    instance->aliased->methods[0].name = "init"; instance->aliased->methods[0].namelen = 4;
    count->aliased->methods[0].name = "init"; count->aliased->methods[0].namelen = 4;
    T_ASSERT(!tc_satisfies_iface_strict(&sem, scope, instance, count));

    tc_gbind host_binding = { "U", 1, tc_sem_named(&sem, "U", 1) };
    tc_gbind need_binding = { "U", 1, string.type };
    tc_gbind safe_binding = { "V", 1, string.type };
    tc_decl *host = contract_proof_decl(module, "CaptureHost");
    T_ASSERT(tc_satisfies_iface_inst_scoped(&sem, scope, host, &host_binding, 1,
        contract_proof_decl(module, "CaptureNeed"), &need_binding, 1, 1, &adapter));
    T_ASSERT(tc_satisfies_iface_inst_scoped(&sem, scope, host, &host_binding, 1,
        contract_proof_decl(module, "CaptureSafe"), &safe_binding, 1, 1, &adapter));

    /* Matching expanding protocols must terminate without losing later method obligations. */
    T_ASSERT(tc_satisfies_iface_inst(&sem, scope, contract_proof_decl(module, "GrowA"), &integer, 1,
                                    contract_proof_decl(module, "GrowB"), &integer, 1, 1));
    T_ASSERT(!tc_satisfies_iface_inst(&sem, scope, contract_proof_decl(module, "WrongA"), &integer, 1,
                                     contract_proof_decl(module, "WrongB"), &integer, 1, 1));
    tc_gbind renamed = { "V", 1, integer.type };
    T_ASSERT(tc_satisfies_iface_inst(&sem, scope, contract_proof_decl(module, "GrowA"), &integer, 1,
                                    contract_proof_decl(module, "AlphaGrow"), &renamed, 1, 1));
    T_ASSERT(!tc_satisfies_iface_inst(&sem, scope, contract_proof_decl(module, "GrowA"), &integer, 1,
                                     contract_proof_decl(module, "NullableGrow"), &integer, 1, 1));
    T_ASSERT(!tc_satisfies_iface_inst(&sem, scope, contract_proof_decl(module, "ConstantGrow"), &integer, 1,
                                     contract_proof_decl(module, "GrowB"), &integer, 1, 1));
    T_ASSERT(!tc_satisfies_iface_inst(&sem, scope, contract_proof_decl(module, "CoincideA"), &integer, 1,
                                     contract_proof_decl(module, "CoincideB"), &integer, 1, 1));
    T_ASSERT(tc_satisfies_iface_inst(&sem, scope, contract_proof_decl(module, "MutualA"), &integer, 1,
                                    contract_proof_decl(module, "MutualB"), &integer, 1, 1));
    tc_gbind other_symbol = { "T", 1, tc_sem_named(&sem, "V", 1) };
    T_ASSERT(!tc_satisfies_iface_inst(&sem, scope, contract_proof_decl(module, "GrowA"), &symbolic, 1,
                                     contract_proof_decl(module, "GrowB"), &other_symbol, 1, 1));
    T_ASSERT(tc_satisfies_iface_inst(&sem, scope, contract_proof_decl(module, "AcyclicA"), &integer, 1,
                                    contract_proof_decl(module, "AcyclicB"), &integer, 1, 1));
    T_ASSERT(tc_satisfies_iface_inst(&sem, scope, contract_proof_decl(module, "SettleA"), &string, 1,
                                    contract_proof_decl(module, "SettleB"), &integer, 1, 1));
    tc_gbind integers = { "T", 1, tc_sem_array(&sem, integer.type) };
    T_ASSERT(tc_satisfies_iface_inst(&sem, scope, contract_proof_decl(module, "SettleArrayA"), &integer, 1,
                                    contract_proof_decl(module, "SettleArrayB"), &integers, 1, 1));
    tc_gbind delayed[] = { { "X", 1, integer.type }, { "Y", 1, tc_sem_prim(&sem, TCS_BOOL) } };
    T_ASSERT(!tc_satisfies_iface_inst(&sem, scope, contract_proof_decl(module, "DelayA"), delayed, 2,
                                     contract_proof_decl(module, "DelayB"), delayed, 2, 1));
    T_ASSERT(!tc_satisfies_iface_inst_scoped(&sem, scope, contract_proof_decl(module, "CloneGrowA"), &integer, 1,
                                            contract_proof_decl(module, "CloneGrowB"), &integer, 1, 1, &adapter));
    T_ASSERT(!tc_satisfies_iface_inst(&sem, scope, contract_proof_decl(module, "CacheRoot"), NULL, 0,
                                     contract_proof_decl(module, "CacheNeed"), NULL, 0, 1));
    T_ASSERT(!tc_satisfies_iface_inst(&sem, scope, contract_proof_decl(module, "CacheGrowRoot"), &integer, 1,
                                     contract_proof_decl(module, "CacheGrowNeed"), &integer, 1, 1));
    tc_sem_ctx_destroy(&sem);
    tc_arena_destroy(&arena);
}

static void contract_receiver_origins(void) {
    static const char source[] =
        "type OriginView<T> = interface { fn get() -> T }\n"
        "type Independent = interface { fn get() -> Self, fn child() -> Independent }\n"
        "type Same = interface { fn get() -> Self, fn child() -> Self }\n"
        "type OriginNeed = interface { fn child() -> OriginView<Self> }\n"
        "type OrdinaryNeed = interface { fn child() -> OriginView<Independent> }\n"
        "type Box<X, Y> = variant { Item(first: X, second: Y) }\n"
        "type UnaryBox<X> = variant { Item(value: X) }\n"
        "type View<X> = interface { fn contents() -> X }\n"
        "type SelfView<X> = interface { fn self() -> X }\n"
        "type ArrayView<X> = interface { fn contents() -> X[] }\n"
        "type MixedA<T> = interface { fn value() -> T, fn view() -> Self, fn contents() -> Box<Self, T>, fn next() -> MixedA<T[]> }\n"
        "type MixedBad<T> = interface { fn value() -> T, fn view() -> MixedBad<T>, fn contents() -> Box<Self, T>, fn next() -> MixedBad<T[]> }\n"
        "type MixedB<T> = interface { fn value() -> T, fn view() -> View<Box<Self, T>>, fn next() -> MixedB<T[]> }\n"
        "type NamedA<T> = interface { fn value() -> T, fn view() -> Self, fn contents() -> UnaryBox<Self>, fn next() -> NamedA<T[]> }\n"
        "type NamedB<T> = interface { fn value() -> T, fn view() -> View<UnaryBox<Self>>, fn next() -> NamedB<T[]> }\n"
        "type NullableA<T> = interface { fn value() -> T, fn self() -> Self, fn next() -> NullableA<T[]> }\n"
        "type NullableB<T> = interface { fn value() -> T, fn self() -> SelfView<Self?>, fn next() -> NullableB<T[]> }\n"
        "type ArrayA<T> = interface { fn value() -> T, fn view() -> Self, fn contents() -> Self[], fn next() -> ArrayA<T[]> }\n"
        "type ArrayB<T> = interface { fn value() -> T, fn view() -> ArrayView<Self>, fn next() -> ArrayB<T[]> }\n"
        "type Phantom<T> = interface { fn next() -> Phantom<T>, fn ping() -> int }\n"
        "type FreshA = interface { fn next() -> FreshA, fn mark() -> Phantom<int> }\n"
        "type FreshB<T> = interface { fn next() -> FreshB<Self>, fn mark() -> Phantom<T> }\n"
        "type ObservableA = interface { fn next() -> ObservableA, fn value() -> int }\n"
        "type ObservableB<T> = interface { fn next() -> ObservableB<Self>, fn value() -> T }\n"
        "type PermuteA<X, Y> = interface { fn first() -> X, fn second() -> Y, fn next() -> PermuteA<X[], Y?> }\n"
        "type PermuteB<P, Q> = interface { fn first() -> Q, fn second() -> P, fn next() -> PermuteB<P?, Q[]> }\n";
    tc_arena arena; tc_arena_init(&arena, 4096);
    tc_parser parser;
    tc_parser_init(&parser, &arena, "receiver-origins.tc", source, strlen(source));
    tc_module *module = tc_parse_module(&parser);
    T_ASSERT_EQ_I(parser.errors, 0);
    tc_sem_ctx sem; tc_sem_ctx_init(&sem, &arena);
    tc_scope *scope = tc_scope_new(&arena, NULL);
    for (int i = 0; i < module->ndecls; i++)
        tc_scope_add(scope, TC_SYM_TYPE, module->decls[i]->name, module->decls[i]->namelen, module->decls[i]);
    tc_gbind integer = { "T", 1, tc_sem_prim(&sem, TCS_INT) };
    static const struct { const char *from, *to; int from_args, to_args, expected; } cases[] = {
        { "Independent", "OriginNeed", 0, 0, 0 },
        { "Same", "OriginNeed", 0, 0, 1 },
        { "Independent", "OrdinaryNeed", 0, 0, 1 },
        { "MixedA", "MixedB", 1, 1, 1 },
        { "MixedBad", "MixedB", 1, 1, 0 },
        { "NamedA", "NamedB", 1, 1, 1 },
        { "NullableA", "NullableB", 1, 1, 1 },
        { "ArrayA", "ArrayB", 1, 1, 1 },
        { "FreshA", "FreshB", 0, 1, 1 },
        { "ObservableA", "ObservableB", 0, 1, 0 }
    };
    for (size_t i = 0; i < sizeof cases / sizeof *cases; i++)
        T_ASSERT_EQ_I(tc_satisfies_iface_inst(&sem, scope, contract_proof_decl(module, cases[i].from),
            cases[i].from_args ? &integer : NULL, cases[i].from_args,
            contract_proof_decl(module, cases[i].to), cases[i].to_args ? &integer : NULL, cases[i].to_args, 1), cases[i].expected);
    tc_decl *need = contract_proof_decl(module, "OriginNeed");
    T_ASSERT(!tc_satisfies_iface_body(&sem, scope, contract_proof_decl(module, "Independent"), need->aliased));
    T_ASSERT(tc_satisfies_iface_body(&sem, scope, contract_proof_decl(module, "Same"), need->aliased));
    tc_gbind left[] = { { "X", 1, integer.type }, { "Y", 1, tc_sem_prim(&sem, TCS_STRING) } };
    tc_gbind right[] = { { "P", 1, left[1].type }, { "Q", 1, left[0].type } };
    T_ASSERT(tc_satisfies_iface_inst(&sem, scope, contract_proof_decl(module, "PermuteA"), left, 2,
                                    contract_proof_decl(module, "PermuteB"), right, 2, 1));

    /* Repeated successful and failed certificates must reuse permanent semantic nodes. */
    size_t named = sem.nnamed, interned = sem.count, bytes = arena.total;
    for (int repeat = 0; repeat < 32; repeat++) {
        T_ASSERT(tc_satisfies_iface_inst(&sem, scope, contract_proof_decl(module, "MixedA"), &integer, 1,
                                        contract_proof_decl(module, "MixedB"), &integer, 1, 1));
        T_ASSERT(!tc_satisfies_iface_inst(&sem, scope, contract_proof_decl(module, "MixedBad"), &integer, 1,
                                         contract_proof_decl(module, "MixedB"), &integer, 1, 1));
    }
    T_ASSERT(sem.nnamed == named);
    T_ASSERT(sem.count == interned);
    T_ASSERT(arena.total == bytes);
    tc_sem_ctx_destroy(&sem); tc_arena_destroy(&arena);
}

static void contract_self_parameters(void) {
    const char *path = "contract-self-parameters.tc";
    const char *source =
        "type SelfView = interface { fn same(other: Self) -> bool }\n"
        "type Declared = class SelfView { fn same(other: Self) -> bool = true }\n"
        "type Structural = class { fn same(other: Self) -> bool = true }\n"
        "type Abstract = interface { fn same(other: Self) -> bool }\n"
        "type Nested = interface { fn all(xs: Self[], callback: fn(Self) -> int) -> bool }\n"
        "type NestedClass = class { fn all(xs: Self[], callback: fn(Self) -> int) -> bool = true }\n"
        "type NestedAbstract = interface { fn all(xs: Self[], callback: fn(Self) -> int) -> bool }\n"
        "type Explicit = interface { fn same(other: Explicit) -> bool }\n"
        "type Wrong = class { fn same(other: Self) -> bool = true }\n"
        "type Right = class { fn same(other: Explicit) -> bool = true }\n";
    tc_arena arena; tc_arena_init(&arena, 4096);
    tc_parser parser; tc_parser_init(&parser, &arena, path, source, strlen(source));
    tc_module *module = tc_parse_module(&parser);
    T_ASSERT_EQ_I(parser.errors, 0);
    tc_sem_ctx sem; tc_sem_ctx_init(&sem, &arena);
    tc_scope_prefer_src(NULL, NULL);
    tc_scope *scope = tc_resolve_module(&arena, module);
    tc_check cc; tc_check_init(&cc, &sem, scope, path); cc.module = module;
    tc_scope_prefer_src(path, module);
    static const struct { const char *from, *to; int expected; } cases[] = {
        { "Declared", "SelfView", 1 }, { "Structural", "SelfView", 1 },
        { "Abstract", "SelfView", 1 }, { "NestedClass", "Nested", 1 },
        { "NestedAbstract", "Nested", 1 }, { "Wrong", "Explicit", 0 },
        { "Right", "Explicit", 1 }
    };
    for (size_t i = 0; i < sizeof cases / sizeof *cases; i++) {
        tc_decl *from = contract_proof_decl(module, cases[i].from);
        tc_decl *to = contract_proof_decl(module, cases[i].to);
        for (int strict = 0; strict < 2; strict++)
            T_ASSERT_EQ_I(tc_satisfies_iface_inst(&sem, scope, from, NULL, 0, to, NULL, 0, strict),
                          cases[i].expected);
        tc_sem *source_type = contract_type(&cc, cases[i].from);
        tc_sem *target_type = contract_type(&cc, cases[i].to);
        T_ASSERT_EQ_I(prove_type_ctx(&cc, source_type, target_type, TC_REL_CONVERSION_FREE), cases[i].expected);
        T_ASSERT_EQ_I(assignable_ctx(&cc, NULL, source_type, target_type), cases[i].expected);
        tc_sem *provider = tc_sem_function(&sem, NULL, 0, source_type, 0);
        tc_sem *required = tc_sem_function(&sem, NULL, 0, target_type, 0);
        T_ASSERT_EQ_I(prove_type_ctx(&cc, provider, required, TC_REL_CONVERSION_FREE), cases[i].expected);
    }
    tc_check_dispose(&cc);
    tc_scope_prefer_src(NULL, NULL);
    tc_sem_ctx_destroy(&sem);
    tc_arena_destroy(&arena);
}

static void contract_bound_discovery(void) {
    tc_arena arena; tc_arena_init(&arena, 4096);
    tc_sem_ctx sem; tc_sem_ctx_init(&sem, &arena);
    tc_scope *outer = tc_scope_new(&arena, NULL);
    tc_sem *integer = tc_sem_prim(&sem, TCS_INT);
    tc_sem *callback = tc_sem_function(&sem, NULL, 0, integer, 0);
    tc_sem *u = tc_sem_named(&sem, "U", 1), *t = tc_sem_named(&sem, "T", 1);
    tc_sem *w = tc_sem_named(&sem, "W", 1);
    tc_sym *symbol = tc_scope_add(outer, TC_SYM_GENERIC, "U", 1, NULL);
    symbol->type = symbol->decl_type = callback;
    symbol = tc_scope_add(outer, TC_SYM_GENERIC, "T", 1, NULL);
    symbol->type = callback; symbol->decl_type = u;
    symbol = tc_scope_add(outer, TC_SYM_GENERIC, "W", 1, NULL);
    symbol->type = callback; symbol->decl_type = u;
    /* A native scope shadow tests discovery independently of source shadowing restrictions. */
    tc_scope *inner = tc_scope_new(&arena, outer);
    symbol = tc_scope_add(inner, TC_SYM_GENERIC, "U", 1, NULL);
    symbol->type = symbol->decl_type = integer;
    tc_check cc; tc_check_init(&cc, &sem, inner, "bound-discovery.tc");
    tc_expr value = { .kind = TC_E_IDENT };
    tc_expr cast = { .kind = TC_E_CAST, .cast_op = TC_CAST_AS, .a = &value };
    T_ASSERT_EQ_I(callable_cast_fit(&cc, &cast, tc_sem_array(&sem, t), tc_sem_array(&sem, w)), 0);
    T_ASSERT_EQ_I(callable_cast_fit(&cc, &cast, tc_sem_array(&sem, t), tc_sem_array(&sem, t)), 1);
    const char *names[] = { "callback" }; int lengths[] = { 8 };
    tc_sem *from = tc_sem_struct(&sem, names, lengths, &t, 1);
    tc_sem *to = tc_sem_struct(&sem, names, lengths, &w, 1);
    T_ASSERT_EQ_I(callable_cast_fit(&cc, &cast, from, to), 0);
    tc_type body = { .kind = TC_T_CLASS };
    tc_decl box = { .kind = TC_D_TYPE, .name = "Box", .namelen = 3, .aliased = &body };
    from = tc_sem_nominal_g(&sem, &box, "Box", 3, &t, 1);
    to = tc_sem_nominal_g(&sem, &box, "Box", 3, &w, 1);
    T_ASSERT_EQ_I(callable_cast_fit(&cc, &cast, from, to), 0);
    T_ASSERT(cc.scope == inner && symbol->type == integer);
    T_ASSERT(tc_scope_lookup_local(outer, "T", 1)->type == callback);
    tc_check_dispose(&cc);
    tc_sem_ctx_destroy(&sem);
    tc_arena_destroy(&arena);
}

typedef struct {
    tc_check *cc;
    tc_sem *from[3], *to[3];
    int failed[8];
} contract_readonly_jobs;

static void contract_readonly_worker(void *opaque, int job) {
    contract_readonly_jobs *jobs = opaque;
    for (int repeat = 0; repeat < 64; repeat++)
        for (int i = 0; i < 3; i++)
            if (prove_checked_type_readonly(jobs->cc, jobs->from[i], jobs->to[i],
                                             TC_REL_CONVERSION_FREE) != (i != 2))
                jobs->failed[job]++;
}

static void contract_readonly_proofs(void) {
    const char *path = "readonly-contracts.tc";
    const char *source =
        "type Named = interface { fn name() -> string }\n"
        "type Explicit = class { fn name() -> string = \"cat\" }\n"
        "type Inferred = class { fn name() = \"cat\" }\n"
        "type Wrong = class { fn name() -> int = 1 }\n"
        "type Parameter = class { fn take(value: int) -> int = value }\n"
        "type Takes = interface { fn take(value: int) -> int }\n"
        "type Choice = class { fn left() = \"left\" fn right() -> string = \"right\" }\n"
        "type Either = interface { fn right() -> string }\n"
        "type OmittedVoid = interface { fn put(value:int) }\n"
        "type ConcreteVoid = class { fn put(value:int) {} }\n"
        "type ExplicitVoid = class { fn put(value:int)->void {} }\n"
        "type WrongVoid = class { fn put(value:int)->int = value }\n";
    tc_arena arena; tc_arena_init(&arena, 4096);
    tc_parser parser; tc_parser_init(&parser, &arena, path, source, strlen(source));
    tc_module *module = tc_parse_module(&parser);
    T_ASSERT_EQ_I(parser.errors, 0);
    tc_sem_ctx sem; tc_sem_ctx_init(&sem, &arena);
    tc_scope_prefer_src(NULL, NULL);
    tc_scope *scope = tc_resolve_module(&arena, module);
    tc_check cc; tc_check_init(&cc, &sem, scope, path);
    tc_check_module(&cc, module);
    T_ASSERT_EQ_I(cc.errors, 0);
    tc_scope_prefer_src(path, module);
    tc_sem *named = contract_type(&cc, "Named");
    const char *providers[] = { "Explicit", "Inferred", "Wrong" };
    contract_readonly_jobs jobs = { .cc = &cc };
    for (int i = 0; i < 3; i++) {
        jobs.from[i] = tc_sem_function(&sem, NULL, 0, contract_type(&cc, providers[i]), 0);
        jobs.to[i] = tc_sem_function(&sem, NULL, 0, named, 0);
        tc_check snapshot = cc;
        T_ASSERT_EQ_I(prove_checked_type_readonly(&cc, jobs.from[i], jobs.to[i],
                                                 TC_REL_CONVERSION_FREE), i != 2);
        T_ASSERT(!memcmp(&cc, &snapshot, sizeof cc));
    }

    tc_method *inferred = &contract_proof_decl(module, "Inferred")->aliased->methods[0];
    void *saved_result = inferred->sem_ret;
    tc_sem *missing[] = { NULL, tc_sem_prim(&sem, TCS_ANY), tc_sem_prim(&sem, TCS_ERROR) };
    for (int i = 0; i < 3; i++) {
        inferred->sem_ret = missing[i];
        tc_method method_snapshot = *inferred;
        tc_expr body_snapshot = *inferred->body_expr;
        tc_check snapshot = cc;
        T_ASSERT_EQ_I(prove_checked_type_readonly(&cc, jobs.from[1], jobs.to[1],
                                                 TC_REL_CONVERSION_FREE), -1);
        T_ASSERT(!memcmp(inferred, &method_snapshot, sizeof *inferred));
        T_ASSERT(!memcmp(inferred->body_expr, &body_snapshot, sizeof body_snapshot));
        T_ASSERT(!memcmp(&cc, &snapshot, sizeof cc));
    }
    inferred->sem_ret = saved_result;

    tc_method *parameter = &contract_proof_decl(module, "Parameter")->aliased->methods[0];
    tc_type *saved_parameter = parameter->params[0].type;
    tc_type error_type = { .kind = TC_T_ERROR };
    tc_sem *provider = contract_type(&cc, "Parameter"), *required = contract_type(&cc, "Takes");
    for (int i = 0; i < 2; i++) {
        parameter->params[0].type = i ? &error_type : NULL;
        tc_check snapshot = cc;
        T_ASSERT_EQ_I(prove_checked_type_readonly(&cc, provider, required, TC_REL_CONVERSION_FREE), -1);
        T_ASSERT(parameter->params[0].type == (i ? &error_type : NULL));
        T_ASSERT(!memcmp(&cc, &snapshot, sizeof cc));
    }
    parameter->params[0].type = saved_parameter;
    T_ASSERT_EQ_I(prove_checked_type_readonly(&cc, provider, required, TC_REL_CONVERSION_FREE), 1);

    tc_sem *unknown[] = { tc_sem_named(&sem, "External", 8), missing[1], missing[2] };
    for (int i = 0; i < 3; i++) {
        tc_sem *nested = tc_sem_function(&sem, NULL, 0, unknown[i], 0);
        for (int depth = 0; depth < 20; depth++) {
            tc_sem *pair[] = { nested, nested };
            nested = tc_sem_tuple(&sem, pair, 2);
        }
        T_ASSERT_EQ_I(prove_checked_type_readonly(&cc, nested, nested, TC_REL_IDENTITY), -1);
        T_ASSERT_EQ_I(prove_checked_type_readonly(&cc, nested, named, TC_REL_CONVERSION_FREE), -1);
        T_ASSERT_EQ_I(prove_checked_type_readonly(&cc, named, nested, TC_REL_CONVERSION_FREE), -1);
    }
    tc_method *left = &contract_proof_decl(module, "Choice")->aliased->methods[0];
    saved_result = left->sem_ret;
    left->sem_ret = NULL;
    T_ASSERT_EQ_I(prove_checked_type_readonly(&cc, contract_type(&cc, "Choice"),
                                             contract_type(&cc, "Either"), TC_REL_CONVERSION_FREE), 1);
    T_ASSERT(left->sem_ret == NULL);
    left->sem_ret = saved_result;

    tc_decl *omitted_decl = contract_proof_decl(module, "OmittedVoid");
    tc_decl *concrete_decl = contract_proof_decl(module, "ConcreteVoid");
    tc_decl *explicit_decl = contract_proof_decl(module, "ExplicitVoid");
    tc_decl *wrong_decl = contract_proof_decl(module, "WrongVoid");
    tc_method *omitted = &omitted_decl->aliased->methods[0];
    tc_method *concrete = &concrete_decl->aliased->methods[0];
    T_ASSERT(omitted->ret == NULL && omitted->sem_ret == NULL);
    T_ASSERT(concrete->ret == NULL && concrete->sem_ret == tc_sem_prim(&sem, TCS_VOID));
    tc_method omitted_snapshot = *omitted;
    tc_sem *void_requirement = contract_type(&cc, "OmittedVoid");
    const char *void_providers[] = { "ConcreteVoid", "ExplicitVoid", "WrongVoid" };
    for (int i = 0; i < 3; i++) {
        tc_sem *value = contract_type(&cc, void_providers[i]);
        tc_check before = cc;
        T_ASSERT_EQ_I(prove_checked_type_readonly(&cc, value, void_requirement,
                                                 TC_REL_CONVERSION_FREE), i != 2);
        tc_sem *callback = tc_sem_function(&sem, NULL, 0, value, 0);
        tc_sem *required_callback = tc_sem_function(&sem, NULL, 0, void_requirement, 0);
        T_ASSERT_EQ_I(prove_checked_type_readonly(&cc, callback, required_callback,
                                                 TC_REL_CONVERSION_FREE), i != 2);
        T_ASSERT(!memcmp(omitted, &omitted_snapshot, sizeof *omitted));
        T_ASSERT(!memcmp(&cc, &before, sizeof cc));
    }
    void *saved_void = concrete->sem_ret;
    for (int i = 0; i < 3; i++) {
        concrete->sem_ret = missing[i];
        tc_method before_method = *concrete;
        tc_check before = cc;
        T_ASSERT_EQ_I(prove_checked_type_readonly(&cc, contract_type(&cc, "ConcreteVoid"),
                                                 void_requirement, TC_REL_CONVERSION_FREE), -1);
        T_ASSERT(!memcmp(concrete, &before_method, sizeof *concrete));
        T_ASSERT(!memcmp(omitted, &omitted_snapshot, sizeof *omitted));
        T_ASSERT(!memcmp(&cc, &before, sizeof cc));
    }
    concrete->sem_ret = saved_void;
    T_ASSERT(tc_satisfies_iface_strict(&sem, scope, explicit_decl, omitted_decl));
    T_ASSERT(!tc_satisfies_iface_strict(&sem, scope, wrong_decl, omitted_decl));
    T_ASSERT(!tc_satisfies_iface_strict(&sem, scope, concrete_decl, omitted_decl));
    T_ASSERT(tc_satisfies_iface_body(&sem, scope, explicit_decl, omitted_decl->aliased));
    T_ASSERT(!tc_satisfies_iface_body(&sem, scope, wrong_decl, omitted_decl->aliased));
    T_ASSERT(!tc_satisfies_iface_body(&sem, scope, concrete_decl, omitted_decl->aliased));
    T_ASSERT(concrete->sem_ret == saved_void);
    T_ASSERT(!memcmp(omitted, &omitted_snapshot, sizeof *omitted));

    tc_check snapshot = cc;
    tc_method method_snapshot = *inferred;
    tc_expr body_snapshot = *inferred->body_expr;
    size_t named_count = sem.nnamed, interned = sem.count, bytes = arena.total;
    tc_pool_parallel_for(8, 8, contract_readonly_worker, &jobs);
    for (int i = 0; i < 8; i++) T_ASSERT_EQ_I(jobs.failed[i], 0);
    T_ASSERT(!memcmp(&cc, &snapshot, sizeof cc));
    T_ASSERT(!memcmp(inferred, &method_snapshot, sizeof *inferred));
    T_ASSERT(!memcmp(inferred->body_expr, &body_snapshot, sizeof body_snapshot));
    T_ASSERT(sem.nnamed == named_count && sem.count == interned && arena.total == bytes);
    tc_check_dispose(&cc);
    tc_scope_prefer_src(NULL, NULL);
    tc_sem_ctx_destroy(&sem);
    tc_arena_destroy(&arena);
}

static void contract_generic_bounds(void) {
    const char *path = "contract-generic-bounds.tc";
    const char *source =
        "type U = string\n"
        "fn forward<T: U, U: int>() -> void {}\n"
        "fn backward<U: int, T: U>() -> void {}\n"
        "fn chain<T: U, U: V, V: int>() -> void {}\n"
        "fn distinct<T: int, U: int>() -> void {}\n"
        "fn unbounded<T: U, U>() -> void {}\n"
        "fn cycle<T: U, U: T>() -> void {}\n";
    tc_arena arena; tc_arena_init(&arena, 4096);
    tc_parser parser; tc_parser_init(&parser, &arena, path, source, strlen(source));
    tc_module *module = tc_parse_module(&parser);
    T_ASSERT_EQ_I(parser.errors, 0);
    tc_sem_ctx sem; tc_sem_ctx_init(&sem, &arena);
    tc_scope_prefer_src(NULL, NULL);
    tc_scope *global = tc_resolve_module(&arena, module);
    tc_check cc; tc_check_init(&cc, &sem, global, path); cc.module = module;
    tc_scope_prefer_src(path, module);
    tc_sem *t = tc_sem_named(&sem, "T", 1), *u = tc_sem_named(&sem, "U", 1);
    tc_sem *v = tc_sem_named(&sem, "V", 1), *integer = tc_sem_prim(&sem, TCS_INT);
    for (int i = 1; i < module->ndecls; i++) {
        tc_decl *fn = module->decls[i];
        cc.scope = tc_scope_new(&arena, global);
        if (i == 1) for (int j = 0; j < 15; j++)
            tc_scope_add(cc.scope, TC_SYM_VAR, "padding", 7, NULL);
        bind_generics(&cc, cc.scope, fn->generics, fn->ngenerics);
        tc_sym *ts = tc_scope_lookup_local(cc.scope, "T", 1);
        tc_sym *us = tc_scope_lookup_local(cc.scope, "U", 1);
        T_ASSERT(ts && ts->kind == TC_SYM_GENERIC && us && us->kind == TC_SYM_GENERIC);
        if (!ts || !us) continue;
        T_ASSERT(ts->decl_type == (i == 4 ? integer : u));
        T_ASSERT(us->decl_type == (i == 3 ? v : i == 5 ? NULL : i == 6 ? t : integer));
        T_ASSERT(ts->type == (i >= 5 ? NULL : integer));
        T_ASSERT(us->type == (i >= 5 ? NULL : integer));
        if (i != 6) T_ASSERT_EQ_I(prove_type_ctx(&cc, t, u, TC_REL_CONVERSION_FREE), i != 4);
        T_ASSERT_EQ_I(prove_type_ctx(&cc, t, integer, TC_REL_CONVERSION_FREE), i < 5);
        T_ASSERT(!prove_type_ctx(&cc, integer, t, TC_REL_CONVERSION_FREE));
        T_ASSERT(!prove_type_ctx(&cc, t, u, TC_REL_IDENTITY));
        T_ASSERT(prove_type_ctx(&cc, t, t, TC_REL_IDENTITY));
        T_ASSERT(!prove_type_ctx(&cc, tc_sem_array(&sem, t), tc_sem_array(&sem, u),
                                TC_REL_CONVERSION_FREE));
        if (i == 3) {
            T_ASSERT(prove_type_ctx(&cc, t, v, TC_REL_CONVERSION_FREE));
            T_ASSERT(!prove_type_ctx(&cc, v, t, TC_REL_CONVERSION_FREE));
        }
        if (i == 6) {
            int errors = cc.errors;
            check_generic_constraints(&cc, fn->generics, fn->ngenerics, fn->line, fn->col);
            T_ASSERT_EQ_I(cc.errors - errors, 2);
        }
    }
    tc_check_dispose(&cc);
    tc_scope_prefer_src(NULL, NULL);
    tc_sem_ctx_destroy(&sem);
    tc_arena_destroy(&arena);
}

static void contract_lexical_lowering(void) {
    static const char owner_path[] = "contract-owner.tc", caller_path[] = "contract-caller.tc";
    static const char source[] =
        "type Value = string\n"
        "type T = bool\n"
        "type Alias = Value\n"
        "type Generic<T> = fn(Value, T) -> T\n"
        "namespace Outer {\n"
        " type Value = int\n"
        " type Alias = Value\n"
        " type Generic<T> = fn(Value, T) -> T\n"
        " namespace Inner { type Target = Value }\n"
        "}\n";
    tc_arena arena; tc_arena_init(&arena, 4096);
    tc_arena temporary; tc_arena_init(&temporary, 4096);
    tc_parser parser; tc_parser_init(&parser, &arena, owner_path, source, strlen(source));
    tc_module *module = tc_parse_module(&parser);
    T_ASSERT_EQ_I(parser.errors, 0);
    for (int i = 0; i < module->ndecls; i++) module->decls[i]->src_path = owner_path;
    tc_decl import_all; memset(&import_all, 0, sizeof import_all);
    import_all.kind = TC_D_IMPORT; import_all.src_path = caller_path; import_all.import_src = owner_path; import_all.import_all = 1;
    tc_decl **with_import = tc_arena_alloc(&arena, sizeof(*with_import) * (size_t)(module->ndecls + 1));
    memcpy(with_import, module->decls, sizeof(*with_import) * (size_t)module->ndecls);
    with_import[module->ndecls] = &import_all;
    module->decls = with_import; module->ndecls++;
    tc_sem_ctx sem; tc_sem_ctx_init(&sem, &arena);
    tc_scope *global = tc_resolve_module(&arena, module);
    tc_scope *caller = tc_scope_new(&temporary, global);
    tc_scope_add(caller, TC_SYM_GENERIC, "Value", 5, NULL);
    tc_sem *value = tc_sem_named(&sem, "Value", 5);
    tc_scope_prefer_src(caller_path, module);
    static const struct { const char *name; tc_sem_kind kind, parameter; } cases[] = {
        {"Alias", TCS_STRING, TCS_ANY},
        {"Outer.Alias", TCS_INT, TCS_ANY},
        {"Outer.Inner.Target", TCS_INT, TCS_ANY},
        {"Generic<f64>", TCS_FUNCTION, TCS_STRING},
        {"Outer.Generic<f64>", TCS_FUNCTION, TCS_INT},
        {"Generic<Value>", TCS_FUNCTION, TCS_STRING}
    };
    for (int i = 0; i < 6; i++) {
        tc_parser input; tc_parser_init(&input, &arena, caller_path, cases[i].name, strlen(cases[i].name));
        tc_type *syntax = tc_parse_type_toplevel(&input);
        T_ASSERT_EQ_I(input.errors, 0);
        tc_sem *actual = tc_lower_type_scoped(&sem, caller, syntax);
        T_ASSERT_EQ_I(actual->kind, cases[i].kind);
        if (actual->kind == TCS_FUNCTION) {
            T_ASSERT_EQ_I(actual->nmembers, 2);
            T_ASSERT_EQ_I(actual->members[0]->kind, cases[i].parameter);
            T_ASSERT(actual->members[1] == (i == 5 ? value : tc_sem_prim(&sem, TCS_F64)));
            T_ASSERT(actual->elem == actual->members[1]);
        }
        T_ASSERT(tc_scope_cur_src() == caller_path);
        T_ASSERT(tc_scope_cur_module() == module);
    }
    tc_decl *outer = contract_proof_decl(module, "Outer");
    tc_decl *inner = outer->subdecls[3], *target = inner->subdecls[0];
    tc_scope *home = tc_scope_decl_home(&temporary, global, caller, target);
    T_ASSERT(home->namespace_decl == inner && home->parent->namespace_decl == outer);
    T_ASSERT(home->parent->parent == global);
    T_ASSERT(tc_scope_decl_home(&temporary, global, home, target) == home);
    tc_scope *local = tc_scope_new(&temporary, home);
    tc_scope_add(local, TC_SYM_GENERIC, "Value", 5, NULL);
    T_ASSERT(tc_scope_decl_home(&temporary, global, local, target) == home);
    T_ASSERT(tc_scope_decl_home(&temporary, global, local, module->decls[2]) == global);
    tc_scope *foreign = tc_scope_new(&temporary, NULL);
    tc_scope *foreign_home = tc_scope_decl_home(&temporary, foreign, local, target);
    T_ASSERT(foreign_home != home && foreign_home->parent->parent == foreign);
    tc_scope *wrong_parent = tc_scope_new(&temporary, home->parent);
    tc_scope *malformed = tc_scope_new(&temporary, wrong_parent);
    malformed->namespace_decl = inner;
    tc_scope *repaired = tc_scope_decl_home(&temporary, global, malformed, target);
    T_ASSERT(repaired != malformed && repaired->parent->parent == global);
    tc_scope_prefer_src(NULL, NULL);
    tc_arena_destroy(&temporary);
    tc_sem_ctx_destroy(&sem); tc_arena_destroy(&arena);
}

static tc_sem *contract_variant_type(tc_check *cc, const char *text) {
    tc_parser parser;
    tc_parser_init(&parser, cc->sem->arena, "variant-rows.tc", text, strlen(text));
    tc_type *type = tc_parse_type_toplevel(&parser);
    T_ASSERT_EQ_I(parser.errors, 0);
    return tc_lower_type_scoped(cc->sem, cc->scope, type);
}

static void contract_variant_rows(void) {
    const char *path = "variant-rows.tc";
    char source[8192] =
        "type Point=struct{x:int}\n"
        "type Read=fn(p:Point)->int type Write=fn(mut p:Point)->int\n"
        "type Guard=fn(p:Point?)->p is Point type Plain=fn(p:Point?)->bool\n"
        "type A<T> =variant{Some(value:T)} type B<T> =variant{None(),Some(value:T)}\n"
        "type Empty<T> =variant{None()}\n"
        "type DR=variant{Some(value:Read)} type DW=variant{Some(value:Write)}\n"
        "type OrderA=variant{Some(a:Read,b:int)} type OrderB=variant{Some(b:int,a:Read)}\n"
        "type Payload=Write type GlobalAlias=Payload\n"
        "namespace Inner { type Payload=Read type Left=variant{Some(value:GlobalAlias)} "
        "type Local=variant{Some(value:Payload)} }\n";
    size_t used = strlen(source);
    for (int side = 0; side < 2; side++) {
        int n = snprintf(source + used, sizeof(source) - used, "type Many%c<T> =variant{", 'A' + side);
        T_ASSERT(n > 0 && (size_t)n < sizeof(source) - used);
        if (n <= 0 || (size_t)n >= sizeof(source) - used) return;
        used += (size_t)n;
        for (int i = 0; i < 96; i++) {
            n = snprintf(source + used, sizeof(source) - used, "%sC%d(value:T)", i ? "," : "", i);
            T_ASSERT(n > 0 && (size_t)n < sizeof(source) - used);
            if (n <= 0 || (size_t)n >= sizeof(source) - used) return;
            used += (size_t)n;
        }
        memcpy(source + used, "}\n", 3); used += 2;
    }
    tc_arena arena; tc_arena_init(&arena, 4096);
    tc_parser parser; tc_parser_init(&parser, &arena, path, source, used);
    tc_module *module = tc_parse_module(&parser);
    T_ASSERT_EQ_I(parser.errors, 0);
    if (parser.errors) { tc_arena_destroy(&arena); return; }
    tc_sem_ctx sem; tc_sem_ctx_init(&sem, &arena);
    tc_scope_prefer_src(NULL, NULL);
    tc_scope *scope = tc_resolve_module(&arena, module);
    tc_check cc; tc_check_init(&cc, &sem, scope, path); cc.module = module;
    tc_scope_prefer_src(path, module);
    const struct { const char *from, *to; int matched, considered; } cases[] = {
        {"A<Read>","B<Read>",1,1}, {"A<Read>","B<Write>",0,1},
        {"B<Read>","A<Read>",1,2}, {"B<Read>","A<Write>",0,2},
        {"A.Some<Read>","B.Some<Read>",1,1}, {"A.Some<Read>","B.None<Read>",0,1},
        {"B.None<Read>","Empty<Write>",1,1}, {"B.Some<Read>","Empty<Write>",0,1},
        {"DR","DW",0,1}, {"DW","DR",0,1}, {"OrderA","OrderB",0,1},
        {"A<Read[]>","B<Write[]>",0,1}, {"A<Guard>","B<Plain>",0,1},
        {"A<fn()->int>","B<cfn()->int>",0,1},
        {"Inner.Left","DW",1,1}, {"Inner.Left","DR",0,1}, {"Inner.Local","DR",1,1},
        {"ManyA<Read>","ManyB<Read>",96,96}, {"ManyA<Read>","ManyB<Write>",0,96},
        {"B.None<Read>","B<Write>",1,1}, {"B.None<never>","B<Read>",1,1},
        {"B.None<Read>","B.None<Write>",1,1}, {"B.None<Read>","B.Some<Write>",0,1},
        {"B.Some<Read>","B<Write>",0,1}, {"B.Some<Write>","B<Read>",0,1},
        {"B<Read>","B<Write>",0,2}, {"B<Write>","B<Read>",0,2},
        {"B.Some<Read>","B<Read>",1,1}, {"B<Read>","B<Read>",2,2}
    };
    for (size_t i = 0; i < sizeof(cases) / sizeof(*cases); i++) {
        tc_sem *from = contract_variant_type(&cc, cases[i].from);
        tc_sem *to = contract_variant_type(&cc, cases[i].to);
        tc_check snapshot = cc;
        tc_variant_rows rows;
        T_ASSERT_EQ_I(prove_variant_rows_readonly(&cc, from, to, &rows), cases[i].matched);
        T_ASSERT_EQ_I(rows.considered, cases[i].considered);
        T_ASSERT_EQ_I(rows.count, ((tc_decl *)from->decl)->aliased->nctors);
        T_ASSERT(rows.matches != NULL);
        if (rows.matches) {
            int sum = 0;
            for (int row = 0; row < rows.count; row++) sum += rows.matches[row];
            T_ASSERT_EQ_I(sum, cases[i].matched);
            if (i == 2) T_ASSERT(rows.count == 2 && rows.matches[0] == 0 && rows.matches[1] == 1);
        }
        T_ASSERT(!memcmp(&cc, &snapshot, sizeof cc));
        T_ASSERT(tc_scope_cur_src() == path && tc_scope_cur_module() == module);
        free(rows.matches);
    }
    tc_sem *from = contract_variant_type(&cc, "DR"), *to = contract_variant_type(&cc, "DW");
    tc_field *field = &((tc_decl *)from->decl)->aliased->ctors[0].params[0];
    tc_type *saved = field->type;
    field->type = NULL;
    tc_check snapshot = cc;
    tc_variant_rows unavailable;
    T_ASSERT_EQ_I(prove_variant_rows_readonly(&cc, from, to, &unavailable), -1);
    T_ASSERT(!unavailable.matches && !unavailable.count && !unavailable.considered);
    T_ASSERT(!memcmp(&cc, &snapshot, sizeof cc));
    T_ASSERT(field->type == NULL);
    field->type = saved;
    tc_check_dispose(&cc);
    tc_scope_prefer_src(NULL, NULL);
    tc_sem_ctx_destroy(&sem);
    tc_arena_destroy(&arena);
}

static void contract_synthetic_results(void) {
    tc_arena arena; tc_arena_init(&arena, 4096);
    tc_sem_ctx sem; tc_sem_ctx_init(&sem, &arena);
    tc_scope *scope = tc_scope_new(&arena, NULL);
    tc_check cc; tc_check_init(&cc, &sem, scope, "synthetic-results.tc");
    tc_type int_ast = {.kind = TC_T_NAME, .name = "int", .namelen = 3};
    tc_method synthetic_method = {.name = "value", .namelen = 5};
    tc_method integer_method = {.name = "value", .namelen = 5, .ret = &int_ast};
    tc_method void_method = {.name = "value", .namelen = 5};
    tc_type synthetic_body = {.kind = TC_T_INTERFACE, .methods = &synthetic_method, .nmethods = 1};
    tc_type integer_body = {.kind = TC_T_INTERFACE, .methods = &integer_method, .nmethods = 1};
    tc_type void_body = {.kind = TC_T_INTERFACE, .methods = &void_method, .nmethods = 1};
    tc_sem_iface origin = {0};
    tc_decl synthetic_decl = {.kind = TC_D_TYPE, .name = "Synthetic", .namelen = 9,
        .aliased = &synthetic_body, .common_origin = &origin};
    tc_decl integer_decl = {.kind = TC_D_TYPE, .name = "Integer", .namelen = 7, .aliased = &integer_body};
    tc_decl void_decl = {.kind = TC_D_TYPE, .name = "Void", .namelen = 4, .aliased = &void_body};
    tc_sem *synthetic = tc_sem_nominal(&sem, &synthetic_decl, synthetic_decl.name, synthetic_decl.namelen);
    tc_sem *integer = tc_sem_nominal(&sem, &integer_decl, integer_decl.name, integer_decl.namelen);
    tc_sem *void_type = tc_sem_nominal(&sem, &void_decl, void_decl.name, void_decl.namelen);
    tc_sem *results[] = {tc_sem_prim(&sem, TCS_INT), tc_sem_prim(&sem, TCS_VOID), NULL,
        tc_sem_prim(&sem, TCS_ANY), tc_sem_prim(&sem, TCS_ERROR)};
    for (int n = 0; n < 5; n++) {
        synthetic_method.sem_ret = results[n];
        tc_check snapshot = cc;
        tc_method before = synthetic_method;
        for (int target = 0; target < 2; target++) {
            tc_sem *required = target ? void_type : integer;
            tc_decl *required_decl = target ? &void_decl : &integer_decl;
            int match = n < 2 && n == target;
            T_ASSERT_EQ_I(prove_checked_type_readonly(&cc, synthetic, required,
                                                     TC_REL_CONVERSION_FREE), n < 2 ? match : -1);
            T_ASSERT_EQ_I(prove_type_ctx(&cc, synthetic, required, TC_REL_CONVERSION_FREE), match);
            T_ASSERT_EQ_I(tc_satisfies_iface_strict(&sem, scope, &synthetic_decl, required_decl), match);
            T_ASSERT_EQ_I(tc_satisfies_iface_body(&sem, scope, &synthetic_decl, required_decl->aliased), match);
            tc_sem *from_fn = tc_sem_function(&sem, NULL, 0, synthetic, 0);
            tc_sem *to_fn = tc_sem_function(&sem, NULL, 0, required, 0);
            T_ASSERT_EQ_I(prove_checked_type_readonly(&cc, from_fn, to_fn,
                                                     TC_REL_CONVERSION_FREE), n < 2 ? match : -1);
        }
        T_ASSERT(!memcmp(&cc, &snapshot, sizeof cc));
        T_ASSERT(!memcmp(&synthetic_method, &before, sizeof synthetic_method));
    }
    /* A real interface omission means void despite an incidental stale result cache. */
    synthetic_decl.common_origin = NULL;
    synthetic_method.sem_ret = tc_sem_prim(&sem, TCS_INT);
    T_ASSERT_EQ_I(prove_checked_type_readonly(&cc, synthetic, void_type, TC_REL_CONVERSION_FREE), 1);
    T_ASSERT_EQ_I(tc_satisfies_iface_strict(&sem, scope, &synthetic_decl, &void_decl), 1);
    T_ASSERT_EQ_I(prove_checked_type_readonly(&cc, synthetic, integer, TC_REL_CONVERSION_FREE), 0);
    /* Unknown concrete methods retain unavailable evidence rather than implicit void. */
    synthetic_body.kind = TC_T_CLASS;
    synthetic_method.sem_ret = NULL;
    T_ASSERT_EQ_I(prove_checked_type_readonly(&cc, synthetic, void_type, TC_REL_CONVERSION_FREE), -1);
    T_ASSERT_EQ_I(tc_satisfies_iface_strict(&sem, scope, &synthetic_decl, &void_decl), 0);
    tc_check_dispose(&cc);
    tc_scope_prefer_src(NULL, NULL);
    tc_sem_ctx_destroy(&sem);
    tc_arena_destroy(&arena);
}

static void contract_constraint_provenance(void) {
    const char *path = "constraint-owner.tc";
    const char *source =
        "type Owner = class { fn accept<X:int>(value:X)->void {} }\n"
        "type Value = struct { n:int }\n"
        "prototype Value { fn accept<X:int>(value:X)->void {} }\n";
    tc_arena arena; tc_arena_init(&arena, 4096);
    tc_parser parser; tc_parser_init(&parser, &arena, path, source, strlen(source));
    tc_module *module = tc_parse_module(&parser);
    T_ASSERT_EQ_I(parser.errors, 0);
    tc_decl *owner = module->decls[0], *prototype = module->decls[2];
    tc_method *method = &owner->aliased->methods[0];
    T_ASSERT(method->lexical_owner == owner);
    T_ASSERT(prototype->methods[0].lexical_owner == prototype);

    tc_sem_ctx sem; tc_sem_ctx_init(&sem, &arena);
    tc_scope_prefer_src(NULL, NULL);
    tc_scope *scope = tc_resolve_module(&arena, module);
    tc_check cc; tc_check_init(&cc, &sem, scope, path); cc.module = module;
    tc_sem *integer = tc_sem_prim(&sem, TCS_INT);
    tc_type *constraint = method->generics[0].constraint;
    T_ASSERT(!satisfies_decl_constraint(&cc, integer, constraint, NULL, 0, NULL, NULL, 0));
    T_ASSERT(satisfies_decl_constraint(&cc, integer, constraint, NULL, 0,
                                      owner, method->generics, method->ngenerics));
    const char *caller_path = "constraint-caller.tc";
    tc_scope_prefer_src(caller_path, module);
    tc_check snapshot = cc;
    tc_sem *arguments[] = {integer, tc_sem_prim(&sem, TCS_STRING)};
    for (int i = 0; i < 2; i++) {
        T_ASSERT_EQ_I(satisfies_decl_constraint(&cc, arguments[i], constraint, NULL, 0,
                                               owner, method->generics, method->ngenerics), i == 0);
        T_ASSERT(!memcmp(&cc, &snapshot, sizeof cc));
        T_ASSERT(tc_scope_cur_src() == caller_path);
    }
    tc_check_dispose(&cc);
    tc_scope_prefer_src(NULL, NULL);
    tc_sem_ctx_destroy(&sem);
    tc_arena_destroy(&arena);
}

void suite_fn_contract_context(void) {
    static const char path[] = "fn-contract-context.tc";
    static const char source[] =
        "type Point = struct { x: int }\n"
        "type Wide = struct { x: int, y: int }\n"
        "type Recursive = class { mut fn init() {} fn check(p: Recursive?) -> p is Recursive = p != null }\n"
        "type Read = interface { fn ()(p: Point) -> int }\n"
        "type Write = interface { fn ()(mut p: Point) -> int }\n"
        "type Guard = interface { fn ()(p: Point?) -> p is Point }\n"
        "type Renamed = interface { fn ()(value: Point?) -> value is Point }\n"
        "type Plain = interface { fn ()(p: Point?) -> bool }\n"
        "type First = interface { fn ()(a: Point?, b: Point?) -> a is Point }\n"
        "type Second = interface { fn ()(a: Point?, b: Point?) -> b is Point }\n";
    tc_arena arena; tc_arena_init(&arena, 4096);
    tc_parser parser; tc_parser_init(&parser, &arena, path, source, strlen(source));
    tc_module *module = tc_parse_module(&parser);
    T_ASSERT_EQ_I(parser.errors, 0);
    for (int i = 0; i < module->ndecls; i++) module->decls[i]->src_path = path;
    tc_sem_ctx sem; tc_sem_ctx_init(&sem, &arena);
    tc_scope_prefer_src(NULL, NULL);
    tc_scope *scope = tc_resolve_module(&arena, module);
    tc_check cc; tc_check_init(&cc, &sem, scope, path);
    tc_check_module(&cc, module);
    T_ASSERT_EQ_I(cc.errors, 0);
    tc_scope_prefer_src(path, module);

    tc_sem *point = contract_type(&cc, "Point");
    tc_sem *nullable = tc_sem_nullable(&sem, point);
    tc_sem *integer = tc_sem_prim(&sem, TCS_INT), *boolean = tc_sem_prim(&sem, TCS_BOOL);
    tc_sem *write = member_type(&cc, NULL, contract_type(&cc, "Write"), "()", 2);
    tc_sem *guard = member_type(&cc, NULL, contract_type(&cc, "Guard"), "()", 2);
    T_ASSERT(write && write->kind == TCS_FUNCTION);
    T_ASSERT(guard && guard->kind == TCS_FUNCTION);
    T_ASSERT(tc_sem_param_mut(write, 0));
    T_ASSERT_EQ_I(tc_sem_guard_param(guard), 0);
    T_ASSERT(tc_sem_guard_type(guard) == point);

    static const struct {
        const char *left, *right;
        int nparams, nullable, mut, guard;
    } cases[] = {
        { "Read", "Write", 1, 0, 1, -1 },
        { "Guard", "Renamed", 1, 1, 0, 0 },
        { "Guard", "Plain", 1, 1, 0, -1 },
        { "First", "Second", 2, 1, 0, -1 }
    };
    for (int c = 0; c < 4; c++) {
        tc_sem *alternatives[] = { contract_type(&cc, cases[c].left), contract_type(&cc, cases[c].right) };
        for (int reverse = 0; reverse < 2; reverse++) {
            tc_sem *ordered[] = { alternatives[reverse], alternatives[1 - reverse] };
            cc.scope = tc_scope_new(&arena, scope);
            tc_sym *parameter = tc_scope_add(cc.scope, TC_SYM_GENERIC, "T", 1, NULL);
            parameter->type = tc_sem_union(&sem, ordered, 2);
            tc_sem *receiver = tc_sem_named(&sem, "T", 1);
            tc_sem *arg = cases[c].nullable ? nullable : point;
            tc_sem *args[] = { arg, arg };
            tc_expr call = { .kind = TC_E_CALL, .line = 1, .col = 1 };
            tc_sem *signature = union_bound_operator(&cc, &call, receiver, "()", 2,
                                                     NULL, args, cases[c].nparams, 0);
            T_ASSERT(signature && signature->kind == TCS_FUNCTION);
            if (!signature || signature->kind != TCS_FUNCTION) continue;
            T_ASSERT_EQ_I(signature->nmembers, cases[c].nparams);
            for (int p = 0; p < signature->nmembers; p++) {
                T_ASSERT(signature->members[p] == arg);
                T_ASSERT_EQ_I(tc_sem_param_mut(signature, p), cases[c].mut);
            }
            T_ASSERT(signature->elem == (cases[c].nullable ? boolean : integer));
            T_ASSERT_EQ_I(tc_sem_guard_param(signature), cases[c].guard);
            T_ASSERT(tc_sem_guard_type(signature) == (cases[c].guard < 0 ? NULL : point));
            T_ASSERT(call.rmethod != NULL);
            T_ASSERT_EQ_I(cc.errors, 0);
        }
        cc.scope = scope;
    }
    contract_named_discovery(&cc);
    contract_names(&cc);
    contract_dispatch_limits(&cc);
    contract_name_graphs();
    contract_origin_names();
    contract_nominal_proofs();
    contract_receiver_origins();
    contract_lexical_lowering();
    contract_generic_bounds();
    contract_self_parameters();
    contract_bound_discovery();
    contract_readonly_proofs();
    contract_variant_rows();
    contract_constraint_provenance();
    contract_synthetic_results();
    tc_check_dispose(&cc);
    tc_scope_prefer_src(NULL, NULL);
    tc_sem_ctx_destroy(&sem);
    tc_arena_destroy(&arena);
}
