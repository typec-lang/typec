#include "tc_chk.h"
#include "tc_unit.h"

static tc_sem *context_type(tc_check *cc, const char *name) {
    tc_type type = { .kind = TC_T_NAME, .name = name, .namelen = (int)strlen(name) };
    return tc_lower_type_scoped(cc->sem, cc->scope, &type);
}

void suite_const_context(void) {
    static const char path[] = "const-context.tc";
    static const char source[] =
        "type Point = struct { x: int }\n"
        "type Reader = interface { fn get() -> int }\n"
        "type Sized = interface { fn size() -> int }\n"
        "type First = class { mut fn init() {} fn get() -> int = 1 fn size() -> int = 2 }\n"
        "type Second = class { mut fn init() {} fn get() -> int = 3 fn size() -> int = 4 }\n"
        "type Small = variant { Ok(value: int) }\n"
        "type Large = variant { Ok(value: int), Err(code: int) }\n"
        "type List<T> = T[]\n"
        "type Wrapped<T> = variant { Value(value: T) }\n";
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

    tc_sem *integer = tc_sem_prim(&sem, TCS_INT);
    tc_sem *point = context_type(&cc, "Point");
    tc_sem *first = context_type(&cc, "First"), *second = context_type(&cc, "Second");
    tc_sem *reader = context_type(&cc, "Reader"), *sized = context_type(&cc, "Sized");
    tc_sem *ro_first = tc_sem_const(&sem, first), *ro_reader = tc_sem_const(&sem, reader);
    tc_expr value = { .kind = TC_E_IDENT, .name = "value", .namelen = 5, .sem = ro_first };

    /* Structural interface satisfaction must not bypass the reference restriction. */
    T_ASSERT(assignable_ctx(&cc, &value, first, reader));
    T_ASSERT(assignable_ctx(&cc, &value, first, ro_reader));
    T_ASSERT(assignable_ctx(&cc, &value, ro_first, ro_reader));
    T_ASSERT(!assignable_ctx(&cc, &value, ro_first, reader));
    T_ASSERT(assignable_ctx(&cc, &value, tc_sem_nullable(&sem, ro_first), tc_sem_nullable(&sem, ro_reader)));
    T_ASSERT(!assignable_ctx(&cc, &value, tc_sem_nullable(&sem, ro_first), tc_sem_nullable(&sem, reader)));
    tc_sem *interfaces[] = { reader, sized };
    tc_sem *joined = tc_sem_join(&sem, interfaces, 2), *ro_joined = tc_sem_const(&sem, joined);
    T_ASSERT(assignable_ctx(&cc, &value, first, ro_joined));
    T_ASSERT(assignable_ctx(&cc, &value, ro_first, ro_joined));
    T_ASSERT(!assignable_ctx(&cc, &value, ro_first, joined));

    tc_sem *small = context_type(&cc, "Small"), *large = context_type(&cc, "Large");
    tc_sem *ro_small = tc_sem_const(&sem, small), *ro_large = tc_sem_const(&sem, large);
    T_ASSERT(assignable_ctx(&cc, &value, small, large));
    T_ASSERT(assignable_ctx(&cc, &value, ro_small, ro_large));
    T_ASSERT(!assignable_ctx(&cc, &value, ro_small, large));

    /* An explicit mutable lambda parameter cannot satisfy a readonly input contract. */
    tc_type point_ast = { .kind = TC_T_NAME, .name = "Point", .namelen = 5 };
    tc_param parameter = { .name = "p", .namelen = 1, .type = &point_ast };
    tc_expr body = { .kind = TC_E_IDENT, .name = "answer", .namelen = 6, .sem = integer };
    tc_expr lambda = { .kind = TC_E_LAMBDA, .params = &parameter, .nparams = 1, .a = &body };
    tc_sem *ro_point = tc_sem_const(&sem, point);
    tc_sem *alternatives[] = { ro_point, integer };
    tc_sem *readonly_union = tc_sem_union(&sem, alternatives, 2);
    T_ASSERT(assignable_ctx(&cc, &value, ro_point, readonly_union));
    T_ASSERT(assignable_ctx(&cc, &value, ro_point, tc_sem_nullable(&sem, readonly_union)));
    T_ASSERT(assignable_ctx(&cc, &value, ro_point, tc_sem_prim(&sem, TCS_ANY)));
    T_ASSERT(assignable_ctx(&cc, &value, ro_point, tc_sem_prim(&sem, TCS_ERROR)));
    tc_sem *mutable_fn = tc_sem_function(&sem, &point, 1, integer, 0);
    tc_sem *readonly_fn = tc_sem_function(&sem, &ro_point, 1, integer, 0);
    T_ASSERT(assignable_ctx(&cc, &lambda, mutable_fn, mutable_fn));
    T_ASSERT(!assignable_ctx(&cc, &lambda, mutable_fn, readonly_fn));
    tc_type int_ast = { .kind = TC_T_NAME, .name = "int", .namelen = 3 };
    tc_type nested_ast[2], *nested_params[2];
    tc_sem *nested_mutable = point, *nested_readonly = ro_point;
    for (int layer = 0; layer < 2; layer++) {
        nested_params[layer] = layer ? &nested_ast[layer - 1] : &point_ast;
        nested_ast[layer] = (tc_type){ .kind = TC_T_FN, .list = &nested_params[layer], .nlist = 1, .ret = &int_ast };
        nested_mutable = tc_sem_function(&sem, &nested_mutable, 1, integer, 0);
        nested_readonly = tc_sem_function(&sem, &nested_readonly, 1, integer, 0);
        tc_param callback_parameter = { .name = "callback", .namelen = 8, .type = &nested_ast[layer] };
        tc_expr callback_lambda = { .kind = TC_E_LAMBDA, .params = &callback_parameter, .nparams = 1, .a = &body };
        tc_sem *actual = tc_sem_function(&sem, &nested_mutable, 1, integer, 0);
        tc_sem *expected = tc_sem_function(&sem, &nested_readonly, 1, integer, 0);
        T_ASSERT(assignable_ctx(&cc, &callback_lambda, actual, expected) == (layer == 0));
    }
    tc_expr result_body = { .kind = TC_E_IDENT, .name = "result", .namelen = 6, .sem = ro_small };
    tc_expr result_lambda = { .kind = TC_E_LAMBDA, .a = &result_body };
    tc_sem *ro_result = tc_sem_function(&sem, NULL, 0, ro_small, 0);
    tc_sem *mutable_result = tc_sem_function(&sem, NULL, 0, small, 0);
    T_ASSERT(assignable_ctx(&cc, &result_lambda, ro_result, ro_result));
    T_ASSERT(!assignable_ctx(&cc, &result_lambda, ro_result, mutable_result));
    tc_decl *wrapped_decl = module->decls[8];
    tc_sem *wrapped_mutable = tc_sem_nominal_g(&sem, wrapped_decl, "Wrapped", 7, &point, 1);
    tc_sem *wrapped_readonly = tc_sem_nominal_g(&sem, wrapped_decl, "Wrapped", 7, &ro_point, 1);
    tc_expr wrapped_body = { .kind = TC_E_IDENT, .name = "wrapped", .namelen = 7, .sem = wrapped_readonly };
    tc_expr wrapped_lambda = { .kind = TC_E_LAMBDA, .a = &wrapped_body };
    tc_sem *wrapped_from = tc_sem_function(&sem, NULL, 0, wrapped_readonly, 0);
    tc_sem *wrapped_to = tc_sem_function(&sem, NULL, 0, wrapped_mutable, 0);
    T_ASSERT(!assignable_ctx(&cc, &wrapped_lambda, wrapped_from, wrapped_to));
    T_ASSERT(assignable_ctx(&cc, &wrapped_lambda, wrapped_from, wrapped_from));

    tc_sem *array = tc_sem_array(&sem, point), *ro_array = tc_sem_const(&sem, array);
    tc_decl *list_decl = module->decls[7];
    tc_sem *list = tc_sem_nominal_g(&sem, list_decl, "List", 4, &point, 1);
    T_ASSERT(assignable_ctx(&cc, &value, array, list));
    T_ASSERT(assignable_ctx(&cc, &value, ro_array, tc_sem_const(&sem, list)));
    T_ASSERT(!assignable_ctx(&cc, &value, ro_array, list));

    /* A new readonly array can adapt its elements; an existing writable array cannot. */
    tc_expr *items[] = { &value };
    tc_expr literal = { .kind = TC_E_ARRAY, .list = items, .nlist = 1 };
    tc_sem *source_array = tc_sem_array(&sem, ro_first);
    tc_sem *target_array = tc_sem_array(&sem, reader);
    T_ASSERT(assignable_ctx(&cc, &literal, source_array, tc_sem_const(&sem, target_array)));
    T_ASSERT(!assignable_ctx(&cc, &literal, source_array, target_array));
    T_ASSERT(!assignable_ctx(&cc, &value, source_array, tc_sem_const(&sem, target_array)));

    tc_sem *common = class_iface_lub(&cc, first, second);
    tc_sem *readonly_common = class_iface_lub(&cc, ro_first, second);
    T_ASSERT(common && readonly_common == tc_sem_const(&sem, common));
    T_ASSERT(class_iface_lub(&cc, second, ro_first) == readonly_common);
    T_ASSERT(class_iface_lub(&cc, ro_first, reader) == ro_reader);
    T_ASSERT(join_nominals(&cc, tc_sem_nullable(&sem, ro_first), second) ==
             tc_sem_nullable(&sem, tc_sem_const(&sem, common)));

    tc_check_dispose(&cc);
    tc_scope_prefer_src(NULL, NULL);
    tc_sem_ctx_destroy(&sem);
    tc_arena_destroy(&arena);
}
