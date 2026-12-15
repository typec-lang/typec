#include "tc_chk.h"
#include "tc_codegen.h"
#include "tc_unit.h"

typedef struct {
    tc_arena arena;
    tc_sem_ctx sem;
    tc_check check;
    tc_ir_program *program;
} static_arguments_fixture;

static tc_ir_func *static_function(static_arguments_fixture *f, const char *name, int len) {
    for (int i = 0; i < f->program->nfuncs; i++) {
        tc_ir_func *fn = f->program->funcs[i];
        if (fn->namelen == len && !memcmp(fn->name, name, (size_t)len)) return fn;
    }
    T_ASSERT(0);
    return NULL;
}

static tc_ir_instr *static_call(tc_ir_func *fn) {
    tc_ir_instr *call = NULL;
    int count = 0;
    for (int i = 0; i < fn->ncode; i++) {
        if (fn->code[i].op != TC_IROP_CALL) continue;
        call = &fn->code[i];
        count++;
    }
    T_ASSERT_EQ_I(count, 1);
    return call;
}

static tc_ir_type static_operand_type(tc_ir_func *fn, tc_vreg reg) {
    if (reg < (tc_vreg)fn->nparams) return fn->params[reg].type;
    for (int i = 0; i < fn->ncode; i++)
        if (fn->code[i].dest == reg) return fn->code[i].type;
    T_ASSERT(0);
    return tc_ir_void_t();
}

static void static_numeric_type(tc_ir_type type, int scalar) {
    T_ASSERT_EQ_I(type.tag, TC_IRT_SCALAR);
    if (type.tag == TC_IRT_SCALAR) T_ASSERT_EQ_I(type.u.scalar, scalar);
}

static void static_argument_shape(static_arguments_fixture *f, tc_ir_func *caller,
                                  int scalar, int casts, int direct_parameter) {
    if (!caller) return;
    T_ASSERT_EQ_I(caller->errors, 0);
    tc_ir_instr *call = static_call(caller);
    if (!call) return;
    tc_ir_func *callee = static_function(f, call->name, call->namelen);
    T_ASSERT_EQ_I(call->nvals, 1);
    T_ASSERT(call->arg_nb == NULL);
    if (!callee || call->nvals != 1) return;
    T_ASSERT_EQ_I(callee->errors, 0);
    T_ASSERT_EQ_I(callee->nparams, 1);
    T_ASSERT_EQ_I(callee->nrettypes, 1);
    static_numeric_type(static_operand_type(caller, call->vals[0]), scalar);
    if (callee->nparams == 1) static_numeric_type(callee->params[0].type, scalar);
    if (callee->nrettypes == 1) static_numeric_type(callee->rettypes[0], scalar);
    static_numeric_type(call->type, scalar);
    int actual_casts = 0;
    for (int i = 0; i < caller->ncode; i++) actual_casts += caller->code[i].op == TC_IROP_CAST;
    T_ASSERT_EQ_I(actual_casts, casts);
    if (direct_parameter) T_ASSERT_EQ_I(call->vals[0], 0);
}

static void static_nullable_shape(static_arguments_fixture *f, const char *name,
                                   int bit, int casts, int numeric) {
    tc_ir_func *fn = static_function(f, name, (int)strlen(name));
    if (!fn) return;
    tc_ir_instr *call = static_call(fn);
    if (!call) return;
    T_ASSERT_EQ_I(call->nvals, 1);
    T_ASSERT(call->arg_nb != NULL);
    if (call->arg_nb && call->nvals == 1) T_ASSERT_EQ_I(call->arg_nb[0], bit);
    T_ASSERT_EQ_I(call->nb, 1);
    static_numeric_type(call->type, TC_IRS_F64);
    if (numeric && call->nvals == 1)
        static_numeric_type(static_operand_type(fn, call->vals[0]), TC_IRS_F64);
    tc_ir_func *callee = static_function(f, call->name, call->namelen);
    if (callee) {
        T_ASSERT_EQ_I(callee->nparams, 1);
        if (callee->nparams == 1) static_numeric_type(callee->params[0].type, TC_IRS_F64);
        T_ASSERT(callee->has_bnt);
    }
    int actual_casts = 0;
    for (int i = 0; i < fn->ncode; i++) actual_casts += fn->code[i].op == TC_IROP_CAST;
    T_ASSERT_EQ_I(actual_casts, casts);
}

