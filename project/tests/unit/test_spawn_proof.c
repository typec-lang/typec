/* Two compilations reuse the program, function and instruction addresses. Only
 * the definition of v2 changes: a separate array, or an alias of the gift v1. */
#include "tc_chk.h"
#include "tc_codegen.h"
#include "tc_emit.h"
#include "tc_opt.h"
#include "tc_unit.h"
#include "vendor/subprocess/subprocess.h"

typedef struct {
    tc_ir_program prog;
    tc_ir_func parent, child;
    tc_ir_instr code[8], body[2];
} fixture;

typedef struct {
    uint32_t proof;
    uint32_t words[24];
    int count;
} emission;

static int compile_case(fixture *x, int alias, emission *out) {
    memset(x, 0, sizeof *x);
    tc_ir_func *f = &x->parent, *g = &x->child;
    tc_ir_func *funcs[] = { f, g };
    x->prog.funcs = funcs;
    x->prog.nfuncs = 2;
    tc_ir_type array = tc_ir_ptr_t(TC_IRP_ARRAY), num = tc_ir_scalar_t(TC_IRS_I64);
    tc_ir_param param = { .type = array };
    *g = (tc_ir_func){ .name = "child", .namelen = 5, .params = &param, .nparams = 1,
        .code = x->body, .codecap = 2, .nregs = 2, .rettypes = &num, .nrettypes = 1 };
    tc_ir_instr *in = tc_ir_emit(g, TC_IROP_ARRAY_LENGTH);
    in->dest = 1; in->a = 0; in->type = num;
    tc_ir_emit(g, TC_IROP_RET)->a = 1;

    *f = (tc_ir_func){ .name = "main", .namelen = 4, .code = x->code, .codecap = 8,
        .nregs = 6, .rettypes = &num, .nrettypes = 1 };
    in = tc_ir_emit(f, TC_IROP_CONST_INT);
    in->dest = 0; in->type = num;
    in = tc_ir_emit(f, TC_IROP_ARRAY_ALLOC);
    in->dest = 1; in->a = 0; in->type = num;
    in = tc_ir_emit(f, alias ? TC_IROP_MOV : TC_IROP_ARRAY_ALLOC);
    in->dest = 2; in->a = alias ? 1 : 0; in->type = alias ? array : num;
    tc_vreg gift = 1, results[] = { 4, 5 };
    signed char kind = 2;
    in = tc_ir_emit(f, TC_IROP_SPAWN);
    in->dest = 3; in->type = tc_ir_ptr_t(TC_IRP_PROCESS);
    in->name = g->name; in->namelen = g->namelen;
    in->vals = &gift; in->nvals = 1; in->arg_chan = &kind;
    in = tc_ir_emit(f, TC_IROP_ARRAY_PUSH);
    in->a = 2; in->b = 0; in->type = num;
    in = tc_ir_emit(f, TC_IROP_PROC_AWAIT);
    in->a = 3; in->dests = results; in->ndests = 2; in->type = num;
    tc_ir_emit(f, TC_IROP_RET)->a = 4;

    tc_opt_set_mask(0);
    uint8_t phys[] = { 0, 1, 2, 3, 4, 5 };
    tc_constpool cp = { 0 };
    out->count = 0;
    for (int i = 0; i < 2; i++) {
        int n = tc_emit_func(funcs[i], phys, out->words + out->count, 24 - out->count,
                             &cp, 6, &x->prog, 0, 0, 0, NULL, NULL, NULL);
        tc_constpool_free(&cp);
        if (n <= 0) { tc_ir_program_release(&x->prog); return 0; }
        out->count += n;
    }
    tc_ir_program_release(&x->prog);
    for (int i = 0; i < out->count; i++) {
        if ((out->words[i] & 255) == TV_PROC_START) {
            out->proof = out->words[i] >> 16;
            return 1;
        }
    }
    return 0;
}

#ifdef _WIN32
#include <fcntl.h>
#include <io.h>
#endif

int spawn_proof_child(int alias) {
    fixture x;
    emission result = { 0 };
    if (!compile_case(&x, alias, &result)) return 1;
#ifdef _WIN32
    _setmode(_fileno(stdout), _O_BINARY);
#endif
    return fwrite(&result, sizeof result, 1, stdout) == 1 ? 0 : 1;
}

static int isolated(const char *self, int alias, emission *out) {
    const char *args[] = { self, "--spawn-proof", alias ? "alias" : "distinct", NULL };
    tv_subprocess_options options = { .argv = args, .inherit_env = 1, .search_path = 1,
                                      .err.kind = TV_SP_STDIO_INHERIT };
    tv_subprocess *p = tv_subprocess_spawn(&options, NULL);
    if (!p) return 0;
    size_t got = 0;
    while (got < sizeof *out) {
        ssize_t n = tv_subprocess_read_stdout(p, (char *)out + got, sizeof *out - got);
        if (n <= 0) break;
        got += (size_t)n;
    }
    tv_subprocess_status status;
    int ok = tv_subprocess_wait(p, &status) == TV_SP_OK && status.exited && !status.exit_code;
    tv_subprocess_destroy(p);
    return ok && got == sizeof *out;
}

