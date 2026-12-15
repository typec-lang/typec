#include "tc_chk.h"
#include "tc_codegen.h"
#include "tc_unit.h"

typedef struct {
    tc_arena arena;
    tc_sem_ctx sem;
    tc_check check;
    tc_ir_program *program;
} receiver_fixture;

static void receiver_lower(receiver_fixture *f, const char *source) {
    static const char path[] = "receiver-capture.tc";
    tc_arena_init(&f->arena, 4096);
    tc_parser parser;
    tc_parser_init(&parser, &f->arena, path, source, strlen(source));
    tc_module *module = tc_parse_module(&parser);
    T_ASSERT_EQ_I(parser.errors, 0);
    for (int i = 0; i < module->ndecls; i++) module->decls[i]->src_path = path;
    tc_sem_ctx_init(&f->sem, &f->arena);
    tc_scope_prefer_src(NULL, NULL);
    tc_scope *scope = tc_resolve_module(&f->arena, module);
    tc_check_init(&f->check, &f->sem, scope, path);
    tc_check_module(&f->check, module);
    T_ASSERT_EQ_I(f->check.errors, 0);
    f->program = tc_codegen_module(&f->arena, module, &f->check, 1);
}

static void receiver_dispose(receiver_fixture *f) {
    tc_ir_program_release(f->program);
    tc_check_dispose(&f->check);
    tc_scope_prefer_src(NULL, NULL);
    tc_sem_ctx_destroy(&f->sem);
    tc_arena_destroy(&f->arena);
}

static tc_ir_func *receiver_function(receiver_fixture *f, const char *name) {
    for (int i = 0; i < f->program->nfuncs; i++) {
        tc_ir_func *fn = f->program->funcs[i];
        if (fn->namelen == (int)strlen(name) && !memcmp(fn->name, name, strlen(name))) return fn;
    }
    T_ASSERT(0);
    return NULL;
}

static void receiver_closure(receiver_fixture *f, const char *parent_name,
                             const char *body_name, int captures) {
    tc_ir_func *parent = receiver_function(f, parent_name);
    tc_ir_func *body = receiver_function(f, body_name);
    if (!parent || !body) return;
    T_ASSERT_EQ_I(parent->errors, 0);
    T_ASSERT_EQ_I(body->errors, 0);
    T_ASSERT_EQ_I(body->nupvals, captures);
    if (captures && body->nupvals == captures) {
        tc_ir_param *receiver = &body->params[body->nparams];
        T_ASSERT_EQ_I(receiver->namelen, 4);
        T_ASSERT(!memcmp(receiver->name, "this", 4));
        T_ASSERT_EQ_I(receiver->type.tag, TC_IRT_PTR);
        T_ASSERT_EQ_I(receiver->type.u.ptr, TC_IRP_CLASS);
    }
    int found = 0;
    for (int i = 0; i < parent->ncode; i++) {
        tc_ir_instr *in = &parent->code[i];
        if (in->op != TC_IROP_FUNC_REF || in->namelen != (int)strlen(body_name) ||
            memcmp(in->name, body_name, strlen(body_name))) continue;
        found++;
        T_ASSERT_EQ_I(in->nvals, captures);
        if (captures && in->nvals == captures) {
            tc_vreg actual = TC_VREG_NONE;
            for (int j = 0; j < parent->nparams + parent->nupvals; j++)
                if (parent->params[j].namelen == 4 && !memcmp(parent->params[j].name, "this", 4)) actual = (tc_vreg)j;
            T_ASSERT(actual != TC_VREG_NONE);
            T_ASSERT_EQ_I(in->vals[0], actual);
        }
    }
    T_ASSERT_EQ_I(found, 1);
}

static void receiver_shapes(void) {
    receiver_fixture f;
    receiver_lower(&f,
        "type Box = class {\n"
        " let value: int\n"
        " mut fn init() { this.value = 7 }\n"
        " fn *read() -> fn() -> int = fn() -> int = this.value\n"
        " fn *nested() -> fn() -> fn() -> int = fn() -> fn() -> int = fn() -> int = this.value\n"
        " fn constant() -> fn() -> int = fn() -> int = 13\n"
        " fn shadow() -> fn() -> int = fn() -> int { let value = 17\n return value }\n"
        " fn parameter() -> fn(int) -> int = fn(value: int) -> int = value\n"
        " fn outer(value: int) -> fn() -> int = fn() -> int = value\n"
        "}\nfn main() -> int = 0\n");
    receiver_closure(&f, "Box.read", "Box.read$L0", 1);
    receiver_closure(&f, "Box.nested", "Box.nested$L0", 1);
    receiver_closure(&f, "Box.nested$L0", "Box.nested$L0$L0", 1);
    receiver_closure(&f, "Box.constant", "Box.constant$L0", 0);
    receiver_closure(&f, "Box.shadow", "Box.shadow$L0", 0);
    receiver_closure(&f, "Box.parameter", "Box.parameter$L0", 0);
    tc_ir_func *outer = receiver_function(&f, "Box.outer$L0");
    if (outer) {
        T_ASSERT_EQ_I(outer->nupvals, 1);
        if (outer->nupvals == 1) {
            T_ASSERT_EQ_I(outer->params[outer->nparams].type.tag, TC_IRT_SCALAR);
            T_ASSERT_EQ_I(outer->params[outer->nparams].type.u.scalar, TC_IRS_I64);
        }
    }
    receiver_dispose(&f);
}

static void receiver_capacity(int outer) {
    char source[8192];
    int n = outer ? 64 : 70;
    size_t at = (size_t)snprintf(source, sizeof(source),
        "type Box = class {\n let value: int\n mut fn init() { this.value = 3 }\n"
        " fn *read() -> fn() -> int {\n%s", outer ? "" : "return fn() -> int {\n");
    for (int i = 0; i < n; i++)
        at += (size_t)snprintf(source + at, sizeof(source) - at, "let n%d = %d\n", i, i);
    at += (size_t)snprintf(source + at, sizeof(source) - at,
                           "%s", outer ? "return fn() -> int = " : "return ");
    for (int i = 0; i < n; i++)
        at += (size_t)snprintf(source + at, sizeof(source) - at, "n%d + ", i);
    snprintf(source + at, sizeof(source) - at, "this.value\n%s}\n}\nfn main() -> int = 0\n", outer ? "" : "}\n");
    receiver_fixture f;
    receiver_lower(&f, source);
    if (outer) {
        tc_ir_func *body = receiver_function(&f, "Box.read$L0");
        if (body) {
            T_ASSERT(body->errors > 0);
            T_ASSERT(body->nupvals <= 64);
        }
    } else receiver_closure(&f, "Box.read", "Box.read$L0", 1);
    receiver_dispose(&f);
}

void suite_receiver_capture(void) {
    receiver_shapes();
    receiver_capacity(0);
    receiver_capacity(1);
}
