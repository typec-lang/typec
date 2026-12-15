/**
 * tc_ir.c - IR builders, type helpers, and textual LIR dump. See tc_ir.h.
 */

#include "tc_ir.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* ---- type model ------------------------------------------------------- */

tc_ir_type tc_ir_scalar_t(tc_ir_scalar s) { tc_ir_type t; t.tag = TC_IRT_SCALAR; t.u.scalar = s; return t; }
tc_ir_type tc_ir_ptr_t(tc_ir_ptr p)       { tc_ir_type t; t.tag = TC_IRT_PTR;    t.u.ptr = p;    return t; }
tc_ir_type tc_ir_void_t(void)             { tc_ir_type t; t.tag = TC_IRT_VOID;    t.u.scalar = TC_IRS_I64; return t; }

int tc_ir_type_esize(tc_ir_type t) {
    if (t.tag == TC_IRT_PTR) return 8;
    if (t.tag == TC_IRT_VOID) return 0;
    switch (t.u.scalar) {
        case TC_IRS_I8: case TC_IRS_U8: case TC_IRS_BOOL: return 1;
        case TC_IRS_F32: return 4;
        default: return 8;   /* i64/u64/f64 */
    }
}
int tc_ir_is_ptr(tc_ir_type t)    { return t.tag == TC_IRT_PTR; }
int tc_ir_is_scalar(tc_ir_type t) { return t.tag == TC_IRT_SCALAR; }
int tc_ir_is_signed_int(tc_ir_type t) { return t.tag == TC_IRT_SCALAR && (t.u.scalar == TC_IRS_I64 || t.u.scalar == TC_IRS_I8); }
int tc_ir_is_float(tc_ir_type t)  { return t.tag == TC_IRT_SCALAR && (t.u.scalar == TC_IRS_F32 || t.u.scalar == TC_IRS_F64); }
int tc_ir_is_int(tc_ir_type t)    { return t.tag == TC_IRT_SCALAR && !tc_ir_is_float(t) && t.u.scalar != TC_IRS_BOOL; }
int tc_ir_func_npredef(const tc_ir_func *f) { return f->nparams + f->nupvals; }

/* ---- builders --------------------------------------------------------- */

tc_ir_func *tc_ir_func_new(tc_arena *a, const char *name, int namelen) {
    tc_ir_func *f = (tc_ir_func *)tc_arena_alloc(a, sizeof(tc_ir_func));
    memset(f, 0, sizeof(*f));
    f->name = name; f->namelen = namelen; f->arena = a;
    return f;
}

tc_vreg tc_ir_new_reg(tc_ir_func *f) { return f->nregs++; }
int     tc_ir_new_label(tc_ir_func *f) { return f->nlabels++; }

tc_ir_instr *tc_ir_emit(tc_ir_func *f, tc_ir_op op) {
    if (f->ncode == f->codecap) {
        int nc = f->codecap ? f->codecap * 2 : 16;
        tc_ir_instr *nv = (tc_ir_instr *)tc_arena_alloc(f->arena, sizeof(tc_ir_instr) * (size_t)nc);
        if (f->code) memcpy(nv, f->code, sizeof(tc_ir_instr) * (size_t)f->ncode);
        f->code = nv; f->codecap = nc;
    }
    tc_ir_instr *in = &f->code[f->ncode++];
    memset(in, 0, sizeof(*in));
    in->file = f->file;
    in->line = f->current_line;
    in->op = op; in->dest = TC_VREG_NONE; in->a = TC_VREG_NONE; in->b = TC_VREG_NONE; in->c = TC_VREG_NONE;
    in->label_true = in->label_false = -1;
    return in;
}

void tc_ir_program_init(tc_ir_program *p, tc_arena *a) { memset(p, 0, sizeof(*p)); p->arena = a; }

void tc_ir_program_release(tc_ir_program *p) {
    for (int i = 0; i < p->nwarenas; i++) tc_arena_destroy(&p->warenas[i]);
    free(p->warenas);
    p->warenas = NULL; p->nwarenas = 0;
    free(p->quiet_memo); p->quiet_memo = NULL; p->quiet_memo_n = 0;
    free(p->effect_memo); p->effect_memo = NULL; p->effect_memo_n = 0;
    free(p->taken_memo); p->taken_memo = NULL; p->taken_memo_n = 0;
}