static int pool_proof(tc_ir_program *prog, tc_ir_func *f) {
    uint8_t phys[64];
    uint32_t words[256];
    if (f->nregs > 64) return -1;
    for (int i = 0; i < f->nregs; i++) phys[i] = (uint8_t)i;
    tc_constpool cp = { 0 };
    int n = tc_emit_func(f, phys, words, 256, &cp, f->nregs, prog, 0, 0, 0, NULL, NULL, NULL);
    tc_constpool_free(&cp);
    for (int i = 0; i < n; i++)
        if ((words[i] & 255) == TV_PROC_START) return (words[i] >> 17) & 1;
    return -1;
}

static void pool_exits(int stored) {
    const char *path = "pool.tc";
    char src[512];
    snprintf(src, sizeof src,
        "fn work(a: int[]) -> %s\n"
        "fn main() -> int {\n"
        "    let a = [1]  let hs: process<%s>[] = []  let i = 0\n"
        "    while i < 10 { hs.push(spawn work(a))  i = i + 1 }\n"
        "    let (vs, ss) = process.awaitAll(hs)\n"
        "    a.push(2)  return 0\n"
        "}\n", stored ? "uint = a.length" : "void { let n = a.length }", stored ? "uint" : "void");
    tc_arena arena;
    tc_arena_init(&arena, 4096);
    tc_parser parser;
    tc_parser_init(&parser, &arena, path, src, strlen(src));
    tc_module *module = tc_parse_module(&parser);
    T_ASSERT_EQ_I(parser.errors, 0);
    for (int i = 0; i < module->ndecls; i++) module->decls[i]->src_path = path;
    tc_sem_ctx sem;
    tc_sem_ctx_init(&sem, &arena);
    tc_scope_prefer_src(NULL, NULL);
    tc_check check;
    tc_check_init(&check, &sem, tc_resolve_module(&arena, module), path);
    tc_check_module(&check, module);
    T_ASSERT_EQ_I(check.errors, 0);
    tc_ir_program *prog = tc_codegen_module(&arena, module, &check, 1);
    int found = 0;
    for (int i = 0; i < prog->nfuncs; i++) {
        tc_ir_func *f = prog->funcs[i];
        if (f->namelen != 4 || memcmp(f->name, "main", 4)) continue;
        found++;
        tc_ir_instr *branches[3] = { 0 }, *await = NULL;
        int n = 0;
        for (int j = 0; j < f->ncode; j++) {
            tc_ir_instr *in = &f->code[j];
            if (in->op == TC_IROP_BR && n < 3) branches[n++] = in;
            if (in->op == TC_IROP_PROC_AWAIT) await = in;
        }
        T_ASSERT(n == 2 + stored && await && await->ndests == 2);
        if (n != 2 + stored || !await || await->ndests != 2) break;
        T_ASSERT_EQ_I(pool_proof(prog, f), 1);
        int target = branches[0]->label_false;
        branches[0]->label_false = branches[1]->label_false;
        T_ASSERT_EQ_I(pool_proof(prog, f), 0);
        branches[0]->label_false = branches[1]->label_true;
        T_ASSERT_EQ_I(pool_proof(prog, f), 0);
        branches[0]->label_false = target;
        if (stored) {
            target = branches[2]->label_false;
            branches[2]->label_false = branches[1]->label_false;
            T_ASSERT_EQ_I(pool_proof(prog, f), 0);
            branches[2]->label_false = target;
        }
        await->imm = 1;
        T_ASSERT_EQ_I(pool_proof(prog, f), 0);
        await->imm = 0;
        tc_vreg count = branches[1][-1].b;
        tc_vreg result = await->dests[0];
        await->dests[0] = count;
        T_ASSERT_EQ_I(pool_proof(prog, f), 0);
        await->dests[0] = result;
        T_ASSERT_EQ_I(pool_proof(prog, f), 1);
    }
    T_ASSERT_EQ_I(found, 1);
    tc_ir_program_release(prog);
    tc_check_dispose(&check);
    tc_scope_prefer_src(NULL, NULL);
    tc_sem_ctx_destroy(&sem);
    tc_arena_destroy(&arena);
}

void test_spawn_proof(const char *self) {
    pool_exits(0);
    pool_exits(1);
    fixture x;
    emission alone[2] = { 0 }, pair[2] = { 0 };
    for (int i = 0; i < 2; i++) {
        T_ASSERT(isolated(self, i, &alone[i]));
        T_ASSERT_EQ_I(alone[i].proof, i ? 4 : 6); /* plain in both, quiet only when distinct */
    }
    for (int i = 0; i < 2; i++) {
        T_ASSERT(compile_case(&x, i, &pair[i]));
        T_ASSERT_EQ_I(pair[i].proof, alone[i].proof);
        T_ASSERT_EQ_I(pair[i].count, alone[i].count);
        T_ASSERT(!memcmp(pair[i].words, alone[i].words, sizeof pair[i].words));
    }
}
