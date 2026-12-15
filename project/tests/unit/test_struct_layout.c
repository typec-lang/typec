/* A struct's slots are its fields in declaration order: the shape the compiler emits, the slot a
 * literal stores to, and the pointer and null masks the loader derives from them. */
#include "tc_ast.h"
#include "tc_check.h"
#include "tc_codegen.h"
#include "tc_parse.h"
#include "tc_resolve.h"
#include "tc_tvbc.h"
#include "tc_unit.h"
#include "tvloader.h"

#include <string.h>

static int shapes_with(const tv_loaded_program *p, unsigned nfields, unsigned ptrs, unsigned nulls) {
    int found = 0;
    for (unsigned s = 0; s < p->num_structs; s++) {
        const tv_loaded_struct_shape *sh = &p->struct_shapes[s];
        if (sh->num_fields != nfields || sh->data_size != nfields * 8) continue;
        unsigned pm = 0, nm = 0;
        for (unsigned f = 0; f < nfields; f++) {
            pm |= (unsigned)((sh->cached_ptrbm[f / 8] >> (f % 8)) & 1) << f;
            nm |= (unsigned)((sh->cached_init_nullbm[f / 8] >> (f % 8)) & 1) << f;
        }
        found += pm == ptrs && nm == nulls;
    }
    return found;
}

void suite_struct_layout(void) {
    static const char source[] =
        "type A = struct { id: int, name: string, n: int? }\n"
        "type B = struct { name: string, id: int }\n"
        "type W<T> = struct { idx: uint, value: T }\n"
        "type L = struct { a: int }\n"
        "type R = struct { b: string, c: f64?, d: int }\n"
        "type J = L & R\n"
        "type V = variant { Ok(n: int?, s: string) }\n"
        "fn readId(a: A) -> int = a.id\n"
        "fn readHead(h: { id: int }) -> int = h.id\n"
        "fn main() -> int {\n"
        "    let a: A = { n: null, name: \"x\", id: 7 }\n"
        "    let b: B = { id: 1, name: \"y\" }\n"
        "    let wi: W<int> = { value: 1, idx: 1u }\n"
        "    let ws: W<string> = { value: \"s\", idx: 2u }\n"
        "    let wn: W<int?> = { value: null, idx: 3u }\n"
        "    let j: J = { d: 1, c: null, b: \"j\", a: 2 }\n"
        "    let v = V.Ok(null, \"s\")\n"
        "    if v is V.Ok { return v.s.length() as int }\n"
        "    return readId(a) + readHead(a) + b.id + wi.value + (wn.value ?? 0) + ws.value.length() as int + j.a\n"
        "}\n";
    const char *path = "<unit-struct-layout>";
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
    tc_ir_program *program = tc_codegen_module(&arena, module, &cc, 1);

    tc_ir_func *fn = NULL;
    for (int j = 0; j < program->nfuncs; j++)
        if (program->funcs[j]->namelen == 4 && !memcmp(program->funcs[j]->name, "main", 4)) fn = program->funcs[j];
    T_ASSERT(fn != NULL);
    if (!fn) return;
    /* the first literal is written n, name, id and lands on slots 2, 1, 0 */
    int sets[3], nsets = 0;
    for (int j = 0; j < fn->ncode && nsets < 3; j++)
        if (fn->code[j].op == TC_IROP_STRUCT_SET) sets[nsets++] = (int)fn->code[j].imm;
    T_ASSERT_EQ_I(nsets, 3);
    T_ASSERT_EQ_I(sets[0], 2); T_ASSERT_EQ_I(sets[1], 1); T_ASSERT_EQ_I(sets[2], 0);

    tv_loaded_program *loaded = NULL;
    T_ASSERT_EQ_I(tc_tvbc_build_program(program, &loaded), 0);
    if (!loaded) return;
    T_ASSERT_EQ_I(shapes_with(loaded, 3, 2, 4), 1);    /* A: id, name*, n? */
    T_ASSERT_EQ_I(shapes_with(loaded, 2, 1, 0), 1);    /* B: name*, id, the same names elsewhere */
    T_ASSERT_EQ_I(shapes_with(loaded, 2, 0, 0), 1);    /* W<int> */
    T_ASSERT_EQ_I(shapes_with(loaded, 2, 2, 0), 1);    /* W<string> */
    T_ASSERT_EQ_I(shapes_with(loaded, 2, 0, 2), 1);    /* W<int?> */
    T_ASSERT_EQ_I(shapes_with(loaded, 4, 2, 4), 1);    /* J: a, b*, c?, d, A's fields then R's */
    T_ASSERT_EQ_I(shapes_with(loaded, 3, 4, 2), 1);    /* V.Ok: tag, n?, s* */
    tv_program_free(loaded);
}