int tc_ir_ffi_intern(tc_ir_program *p, const char *lib, int liblen, const char *method, int methodlen, int ordinal, int nargs, int nrets) {
    for (int i = 0; i < p->nffi; i++)
        if (p->ffi[i].ordinal == ordinal && p->ffi[i].liblen == liblen &&
            memcmp(p->ffi[i].lib, lib, (size_t)liblen) == 0) return i;
    if (p->nffi == p->ffi_cap) {
        int nc = p->ffi_cap ? p->ffi_cap * 2 : 8;
        tc_ffi_entry *nv = (tc_ffi_entry *)tc_arena_alloc(p->arena, sizeof(tc_ffi_entry) * (size_t)nc);
        if (p->ffi) memcpy(nv, p->ffi, sizeof(tc_ffi_entry) * (size_t)p->nffi);
        p->ffi = nv; p->ffi_cap = nc;
    }
    p->ffi[p->nffi] = (tc_ffi_entry){ lib, liblen, method, methodlen, ordinal, nargs, nrets };
    return p->nffi++;
}

int tc_ir_class_uid(tc_ir_program *p, const char *name, int len) {
    if (!name) return 0;
    for (int i = 0; i < p->nclass_uids; i++)
        if (p->cnamelens[i] == len && memcmp(p->cnames[i], name, (size_t)len) == 0) return i;
    if (p->nclass_uids == p->class_uid_cap) {
        int nc = p->class_uid_cap ? p->class_uid_cap * 2 : 8;
        const char **nn = (const char **)tc_arena_alloc(p->arena, sizeof(char *) * (size_t)nc);
        int *nl = (int *)tc_arena_alloc(p->arena, sizeof(int) * (size_t)nc);
        if (p->cnames) { memcpy(nn, p->cnames, sizeof(char *) * (size_t)p->nclass_uids); memcpy(nl, p->cnamelens, sizeof(int) * (size_t)p->nclass_uids); }
        p->cnames = nn; p->cnamelens = nl; p->class_uid_cap = nc;
    }
    p->cnames[p->nclass_uids] = name; p->cnamelens[p->nclass_uids] = len;
    return p->nclass_uids++;
}

/* is this method NAME overloaded (declared more than once by some type)? Such names dispatch under
 * `name@sig` keys (tc_codegen method_key). */
int tc_ir_method_overloaded(const tc_ir_program *p, const char *name, int len) {
    for (int i = 0; i < p->novl; i++)
        if (p->ovl_lens[i] == len && memcmp(p->ovl_names[i], name, (size_t)len) == 0) return 1;
    return 0;
}

int tc_ir_method_name_id(const tc_ir_program *p, const char *name, int len) {
    for (int i = 0; i < p->nmnames; i++)
        if (p->mnamelens[i] == len && memcmp(p->mnames[i], name, (size_t)len) == 0) return i;
    return -1;
}

/* Method dispatch NAME -> colored slot. The name's index in `mnames` is NOT the slot: names that
 * never share a class share a slot, so the vtable is as wide as the biggest class rather than as
 * wide as the program's method-name universe (tc_color.c). */
int tc_ir_method_slot(const tc_ir_program *p, const char *name, int len) {
    for (int i = 0; i < p->nmnames; i++)
        if (p->mnamelens[i] == len && memcmp(p->mnames[i], name, (size_t)len) == 0)
            return p->mslots ? p->mslots[i] : i;
    return -1;
}

/* See the header: a spawn's wrapper is rooted ONLY by the register PROC_START put it in, and the
 * child writes through it at completion — so that register must not be recycled while the
 * function can still be running. SPAWN is the only such op: every other GC pointer we emit is
 * reachable either from a register the map already covers for its real live range, or from
 * another object the collector traverses. */
int tc_ir_op_pins_dest_to_end(tc_ir_op op) { return op == TC_IROP_SPAWN || op == TC_IROP_SHARED_SPAWN; }

/* See the header. Deciding from `in->type` alone left every scalar-element array literal unrooted
 * between its ARRAY_ALLOC and the MOV into its variable: `[("x" + i).length(), 7]` allocates while
 * the array temp is live, and the collector freed it (found via generic_call_inside_generic_body
 * once its argument arrays got their real element type, 2026-08-16). */
tc_ir_type tc_ir_dest_type(const tc_ir_instr *in) {
    return in->op == TC_IROP_ARRAY_ALLOC ? tc_ir_ptr_t(TC_IRP_ARRAY) : in->type;
}

void tc_ir_program_add(tc_ir_program *p, tc_ir_func *f) {
    if (p->nfuncs == p->funccap) {
        int nc = p->funccap ? p->funccap * 2 : 16;
        tc_ir_func **nv = (tc_ir_func **)tc_arena_alloc(p->arena, sizeof(tc_ir_func *) * (size_t)nc);
        if (p->funcs) memcpy(nv, p->funcs, sizeof(tc_ir_func *) * (size_t)p->nfuncs);
        p->funcs = nv; p->funccap = nc;
    }
    p->funcs[p->nfuncs++] = f;
}