void suite_static_arguments(void) {
    static const char path[] = "static-arguments.tc";
    static const char source[] =
        "type Scalar = int\n"
        "namespace Numeric {\n"
        " type Scalar = f64\n"
        " type Calls = class {\n"
        "  static fn wide(value: Scalar) -> Scalar = value\n"
        "  static fn narrow(value: f32) -> f32 = value\n"
        "  static fn defaultWide(value: Scalar = 7) -> Scalar = value\n"
        "  static fn defaultNarrow(value: f32 = 4.5) -> f32 = value\n"
        "  static fn inferred<T>(value: T) = value\n"
        "  static fn nullable(value: Scalar?) -> Scalar? = value\n"
        "  static fn nullableDefault(value: Scalar? = 7) -> Scalar? = value\n"
        "  static fn nullDefault(value: Scalar? = null) -> Scalar? = value\n"
        " }\n"
        " type Part = impl () { static fn inherited(value: Scalar) -> Scalar = value }\n"
        "}\n"
        "type Alias = Numeric.Calls\n"
        "type Adopted = class { impl Numeric.Part() }\n"
        "type Direct = class { static fn value(value: f64) -> f64 = value }\n"
        "fn direct() -> f64 = Direct.value(1)\n"
        "fn aliasWide() -> f64 = Alias.wide(2)\n"
        "fn aliasNarrow() -> f32 = Alias.narrow(3)\n"
        "fn defaultWide() -> f64 = Alias.defaultWide()\n"
        "fn defaultNarrow() -> f32 = Alias.defaultNarrow()\n"
        "fn typedWide(value: f64) -> f64 = Alias.wide(value)\n"
        "fn typedNarrow(value: f32) -> f32 = Alias.narrow(value)\n"
        "fn adopted() -> f64 = Adopted.inherited(8)\n"
        "fn outer<T>(unused: T) -> f64 = Alias.inferred<f64>(9)\n"
        "fn shadow() -> f64 = outer<bool>(true)\n"
        "fn nullableLiteral() -> f64? = Alias.nullable(7)\n"
        "fn nullableDefault() -> f64? = Alias.nullableDefault()\n"
        "fn nullableTyped(value: f64?) -> f64? = Alias.nullable(value)\n"
        "fn nullableNull() -> f64? = Alias.nullable(null)\n"
        "fn nullableNullDefault() -> f64? = Alias.nullDefault()\n"
        "fn main() -> int = 0\n";
    static_arguments_fixture f;
    tc_arena_init(&f.arena, 4096);
    tc_parser parser;
    tc_parser_init(&parser, &f.arena, path, source, sizeof(source) - 1);
    tc_module *module = tc_parse_module(&parser);
    T_ASSERT_EQ_I(parser.errors, 0);
    for (int i = 0; i < module->ndecls; i++) module->decls[i]->src_path = path;
    tc_sem_ctx_init(&f.sem, &f.arena);
    tc_scope_prefer_src(NULL, NULL);
    tc_scope *scope = tc_resolve_module(&f.arena, module);
    tc_check_init(&f.check, &f.sem, scope, path);
    tc_check_module(&f.check, module);
    T_ASSERT_EQ_I(f.check.errors, 0);
    f.program = tc_codegen_module(&f.arena, module, &f.check, 1);
    const struct { const char *name; int scalar, casts, direct_parameter; } cases[] = {
        { "direct", TC_IRS_F64, 1, 0 },
        { "aliasWide", TC_IRS_F64, 1, 0 },
        { "aliasNarrow", TC_IRS_F32, 1, 0 },
        { "defaultWide", TC_IRS_F64, 1, 0 },
        { "defaultNarrow", TC_IRS_F32, 1, 0 },
        { "typedWide", TC_IRS_F64, 0, 1 },
        { "typedNarrow", TC_IRS_F32, 0, 1 },
        { "adopted", TC_IRS_F64, 1, 0 },
    };
    for (size_t i = 0; i < sizeof(cases) / sizeof(cases[0]); i++) {
        tc_ir_func *fn = static_function(&f, cases[i].name, (int)strlen(cases[i].name));
        static_argument_shape(&f, fn, cases[i].scalar, cases[i].casts, cases[i].direct_parameter);
    }
    tc_ir_func *shadow = static_function(&f, "shadow", 6);
    tc_ir_instr *outer_call = shadow ? static_call(shadow) : NULL;
    if (outer_call) {
        tc_ir_func *outer = static_function(&f, outer_call->name, outer_call->namelen);
        static_argument_shape(&f, outer, TC_IRS_F64, 1, 0);
    }
    static_nullable_shape(&f, "nullableLiteral", 2, 1, 1);
    static_nullable_shape(&f, "nullableDefault", 2, 1, 1);
    static_nullable_shape(&f, "nullableTyped", 1, 0, 1);
    static_nullable_shape(&f, "nullableNull", 1, 0, 0);
    static_nullable_shape(&f, "nullableNullDefault", 1, 0, 0);
    tc_ir_program_release(f.program);
    tc_check_dispose(&f.check);
    tc_scope_prefer_src(NULL, NULL);
    tc_sem_ctx_destroy(&f.sem);
    tc_arena_destroy(&f.arena);
}