/* ---- textual dump ----------------------------------------------------- */

static const char *scalar_name(tc_ir_scalar s) {
    switch (s) {
        case TC_IRS_I64: return "i64"; case TC_IRS_U64: return "u64";
        case TC_IRS_I8: return "i8";   case TC_IRS_U8: return "u8";
        case TC_IRS_F32: return "f32"; case TC_IRS_F64: return "f64";
        case TC_IRS_BOOL: return "bool";
    }
    return "?";
}
static const char *ptr_name(tc_ir_ptr p) {
    static const char *n[] = { "struct","class","array","closure","coroutine","string",
                               "variant","interface","ffi","process","channel","sender","receiver" };
    return (p >= 0 && (int)p < (int)(sizeof n / sizeof n[0])) ? n[p] : "?";
}
static void type_str(tc_ir_type t, char *buf, size_t cap) {
    if (t.tag == TC_IRT_VOID) snprintf(buf, cap, "void");
    else if (t.tag == TC_IRT_PTR) snprintf(buf, cap, "ptr<%s>", ptr_name(t.u.ptr));
    else snprintf(buf, cap, "%s", scalar_name(t.u.scalar));
}

const char *tc_ir_op_name(int op);        /* exposed for the unit suite (table-sync lock) */
static const char *op_name(tc_ir_op op) {
    static const char *n[TC_IROP_KIND_COUNT] = {
        "const_int","const_float","const_bool","const_null","mov","clear_null",
        "add","sub","mul","div","mod","neg","shl","shr","band","bor","bxor","bnot",
        "global_get","global_set",
        "cmp_lt","cmp_le","cmp_gt","cmp_ge","cmp_eq","cmp_ne",
        "is_null","is_true","is_false","and","or","not",
        "widen","narrow","cast","label","jmp","br","ret","exit",
        "call","call_method","call_closure","func_ref","call_indirect","ffi_call","coro_alloc","yield","coro_resume","spawn","proc_await","proc_get_err","proc_kill","is_class","has_method",
        "str_const","str_op","str_cat","str_from_bytes","istc","isfc","array_alloc","array_get","array_set","array_length","array_slice","array_push","array_pop",
        "array_resize","array_resize_v","proc_pid","tailrec","array_insert","array_remove","array_concat","array_copyfrom","array_index_of","array_contains",
        "throw","coro_state",
        "struct_alloc","struct_get","struct_set","class_alloc","class_get","class_set",
        "arena_begin","arena_end","chan_new","chan_send","chan_recv","chan_close",
        "select_begin","select_add_send","select_add_recv","select_wait",
        "proc_self","proc_yield","shared_spawn","close_on_drop","proc_notify","ask_token","ask_reply","ask_wait",
        "for_prep","for_loop","ptr_eq"
    };
    return (op >= 0 && op < TC_IROP_KIND_COUNT && n[op]) ? n[op] : "?";
}

const char *tc_ir_op_name(int op) { return op_name((tc_ir_op)op); }

static void reg_str(tc_vreg r, char *buf, size_t cap) {
    if (r == TC_VREG_NONE) snprintf(buf, cap, "_");
    else snprintf(buf, cap, "%%%u", (unsigned)r);
}

void tc_ir_func_dump(const tc_ir_func *f, void *fpv) {
    FILE *fp = (FILE *)fpv;
    char tb[32];
    fprintf(fp, "func %.*s(", f->namelen, f->name);
    for (int i = 0; i < f->nparams; i++) {
        type_str(f->params[i].type, tb, sizeof tb);
        fprintf(fp, "%s%.*s: %s", i ? ", " : "", f->params[i].namelen, f->params[i].name, tb);
    }
    fprintf(fp, ") -> ");
    if (f->nrettypes == 0) fprintf(fp, "void");
    for (int i = 0; i < f->nrettypes; i++) { type_str(f->rettypes[i], tb, sizeof tb); fprintf(fp, "%s%s", i ? ", " : "", tb); }
    fprintf(fp, " {\n");
    for (int i = 0; i < f->ncode; i++) {
        const tc_ir_instr *in = &f->code[i];
        char d[16], a[16], b[16];
        reg_str(in->dest, d, sizeof d); reg_str(in->a, a, sizeof a); reg_str(in->b, b, sizeof b);
        type_str(in->type, tb, sizeof tb);
        switch (in->op) {
            case TC_IROP_LABEL: fprintf(fp, "  L%lld:\n", (long long)in->imm); break;
            case TC_IROP_JMP:   fprintf(fp, "  jmp L%lld\n", (long long)in->imm); break;
            case TC_IROP_BR:    fprintf(fp, "  br %s, L%d, L%d\n", a, in->label_true, in->label_false); break;
            case TC_IROP_CONST_INT:   fprintf(fp, "  %s = const_int %lld : %s\n", d, (long long)in->imm, tb); break;
            case TC_IROP_CONST_FLOAT: fprintf(fp, "  %s = const_float %g : %s\n", d, in->fimm, tb); break;
            case TC_IROP_CONST_BOOL:  fprintf(fp, "  %s = const_bool %lld\n", d, (long long)in->imm); break;
            case TC_IROP_RET:
                fprintf(fp, "  ret");
                for (int k = 0; k < in->nvals; k++) { reg_str(in->vals[k], a, sizeof a); fprintf(fp, "%s %s", k ? "," : "", a); }
                fprintf(fp, "\n");
                break;
            case TC_IROP_YIELD:   /* single value in `a`, tuple in vals */
                fprintf(fp, "  %s", in->imm ? "yield_final" : "yield");
                if (in->nvals) for (int k = 0; k < in->nvals; k++) { reg_str(in->vals[k], a, sizeof a); fprintf(fp, "%s %s", k ? "," : "", a); }
                else if (in->a != TC_VREG_NONE) fprintf(fp, " %s", a);
                fprintf(fp, "\n");
                break;
            case TC_IROP_STR_CONST: fprintf(fp, "  %s = str_const \"%.*s\"\n", d, in->namelen, in->name ? in->name : ""); break;
            case TC_IROP_ARRAY_ALLOC: fprintf(fp, "  %s = array_alloc %s : %s[]\n", d, a, tb); break;
            case TC_IROP_ARRAY_GET:   fprintf(fp, "  %s = array_get %s[%s] : %s\n", d, a, b, tb); break;
            case TC_IROP_ARRAY_SET: { char cc[16]; reg_str(in->c, cc, sizeof cc); fprintf(fp, "  array_set %s[%s] = %s : %s\n", a, b, cc, tb); break; }
            case TC_IROP_ARRAY_LENGTH: fprintf(fp, "  %s = array_length %s\n", d, a); break;
            case TC_IROP_STRUCT_ALLOC: case TC_IROP_CLASS_ALLOC:
                fprintf(fp, "  %s = %s #%lld : %s\n", d, op_name(in->op), (long long)in->imm, tb); break;
            case TC_IROP_STRUCT_GET: case TC_IROP_CLASS_GET:
                fprintf(fp, "  %s = %s %s.#%lld : %s\n", d, op_name(in->op), a, (long long)in->imm, tb); break;
            case TC_IROP_STRUCT_SET: case TC_IROP_CLASS_SET:
                fprintf(fp, "  %s %s.#%lld = %s : %s\n", op_name(in->op), a, (long long)in->imm, b, tb); break;
            case TC_IROP_CALL: {
                fprintf(fp, "  ");
                for (int k = 0; k < in->ndests; k++) { reg_str(in->dests[k], a, sizeof a); fprintf(fp, "%s%s", k ? ", " : "", a); }
                fprintf(fp, " = call %.*s(", in->namelen, in->name ? in->name : "");
                for (int k = 0; k < in->nvals; k++) { reg_str(in->vals[k], a, sizeof a); fprintf(fp, "%s%s", k ? ", " : "", a); }
                fprintf(fp, ")\n");
                break;
            }
            case TC_IROP_CALL_METHOD: {
                char obj[16]; reg_str(in->a, obj, sizeof obj);
                fprintf(fp, "  ");
                for (int k = 0; k < in->ndests; k++) { reg_str(in->dests[k], b, sizeof b); fprintf(fp, "%s%s", k ? ", " : "", b); }
                fprintf(fp, " = call_method %s.%.*s(", obj, in->namelen, in->name ? in->name : "");
                for (int k = 0; k < in->nvals; k++) { reg_str(in->vals[k], b, sizeof b); fprintf(fp, "%s%s", k ? ", " : "", b); }
                fprintf(fp, ")\n");
                break;
            }
            default:
                if (in->b != TC_VREG_NONE) fprintf(fp, "  %s = %s %s, %s : %s\n", d, op_name(in->op), a, b, tb);
                else if (in->a != TC_VREG_NONE) fprintf(fp, "  %s = %s %s : %s\n", d, op_name(in->op), a, tb);
                else fprintf(fp, "  %s = %s : %s\n", d, op_name(in->op), tb);
                break;
        }
    }
    fprintf(fp, "}\n");
}

void tc_ir_program_dump(const tc_ir_program *p, void *fpv) {
    for (int i = 0; i < p->nfuncs; i++) { tc_ir_func_dump(p->funcs[i], fpv); fputc('\n', (FILE *)fpv); }
}
