/**
 * tc_emit.c - IR → typev v18 bytecode instruction words. See tc_emit.h.
 *
 * First emission slice: arithmetic/bitwise (typed RR), MOV, small-int constants
 * (MOV_RI), and single-value RET (FS_RET). Control-flow label fixups, the const pool
 * (for wide constants/strings), calls, and aggregate ops are added in later slices.
 */

#include <stdatomic.h>
#include "tc_emit.h"
#include "tc_diag_table.h"
#include "tc_opt.h"

#include <stdio.h>
#include <stdarg.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>

/* A spawn whose handle no instruction reads needs no handle object: PROC_START's bit 0. */
static int spawn_handle_unused(const tc_ir_func *f, int at) {
    tc_vreg d = f->code[at].dest;
    if (d == TC_VREG_NONE) return 0;
    for (int j = 0; j < f->ncode; j++) {
        const tc_ir_instr *q = &f->code[j];
        if (j != at && q->dest == d) return 0;
        if (q->a == d || q->b == d || q->c == d) return 0;
        for (int k = 0; k < q->nvals; k++) if (q->vals[k] == d) return 0;
        for (int k = 0; k < q->ndests; k++) if (q->dests[k] == d) return 0;
    }
    return 1;
}

/* ---- constant pool ---------------------------------------------------- */

static int cp_push(tc_constpool *cp, uint32_t v) {
    if (cp->nk == cp->cap) { cp->cap = cp->cap ? cp->cap * 2 : 8; cp->k = (uint32_t *)realloc(cp->k, sizeof(uint32_t) * (size_t)cp->cap); }
    cp->k[cp->nk++] = v;
    return cp->nk;                       /* key = 1-based slot of the just-pushed word */
}
int tc_constpool_add32(tc_constpool *cp, uint32_t v) { return cp_push(cp, v); }
int tc_constpool_add64(tc_constpool *cp, uint64_t v) {
    int k = cp_push(cp, (uint32_t)v);    /* lo @ k */
    cp_push(cp, (uint32_t)(v >> 32));    /* hi @ k+1 */
    return k;
}
void tc_constpool_free(tc_constpool *cp) { free(cp->k); cp->k = NULL; cp->nk = cp->cap = 0; }

/* STR_CAT's opcode by RHS variant (tc_cg_ops.c: 0 string, 1 signed int, 2 unsigned, 3 f32, 4 f64, 5 pointer);
 * `k_form` selects the const-pool twin, which the pointer variant does not have. Named constants only --
 * this used to be `TV_STR_CAT_S_R + 2 * variant`, arithmetic on opcode numbers that the drift lane could
 * not guard because the implied five had no names. */
static int str_cat_op(int variant, int k_form) {
    switch (variant) {
        case 0: return k_form ? TV_STR_CAT_S_K : TV_STR_CAT_S_R;
        case 1: return k_form ? TV_STR_CAT_I_K : TV_STR_CAT_I_R;
        case 2: return k_form ? TV_STR_CAT_U_K : TV_STR_CAT_U_R;
        case 3: return k_form ? TV_STR_CAT_F_K : TV_STR_CAT_F_R;
        case 4: return k_form ? TV_STR_CAT_D_K : TV_STR_CAT_D_R;
        case 5: return k_form ? -1 : TV_STR_CAT_PTR_R;
        default: return -1;
    }
}

/* pick the typed RR opcode for an arithmetic/compare op from the IR result type */
static int arith_op(tc_ir_op op, tc_ir_type t) {
    int isf = t.tag == TC_IRT_SCALAR && t.u.scalar == TC_IRS_F32;
    int isd = t.tag == TC_IRT_SCALAR && t.u.scalar == TC_IRS_F64;
    int sgn = tc_ir_is_signed_int(t);
    switch (op) {
        case TC_IROP_ADD: return isf ? TV_ADD_F_RR : isd ? TV_ADD_D_RR : TV_ADD_IU_RR;
        case TC_IROP_SUB: return isf ? TV_SUB_F_RR : isd ? TV_SUB_D_RR : TV_SUB_IU_RR;
        case TC_IROP_MUL: return isf ? TV_MUL_F_RR : isd ? TV_MUL_D_RR : TV_MUL_IU_RR;
        case TC_IROP_DIV: return isf ? TV_DIV_F_RR : isd ? TV_DIV_D_RR : sgn ? TV_DIV_I_RR : TV_DIV_U_RR;
        case TC_IROP_MOD: return isf ? TV_MOD_F_RR : isd ? TV_MOD_D_RR : sgn ? TV_MOD_I_RR : TV_MOD_U_RR;
        case TC_IROP_SHL: return TV_SHL_RR;
        case TC_IROP_SHR: return sgn ? TV_SHR_I_RR : TV_SHR_U_RR;
        case TC_IROP_BAND: return TV_BAND_RR;
        case TC_IROP_BOR:  return TV_BOR_RR;
        case TC_IROP_BXOR: return TV_BXOR_RR;
        default: return -1;
    }
}

/* compare ops produce R[A] = R[B] <cmp> R[C]; pick by operand type (B's type ≈ result's
 * operand type — here we use the comparison's own IR type which is bool, so default to
 * the I/U family; float/double compares need the operand type, refined with the const pool). */
static int cmp_op(tc_ir_op op, tc_ir_type ot) {
    int isf = ot.tag == TC_IRT_SCALAR && ot.u.scalar == TC_IRS_F32;
    int isd = ot.tag == TC_IRT_SCALAR && ot.u.scalar == TC_IRS_F64;
    int iss = ot.tag == TC_IRT_PTR && ot.u.ptr == TC_IRP_STRING;   /* string value (in)equality */
    int sgn = tc_ir_is_signed_int(ot);
    if (iss) { if (op == TC_IROP_CMP_EQ) return TV_EQ_S; if (op == TC_IROP_CMP_NE) return TV_NE_S; }
    switch (op) {
        case TC_IROP_CMP_LT: return isf ? TV_LT_F : isd ? TV_LT_D : sgn ? TV_LT_I : TV_LT_U;
        case TC_IROP_CMP_LE: return isf ? TV_LE_F : isd ? TV_LE_D : sgn ? TV_LE_I : TV_LE_U;
        case TC_IROP_CMP_GT: return isf ? TV_GT_F : isd ? TV_GT_D : sgn ? TV_GT_I : TV_GT_U;
        case TC_IROP_CMP_GE: return isf ? TV_GE_F : isd ? TV_GE_D : sgn ? TV_GE_I : TV_GE_U;
        case TC_IROP_CMP_EQ: return isf ? TV_EQ_F : isd ? TV_EQ_D : TV_EQ_IU;
        case TC_IROP_CMP_NE: return isf ? TV_NE_F : isd ? TV_NE_D : TV_NE_IU;
        default: return -1;
    }
}

/* Inverse compare — used by TC_OPT_LAYOUT to invert a fused test when the FALSE
 * branch of a BR falls through. FLOAT orderings are NOT inverted (NaN: !(a<b) is
 * not (a>=b)); EQ/NE stay IEEE-safe. Callers check inv_cmp_safe() first. */
static tc_ir_op cmp_inverse(tc_ir_op op) {
    switch (op) {
        case TC_IROP_CMP_LT: return TC_IROP_CMP_GE;
        case TC_IROP_CMP_LE: return TC_IROP_CMP_GT;
        case TC_IROP_CMP_GT: return TC_IROP_CMP_LE;
        case TC_IROP_CMP_GE: return TC_IROP_CMP_LT;
        case TC_IROP_CMP_EQ: return TC_IROP_CMP_NE;
        default:             return TC_IROP_CMP_EQ;
    }
}
static int inv_cmp_safe(const tc_ir_instr *pc) {
    if (pc->op == TC_IROP_CMP_EQ || pc->op == TC_IROP_CMP_NE) return 1;
    return !(pc->type.tag == TC_IRT_SCALAR &&
             (pc->type.u.scalar == TC_IRS_F32 || pc->type.u.scalar == TC_IRS_F64));
}

static int is_cmp(tc_ir_op op) { return op >= TC_IROP_CMP_LT && op <= TC_IROP_CMP_NE; }

/* a compare consumed by the immediately-following BR is folded into the branch (no standalone word) */
static int folded_cmp(const tc_ir_func *f, int i) {
    return i + 1 < f->ncode && f->code[i + 1].op == TC_IROP_BR && f->code[i + 1].a == f->code[i].dest;
}

/* ---- TC_OPT_ISEL: instruction selection over constant operands ------------------------------
 *
 * typev has an immediate form for every integer compare (`LT_I_RI`: A = register, C = an 8-bit
 * immediate, skip-next on true) and for every integer arithmetic op (`ADD_IU_RI`: R[a] = R[b] op
 * imm8). The IR reaches them only as `%k = const_int K ; %d = op %x, %k`: two words where one
 * will do. Fusing the pair deletes the CONST word and puts K in the consumer's C byte. How each
 * row decodes that byte differs (ri_encodes below) -- the window is the opcode's, not a constant.
 *
 * The IR is not SSA (tc_opt.c lets a vreg be defined twice) and it has exactly one label-free
 * control edge — coroutine resume, which rewrites vregs < npredef (tc_ir.h, tc_regalloc.c). So
 * the rule is structural and needs no dataflow:
 *   - strict adjacency: the CONST is at i, its consumer at i+1 — nothing, so no LABEL, between;
 *   - the CONST's vreg occurs exactly twice in the whole function: dest at i, operand at i+1
 *     (counted over dest, dests[], a, b, c AND vals[] — call/ret/yield operands live there);
 *   - the CONST's vreg is >= npredef: never a parameter or upvalue slot;
 *   - the immediate is the RIGHT operand (B); the left stays a register;
 *   - neither instruction carries BNT null-bit state (nb == 0);
 *   - K round-trips through the opcode's own decoder: (int8_t)(uint8_t)K == K.
 * The decision is computed ONCE into a per-instruction table read by BOTH the word-count model
 * (op_words) and the emission loop — the TCE900 dual-model check stays the backstop. Every fused
 * opcode is a named TV_* constant with an explicit value (tc_emit.h), verified against both VM
 * sources by tests/tools/audit/opcode-drift.sh; the pairing is a switch, never arithmetic on
 * opcode numbers (LT_I + 1 is LT_U — a valid opcode with the wrong signedness). */
enum { ISEL_NONE = 0, ISEL_DELETED = 1, ISEL_IMM_B = 2, ISEL_IMM_A = 3,
       ISEL_IMM_C = 4,      /* ARRAY_SET: the stored VALUE is the immediate (k) */
       ISEL_IMM_BC = 5,     /* ARRAY_SET: index (k) AND value (k2) are immediates -- two CONSTs deleted */
       ISEL_IMM_K = 6 };    /* STR_CAT: the rhs constant goes to the CONST POOL, its key in the C byte (family C) */   /* IMM_A: the constant was the LEFT operand of a
                                                                            * COMMUTATIVE op; the register operand is b */
/* `fuse` is TC_OPT_RUNAWAIT's bit, carried in the same table so both decisions ride one
 * allocation and one parameter. The two never collide: isel only ever marks a CONST and its
 * arithmetic/compare/array/strcat consumer, and runawait only ever marks a SPAWN and a
 * PROC_AWAIT. */
typedef struct { uint8_t kind; uint8_t fuse; uint8_t plain; int64_t k, k2; } tc_isel_row;   /* k (and k2): the constant itself, or a string index / float bits for IMM_K */

static int isel_fired[256];                                    /* words emitted per fused opcode */
static int isel_swapped[256];                                  /* ...of which took the constant from the LEFT (stage 2b) */
enum { ISEL_R_LEFT_COMM = 0, ISEL_R_LEFT_ORD, ISEL_R_LEFT_NONCOMM, ISEL_R_RANGE, ISEL_R_USES, ISEL_R_PREDEF, ISEL_R_NB, ISEL_R_TYPE, ISEL_R_FORM, ISEL_R_COUNT };
static int isel_refused[ISEL_R_COUNT];                         /* candidates refused, by reason */
static const char *const isel_refused_name[ISEL_R_COUNT] =
    { "left-commutative", "left-ordered-cmp", "left-noncommutative", "out-of-window", "multi-use", "predef-slot", "null-bit", "type", "no-ri-form" };

/* register-form compare → its _RI twin; -1 when typev has none (float, string) */
static int cmp_ri_op(int rr) {
    switch (rr) {
        case TV_LT_I:  return TV_LT_I_RI;   case TV_LT_U:  return TV_LT_U_RI;
        case TV_GE_I:  return TV_GE_I_RI;   case TV_GE_U:  return TV_GE_U_RI;
        case TV_LE_I:  return TV_LE_I_RI;   case TV_LE_U:  return TV_LE_U_RI;
        case TV_GT_I:  return TV_GT_I_RI;   case TV_GT_U:  return TV_GT_U_RI;
        case TV_EQ_IU: return TV_EQ_IU_RI;  case TV_NE_IU: return TV_NE_IU_RI;
        default: return -1;
    }
}

/* register-form integer arithmetic → its _RI twin; -1 when typev has none (the float rows: stage 3) */
static int arith_ri_op(int rr) {
    switch (rr) {
        case TV_ADD_IU_RR: return TV_ADD_IU_RI;  case TV_SUB_IU_RR: return TV_SUB_IU_RI;  case TV_MUL_IU_RR: return TV_MUL_IU_RI;
        case TV_DIV_I_RR:  return TV_DIV_I_RI;   case TV_DIV_U_RR:  return TV_DIV_U_RI;
        case TV_MOD_I_RR:  return TV_MOD_I_RI;   case TV_MOD_U_RR:  return TV_MOD_U_RI;
        case TV_SHL_RR:    return TV_SHL_RI;     case TV_SHR_I_RR:  return TV_SHR_I_RI;   case TV_SHR_U_RR: return TV_SHR_U_RI;
        case TV_BAND_RR:   return TV_BAND_RI;    case TV_BOR_RR:    return TV_BOR_RI;     case TV_BXOR_RR:  return TV_BXOR_RI;
        /* float rows: the immediate becomes (float)c / (double)c of an int8 (typev.c ADD_F_RI ...) */
        case TV_ADD_F_RR:  return TV_ADD_F_RI;   case TV_SUB_F_RR:  return TV_SUB_F_RI;   case TV_MUL_F_RR: return TV_MUL_F_RI;
        case TV_DIV_F_RR:  return TV_DIV_F_RI;   case TV_MOD_F_RR:  return TV_MOD_F_RI;
        case TV_ADD_D_RR:  return TV_ADD_D_RI;   case TV_SUB_D_RR:  return TV_SUB_D_RI;   case TV_MUL_D_RR: return TV_MUL_D_RI;
        case TV_DIV_D_RR:  return TV_DIV_D_RI;   case TV_MOD_D_RR:  return TV_MOD_D_RI;
        default: return -1;
    }
}
static int is_float_ri(int ri) {
    switch (ri) {
        case TV_ADD_F_RI: case TV_SUB_F_RI: case TV_MUL_F_RI: case TV_DIV_F_RI: case TV_MOD_F_RI:
        case TV_ADD_D_RI: case TV_SUB_D_RI: case TV_MUL_D_RI: case TV_DIV_D_RI: case TV_MOD_D_RI: return 1;
        default: return 0;
    }
}

/* Does K survive THIS opcode's own decoder? Each row reads its C byte its own way (typev.c):
 * sign-extended for the compares, ADD/SUB/MUL, BAND/BOR/BXOR and DIV_I/MOD_I (which also trap
 * on 0 -- and guard -1 exactly as the RR forms do, so -1 is fusable); zero-extended for
 * DIV_U/MOD_U (trap on 0); the shifts mask `c & 63` on both forms, so 0..63 is exact. One rule
 * per row, never a blanket range check: a K that fits one decoder is silently wrong in another. */
static int ri_encodes(int ri, int64_t K) {
    switch (ri) {
        case TV_DIV_U_RI: case TV_MOD_U_RI:                  return K >= 1 && K <= 255;
        case TV_DIV_I_RI: case TV_MOD_I_RI:                  return K != 0 && K >= -128 && K <= 127;
        case TV_SHL_RI: case TV_SHR_I_RI: case TV_SHR_U_RI:  return K >= 0 && K <= 63;
        default:                                             return K >= -128 && K <= 127;
    }
}

/* Stage 2b: the constant on the LEFT may take the immediate slot ONLY for an op where
 * `K op x == x op K` exactly: integer wrap add/mul and the bitwise three, IEEE add/mul (commutative
 * bit-for-bit; with an integral immediate only the register operand can be a NaN), and the
 * symmetric compares. SUB, DIV, MOD and the shifts are NOT commutative -- `1u << n` shifts the
 * constant BY the register, and SHL_RI takes the immediate as the count -- and the ordered
 * compares would need a mirrored opcode, which no corpus site ever selects. Every row here is
 * proven fused == unfused with the constant on the left, on both engines (typev_isel_equiv_test). */
static int is_commutative(tc_ir_op op) {
    switch (op) {
        case TC_IROP_ADD: case TC_IROP_MUL: case TC_IROP_BAND: case TC_IROP_BOR: case TC_IROP_BXOR:
        case TC_IROP_CMP_EQ: case TC_IROP_CMP_NE: return 1;
        default: return 0;
    }
}

static int is_arith(tc_ir_op op) {
    switch (op) {
        case TC_IROP_ADD: case TC_IROP_SUB: case TC_IROP_MUL: case TC_IROP_DIV: case TC_IROP_MOD:
        case TC_IROP_SHL: case TC_IROP_SHR: case TC_IROP_BAND: case TC_IROP_BOR: case TC_IROP_BXOR: return 1;
        default: return 0;
    }
}

/* Stage F: array access with an immediate INDEX (GET/SET/RESIZE) or an immediate VALUE (SET).
 * The index byte is zero-extended and bounds-checked at runtime by the same tv_set_index_oob_error
 * path as the register forms (typev.c ARRAY_SET_II / ARR_BOUNDS); the value byte is stored
 * zero-extended into the element width (ARR_STORE_IMM), so a value immediate is exact only for
 * INTEGER elements with K in 0..255 -- never float elements (the byte would store the integer,
 * not the float's bits) and never pointer elements. Nullable-element arrays (nb) have no
 * immediate twin. ARRAY_SET_PTR_RI keeps the write barrier; ARRAY_EXTEND_I is a safepoint. */
static int irtype_isptr(tc_ir_type t);                       /* defined with the array-shape helpers below */
static int is_array_consumer(tc_ir_op op) { return op == TC_IROP_ARRAY_GET || op == TC_IROP_ARRAY_SET || op == TC_IROP_ARRAY_RESIZE; }
static int array_value_ok(const tc_ir_instr *u) {           /* an immediate VALUE needs an integer scalar element */
    return u->type.tag == TC_IRT_SCALAR && !tc_ir_is_float(u->type);
}
/* slot: 'B' = index / new length, 'C' = stored value, 'X' = both (SET only). -1 = no such form. */
static int array_form(const tc_ir_instr *u, int slot) {
    if (u->nb & 1) return -1;
    switch (u->op) {
        case TC_IROP_ARRAY_GET:    return slot == 'B' ? TV_ARRAY_GET_N_I : -1;
        case TC_IROP_ARRAY_RESIZE: return slot == 'B' ? TV_ARRAY_EXTEND_I : -1;
        case TC_IROP_ARRAY_SET:
            if (slot == 'B') return irtype_isptr(u->type) ? TV_ARRAY_SET_PTR_RI : TV_ARRAY_SET_N_RI;
            if (slot == 'C') return array_value_ok(u) ? TV_ARRAY_SET_IR : -1;
            if (slot == 'X') return array_value_ok(u) ? TV_ARRAY_SET_II : -1;
            return -1;
        default: return -1;
    }
}
/* is `k` a CONST that may become an array immediate at all? (shared by both CONSTs of an II) */
static int array_const_ok(const int *occ, const tc_ir_instr *k, int npredef, int64_t *K) {
    if (k->op != TC_IROP_CONST_INT && k->op != TC_IROP_CONST_BOOL) return 0;
    if (k->nb || k->dest == TC_VREG_NONE || (int)k->dest < npredef) return 0;
    if (k->type.tag != TC_IRT_SCALAR || tc_ir_is_float(k->type)) return 0;
    int64_t v = k->op == TC_IROP_CONST_BOOL ? (k->imm ? 1 : 0) : k->imm;
    if (v < 0 || v > 255) return 0;
    if (occ[k->dest] != 2) return 0;
    *K = v; return 1;
}

/* Family C: `s ++ literal` and `s ++ <int|float constant>` take the STR_CAT_*_K forms, whose C byte
 * is a CONST-POOL KEY: a string-table index (S_K), an int32 / uint32 the handler formats (I_K /
 * U_K -- the _R twins format the full 64-bit register, so the windows are int32 and uint32, where
 * the decimal text is the same), f32 bits (F_K), or a double across two slots (D_K). A deleted
 * string literal also drops its STR_ALLOC -- an allocation per concat, not just a word. The rhs
 * only: concat does not commute. The key must fit 8 bits and is minted during emission, after
 * op_words has spoken, so the predicate bounds the function's pool usage conservatively
 * (the running sum of pool_keys_of) and emission asserts the real key (TCE900 if the bound was wrong). */
static int pool_keys_of(const tc_ir_instr *in) {   /* worst-case const-pool keys this instruction mints */
    switch (in->op) {
        case TC_IROP_CONST_INT:   return (in->imm < -32768 || in->imm > 32767) ? 2 : 0;
        case TC_IROP_CONST_FLOAT: case TC_IROP_FUNC_REF: case TC_IROP_CORO_ALLOC: case TC_IROP_STR_CAT: return 2;
        case TC_IROP_STR_CONST: case TC_IROP_STRUCT_ALLOC: case TC_IROP_CLASS_ALLOC: case TC_IROP_CALL:
        case TC_IROP_SPAWN: case TC_IROP_TAILREC: return 1;
        default: return 0;
    }
}
/* does CONST `k` qualify as the pool-key rhs of STR_CAT `u`? fills *K (int value / string 0 / float bits) */
static int strcat_const_ok(const tc_ir_instr *u, const tc_ir_instr *k, int64_t *K) {
    switch ((int)u->imm) {
        case 0: if (k->op != TC_IROP_STR_CONST) return 0; *K = 0; return 1;                       /* index filled at emission */
        case 1: if (k->op != TC_IROP_CONST_INT || k->imm < INT32_MIN || k->imm > INT32_MAX) return 0; *K = k->imm; return 1;
        case 2: if (k->op != TC_IROP_CONST_INT || k->imm < 0 || k->imm > (int64_t)UINT32_MAX) return 0; *K = k->imm; return 1;
        case 3: { if (k->op != TC_IROP_CONST_FLOAT || k->type.tag != TC_IRT_SCALAR || k->type.u.scalar != TC_IRS_F32) return 0;
                  float fv = (float)k->fimm; uint32_t b; memcpy(&b, &fv, 4); *K = (int64_t)b; return 1; }
        case 4: { if (k->op != TC_IROP_CONST_FLOAT || k->type.tag != TC_IRT_SCALAR || k->type.u.scalar != TC_IRS_F64) return 0;
                  double dv = k->fimm; uint64_t b; memcpy(&b, &dv, 8); *K = (int64_t)b; return 1; }
        default: return 0;                                                                        /* 5 = pointer rhs: no _K form */
    }
}

/* Family B: FOR_PREP/FOR_LOOP take the VM's one-word FORI/FORL when the allocator placed idx, limit, step
 * in consecutive registers (the opcode names one register and reads a+1, a+2); otherwise the classic
 * words. op_words and the emission loop ask the same predicate, so the dual model cannot disagree. */
static int for_triple(const tc_ir_instr *in, const uint8_t *phys) {
    if (in->a == TC_VREG_NONE || in->b == TC_VREG_NONE || in->c == TC_VREG_NONE) return 0;
    int a = phys[in->a], b = phys[in->b], c = phys[in->c];
    return a + 2 <= 255 && b == a + 1 && c == a + 2;
}
static int for_signed(const tc_ir_instr *in) {          /* 1 signed, 0 unsigned, -1 = not an integer loop */
    if (in->type.tag != TC_IRT_SCALAR) return -1;
    if (in->type.u.scalar == TC_IRS_I64) return 1;
    if (in->type.u.scalar == TC_IRS_U64) return 0;
    return -1;
}

/* the consumer's immediate form, or -1. A compare needs BOTH orderings: layout may emit the inverse. */
static int consumer_ri(const tc_ir_instr *u) {
    if (is_cmp(u->op)) {
        int ri = cmp_ri_op(cmp_op(u->op, u->type));
        return (ri >= 0 && cmp_ri_op(cmp_op(cmp_inverse(u->op), u->type)) >= 0) ? ri : -1;
    }
    if (is_arith(u->op)) return arith_ri_op(arith_op(u->op, u->type));
    return -1;
}

/* count one operand slot (occ set), or raise *top past its vreg id (occ NULL) */
static void occ_note(tc_vreg v, int *occ, tc_vreg *top) {
    if (v == TC_VREG_NONE) return;
    if (occ) occ[v]++;
    else if (v + 1 > *top) *top = v + 1;
}
/* how many times each vreg appears anywhere in f — every operand array, vals[] included.
 * Indexed by vreg id; NULL when allocation fails. */
static int *vreg_occurrences(const tc_ir_func *f) {
    tc_vreg top = 0;
    int *occ = NULL;
    for (int pass = 0; pass < 2; pass++) {
        if (pass == 1 && !(occ = (int *)calloc((size_t)top + 1, sizeof(int)))) return NULL;
        for (int i = 0; i < f->ncode; i++) {
            const tc_ir_instr *in = &f->code[i];
            occ_note(in->dest, occ, &top); occ_note(in->a, occ, &top);
            occ_note(in->b, occ, &top);    occ_note(in->c, occ, &top);
            for (int k = 0; k < in->ndests; k++) occ_note(in->dests[k], occ, &top);
            for (int k = 0; k < in->nvals; k++) occ_note(in->vals[k], occ, &top);
        }
    }
    return occ;
}

static void isel_build(const tc_ir_func *f, tc_isel_row *rows) {
    memset(rows, 0, sizeof(*rows) * (size_t)f->ncode);
    if (!tc_opt_enabled(TC_OPT_ISEL)) return;
    int npredef = tc_ir_func_npredef(f);
    int *occ = vreg_occurrences(f);
    if (!occ) return;
    int pool_keys = 0, pool_upto = 0;                                       /* pool_keys = keys minted before pool_upto */
    for (int i = 0; i + 1 < f->ncode; i++) {
        const tc_ir_instr *k = &f->code[i], *u = &f->code[i + 1];
        if (k->op != TC_IROP_CONST_INT && k->op != TC_IROP_CONST_BOOL && k->op != TC_IROP_CONST_FLOAT && k->op != TC_IROP_STR_CONST) continue;
        if (u->op == TC_IROP_STR_CAT) {                                     /* family C: the rhs constant to the pool */
            if (u->b != k->dest) continue;                                  /* the lhs is never a literal we fuse: concat does not commute */
            if (k->nb || u->nb) { isel_refused[ISEL_R_NB]++; continue; }
            if (k->dest == TC_VREG_NONE || (int)k->dest < npredef) { isel_refused[ISEL_R_PREDEF]++; continue; }
            int64_t K;
            if (!strcat_const_ok(u, k, &K)) { isel_refused[(int)u->imm == 5 || (k->op == TC_IROP_STR_CONST) != ((int)u->imm == 0) ? ISEL_R_FORM : ISEL_R_RANGE]++; continue; }
            if (occ[k->dest] != 2) { isel_refused[ISEL_R_USES]++; continue; }
            while (pool_upto < i) pool_keys += pool_keys_of(&f->code[pool_upto++]);
            if (pool_keys + 2 > 255) { isel_refused[ISEL_R_RANGE]++; continue; }   /* the key must fit the C byte */
            rows[i].kind = ISEL_DELETED;
            rows[i + 1].kind = ISEL_IMM_K; rows[i + 1].k = K;
            i++; continue;
        }
        if (k->op == TC_IROP_STR_CONST) continue;                           /* a literal feeds nothing else we fuse */
        if (is_array_consumer(u->op)) {                                     /* stage F: immediate index / value */
            int feeds_b = (u->b == k->dest), feeds_c = (u->op == TC_IROP_ARRAY_SET && u->c == k->dest);
            if (!feeds_b && !feeds_c) continue;                              /* the array operand is never a CONST */
            if (feeds_b && feeds_c) { isel_refused[ISEL_R_USES]++; continue; }
            if (k->nb || (u->nb & 1)) { isel_refused[ISEL_R_NB]++; continue; }
            if (k->dest == TC_VREG_NONE || (int)k->dest < npredef) { isel_refused[ISEL_R_PREDEF]++; continue; }
            if (k->type.tag != TC_IRT_SCALAR || tc_ir_is_float(k->type)) { isel_refused[ISEL_R_TYPE]++; continue; }
            /* This CONST, and -- for a SET -- the CONST just before it feeding the other operand.
             * Each qualifies on its own (form, window, exactly-twice); the farther one sits two
             * before the SET with only the nearer CONST between: not a label, not a terminator, not
             * a definition of its vreg, so it is as adjacent as the soundness argument needs. Both
             * hold -> II (both deleted); one holds -> that one alone, across the other. */
            int64_t K = 0, K2 = 0;
            int form_i = array_form(u, feeds_b ? 'B' : 'C');
            int ok_i = form_i >= 0 && array_const_ok(occ, k, npredef, &K);
            const tc_ir_instr *p = (u->op == TC_IROP_ARRAY_SET && i >= 1) ? &f->code[i - 1] : NULL;
            tc_vreg other = feeds_b ? u->c : u->b;
            int ok_p = p && other != TC_VREG_NONE && p->dest == other && array_form(u, feeds_b ? 'C' : 'B') >= 0 &&
                       array_const_ok(occ, p, npredef, &K2);
            if (ok_i && ok_p && array_form(u, 'X') >= 0) {
                rows[i - 1].kind = ISEL_DELETED; rows[i].kind = ISEL_DELETED;
                rows[i + 1].kind = ISEL_IMM_BC;
                rows[i + 1].k  = (int16_t)(feeds_b ? K : K2);              /* k = index */
                rows[i + 1].k2 = (int16_t)(feeds_b ? K2 : K);              /* k2 = value */
                i++; continue;
            }
            if (ok_i) {
                rows[i].kind = ISEL_DELETED;
                rows[i + 1].kind = feeds_b ? ISEL_IMM_B : ISEL_IMM_C; rows[i + 1].k = (int16_t)K;
                i++; continue;
            }
            if (form_i < 0) isel_refused[ISEL_R_FORM]++; else if (occ[k->dest] != 2) isel_refused[ISEL_R_USES]++; else isel_refused[ISEL_R_RANGE]++;
            if (ok_p) {                                                     /* the farther CONST alone, across this one */
                rows[i - 1].kind = ISEL_DELETED;
                rows[i + 1].kind = feeds_b ? ISEL_IMM_C : ISEL_IMM_B; rows[i + 1].k = (int16_t)K2;
                i++; continue;
            }
            continue;
        }
        if (!is_cmp(u->op) && !is_arith(u->op)) continue;                   /* compares (stage 1), integer arithmetic (stage 2) */
        if (k->dest == TC_VREG_NONE || (u->a != k->dest && u->b != k->dest)) continue;   /* not its consumer */
        int imm_side = ISEL_IMM_B;
        if (u->a == k->dest && u->b == k->dest) { isel_refused[ISEL_R_USES]++; continue; }   /* `K op K`: three occurrences anyway */
        if (u->a == k->dest) {                                          /* the constant is the LEFT operand */
            if (!is_commutative(u->op)) { isel_refused[is_cmp(u->op) ? ISEL_R_LEFT_ORD : ISEL_R_LEFT_NONCOMM]++; continue; }
            imm_side = ISEL_IMM_A;                                      /* stage 2b: `K op x` -> `x op K`, same opcode */
        }
        if (k->nb || u->nb)                    { isel_refused[ISEL_R_NB]++; continue; }
        if ((int)k->dest < npredef)            { isel_refused[ISEL_R_PREDEF]++; continue; }
        int ri = consumer_ri(u);
        if (ri < 0) { isel_refused[ISEL_R_FORM]++; continue; }             /* string compares, float compares */
        int64_t K;
        if (is_float_ri(ri)) {
            /* The immediate becomes (float)c / (double)c: only an INTEGRAL constant in the int8 window
             * survives that exactly (every int8 is exact in binary32). NaN and the infinities fail the
             * integrality test by construction; -0.0 must be refused by name -- `x + -0.0` and `x + +0.0`
             * differ at x = -0.0, and (float)0 is +0.0. The CONST's own type must be the op's float type. */
            if (k->op != TC_IROP_CONST_FLOAT || !tc_ir_is_float(k->type)) { isel_refused[ISEL_R_TYPE]++; continue; }
            double fv = k->fimm; uint64_t fbits; memcpy(&fbits, &fv, sizeof fbits);
            if (!(fv == fv) || fv < -128.0 || fv > 127.0 || fv != (double)(int64_t)fv || (fv == 0.0 && (fbits >> 63))) {
                isel_refused[ISEL_R_RANGE]++; continue;
            }
            K = (int64_t)fv;
        } else {
            if (k->op == TC_IROP_CONST_FLOAT || k->type.tag != TC_IRT_SCALAR || tc_ir_is_float(k->type)) { isel_refused[ISEL_R_TYPE]++; continue; }
            K = k->op == TC_IROP_CONST_BOOL ? (k->imm ? 1 : 0) : k->imm;
        }
        if (!ri_encodes(ri, K)) { isel_refused[ISEL_R_RANGE]++; continue; }
        if (occ[k->dest] != 2) { isel_refused[ISEL_R_USES]++; continue; }
        rows[i].kind = ISEL_DELETED;
        rows[i + 1].kind = (uint8_t)imm_side; rows[i + 1].k = (int16_t)K;
        i++;
    }
    free(occ);
}

/* the test-and-skip word for compare `pc` at IR index ci: the register form, or the _RI form
 * when isel folded the preceding CONST into it. `invert` selects the inverse ordering (layout). */
static uint32_t cmp_word(const tc_ir_instr *pc, int ci, const tc_isel_row *rows, const uint8_t *phys, int invert) {
    int rr = cmp_op(invert ? cmp_inverse(pc->op) : pc->op, pc->type);
    int ra = pc->a == TC_VREG_NONE ? 0 : phys[pc->a];
    if (rows && rows[ci].kind == ISEL_IMM_A) {             /* stage 2b: `K == x` / `K != x` -- symmetric, register is b */
        int ri = cmp_ri_op(rr);
        isel_fired[ri & 0xFF]++; isel_swapped[ri & 0xFF]++;
        return tv_make_abc(ri, pc->b == TC_VREG_NONE ? 0 : phys[pc->b], 0, (int)(uint8_t)rows[ci].k);
    }
    if (rows && rows[ci].kind == ISEL_IMM_B) {
        int ri = cmp_ri_op(rr);                        /* >= 0 by construction: isel_build checked both orderings */
        isel_fired[ri & 0xFF]++;
        return tv_make_abc(ri, ra, 0, (int)(uint8_t)rows[ci].k);
    }
    int rb = pc->b == TC_VREG_NONE ? 0 : phys[pc->b];
    return tv_make_abc(rr, ra, rb, 0);
}

/* byte size of a scalar/ptr IR element type (for array esize) */
static int irtype_esize(tc_ir_type t) {
    if (t.tag == TC_IRT_PTR) return 8;
    if (t.tag == TC_IRT_SCALAR)
        switch (t.u.scalar) {
            case TC_IRS_I8: case TC_IRS_U8: case TC_IRS_BOOL: return 1;
            case TC_IRS_F32: return 4;
            default: return 8;                 /* i64/u64/f64 */
        }
    return 8;
}
static int irtype_isptr(tc_ir_type t) { return t.tag == TC_IRT_PTR ? 1 : 0; }
/* ARRAY_ALLOC C byte: (nullable<<7) | (esize<<1) | isptr */
static int array_shape_byte(tc_ir_type elem) { return (irtype_esize(elem) << 1) | irtype_isptr(elem); }

/* resolve a callee name to its program function index (-1 if not found) */
static int resolve_func(const tc_ir_program *prog, const char *name, int namelen) {
    if (!prog || !name) return -1;
    for (int i = 0; i < prog->nfuncs; i++)
        if (prog->funcs[i]->namelen == namelen && memcmp(prog->funcs[i]->name, name, (size_t)namelen) == 0) return i;
    return -1;
}

/* word count an IR instruction emits (must match the emit pass exactly). A compare
 * immediately consumed by the next BR is folded into the branch (typev compares are
 * test-and-skip, not bool-producing), so it emits no standalone word. */
/* TC_OPT_LAYOUT: which side of a BR falls through to the immediately-following
 * LABEL? 0 = neither (3 words), 1 = false target next (inverted test + JMP true),
 * 2 = true target next (test + JMP false). Layout and emission MUST share this
 * predicate — like the self-move elision — or label addresses go stale. */
static int br_fallthrough(const tc_ir_func *f, int i) {
    if (!tc_opt_enabled(TC_OPT_LAYOUT)) return 0;
    const tc_ir_instr *in = &f->code[i];
    if (in->op != TC_IROP_BR || i + 1 >= f->ncode) return 0;
    const tc_ir_instr *nx = &f->code[i + 1];
    if (nx->op != TC_IROP_LABEL) return 0;
    if ((int)nx->imm == in->label_false) {
        /* false target falls through ⇒ emission would use an INVERTED test. But a
         * fused compare that can't be safely inverted (float orderings — NaN) has no
         * standalone bool to ISFALSE: its dest was folded into this BR and never
         * materialized. Decline the elision so the 3-word non-inverted form is used
         * (else the branch tests a garbage register — stress corpus math_001/010). */
        const tc_ir_instr *pc = (i > 0 && is_cmp(f->code[i - 1].op) && f->code[i - 1].dest == in->a) ? &f->code[i - 1] : NULL;
        if (pc && !inv_cmp_safe(pc)) return 0;
        return 1;
    }
    if ((int)nx->imm == in->label_true)  return 2;
    return 0;
}

static void runawait_build(const tc_ir_func *f, tc_isel_row *rows) {
    if (!tc_opt_enabled(TC_OPT_RUNAWAIT)) return;
    for (int i = 0; i + 1 < f->ncode; i++) {
        const tc_ir_instr *sp = &f->code[i], *aw = &f->code[i + 1];
        if (sp->op != TC_IROP_SPAWN || aw->op != TC_IROP_PROC_AWAIT || aw->imm) continue;
        if (sp->dest == TC_VREG_NONE || aw->a != sp->dest) continue;
        rows[i].fuse = 1;       /* the SPAWN drops its PROC_START word */
        rows[i + 1].fuse = 1;   /* the AWAIT emits PROC_RUN_AWAIT in place of PROC_AWAIT */
        i++;
    }
}

/* Proof that a spawn cannot break the sharing rule (spec 3.10.2), so that the VM places no marks
 * for its child (PROC_START with operand 2; `fuse` 2 on the SPAWN row).
 *
 * The parent must be unable to change the shape of anything that existed before the spawn until the
 * child has certainly ended. Two forms are accepted, and anything not listed is refused.
 *
 *  direct: the handle is awaited further down the same straight code: no label, no branch between.
 *  pool:   the handle is pushed, right after the spawn, into an array this function made and uses
 *          for nothing else; `process.awaitAll` of that array follows. The stretch from the first
 *          instruction a jump inside it can go back to, up to the end of the awaitAll, may hold
 *          loops, but no jump leaves it.
 *
 * In between only these run: reads, arithmetic, strings, channel operations, awaits, the making of
 * objects, stores of numbers, stores of references into objects made after the last spawn in the
 * same straight code, calls to functions that do only these things, foreign calls with no `mut`
 * parameter, and other spawns whose child cannot change the shape of anything that existed before
 * it (a named function that is itself quiet). Anything else is let through only when it cannot reach
 * what the child was given (see "Which objects an instruction can write"). */
enum { Q_MAX = 24, Q_SCAN = 400 };
typedef struct { tc_vreg v[Q_MAX]; int n; } qset;
static int q_has(const qset *s, tc_vreg v) { for (int i = 0; i < s->n; i++) if (s->v[i] == v) return 1; return 0; }
static int q_add(qset *s, tc_vreg v) { if (q_has(s, v)) return 1; if (s->n == Q_MAX) return 0; s->v[s->n++] = v; return 1; }
static void q_del(qset *s, tc_vreg v) { for (int i = 0; i < s->n; i++) if (s->v[i] == v) { s->v[i] = s->v[--s->n]; return; } }
static int q_label(const tc_ir_func *f, int id) {
    for (int i = 0; i < f->ncode; i++) if (f->code[i].op == TC_IROP_LABEL && (int)f->code[i].imm == id) return i;
    return -1;
}
static int q_uses(const tc_ir_instr *in, const qset *s) {
    if ((in->a != TC_VREG_NONE && q_has(s, in->a)) || (in->b != TC_VREG_NONE && q_has(s, in->b)) || (in->c != TC_VREG_NONE && q_has(s, in->c))) return 1;
    for (int k = 0; k < in->nvals; k++) if (q_has(s, in->vals[k])) return 1;
    return 0;
}
static int q_defines(const tc_ir_instr *in, tc_vreg v) {
    if (in->dest == v) return 1;
    for (int k = 0; k < in->ndests; k++) if (in->dests[k] == v) return 1;
    return 0;
}
static int q_is_await_all(const tc_ir_instr *in) {
    return in->op == TC_IROP_ARRAY_LENGTH && in->namelen == 8 && in->name && memcmp(in->name, "awaitAll", 8) == 0;
}

/* The array `first` and its copies: made once by ARRAY_ALLOC here, and used only to push into, to
 * take the length of and to read elements from. Gives the index of the ARRAY_ALLOC, or -1. */
static int q_pool(const tc_ir_func *f, tc_vreg first, qset *pool) {
    pool->n = 0;
    if (!q_add(pool, first)) return -1;
    for (int grew = 1; grew;) {
        grew = 0;
        for (int i = 0; i < f->ncode; i++) {
            const tc_ir_instr *in = &f->code[i];
            if (in->op != TC_IROP_MOV) continue;
            int d = q_has(pool, in->dest), a = q_has(pool, in->a);
            if (d == a) continue;
            if (!q_add(pool, d ? in->a : in->dest)) return -1;
            grew = 1;
        }
    }
    int made = -1, predef = tc_ir_func_npredef(f);
    for (int k = 0; k < pool->n; k++) if ((int)pool->v[k] < predef) return -1;   /* a parameter or a captured value: not made here */
    for (int i = 0; i < f->ncode; i++) {
        const tc_ir_instr *in = &f->code[i];
        int defines = 0;
        for (int k = 0; k < pool->n; k++) defines |= q_defines(in, pool->v[k]);
        if (defines && in->op != TC_IROP_MOV) {
            if (in->op != TC_IROP_ARRAY_ALLOC || made >= 0 || in->ndests) return -1;
            made = i;
        }
        if (!q_uses(in, pool)) continue;
        switch (in->op) {
        case TC_IROP_MOV: break;
        case TC_IROP_ARRAY_LENGTH: if (!q_has(pool, in->a)) return -1; break;
        case TC_IROP_ARRAY_GET: if (!q_has(pool, in->a) || q_has(pool, in->b)) return -1; break;
        case TC_IROP_ARRAY_PUSH: if (!q_has(pool, in->a) || q_has(pool, in->b)) return -1; break;
        default: return -1;
        }
    }
    return made;
}

enum { Q2_EXT = 63, Q2_SITE0 = 16, Q2_SITE_LAST = 62, Q2_PARAMS = 16, Q2_FN_MAX = 2000 };
typedef struct { uint8_t state; uint8_t ret_fresh, ret_ext; uint16_t w, ret; uint8_t cls[Q2_PARAMS];
                 uint16_t esc;      /* parameters a function value made there may hold */
                 uint8_t spawns;    /* it, or something it calls, starts a process */
} q2_sum;   /* state: 1 known, 2 none, 3 being worked out */
typedef struct {
    const tc_ir_func *f;
    uint64_t *roots;          /* per register: the sites its objects may come from */
    uint8_t *num;             /* per register: 1 when it certainly holds a number, never an object */
    uint8_t *own;             /* per register: 1 when it only ever holds an object made by an allocation in this function */
    int *site;                /* per instruction: the site it makes, or 0 */
    uint8_t par[64];
    int nsite, summary, changed, cur, blind;
    uint64_t gifts;           /* what children that cannot change it were given */
    uint64_t rets;            /* what is returned */
    uint64_t esc;             /* what function values made here hold */
    int spawned;              /* a process is started here or in something called */
} q2_ana;

typedef struct {
    const tc_ir_program *prog;
    const tc_ir_func *owner, *in_f;
    q2_ana groups;
    int analyzed, available;
    int assumed, leaf;
    int self, self_used;
    q2_sum provisional;
    const tc_ir_instr *direct_stop, *handle_stop, *later_write;
    int outside, returned;
    int census, spawn_bad;
    const char *spawn_why, *why;
    char note[256];
} q_ctx;

static int q_quiet(q_ctx *ctx, const tc_ir_instr *in, qset *handle, qset *fresh, const qset *pool, const int *stack, int depth);

/* A function that changes the shape of nothing that existed before it was called: it reads,
 * computes, makes objects and stores into those, and calls or starts only functions of the same
 * kind. It runs no function value and calls nothing foreign. */
enum { Q_DEPTH = 5, Q_FN_MAX = 600 };
/* census: the first reason noted while one question is asked (TYPEC_QUIET_CENSUS) */
static void q_note(q_ctx *ctx, const char *fmt, ...) {
    if (ctx->census <= 0 || ctx->note[0]) return;
    va_list ap; va_start(ap, fmt); vsnprintf(ctx->note, sizeof ctx->note, fmt, ap); va_end(ap);
}
static int q2_fn_quiet(q_ctx *ctx, int fidx, int leaf);
enum { Q3_MAX = 24 };
static int q_spawn_fns(q_ctx *ctx, const tc_ir_func *f, const tc_ir_instr *sp, int *out);
static int q_fn_quiet(q_ctx *ctx, int fidx, const int *stack, int depth) {
    const tc_ir_program *prog = ctx->prog;
    if (!prog || fidx < 0 || fidx >= prog->nfuncs) { q_note(ctx, "unresolved"); return 0; }
    tc_ir_program *mp = (tc_ir_program *)prog;         /* the answers are kept with the program; emission is one thread */
    if (mp->quiet_memo_n != prog->nfuncs) {
        free(mp->quiet_memo);
        mp->quiet_memo = (signed char *)calloc((size_t)prog->nfuncs, 2); mp->quiet_memo_n = mp->quiet_memo ? prog->nfuncs : 0;
    }
    signed char *memo = mp->quiet_memo ? mp->quiet_memo + (ctx->leaf ? prog->nfuncs : 0) : NULL;   /* one answer per function and kind */
    if (memo && memo[fidx] && !(ctx->census > 0 && memo[fidx] == 2)) return memo[fidx] == 1;
    if (depth >= Q_DEPTH) { q_note(ctx, "too-deep"); return 0; }
    for (int k = 0; k < depth; k++) if (stack[k] == fidx) { ctx->assumed++; return 1; }   /* a call back into a function being judged */
    const tc_ir_func *g = prog->funcs[fidx];
    if (!g || g->ncode > Q_FN_MAX) { q_note(ctx, "too-big"); if (memo) memo[fidx] = 2; return 0; }
    int before = ctx->assumed, ok = 1;
    int mine[Q_DEPTH];
    for (int k = 0; k < depth; k++) mine[k] = stack[k];
    mine[depth] = fidx;
    qset none = { { 0 }, 0 }, fresh = { { 0 }, 0 };
    const tc_ir_func *outer_f = ctx->in_f;
    ctx->in_f = g;
    for (int j = 0; j < g->ncode; j++) {
        const tc_ir_instr *in = &g->code[j];
        switch (in->op) {
        case TC_IROP_LABEL: fresh.n = 0; continue;                       /* two paths meet */
        case TC_IROP_JMP: case TC_IROP_BR: case TC_IROP_RET: case TC_IROP_TAILREC: continue;
        case TC_IROP_FOR_PREP: continue;                                              /* a counted loop: a test and a jump on numbers */
        case TC_IROP_FOR_LOOP: q_del(&fresh, in->dest); continue;
        case TC_IROP_ISTC: case TC_IROP_ISFC: q_del(&fresh, in->dest); continue;       /* a branch that copies a number */
        default: ok = q_quiet(ctx, in, &none, &fresh, NULL, mine, depth + 1); break;
        }
        if (!ok && ctx->leaf && prog->spawn_notes) prog->funcs[fidx]->leaf_stop = j + 1;
        if (!ok) q_note(ctx, "op=%d,ptr=%d,in=%.*s,callee=%.*s", (int)in->op, irtype_isptr(in->type), g->namelen, g->name, in->namelen, in->name ? in->name : "");
        if (!ok) { if (getenv("TYPEC_QUIET_WHY")) fprintf(stderr, "QUIET-FN fn=%.*s op=%d name=%.*s ptr=%d\n", g->namelen, g->name, (int)in->op, in->namelen, in->name ? in->name : "", irtype_isptr(in->type)); break; }
    }
    ctx->in_f = outer_f;
    /* kept when it rests on no answer given early: a refusal always, an acceptance if nothing was
     * assumed or this is the outermost function judged */
    if (memo) { if (!ok) memo[fidx] = 2; else if (ctx->assumed == before || depth == 0) memo[fidx] = 1; }
    return ok;
}

/* A spawn whose child cannot change the shape of anything that existed before it was started: a
 * named function that is itself quiet. A function value is never one. */
static int q_child_quiet(q_ctx *ctx, const tc_ir_instr *sp, const int *stack, int depth) {
    int tg[Q3_MAX], nt = q_spawn_fns(ctx, ctx->in_f, sp, tg);
    if (nt <= 0) { q_note(ctx, "fnvalue-unresolved"); return 0; }
    for (int t = 0; t < nt; t++)                       /* every function the spawn can start */
        if (!q2_fn_quiet(ctx, tg[t], 0) && !q_fn_quiet(ctx, tg[t], stack, depth)) { ctx->spawn_why = "a target is not quiet"; ctx->spawn_bad = tg[t]; return 0; }
    return 1;
}
/* A child that may run without marks: it changes nothing that existed before it, and neither it nor
 * anything it calls starts a process, so it gives its data to nobody. */
static int q_child_leaf(q_ctx *ctx, const tc_ir_func *f, const tc_ir_instr *sp) {
    int tg[Q3_MAX], nt = q_spawn_fns(ctx, f, sp, tg);
    if (nt <= 0) { q_note(ctx, "fnvalue-unresolved"); return 0; }
    for (int t = 0; t < nt; t++) {                     /* every function the spawn can start */
        if (q2_fn_quiet(ctx, tg[t], 1)) continue;
        ctx->leaf = 1;
        int ok = q_fn_quiet(ctx, tg[t], NULL, 0);
        ctx->leaf = 0;
        if (!ok) { ctx->spawn_why = "a target changes something or starts a process"; ctx->spawn_bad = tg[t]; return 0; }
    }
    return 1;
}

/* One instruction between the spawn and the end of the wait. `fresh`: objects made in the straight
 * code so far. */
static int q_quiet(q_ctx *ctx, const tc_ir_instr *in, qset *handle, qset *fresh, const qset *pool, const int *stack, int depth) {
    const tc_ir_program *prog = ctx->prog;
    int ok = 0;
    switch (in->op) {
    case TC_IROP_CONST_INT: case TC_IROP_CONST_FLOAT: case TC_IROP_CONST_BOOL: case TC_IROP_CONST_NULL:
    case TC_IROP_STR_CONST:
    case TC_IROP_ADD: case TC_IROP_SUB: case TC_IROP_MUL: case TC_IROP_DIV: case TC_IROP_MOD: case TC_IROP_NEG:
    case TC_IROP_AND: case TC_IROP_OR: case TC_IROP_NOT: case TC_IROP_BAND: case TC_IROP_BOR: case TC_IROP_BXOR:
    case TC_IROP_BNOT: case TC_IROP_SHL: case TC_IROP_SHR:
    case TC_IROP_CMP_EQ: case TC_IROP_CMP_NE: case TC_IROP_CMP_LT: case TC_IROP_CMP_LE: case TC_IROP_CMP_GT: case TC_IROP_CMP_GE:
    case TC_IROP_IS_NULL: case TC_IROP_IS_TRUE: case TC_IROP_IS_FALSE: case TC_IROP_PTR_EQ:
    case TC_IROP_CAST: case TC_IROP_WIDEN: case TC_IROP_NARROW:
    case TC_IROP_ARRAY_GET: case TC_IROP_ARRAY_LENGTH: case TC_IROP_STRUCT_GET: case TC_IROP_CLASS_GET:
    case TC_IROP_GLOBAL_GET: case TC_IROP_PROC_PID: case TC_IROP_PROC_SELF: case TC_IROP_PROC_GET_ERR:
    case TC_IROP_PROC_AWAIT:
    case TC_IROP_STR_CAT: case TC_IROP_STR_OP: case TC_IROP_STR_FROM_BYTES: case TC_IROP_CLEAR_NULL:
    case TC_IROP_CHAN_NEW: case TC_IROP_CHAN_SEND: case TC_IROP_CHAN_RECV: case TC_IROP_CHAN_CLOSE:
    case TC_IROP_THROW:                               /* the process ends; no shape changes */
    case TC_IROP_PROC_YIELD:                          /* others run for a while; nothing here changes */
        ok = 1; break;
    case TC_IROP_FUNC_REF:                            /* a function value must not take the handle or the pool with it */
        ok = !q_uses(in, handle) && !(pool && q_uses(in, pool)); break;
    case TC_IROP_MOV:
        ok = 1;
        if (q_has(handle, in->a)) { q_del(fresh, in->dest); return q_add(handle, in->dest); }
        if (q_has(fresh, in->a)) { q_del(handle, in->dest); return q_add(fresh, in->dest); }
        break;
    case TC_IROP_STRUCT_ALLOC: case TC_IROP_CLASS_ALLOC: case TC_IROP_ARRAY_ALLOC:
        if (q_uses(in, handle) || (pool && q_uses(in, pool))) return 0;   /* a new object that holds the handle could carry it to another process */
        q_del(handle, in->dest);
        return in->ndests == 0 && q_add(fresh, in->dest);
    case TC_IROP_STRUCT_SET: case TC_IROP_CLASS_SET:
        ok = !irtype_isptr(in->type) || (q_has(fresh, in->a) && !q_has(handle, in->b)); break;   /* a = the object, b = the value; a number stored changes no shape */
    case TC_IROP_ARRAY_SET:
        ok = !irtype_isptr(in->type) || (q_has(fresh, in->a) && !q_has(handle, in->c)); break;
    case TC_IROP_ARRAY_PUSH:
        ok = (q_has(fresh, in->a) && !q_has(handle, in->b)) || (pool && q_has(pool, in->a)); break;
    case TC_IROP_SPAWN:                               /* another child that cannot change shape, not given this handle or the pool */
        ok = !ctx->leaf && q_child_quiet(ctx, in, stack, depth) && !q_uses(in, handle) && !(pool && q_uses(in, pool));
        fresh->n = 0;                                 /* what was made before it may now be read by it */
        break;
    case TC_IROP_FFI_CALL:                            /* a foreign function with no `mut` parameter */
        ok = !in->may_write && !q_uses(in, handle) && !(pool && q_uses(in, pool)); break;
    case TC_IROP_CALL:                                /* a function that changes nothing that existed before */
        ok = !q_uses(in, handle) && !(pool && q_uses(in, pool));
        if (ok) { int fi = resolve_func(prog, in->name, in->namelen); ok = q2_fn_quiet(ctx, fi, ctx->leaf) || q_fn_quiet(ctx, fi, stack, depth); }
        break;
    default: break;
    }
    if (!ok) return 0;
    /* a name that is given another value no longer names the handle or the new object */
    if (in->dest != TC_VREG_NONE) { q_del(handle, in->dest); q_del(fresh, in->dest); }
    for (int k = 0; k < in->ndests; k++) { q_del(handle, in->dests[k]); q_del(fresh, in->dests[k]); }
    return 1;
}

/* ---- Which objects an instruction can write ---------------------------------------------------
 *
 * The rules above refuse every store of a reference into an object that existed before the spawn,
 * whichever object it is. This part lets through a store that cannot reach what the child was
 * given: the test harness recording a result, a local list being filled.
 *
 * Every object a function handles belongs to a group. Two objects are in one group when one may be
 * reached from the other: a reference to one was stored into the other, or both may be one object.
 * Groups are found for the whole function at once, with no regard to order, so they can only be too
 * large, never too small. A group starts as one place where an object is made (a "site"); everything
 * that comes from outside the function (parameters, globals, results of calls that are not
 * understood) is one group, `Q2_EXT`. The result of an await may be from outside and may also be
 * what any child here was given, so it counts as both.
 *
 * A write of the outside group is let through when the child's data is all local. That rests on
 * three rules of the language: a global holds nothing that can change shape, a channel message is a
 * copy, and a foreign function changes only what it takes as `mut`.
 *
 * A function has a summary: which parameters it may write through, which parameters it may link to
 * one another, and what its result may be. A function with a summary writes nothing else that
 * existed before its call. */
static const q2_sum *q2_summary(q_ctx *ctx, int fidx);

static int q2_find(q2_ana *A, int x) { while (A->par[x] != x) x = A->par[x]; return x; }
static void q2_unite(q2_ana *A, int a, int b) {
    a = q2_find(A, a); b = q2_find(A, b);
    if (a == b) return;
    if (a == Q2_EXT) A->par[b] = (uint8_t)a; else A->par[a] = (uint8_t)b;
    A->changed = 1;
}
static void q2_join(q2_ana *A, uint64_t m1, uint64_t m2) {
    if (!m1 || !m2) return;
    uint64_t m = m1 | m2;
    int first = -1;
    for (int i = 0; i < 64; i++) if (m >> i & 1) { if (first < 0) first = i; else q2_unite(A, first, i); }
}
static uint64_t q2_groups(q2_ana *A, uint64_t m) {
    uint64_t g = 0;
    for (int i = 0; i < 64; i++) if (m >> i & 1) g |= (uint64_t)1 << q2_find(A, i);
    return g;
}
static uint64_t q2_r(const q2_ana *A, tc_vreg v) { return v == TC_VREG_NONE || (int)v >= (int)A->f->nregs || A->num[v] ? 0 : A->roots[v]; }
static void q2_add(q2_ana *A, tc_vreg v, uint64_t m) {
    if (v == TC_VREG_NONE || (int)v >= (int)A->f->nregs || A->num[v] || (A->roots[v] | m) == A->roots[v]) return;
    A->roots[v] |= m; A->changed = 1;
}
static void q2_out(q2_ana *A, tc_vreg v) { q2_join(A, q2_r(A, v), (uint64_t)1 << Q2_EXT); }
static uint64_t q2_site(q2_ana *A, int idx) {
    if (!A->site[idx]) A->site[idx] = A->nsite < Q2_SITE_LAST ? A->nsite++ : Q2_SITE_LAST;
    return (uint64_t)1 << A->site[idx];
}
static int q2_is_string(tc_ir_type t) { return t.tag == TC_IRT_PTR && t.u.ptr == TC_IRP_STRING; }
/* The sites of an object that is written. One that has none is not known at all: `blind` is set, and
 * the write counts as a write of the outside. */
static uint64_t q2_target(q2_ana *A, tc_vreg v) {
    uint64_t m = q2_r(A, v);
    if (m) return m;
    A->blind = 1;
    return (uint64_t)1 << Q2_EXT;
}

/* ---- Who a call through a value or an interface can reach -------------------------------------
 *
 * A function value is made by FUNC_REF only, so a call through a value reaches the one function its
 * FUNC_REF names when the value has one definition in this function, and otherwise one of the
 * functions some FUNC_REF in the program names. A method call reaches a function named
 * `<class>.<key>`, or the function an alias of that key names. The lists can only be too long. */
static const unsigned char *q3_taken(const tc_ir_program *prog) {
    tc_ir_program *mp = (tc_ir_program *)prog;
    if (mp->taken_memo && mp->taken_memo_n == prog->nfuncs) return mp->taken_memo;
    free(mp->taken_memo);
    mp->taken_memo = (unsigned char *)calloc(prog->nfuncs ? (size_t)prog->nfuncs : 1, 1); mp->taken_memo_n = mp->taken_memo ? prog->nfuncs : 0;
    if (!mp->taken_memo) return NULL;
    for (int i = 0; i < prog->nfuncs; i++) {
        const tc_ir_func *g = prog->funcs[i];
        for (int j = 0; g && j < g->ncode; j++) {
            if (g->code[j].op != TC_IROP_FUNC_REF) continue;
            int t = resolve_func(prog, g->code[j].name, g->code[j].namelen);
            if (t < 0) { memset(mp->taken_memo, 2, (size_t)prog->nfuncs); return mp->taken_memo; }   /* a value of a function not in the program: nothing is known */
            if (mp->taken_memo[t] != 2) mp->taken_memo[t] = 1;
        }
    }
    return mp->taken_memo;
}
/* The one FUNC_REF that defines `v` in `f`, through copies; NULL when there is not exactly one. */
static const tc_ir_instr *q3_one_ref(const tc_ir_func *f, tc_vreg v) {
    if (!f) return NULL;
    for (int hop = 0; hop < 8; hop++) {
        if (v == TC_VREG_NONE || (int)v < tc_ir_func_npredef(f)) return NULL;
        const tc_ir_instr *d = NULL; int nd = 0;
        for (int k = 0; k < f->ncode; k++) if (q_defines(&f->code[k], v)) { d = &f->code[k]; nd++; }
        if (nd != 1 || d->ndests) return NULL;
        if (d->op == TC_IROP_FUNC_REF) return d;
        if (d->op != TC_IROP_MOV) return NULL;
        v = d->a;
    }
    return NULL;
}
static int q3_ends_with(const tc_ir_func *g, const char *key, int keylen) {
    return g->namelen > keylen + 1 && g->name[g->namelen - keylen - 1] == '.' && memcmp(g->name + g->namelen - keylen, key, (size_t)keylen) == 0;
}
/* A function this call cannot reach, by the form of its values alone: it takes an object where the
 * call gives a number, or returns one kind where the call expects the other. The collector reads
 * registers by the same types, so a call and its target always agree on them. */
static int q3_misfit(const tc_ir_func *g, const tc_ir_instr *in, const uint8_t *num, int nregs) {
    for (int k = 0; k < in->nvals && k < g->nparams && g->params; k++) {
        tc_vreg v = in->vals[k];
        if (num && v != TC_VREG_NONE && (int)v < nregs && num[v] && g->params[k].type.tag == TC_IRT_PTR) return 1;
    }
    if (!in->ndests && g->nrettypes == 1 && g->rettypes &&
        ((in->type.tag == TC_IRT_SCALAR && g->rettypes[0].tag == TC_IRT_PTR) || (in->type.tag == TC_IRT_PTR && g->rettypes[0].tag == TC_IRT_SCALAR))) return 1;
    return 0;
}
/* The functions `in` (CALL_INDIRECT or CALL_METHOD) can reach: their number, or -1 when not known. */
static int q3_targets(const tc_ir_program *prog, const tc_ir_func *f, const tc_ir_instr *in, int *out, const uint8_t *num) {
    int n = 0;
    if (!prog) return -1;
    if (in->op == TC_IROP_CALL_INDIRECT) {
        const tc_ir_instr *d = q3_one_ref(f, in->a);
        if (d) {
            int t = resolve_func(prog, d->name, d->namelen);
            if (t < 0 || prog->funcs[t]->nparams != in->nvals || prog->funcs[t]->is_coroutine) return -1;
            out[0] = t;
            return 1;
        }
        const unsigned char *taken = q3_taken(prog);
        if (!taken) return -1;
        for (int i = 0; i < prog->nfuncs; i++) {
            if (taken[i] == 2) return -1;
            if (!taken[i] || !prog->funcs[i] || prog->funcs[i]->nparams != in->nvals) continue;
            if (q3_misfit(prog->funcs[i], in, num, f ? (int)f->nregs : 0)) continue;
            if (n == Q3_MAX) return -1;
            out[n++] = i;
        }
        return n ? n : -1;
    }
    if (in->op == TC_IROP_CALL_METHOD && in->name) {
        for (int i = 0; i < prog->nfuncs; i++) {
            const tc_ir_func *g = prog->funcs[i];
            if (!g) continue;
            int hit = q3_ends_with(g, in->name, in->namelen);
            for (int a = 0; a < prog->nmaliases && !hit; a++)
                hit = prog->maliases[a].ikeylen == in->namelen && memcmp(prog->maliases[a].ikey, in->name, (size_t)in->namelen) == 0 &&
                      q3_ends_with(g, prog->maliases[a].ckey, prog->maliases[a].ckeylen);
            if (!hit) continue;
            if (g->nparams != in->nvals || g->nupvals) return -1;
            if (n == Q3_MAX) return -1;
            out[n++] = i;
        }
        return n ? n : -1;
    }
    return -1;
}
/* The functions a spawn can start: their number, or -1 when not known.
 *
 * A named spawn starts that function. A spawn of a value starts one of the functions whose FUNC_REF
 * can reach the value: when every definition of the value, through copies and with no regard to
 * order, is a FUNC_REF, the list is those functions. Otherwise (a parameter, a load, a result) it is
 * every function some FUNC_REF in the program names that takes the same number of arguments in the
 * same form, number or object. A coroutine function in the list, or more than Q3_MAX functions,
 * leaves the list not known. */
static int q_spawn_targets(q_ctx *ctx, const tc_ir_func *f, const tc_ir_instr *sp, int *out, int capacity) {
    const tc_ir_program *prog = ctx->prog;
    ctx->spawn_why = ""; ctx->spawn_bad = -1;
    if (sp->a == TC_VREG_NONE) { out[0] = resolve_func(prog, sp->name, sp->namelen); return out[0] < 0 ? -1 : 1; }
    if (!prog || !f) { ctx->spawn_why = "list unknown"; return -1; }
    int n = 0, local = 1;
    tc_vreg seen[16]; int nseen = 0, at = 0;
    seen[nseen++] = sp->a;
    for (; local && at < nseen; at++) {
        tc_vreg v = seen[at];
        int nd = 0;
        if (v == TC_VREG_NONE || (int)v < tc_ir_func_npredef(f)) { local = 0; break; }
        for (int k = 0; local && k < f->ncode; k++) {
            const tc_ir_instr *d = &f->code[k];
            if (!q_defines(d, v)) continue;
            nd++;
            if (d->ndests) local = 0;
            else if (d->op == TC_IROP_FUNC_REF) {
                int t = resolve_func(prog, d->name, d->namelen), have = 0;
                if (t < 0) { ctx->spawn_why = "list unknown: a function value of a function not in the program"; return -1; }
                for (int j = 0; j < n; j++) have |= out[j] == t;
                if (have) continue;
                if (n == capacity) { ctx->spawn_why = "list unknown: too many targets"; return -1; }
                out[n++] = t;
            } else if (d->op == TC_IROP_MOV) {
                int have = 0;
                for (int j = 0; j < nseen; j++) have |= seen[j] == d->a;
                if (have) continue;
                if (nseen == 16) local = 0; else seen[nseen++] = d->a;
            } else local = 0;
        }
        if (!nd) local = 0;
    }
    if (!local) {                                      /* the value comes from somewhere else: any function a value is made of */
        const unsigned char *taken = q3_taken(prog);
        n = 0;
        if (!taken) { ctx->spawn_why = "list unknown"; return -1; }
        for (int i = 0; i < prog->nfuncs; i++) {
            const tc_ir_func *g = prog->funcs[i];
            if (taken[i] == 2) { ctx->spawn_why = "list unknown: a function value of a function not in the program"; return -1; }
            if (!taken[i] || !g || g->nparams != sp->nvals) continue;
            int misfit = 0;                            /* it takes an object where the spawn gives a number, or the other way round */
            for (int k = 0; k < sp->nvals && sp->arg_chan && g->params && !misfit; k++) {
                int number = sp->arg_chan[k] == 0 || sp->arg_chan[k] == 3;
                misfit = number ? g->params[k].type.tag == TC_IRT_PTR : g->params[k].type.tag == TC_IRT_SCALAR;
            }
            if (misfit) continue;
            if (n == capacity) { ctx->spawn_why = "list unknown: too many targets"; return -1; }
            out[n++] = i;
        }
    }
    if (!n) { ctx->spawn_why = "list unknown: no function fits"; return -1; }
    for (int j = 0; j < n; j++) {
        if (prog->funcs[out[j]]->nparams != sp->nvals) { ctx->spawn_why = "list unknown: a target takes another number of arguments"; ctx->spawn_bad = out[j]; return -1; }
        if (prog->funcs[out[j]]->is_coroutine) { ctx->spawn_why = "list unknown: a coroutine function among the targets"; ctx->spawn_bad = out[j]; return -1; }
    }
    return n;
}

static int q_spawn_fns(q_ctx *ctx, const tc_ir_func *f, const tc_ir_instr *sp, int *out) {
    return q_spawn_targets(ctx, f, sp, out, Q3_MAX);
}

/* Argument `k` of a spawn is given as an object: not a number, not a channel (it has no shape, and
 * what goes through it is copied). */
static int q2_gift_arg(const tc_ir_instr *sp, int k) {
    return !sp->arg_chan || sp->arg_chan[k] == 2;
}

/* One instruction: updates the groups, and gives the sites of the objects whose shape it may change
 * (0: none). `*unknown` is set for an instruction this part does not understand; all it touches is
 * then counted as outside. */
static uint64_t q2_step(q_ctx *ctx, q2_ana *A, int idx, const tc_ir_instr *in, int *unknown) {
    const tc_ir_program *prog = ctx->prog;
    const uint64_t ext = (uint64_t)1 << Q2_EXT;
    A->cur = idx;
    switch (in->op) {
    case TC_IROP_CONST_INT: case TC_IROP_CONST_FLOAT: case TC_IROP_CONST_BOOL: case TC_IROP_CONST_NULL:
    case TC_IROP_ADD: case TC_IROP_SUB: case TC_IROP_MUL: case TC_IROP_DIV: case TC_IROP_MOD: case TC_IROP_NEG:
    case TC_IROP_AND: case TC_IROP_OR: case TC_IROP_NOT: case TC_IROP_BAND: case TC_IROP_BOR: case TC_IROP_BXOR:
    case TC_IROP_BNOT: case TC_IROP_SHL: case TC_IROP_SHR:
    case TC_IROP_CMP_EQ: case TC_IROP_CMP_NE: case TC_IROP_CMP_LT: case TC_IROP_CMP_LE: case TC_IROP_CMP_GT: case TC_IROP_CMP_GE:
    case TC_IROP_IS_NULL: case TC_IROP_IS_TRUE: case TC_IROP_IS_FALSE: case TC_IROP_PTR_EQ:
    case TC_IROP_CAST: case TC_IROP_WIDEN: case TC_IROP_NARROW: case TC_IROP_CLEAR_NULL:
    case TC_IROP_ARRAY_LENGTH: case TC_IROP_ARRAY_INDEX_OF: case TC_IROP_ARRAY_CONTAINS:
    case TC_IROP_PROC_PID: case TC_IROP_PROC_SELF: case TC_IROP_PROC_GET_ERR:
    case TC_IROP_LABEL: case TC_IROP_JMP: case TC_IROP_BR: case TC_IROP_ISTC: case TC_IROP_ISFC:
    case TC_IROP_FOR_PREP: case TC_IROP_FOR_LOOP: case TC_IROP_THROW:
    case TC_IROP_CHAN_CLOSE: case TC_IROP_PROC_YIELD:
        return 0;
    case TC_IROP_CHAN_NEW:                             /* something new with no shape to change */
        q2_add(A, in->dest, q2_site(A, idx));
        return 0;
    case TC_IROP_STR_CONST: case TC_IROP_STR_OP: case TC_IROP_STR_CAT: case TC_IROP_STR_FROM_BYTES: {
        /* a string, or what a string builtin makes (split, bytes, a copy of a message): something new
         * that holds nothing older but strings, and a string never changes */
        uint64_t s = q2_site(A, idx);
        q2_add(A, in->dest, s);
        for (int k = 0; k < in->ndests; k++) q2_add(A, in->dests[k], s);
        return 0;
    }
    case TC_IROP_MOV: case TC_IROP_ARRAY_GET: case TC_IROP_STRUCT_GET: case TC_IROP_CLASS_GET:
        q2_add(A, in->dest, q2_r(A, in->a));
        return 0;
    case TC_IROP_STRUCT_SET: case TC_IROP_CLASS_SET: case TC_IROP_ARRAY_SET: {
        tc_vreg val = in->op == TC_IROP_ARRAY_SET ? in->c : in->b;
        if (!irtype_isptr(in->type)) return 0;                 /* a number: no shape changes */
        if (!q2_is_string(in->type)) q2_join(A, q2_r(A, in->a), q2_r(A, val));
        return q2_target(A, in->a);
    }
    case TC_IROP_ARRAY_PUSH:
        q2_join(A, q2_r(A, in->a), q2_r(A, in->b));
        return q2_target(A, in->a);
    case TC_IROP_ARRAY_INSERT: case TC_IROP_ARRAY_RESIZE_V:
        q2_join(A, q2_r(A, in->a), q2_r(A, in->c));
        return q2_target(A, in->a);
    case TC_IROP_ARRAY_COPYFROM:
        q2_join(A, q2_r(A, in->a), q2_r(A, in->b));
        return q2_target(A, in->a);
    case TC_IROP_ARRAY_POP: case TC_IROP_ARRAY_REMOVE: case TC_IROP_ARRAY_RESIZE:
        q2_add(A, in->dest, q2_r(A, in->a));
        return q2_target(A, in->a);
    case TC_IROP_STRUCT_ALLOC: case TC_IROP_CLASS_ALLOC: case TC_IROP_ARRAY_ALLOC: case TC_IROP_ARRAY_CONCAT: case TC_IROP_ARRAY_SLICE: {
        uint64_t s = q2_site(A, idx);
        q2_add(A, in->dest, s);
        for (int k = 0; k < in->ndests; k++) q2_add(A, in->dests[k], s);
        q2_join(A, s, q2_r(A, in->a)); q2_join(A, s, q2_r(A, in->b)); q2_join(A, s, q2_r(A, in->c));
        for (int k = 0; k < in->nvals; k++) q2_join(A, s, q2_r(A, in->vals[k]));
        return 0;
    }
    case TC_IROP_TAILREC:                              /* the function starts again: its parameters take these values */
        for (int k = 0; k < in->nvals && k < A->f->nparams; k++) q2_add(A, (tc_vreg)k, q2_r(A, in->vals[k]));
        return 0;
    case TC_IROP_FUNC_REF: {
        /* A function value. What it holds counts as outside from here on, in this function and, by
         * the summary, in its callers: whoever runs the value may reach it. */
        if (!in->nvals) { q2_add(A, in->dest, q2_site(A, idx)); return 0; }
        for (int k = 0; k < in->nvals; k++) {
            uint64_t r = q2_r(A, in->vals[k]);
            if ((A->esc | r) != A->esc) { A->esc |= r; A->changed = 1; }
            q2_out(A, in->vals[k]);
        }
        q2_add(A, in->dest, ext);
        return 0;
    }
    case TC_IROP_CALL: case TC_IROP_CALL_INDIRECT: case TC_IROP_CALL_METHOD: {
        int tg[Q3_MAX], nt;
        const q2_sum *sms[Q3_MAX];
        if (in->op == TC_IROP_CALL) {
            tg[0] = resolve_func(prog, in->name, in->namelen); nt = 1;
            if (tg[0] < 0 || prog->funcs[tg[0]]->nupvals) break;      /* a call by name passes no captures */
        } else nt = q3_targets(prog, A->f, in, tg, A->num);
        if (nt <= 0 || in->nvals > Q2_PARAMS) break;
        int all = 1;
        for (int t = 0; t < nt && all; t++) { sms[t] = q2_summary(ctx, tg[t]); all = sms[t] != NULL; }
        if (!all) break;
        uint64_t w = 0, res = 0;
        int fresh = 0, rext = 0;
        for (int t = 0; t < nt; t++) {
            const q2_sum *sm = sms[t];
            for (int k = 0; k < in->nvals; k++) {
                for (int j = 0; j < k; j++) if (sm->cls[j] == sm->cls[k]) q2_join(A, q2_r(A, in->vals[j]), q2_r(A, in->vals[k]));
                if (sm->w >> k & 1) w |= q2_target(A, in->vals[k]);
                if (sm->ret >> k & 1) res |= q2_r(A, in->vals[k]);
                if (sm->esc >> k & 1) {
                    uint64_t r = q2_r(A, in->vals[k]);
                    if ((A->esc | r) != A->esc) { A->esc |= r; A->changed = 1; }
                    q2_out(A, in->vals[k]);
                }
            }
            fresh |= sm->ret_fresh; rext |= sm->ret_ext;
            if (sm->spawns) A->spawned = 1;
        }
        if (fresh) { uint64_t s = q2_site(A, idx); q2_join(A, s, res); res |= s; }
        if (rext) res |= ext | A->gifts;               /* from outside the callee: it may be what a child here was given */
        q2_add(A, in->dest, res);
        for (int k = 0; k < in->ndests; k++) q2_add(A, in->dests[k], res);
        return w;
    }
    case TC_IROP_SPAWN:
        A->spawned = 1;
        {
            const tc_ir_func *outer_f = ctx->in_f;
            ctx->in_f = A->f;
            int quiet = q_child_quiet(ctx, in, NULL, 0);
            ctx->in_f = outer_f;
            if (!quiet) break;
        }
        {                                             /* the handle stands for what the child was given: its result may hold it */
            uint64_t s = q2_site(A, idx), g = q2_r(A, in->a);          /* a function value: what it holds is given too */
            for (int k = 0; k < in->nvals; k++) if (q2_gift_arg(in, k)) g |= q2_r(A, in->vals[k]);
            if ((A->gifts | g) != A->gifts) { A->gifts |= g; A->changed = 1; }
            q2_join(A, s, g);
            q2_add(A, in->dest, s | g);
            return 0;
        }
    case TC_IROP_PROC_AWAIT:                           /* a result may hold what the child was given */
        q2_add(A, in->dest, ext | A->gifts | q2_r(A, in->a));
        for (int k = 0; k < in->ndests; k++) q2_add(A, in->dests[k], ext | A->gifts | q2_r(A, in->a));
        return 0;
    case TC_IROP_CHAN_RECV: case TC_IROP_GLOBAL_GET:
        q2_add(A, in->dest, ext);
        for (int k = 0; k < in->ndests; k++) q2_add(A, in->dests[k], ext);
        return 0;
    case TC_IROP_CHAN_SEND:
        q2_out(A, in->b);
        return 0;
    case TC_IROP_FFI_CALL:
        if (in->may_write) break;
        {
            uint64_t r = ext;                           /* the result may be one of the arguments */
            for (int k = 0; k < in->nvals; k++) r |= q2_r(A, in->vals[k]);
            q2_add(A, in->dest, r);
            for (int k = 0; k < in->ndests; k++) q2_add(A, in->dests[k], r);
        }
        return 0;
    case TC_IROP_RET:
        for (int k = 0; k < in->nvals; k++) A->rets |= q2_r(A, in->vals[k]);
        return 0;
    default: break;
    }
    *unknown = 1;
    q2_out(A, in->a); q2_out(A, in->b); q2_out(A, in->c);
    for (int k = 0; k < in->nvals; k++) q2_out(A, in->vals[k]);
    q2_add(A, in->dest, ext);
    for (int k = 0; k < in->ndests; k++) q2_add(A, in->dests[k], ext);
    return ext;
}

static int q2_run(q_ctx *ctx, const tc_ir_func *f, q2_ana *A, int summary) {
    const tc_ir_program *prog = ctx->prog;
    memset(A, 0, sizeof *A);
    A->f = f; A->summary = summary; A->nsite = Q2_SITE0;
    A->roots = (uint64_t *)calloc(f->nregs ? (size_t)f->nregs : 1, sizeof(uint64_t));
    A->site = (int *)calloc(f->ncode ? (size_t)f->ncode : 1, sizeof(int));
    A->num = (uint8_t *)calloc(f->nregs ? (size_t)f->nregs : 1, 1);
    A->own = (uint8_t *)calloc(f->nregs ? (size_t)f->nregs : 1, 1);
    if (!A->roots || !A->site || !A->num || !A->own) { free(A->roots); free(A->site); free(A->num); free(A->own); A->roots = NULL; A->site = NULL; A->num = NULL; A->own = NULL; return 0; }
    /* Registers that only ever get a new object: every instruction that gives them a value is an
     * allocation, or a copy of such a register. */
    {
        for (int v = tc_ir_func_npredef(f); v < (int)f->nregs; v++) A->own[v] = 1;
        for (int again = 1; again;) {
            again = 0;
            for (int j = 0; j < f->ncode; j++) {
                const tc_ir_instr *in = &f->code[j];
                int made;
                switch (in->op) {
                case TC_IROP_STRUCT_ALLOC: case TC_IROP_CLASS_ALLOC: case TC_IROP_ARRAY_ALLOC: case TC_IROP_ARRAY_CONCAT: case TC_IROP_ARRAY_SLICE:
                    made = in->ndests == 0; break;
                case TC_IROP_MOV:
                    made = in->a != TC_VREG_NONE && (int)in->a < (int)f->nregs && A->own[in->a]; break;
                default: made = 0; break;
                }
                if (made) continue;
                if (in->dest != TC_VREG_NONE && (int)in->dest < (int)f->nregs && A->own[in->dest]) { A->own[in->dest] = 0; again = 1; }
                for (int k = 0; k < in->ndests; k++)
                    if ((int)in->dests[k] < (int)f->nregs && A->own[in->dests[k]]) { A->own[in->dests[k]] = 0; again = 1; }
            }
        }
    }
    /* Registers that only ever get a number: every instruction that gives them a value is one that
     * makes a number, or a copy of such a register. Parameters are not among them. */
    {
        int np = tc_ir_func_npredef(f);
        for (int v = np; v < (int)f->nregs; v++) A->num[v] = 1;
        for (int v = 0; v < f->nparams && v < (int)f->nregs; v++) A->num[v] = f->params && f->params[v].type.tag == TC_IRT_SCALAR;   /* a parameter that is a number */
        for (int again = 1; again;) {
            again = 0;
            for (int j = 0; j < f->ncode; j++) {
                const tc_ir_instr *in = &f->code[j];
                int number;
                switch (in->op) {
                case TC_IROP_CONST_INT: case TC_IROP_CONST_FLOAT: case TC_IROP_CONST_BOOL:
                case TC_IROP_ADD: case TC_IROP_SUB: case TC_IROP_MUL: case TC_IROP_DIV: case TC_IROP_MOD: case TC_IROP_NEG:
                case TC_IROP_AND: case TC_IROP_OR: case TC_IROP_NOT: case TC_IROP_BAND: case TC_IROP_BOR: case TC_IROP_BXOR:
                case TC_IROP_BNOT: case TC_IROP_SHL: case TC_IROP_SHR:
                case TC_IROP_CMP_EQ: case TC_IROP_CMP_NE: case TC_IROP_CMP_LT: case TC_IROP_CMP_LE: case TC_IROP_CMP_GT: case TC_IROP_CMP_GE:
                case TC_IROP_IS_NULL: case TC_IROP_IS_TRUE: case TC_IROP_IS_FALSE: case TC_IROP_PTR_EQ:
                case TC_IROP_ARRAY_LENGTH: case TC_IROP_ARRAY_INDEX_OF: case TC_IROP_ARRAY_CONTAINS:
                case TC_IROP_PROC_PID: case TC_IROP_PROC_SELF: case TC_IROP_FOR_LOOP:
                case TC_IROP_CAST: case TC_IROP_WIDEN: case TC_IROP_NARROW:      /* conversions exist between numbers only */
                    number = 1; break;
                case TC_IROP_GLOBAL_GET:
                    number = prog && in->imm >= 0 && in->imm < prog->nglobals && prog->globals[in->imm].type.tag == TC_IRT_SCALAR; break;
                case TC_IROP_ARRAY_GET: case TC_IROP_STRUCT_GET: case TC_IROP_CLASS_GET:   /* a load of a number: the collector trusts the same type */
                    number = in->type.tag == TC_IRT_SCALAR && !in->ndests; break;
                case TC_IROP_MOV:
                    number = in->a != TC_VREG_NONE && (int)in->a < (int)f->nregs && A->num[in->a]; break;
                default: number = 0; break;
                }
                if (number) continue;
                if (in->dest != TC_VREG_NONE && (int)in->dest < (int)f->nregs && A->num[in->dest]) { A->num[in->dest] = 0; again = 1; }
                for (int k = 0; k < in->ndests; k++)
                    if ((int)in->dests[k] < (int)f->nregs && A->num[in->dests[k]]) { A->num[in->dests[k]] = 0; again = 1; }
            }
        }
    }
    for (int i = 0; i < 64; i++) A->par[i] = (uint8_t)i;
    int predef = tc_ir_func_npredef(f), unknown = 0;
    for (int v = 0; v < predef && v < (int)f->nregs; v++)
        A->roots[v] = (uint64_t)1 << (summary && v < f->nparams && v < Q2_PARAMS ? v : Q2_EXT);
    A->cur = -1;
    if (!summary) for (int v = 0; v < Q2_PARAMS; v++) q2_unite(A, v, Q2_EXT);   /* two parameters may be one object */
    for (int pass = 0; pass < 64; pass++) {
        A->changed = 0;
        for (int j = 0; j < f->ncode; j++) (void)q2_step(ctx, A, j, &f->code[j], &unknown);
        if (!A->changed) return 1;
    }
    return 0;                                          /* no end reached: nothing is known */
}
static void q2_free(q2_ana *A) { free(A->roots); free(A->site); free(A->num); free(A->own); A->roots = NULL; A->site = NULL; A->num = NULL; A->own = NULL; }
/* A store straight into an object this function made itself: it changes the shape of that new
 * object only, so for a summary, which speaks of what existed before the call, it is no write. What
 * the new object holds is not touched by it. (Not used for the stretch after a spawn: there the new
 * object may already be the child's.) */
static int q2_own_store(const q2_ana *A, const tc_ir_instr *in) {
    switch (in->op) {
    case TC_IROP_STRUCT_SET: case TC_IROP_CLASS_SET: case TC_IROP_ARRAY_SET: case TC_IROP_ARRAY_PUSH: case TC_IROP_ARRAY_POP:
    case TC_IROP_ARRAY_INSERT: case TC_IROP_ARRAY_REMOVE: case TC_IROP_ARRAY_RESIZE: case TC_IROP_ARRAY_RESIZE_V: case TC_IROP_ARRAY_COPYFROM:
        return in->a != TC_VREG_NONE && (int)in->a < (int)A->f->nregs && A->own[in->a];
    default: return 0;
    }
}

static const q2_sum *q2_summary(q_ctx *ctx, int fidx) {
    const tc_ir_program *prog = ctx->prog;
    if (!prog || fidx < 0 || fidx >= prog->nfuncs) return NULL;
    tc_ir_program *mp = (tc_ir_program *)prog;
    if (mp->effect_memo_n != prog->nfuncs) {
        free(mp->effect_memo);
        mp->effect_memo = calloc((size_t)prog->nfuncs, sizeof(q2_sum)); mp->effect_memo_n = mp->effect_memo ? prog->nfuncs : 0;
    }
    q2_sum *memo = (q2_sum *)mp->effect_memo;
    if (!memo) return NULL;
    q2_sum *sm = &memo[fidx];
    if (sm->state == 1) return sm;
    if (sm->state == 2 && ctx->census > 0 && prog->funcs[fidx] && prog->funcs[fidx]->ncode <= Q2_FN_MAX && prog->funcs[fidx]->nparams <= Q2_PARAMS && !prog->funcs[fidx]->is_coroutine) sm->state = 0;   /* census: work the reason out again */
    /* A function that calls itself: the call is judged with the summary found so far, starting from
     * "does nothing", and the function is judged again until its summary no longer grows. A call
     * back into a function further up (two functions that call each other) is not understood. */
    if (sm->state == 3 && ctx->self == fidx) { ctx->self_used = 1; return &ctx->provisional; }
    if (sm->state) { q_note(ctx, sm->state == 3 ? "sum:recursion,fn=%.*s" : "sum:none,fn=%.*s", prog->funcs[fidx]->namelen, prog->funcs[fidx]->name); return NULL; }   /* none, or being worked out */
    const tc_ir_func *g = prog->funcs[fidx];
    sm->state = 2;
    if (!g || g->ncode > Q2_FN_MAX || g->nparams > Q2_PARAMS || g->is_coroutine) return NULL;
    sm->state = 3;
    const int outer_self = ctx->self, outer_used = ctx->self_used;
    const q2_sum outer_prov = ctx->provisional;
    ctx->self = fidx;
    memset(&ctx->provisional, 0, sizeof ctx->provisional);
    ctx->provisional.state = 1;
    for (int k = 0; k < Q2_PARAMS; k++) ctx->provisional.cls[k] = (uint8_t)k;
    int ok = 0;
    q2_sum out;
    for (int round = 0; round < 24; round++) {
    ctx->self_used = 0;
    q2_ana A;
    ok = q2_run(ctx, g, &A, 1);
    memset(&out, 0, sizeof out);
    for (int j = 0; ok && j < g->ncode; j++) {             /* first: is every instruction understood */
        int unknown = 0;
        (void)q2_step(ctx, &A, j, &g->code[j], &unknown);
        if (unknown && prog->spawn_notes) prog->funcs[fidx]->summary_stop = j + 1;
        if (unknown) q_note(ctx, "sum:not-understood,op=%d,in=%.*s,callee=%.*s", (int)g->code[j].op, g->namelen, g->name, g->code[j].namelen, g->code[j].name ? g->code[j].name : "");
        if (unknown) { if (getenv("TYPEC_QUIET_WHY")) fprintf(stderr, "QUIET-SUM fn=%.*s no summary: op=%d name=%.*s\n", g->namelen, g->name, (int)g->code[j].op, g->code[j].namelen, g->code[j].name ? g->code[j].name : ""); ok = 0; }
    }
    for (int j = 0; ok && j < g->ncode; j++) {
        int unknown = 0;
        uint64_t w = q2_step(ctx, &A, j, &g->code[j], &unknown);
        if (unknown) { if (getenv("TYPEC_QUIET_WHY")) fprintf(stderr, "QUIET-SUM fn=%.*s no summary: op=%d name=%.*s\n", g->namelen, g->name, (int)g->code[j].op, g->code[j].namelen, g->code[j].name ? g->code[j].name : ""); ok = 0; break; }
        if (q2_own_store(&A, &g->code[j])) w = 0;
        uint64_t wg = q2_groups(&A, w);
        if (wg >> Q2_EXT & 1) q_note(ctx, "sum:writes-outside,op=%d,in=%.*s,callee=%.*s", (int)g->code[j].op, g->namelen, g->name, g->code[j].namelen, g->code[j].name ? g->code[j].name : "");
        if (wg >> Q2_EXT & 1) { if (getenv("TYPEC_QUIET_WHY")) fprintf(stderr, "QUIET-SUM fn=%.*s no summary: writes outside at op=%d (a=%d nparams=%d nupvals=%d roots=%llx j=%d)\n", g->namelen, g->name, (int)g->code[j].op, (int)g->code[j].a, g->nparams, g->nupvals, (unsigned long long)q2_r(&A, g->code[j].a), j); ok = 0; break; }       /* it writes something that is not its own and not a parameter's */
        for (int k = 0; k < g->nparams; k++) if (wg >> q2_find(&A, k) & 1) out.w |= (uint16_t)(1u << k);
    }
    if (ok) {
        for (int k = 0; k < Q2_PARAMS; k++) {
            out.cls[k] = (uint8_t)k;
            for (int j = 0; j < k && k < g->nparams; j++) if (q2_find(&A, j) == q2_find(&A, k)) { out.cls[k] = out.cls[j]; break; }
        }
        uint64_t rg = q2_groups(&A, A.rets);
        for (int k = 0; k < g->nparams; k++) if (rg >> q2_find(&A, k) & 1) out.ret |= (uint16_t)(1u << k);
        for (int i = Q2_SITE0; i <= Q2_SITE_LAST; i++) if (A.rets >> i & 1) out.ret_fresh = 1;
        if (rg >> Q2_EXT & 1) out.ret_ext = 1;
        uint64_t eg = q2_groups(&A, A.esc);
        for (int k = 0; k < g->nparams; k++) if (eg >> q2_find(&A, k) & 1) out.esc |= (uint16_t)(1u << k);
        out.spawns = (uint8_t)(A.spawned != 0);
    }
    q2_free(&A);
    out.state = 1;
    if (!ok || !ctx->self_used || memcmp(&out, &ctx->provisional, sizeof out) == 0) break;
    ctx->provisional = out;
    ok = 0;                                            /* not settled if the rounds run out */
    }
    ctx->self = outer_self; ctx->self_used = outer_used; ctx->provisional = outer_prov;
    sm = &((q2_sum *)mp->effect_memo)[fidx];
    if (!ok) { sm->state = 2; return NULL; }
    out.state = 1;
    *sm = out;
    return sm;
}

/* A function with a summary that writes through no parameter changes the shape of nothing that
 * existed before its call: a summary already says it writes nothing from outside. `leaf`: it must
 * also start no process, itself or through what it calls. */
static int q2_fn_quiet(q_ctx *ctx, int fidx, int leaf) {
    const tc_ir_program *prog = ctx->prog;
    const q2_sum *sm = q2_summary(ctx, fidx);
    if (sm && sm->w) q_note(ctx, "sum:writes-param,w=%x,fn=%.*s", (unsigned)sm->w, prog->funcs[fidx]->namelen, prog->funcs[fidx]->name);
    else if (sm && leaf && sm->spawns) q_note(ctx, "sum:spawns,fn=%.*s", prog->funcs[fidx]->namelen, prog->funcs[fidx]->name);
    return sm && !sm->w && !(leaf && sm->spawns);
}

/* The groups of the function being emitted, worked out once. */
static q2_ana *q2_of(q_ctx *ctx) {
    if (!ctx->analyzed) {
        ctx->analyzed = 1;
        ctx->available = ctx->owner->ncode <= Q2_FN_MAX * 4 &&
                         q2_run(ctx, ctx->owner, &ctx->groups, 0);
    }
    return ctx->available ? &ctx->groups : NULL;
}

/* Instruction `j`, between the spawn at `si` and its await, changes only objects that cannot be
 * reached from what that child was given: the child's data is in groups of its own, made in this
 * function and never joined with anything from outside, and the instruction writes other groups. */
static int q2_harmless(q_ctx *ctx, const tc_ir_func *f, int si, int j) {
    const tc_ir_instr *in = &f->code[j], *sp = &f->code[si];
    ctx->why = "n/a";
    switch (in->op) {
    case TC_IROP_STRUCT_SET: case TC_IROP_CLASS_SET: case TC_IROP_ARRAY_SET: case TC_IROP_ARRAY_PUSH: case TC_IROP_ARRAY_POP:
    case TC_IROP_ARRAY_INSERT: case TC_IROP_ARRAY_REMOVE: case TC_IROP_ARRAY_RESIZE: case TC_IROP_ARRAY_RESIZE_V:
    case TC_IROP_ARRAY_COPYFROM: case TC_IROP_CALL: break;
    case TC_IROP_CALL_INDIRECT: case TC_IROP_CALL_METHOD: break;
    default: return 0;
    }
    q2_ana *A = q2_of(ctx);
    if (!A) return 0;
    int unknown = 0;
    A->blind = 0;
    uint64_t w = q2_step(ctx, A, j, in, &unknown);
    if (A->blind) { ctx->why = "blind"; return 0; }      /* it writes an object this part knows nothing about */
    if (unknown) ctx->why = "not-understood";
    if (unknown) { if (getenv("TYPEC_QUIET_WHY")) fprintf(stderr, "QUIET-Q2 fn=%.*s spawn@%d at@%d op=%d name=%.*s why=not-understood\n", f->namelen, f->name, si, j, (int)in->op, in->namelen, in->name ? in->name : ""); return 0; }
    uint64_t gifts = 0;
    for (int k = -1; k < sp->nvals; k++) {             /* -1: a function value, with what it holds */
        tc_vreg v = k < 0 ? sp->a : sp->vals[k];
        if (k >= 0 && !q2_gift_arg(sp, k)) continue;
        if (k >= 0 && sp->arg_chan && v != TC_VREG_NONE && (int)v < (int)f->nregs && A->num[v]) { ctx->why = "gift-unknown"; return 0; }   /* given as an object, known here as a number: not understood */
        if (v != TC_VREG_NONE && (int)v < (int)f->nregs && !A->num[v] && !A->roots[v]) { ctx->why = "gift-unknown"; return 0; }   /* a gift this part knows nothing about */
        gifts |= q2_r(A, v);
    }
    uint64_t gg = q2_groups(A, gifts), wg = q2_groups(A, w);
    if (getenv("TYPEC_QUIET_WHY") && ((gg >> Q2_EXT & 1) || (gg & wg)))
        fprintf(stderr, "QUIET-Q2 fn=%.*s spawn@%d at@%d op=%d name=%.*s why=%s\n", f->namelen, f->name, si, j, (int)in->op, in->namelen, in->name ? in->name : "", (gg >> Q2_EXT & 1) ? "gift-from-outside" : "writes-the-gift");
    ctx->why = (gg & wg) ? ((gg >> Q2_EXT & 1) ? "gift-from-outside" : "writes-the-gift") : "ok";
    /* a gift from outside: a write of a group made here and never joined with the outside still
     * cannot reach it */
    return !(gg & wg);
}

/* The function awaits its parameter `k` before anything else can happen: from its first instruction
 * to that await there is only straight code that computes. A call of it with a handle is then an
 * await of that handle. */
static int q_fn_awaits_param(const tc_ir_program *prog, int fidx, int k) {
    if (!prog || fidx < 0 || fidx >= prog->nfuncs) return 0;
    const tc_ir_func *g = prog->funcs[fidx];
    if (!g || k < 0 || k >= g->nparams) return 0;
    qset h = { { 0 }, 0 };
    q_add(&h, (tc_vreg)k);
    for (int j = 0; j < g->ncode && j < 64; j++) {
        const tc_ir_instr *in = &g->code[j];
        if (in->op == TC_IROP_PROC_AWAIT) return !in->imm && q_has(&h, in->a);
        if (in->op == TC_IROP_MOV) {
            if (q_has(&h, in->a)) { if (!q_add(&h, in->dest)) return 0; } else q_del(&h, in->dest);
            continue;
        }
        switch (in->op) {
        case TC_IROP_CONST_INT: case TC_IROP_CONST_FLOAT: case TC_IROP_CONST_BOOL: case TC_IROP_CONST_NULL: case TC_IROP_STR_CONST:
            q_del(&h, in->dest); continue;
        default: return 0;
        }
    }
    return 0;
}

/* The direct form. Branches forward are allowed: no jump goes back, and none lands past the await,
 * so every path runs into it. After the first branch the handle is followed under its names so far
 * only. */
static int quiet_direct(q_ctx *ctx, const tc_ir_func *f, int i) {
    const tc_ir_program *prog = ctx->prog;
    qset handle = { { 0 }, 0 }, fresh = { { 0 }, 0 };
    q_add(&handle, f->code[i].dest);
    int furthest = i, branched = 0;
    for (int j = i + 1; j < f->ncode && j < i + Q_SCAN; j++) {
        const tc_ir_instr *in = &f->code[j];
        ctx->direct_stop = in;
        ctx->note[0] = 0; ctx->why = "n/a";
        if (in->op == TC_IROP_PROC_AWAIT && !in->imm && q_has(&handle, in->a)) { if (furthest > j) q_note(ctx, "await-inside-branch"); return furthest <= j; }
        if (in->op == TC_IROP_CALL && q_uses(in, &handle)) {          /* a helper that awaits the handle first */
            int k = -1, n = 0;
            for (int a = 0; a < in->nvals; a++) if (q_has(&handle, in->vals[a])) { k = a; n++; }
            int fi = resolve_func(prog, in->name, in->namelen);
            { int r = n == 1 && furthest <= j && q_fn_quiet(ctx, fi, NULL, 0) && q_fn_awaits_param(prog, fi, k);
              if (!r) { char inner[200]; snprintf(inner, sizeof inner, "%s", ctx->note); ctx->note[0] = 0; q_note(ctx, "handle-to-call:callee=%.*s,inner=%s", in->namelen, in->name ? in->name : "", inner); }
              return r; }
        }
        if (in->op == TC_IROP_LABEL) { fresh.n = 0; branched = 1; continue; }
        if (in->op == TC_IROP_JMP || in->op == TC_IROP_BR || in->op == TC_IROP_ISTC || in->op == TC_IROP_ISFC) {
            int t[2], nt = 0;
            if (in->op == TC_IROP_JMP) t[nt++] = q_label(f, (int)in->imm);
            else { t[nt++] = q_label(f, in->label_true); t[nt++] = q_label(f, in->label_false); }
            for (int k = 0; k < nt; k++) { if (t[k] <= j) { q_note(ctx, "loop-back"); return 0; } if (t[k] > furthest) furthest = t[k]; }
            if (in->op != TC_IROP_JMP && in->op != TC_IROP_BR) { q_del(&handle, in->dest); q_del(&fresh, in->dest); }
            branched = 1;
            continue;
        }
        if (branched && in->op == TC_IROP_MOV && q_has(&handle, in->a)) { q_note(ctx, "handle-moved-after-branch"); return 0; }
        if (!q_uses(in, &handle) && q2_harmless(ctx, f, i, j)) {       /* it writes, but nothing the child can reach */
            if (in->dest != TC_VREG_NONE) { q_del(&handle, in->dest); q_del(&fresh, in->dest); }
            for (int k = 0; k < in->ndests; k++) { q_del(&handle, in->dests[k]); q_del(&fresh, in->dests[k]); }
            continue;
        }
        if (!q_quiet(ctx, in, &handle, &fresh, NULL, NULL, 0)) { if (ctx->census > 0) { char inner[200]; snprintf(inner, sizeof inner, "%s", ctx->note); ctx->note[0] = 0; q_note(ctx, "stop:op=%d,ptr=%d,useshandle=%d,q2=%s,name=%.*s,inner=[%s]", (int)in->op, irtype_isptr(in->type), q_uses(in, &handle), ctx->why, in->namelen, in->name ? in->name : "", inner); }
          if (getenv("TYPEC_QUIET_WHY")) { int gv = f->code[i].a != TC_VREG_NONE; for (int k = 0; k < f->code[i].nvals && !gv; k++) gv = f->code[i].arg_chan && f->code[i].arg_chan[k] == 2; fprintf(stderr, "QUIET-WHY gives=%d fn=%.*s spawn@%d stopped@%d op=%d name=%.*s\n", gv, f->namelen, f->name, i, j, (int)in->op, in->namelen, in->name ? in->name : ""); } return 0; }
    }
    ctx->direct_stop = NULL;
    ctx->note[0] = 0; q_note(ctx, "no-await-in-scan");
    return 0;
}

static int q_pool_wait(const tc_ir_func *f, int wait) {
    const tc_ir_instr *init = f->code + wait;
    int remaining = f->ncode - wait;
    if (remaining < 16) return -1;
    tc_vreg count = init->dest, index = init[1].dest, step = init[2].dest;
    if (init[1].op != TC_IROP_CONST_INT || init[1].imm != 0 ||
        init[2].op != TC_IROP_CONST_INT || init[2].imm != 1 ||
        init[3].op != TC_IROP_CONST_INT || init[3].imm != 0 ||
        init[4].op != TC_IROP_ARRAY_ALLOC || init[5].op != TC_IROP_ARRAY_ALLOC) return -1;

    const tc_ir_instr *head = init + 6, *body = head + 3;
    if (head->op != TC_IROP_LABEL || head[1].op != TC_IROP_CMP_LT ||
        head[1].a != index || head[1].b != count ||
        head[2].op != TC_IROP_BR || head[2].a != head[1].dest ||
        body->op != TC_IROP_LABEL || head[2].label_true != body->imm ||
        body[1].op != TC_IROP_ARRAY_GET || body[1].a != init->a || body[1].b != index ||
        body[2].op != TC_IROP_PROC_AWAIT || body[2].imm || body[2].a != body[1].dest) return -1;

    const tc_ir_instr *tail = body + 3;
    if (tail->op == TC_IROP_CMP_EQ) {
        if (remaining < 22 || tail[1].op != TC_IROP_BR ||
            tail[2].op != TC_IROP_LABEL || tail[1].label_false != tail[2].imm ||
            (tail[3].op != TC_IROP_CONST_INT && tail[3].op != TC_IROP_CONST_NULL &&
             tail[3].op != TC_IROP_STR_CONST) ||
            tail[4].op != TC_IROP_LABEL || tail[1].label_true != tail[4].imm ||
            tail[5].op != TC_IROP_ARRAY_SET || tail[5].a != init[4].dest) return -1;
        tail += 6;
    }
    if (tail->op != TC_IROP_ARRAY_SET || tail->a != init[5].dest ||
        tail[1].op != TC_IROP_ADD || tail[1].dest != index ||
        tail[1].a != index || tail[1].b != step ||
        tail[2].op != TC_IROP_JMP || tail[2].imm != head->imm ||
        tail[3].op != TC_IROP_LABEL || head[2].label_false != tail[3].imm) return -1;
    if (count == index || count == step || index == step ||
        head[1].type.tag != TC_IRT_SCALAR || head[1].type.u.scalar != TC_IRS_U64 ||
        tail[1].type.tag != TC_IRT_SCALAR || tail[1].type.u.scalar != TC_IRS_U64) return -1;
    for (const tc_ir_instr *in = init + 1; in < tail + 1; in++) {
        if (q_defines(in, count) || (in != init + 1 && q_defines(in, index)) ||
            (in != init + 2 && q_defines(in, step))) return -1;
    }
    return (int)(tail + 3 - f->code);
}

static int quiet_pool(q_ctx *ctx, const tc_ir_func *f, int i) {
    const tc_ir_instr *sp = &f->code[i];
    if (i + 1 >= f->ncode) return 0;
    const tc_ir_instr *push = &f->code[i + 1];
    if (push->op != TC_IROP_ARRAY_PUSH || push->b != sp->dest || push->a == TC_VREG_NONE) return 0;
    qset pool, handle = { { 0 }, 0 }, fresh = { { 0 }, 0 };
    int made = q_pool(f, push->a, &pool);
    if (made < 0) return 0;
    /* the handle is used by the push only */
    q_add(&handle, sp->dest);
    for (int k = 0; k < f->ncode; k++) if (k != i + 1 && q_uses(&f->code[k], &handle)) return 0;
    /* the awaitAll of this pool that follows, and its last label */
    int wait = -1, end = -1;
    for (int j = i + 2; j < f->ncode && j < i + Q_SCAN; j++)
        if (q_is_await_all(&f->code[j]) && q_has(&pool, f->code[j].a)) { wait = j; break; }
    if (wait < 0) return 0;
    end = q_pool_wait(f, wait);
    if (end < 0) return 0;
    int start = i;
    for (int again = 1; again;) {
        again = 0;
        for (int j = start; j < wait; j++) {
            const tc_ir_instr *in = &f->code[j];
            int t[2] = { -1, -1 }, nt = 0;
            if (in->op == TC_IROP_JMP) t[nt++] = q_label(f, (int)in->imm);
            else if (in->op == TC_IROP_BR || in->op == TC_IROP_ISTC || in->op == TC_IROP_ISFC) { t[nt++] = q_label(f, in->label_true); t[nt++] = q_label(f, in->label_false); }
            else if (in->op == TC_IROP_YIELD || in->op == TC_IROP_RET || in->op == TC_IROP_TAILREC || in->op == TC_IROP_THROW || in->op == TC_IROP_EXIT ||
                     in->op == TC_IROP_FOR_PREP || in->op == TC_IROP_FOR_LOOP) return 0;
            for (int k = 0; k < nt; k++) {
                if (t[k] < 0 || t[k] >= wait) return 0;
                if (t[k] < start) { start = t[k]; again = 1; }
            }
        }
    }
    if (made >= start && made <= end) return 0;           /* the pool is one array for the whole stretch */
    if (end - start > Q_SCAN) return 0;
    for (int j = start; j < wait; j++) {
        const tc_ir_instr *in = &f->code[j];
        if (in->op == TC_IROP_ARRAY_GET && q_has(&pool, in->a)) return 0;   /* a handle taken back out before the wait could reach another process */
        if (in->op == TC_IROP_LABEL) { fresh.n = 0; continue; }   /* two paths meet: what was made on one of them is not known here */
        if (in->op == TC_IROP_JMP || in->op == TC_IROP_BR) continue;
        if (in->op == TC_IROP_SPAWN) {                     /* every child of the stretch goes into the pool */
            if (j + 1 >= wait || f->code[j + 1].op != TC_IROP_ARRAY_PUSH || f->code[j + 1].b != in->dest || !q_has(&pool, f->code[j + 1].a)) return 0;
            if (q_uses(in, &pool) || !q_child_quiet(ctx, in, NULL, 0)) return 0;          /* its instances are siblings of one another */
            fresh.n = 0;                                   /* what was made before it may now be read by it */
            continue;
        }
        qset none = { { 0 }, 0 };
        if (!q_uses(in, &pool) && q2_harmless(ctx, f, i, j)) {
            if (in->dest != TC_VREG_NONE) q_del(&fresh, in->dest);
            for (int k = 0; k < in->ndests; k++) q_del(&fresh, in->dests[k]);
            continue;
        }
        if (!q_quiet(ctx, in, &none, &fresh, &pool, NULL, 0)) return 0;
    }
    return 1;
}

/* The third form: nothing the child was given is ever changed again, so no await is needed.
 *
 * Everything given is in groups made in this function and never joined with the outside: no
 * parameter, no global, no result of something not understood, nothing a function value holds,
 * nothing sent away. Then only this function's own instructions can reach it. None of those that can
 * run after the spawn writes one of these groups, and the function returns nothing of them. The
 * handle is in the group of what was given, so a result taken from it, or the handle passed on, is
 * covered by the same test.
 *
 * "Can run after the spawn" is every instruction from the spawn to the end of the function, and from
 * the earliest instruction a jump in that range goes back to. */
static int q_handle_stays(const tc_ir_func *f, int i, const tc_ir_instr **stop);
static int quiet_detached(q_ctx *ctx, const tc_ir_func *f, int i) {
    const tc_ir_instr *sp = &f->code[i];
    /* the same handle rule as the other two forms, in its plainest form: only the starter ever awaits */
    ctx->handle_stop = ctx->later_write = NULL;
    ctx->outside = ctx->returned = 0;
    if (!q_handle_stays(f, i, &ctx->handle_stop)) { q_note(ctx, "detached:handle-leaves"); return 0; }
    /* an arena body gives its memory back at its end, and a coroutine's frame outlives one call:
     * neither is judged here */
    if (f->is_arena_body || f->is_coroutine) { q_note(ctx, "detached:arena-or-coroutine"); return 0; }
    for (int j = 0; j < f->ncode; j++) if (f->code[j].op == TC_IROP_ARENA_BEGIN || f->code[j].op == TC_IROP_ARENA_END) { q_note(ctx, "detached:arena-or-coroutine"); return 0; }
    q2_ana *A = q2_of(ctx);
    if (!A) { q_note(ctx, "detached:no-analysis"); return 0; }
    uint64_t gifts = q2_r(A, sp->dest);
    for (int k = -1; k < sp->nvals; k++) {
        tc_vreg v = k < 0 ? sp->a : sp->vals[k];
        if (k >= 0 && !q2_gift_arg(sp, k)) continue;
        if (k >= 0 && sp->arg_chan && v != TC_VREG_NONE && (int)v < (int)f->nregs && A->num[v]) { q_note(ctx, "detached:gift-unknown"); return 0; }
        if (v != TC_VREG_NONE && (int)v < (int)f->nregs && !A->num[v] && !A->roots[v]) { q_note(ctx, "detached:gift-unknown"); return 0; }
        gifts |= q2_r(A, v);
    }
    uint64_t gg = q2_groups(A, gifts);
    if (gg >> Q2_EXT & 1) { ctx->outside = 1; q_note(ctx, "detached:gift-from-outside"); return 0; }
    if (gg & q2_groups(A, A->rets)) { ctx->returned = 1; q_note(ctx, "detached:gift-returned"); return 0; }
    int start = i;
    for (int again = 1; again;) {
        again = 0;
        for (int j = start; j < f->ncode; j++) {
            const tc_ir_instr *in = &f->code[j];
            int t[3], nt = 0;
            if (in->op == TC_IROP_TAILREC) t[nt++] = 0;
            if (in->op == TC_IROP_JMP) t[nt++] = q_label(f, (int)in->imm);
            if (in->label_true >= 0) t[nt++] = q_label(f, in->label_true);
            if (in->label_false >= 0) t[nt++] = q_label(f, in->label_false);
            for (int k = 0; k < nt; k++) {
                if (t[k] < 0) { q_note(ctx, "detached:label"); return 0; }
                if (t[k] < start) { start = t[k]; again = 1; }
            }
        }
    }
    for (int j = start; j < f->ncode; j++) {
        const tc_ir_instr *in = &f->code[j];
        int unknown = 0;
        A->blind = 0;
        uint64_t w = q2_step(ctx, A, j, in, &unknown);
        if (A->blind) { q_note(ctx, "detached:blind-write,op=%d", (int)in->op); return 0; }
        if (A->changed) { q_note(ctx, "detached:unstable"); return 0; }
        if (gg & q2_groups(A, w)) { ctx->later_write = in; q_note(ctx, "detached:written-later,op=%d,name=%.*s", (int)in->op, in->namelen, in->name ? in->name : ""); return 0; }
    }
    return 1;
}

/* The handle of the spawn at `i` stays with the process that started the child: in this function it
 * and its copies are used by nothing but awaits and reads of the error and the pid. It is not given
 * to a spawn or a call, not stored, not returned, not captured. Then no other process can await the
 * child and receive a result that holds what the starter gave. */
static int q_handle_stays(const tc_ir_func *f, int i, const tc_ir_instr **stop) {
    const tc_ir_instr *sp = &f->code[i];
    if (sp->dest == TC_VREG_NONE) return 0;
    qset h = { { 0 }, 0 };
    q_add(&h, sp->dest);
    for (int grew = 1; grew;) {
        grew = 0;
        for (int j = 0; j < f->ncode; j++) {
            const tc_ir_instr *in = &f->code[j];
            if (in->op != TC_IROP_MOV || !q_has(&h, in->a) || q_has(&h, in->dest)) continue;
            if (!q_add(&h, in->dest)) { if (stop) *stop = in; return 0; }
            grew = 1;
        }
    }
    for (int j = 0; j < f->ncode; j++) {
        const tc_ir_instr *in = &f->code[j];
        if (j == i || !q_uses(in, &h)) continue;
        if (stop) *stop = in;
        switch (in->op) {
        case TC_IROP_MOV: break;
        case TC_IROP_PROC_AWAIT: case TC_IROP_PROC_GET_ERR: case TC_IROP_PROC_PID:
            if (!q_has(&h, in->a) || q_has(&h, in->b) || q_has(&h, in->c) || in->nvals) return 0;
            break;
        default: return 0;                               /* the handle goes somewhere else */
        }
    }
    if (stop) *stop = NULL;
    return 1;
}

/* The result of this child needs no walk, neither at the child's end nor at the await.
 *
 * The child changes nothing that existed before it and starts no process, and its summary says that
 * what it returns reaches only objects it made itself and objects reachable from its arguments:
 * nothing from a global, a message or a function value's captures. The handle is used by nothing
 * but awaits (and reads of the error and the pid) in this function, so the process that started the
 * child is the only one that ever sees the result. All of it is then its own, or something it could
 * already reach when it gave it. */
static int q_result_plain(q_ctx *ctx, const tc_ir_func *f, int i) {
    const tc_ir_program *prog = ctx->prog;
    const tc_ir_instr *sp = &f->code[i];
    if (sp->dest == TC_VREG_NONE) return 0;
    int tg[Q3_MAX], nt = q_spawn_fns(ctx, f, sp, tg);
    if (nt <= 0) return 0;
    for (int t = 0; t < nt; t++) {                     /* the bit is one for the site: every target must pass */
        const q2_sum *sm = q2_summary(ctx, tg[t]);
        if (getenv("TYPEC_QUIET_WHY")) fprintf(stderr, "PLAIN fn=%.*s at=%d target=%.*s sm=%d w=%x spawns=%d ret_ext=%d\n", f->namelen, f->name, i, prog->funcs[tg[t]]->namelen, prog->funcs[tg[t]]->name, sm != NULL, sm ? sm->w : 0, sm ? sm->spawns : 0, sm ? sm->ret_ext : 0);
        if (!sm || sm->w || sm->spawns || sm->ret_ext) return 0;
    }
    if (!q_handle_stays(f, i, NULL)) return 0;
    return 1;
}

static _Atomic int q_stat_sites, q_stat_ptr, q_stat_fused, q_stat_quiet, q_stat_det, q_stat_plain, q_stat_on = -1;
static void q_stats_print(void) {
    fprintf(stderr, "QUIET-STATS sites=%d giving_objects=%d one_step=%d proven=%d of_them_no_await=%d plain_results=%d\n", (int)q_stat_sites, (int)q_stat_ptr, (int)q_stat_fused, (int)q_stat_quiet, (int)q_stat_det, (int)q_stat_plain);
}
static void q_explain(q_ctx *ctx, const tc_ir_instr *sp, int child,
                      const tc_ir_func *immediate, const tc_ir_instr *obstacle) {
    tc_spawn_site *site = sp->spawn_site;
    if (!site || !site->file) return;
    const tc_ir_func *where = ctx->owner;
    const tc_ir_instr *in = ctx->direct_stop;
    const char *why = NULL, *fix = NULL;
    const char *local = "keep the handle in a local and await it in the spawning function";
    const char *wait = "move the change after the blocking await";
    const char *target = "";
    int len = 0;
    if (child) {
        fix = "spawn a named function with a known body";
        if (ctx->spawn_bad < 0) {
            in = sp;
            why = "the compiler cannot determine all possible functions this spawn can start";
            if (strstr(ctx->spawn_why, "too many")) why = "the function value has too many possible targets to check";
            else if (strstr(ctx->spawn_why, "no function fits")) why = "no known function matches this function value";
        } else {
            where = ctx->prog->funcs[ctx->spawn_bad];
            target = where->name;
            len = where->namelen;
            in = NULL;
            if (immediate) {
                where = immediate;
                in = obstacle;
                fix = NULL;
                if (in->op == TC_IROP_CALL) why = "the immediate await cannot rule out a nested spawn at this call depth";
                if (in->op == TC_IROP_CALL_INDIRECT || in->op == TC_IROP_CALL_CLOSURE || in->op == TC_IROP_CALL_METHOD) {
                    why = "the immediate await cannot rule out a nested spawn through this indirect call";
                    fix = "call a known function directly";
                }
            } else if (where->is_coroutine) why = "a possible target is a coroutine";
            else if (where->nparams != sp->nvals) why = "a possible target has a different number of arguments";
            else {
                fix = NULL;
                for (int d = 0; d < Q_DEPTH; d++) {
                    int stop = where->summary_stop ? where->summary_stop : where->leaf_stop;
                    if (!stop) break;
                    in = &where->code[stop - 1];
                    if (in->op != TC_IROP_CALL) break;
                    int next = resolve_func(ctx->prog, in->name, in->namelen);
                    if (d + 1 == Q_DEPTH || next < 0 || !ctx->prog->funcs[next]->leaf_stop) break;
                    where = ctx->prog->funcs[next];
                }
                if (!in) why = "the child exceeds the size or call depth the compiler can check";
            }
        }
    } else if (sp->dest == TC_VREG_NONE) {
        why = "the spawn has no process handle to follow";
        fix = local;
    } else if (ctx->handle_stop && !(in && in < ctx->handle_stop && ctx->handle_stop->op == TC_IROP_CALL)) {
        in = ctx->handle_stop;
        fix = local;
        switch (in->op) {
        case TC_IROP_GLOBAL_SET: why = "the handle is stored in a global"; break;
        case TC_IROP_PROC_KILL: why = "the handle is used to kill the child"; fix = NULL; break;
        case TC_IROP_PROC_NOTIFY: fix = NULL; why = "notify uses the handle outside the supported await pattern"; break;
        case TC_IROP_RET: why = "the function returns the process handle"; break;
        case TC_IROP_SPAWN: case TC_IROP_CHAN_SEND: why = "the handle can pass to another process"; break;
        case TC_IROP_CALL: case TC_IROP_CALL_METHOD: case TC_IROP_CALL_INDIRECT: case TC_IROP_CALL_CLOSURE:
            why = "the handle goes to a call that may not await it immediately"; break;
        case TC_IROP_FUNC_REF: why = "a function value captures the process handle"; break;
        case TC_IROP_MOV: why = "the handle has too many aliases to follow"; break;
        case TC_IROP_ARRAY_SET: case TC_IROP_ARRAY_PUSH: case TC_IROP_ARRAY_ALLOC:
            why = "the handle is stored in an array outside a recognised wait loop"; break;
        case TC_IROP_STRUCT_SET: case TC_IROP_CLASS_SET: case TC_IROP_STRUCT_ALLOC: case TC_IROP_CLASS_ALLOC:
            why = "the handle is stored in an object"; break;
        default: why = "the proof cannot follow this use of the process handle"; break;
        }
    } else if (!in || in->op == TC_IROP_RET || in->op == TC_IROP_EXIT || in->op == TC_IROP_TAILREC) {
        fix = "await the child before returning";
        if (ctx->outside) {
            why = "there is no guaranteed await and the shared data may come from the caller or another outside source";
            fix = "await before returning or build the shared data locally";
        } else if (ctx->later_write) {
            in = ctx->later_write;
            why = "a later write may reach the child's data without a guaranteed await";
            fix = wait;
        } else if (ctx->returned) why = "the function may return shared data without awaiting the child";
        else if (where->is_arena_body || where->is_coroutine) why = "the proof needs a blocking await inside a message builder or coroutine";
        else why = "the compiler cannot establish a blocking await or an independent lifetime for the shared data";
    }
    if (!why && in) {
        switch (in->op) {
        case TC_IROP_ASK_TOKEN: case TC_IROP_ASK_REPLY: case TC_IROP_ASK_WAIT:
        case TC_IROP_SHARED_SPAWN: why = "the proof does not cover communication with a shared spawn owner"; break;
        case TC_IROP_SPAWN:
            why = child ? "the child starts another process" : "another spawn before the await may change shared data";
            fix = child ? "have the parent start both processes" : "await the first child before starting the next one"; break;
        case TC_IROP_CALL_INDIRECT: case TC_IROP_CALL_CLOSURE: case TC_IROP_CALL_METHOD:
            why = "a call through a function value or interface may change shared data";
            fix = "call a known read-only function directly"; break;
        case TC_IROP_FFI_CALL:
            why = "a foreign call with a mut parameter may change shared data";
            fix = child ? "pass a private copy to the foreign call" : wait; break;
        case TC_IROP_CALL:
            why = "the compiler cannot rule out a change to shared data through this call";
            fix = child ? "use a helper that only reads the shared data" : wait; break;
        case TC_IROP_ARRAY_PUSH: case TC_IROP_ARRAY_POP: case TC_IROP_ARRAY_RESIZE: case TC_IROP_ARRAY_RESIZE_V:
        case TC_IROP_ARRAY_INSERT: case TC_IROP_ARRAY_REMOVE: case TC_IROP_ARRAY_COPYFROM:
        case TC_IROP_ARRAY_SET: case TC_IROP_STRUCT_SET: case TC_IROP_CLASS_SET: case TC_IROP_GLOBAL_SET:
            why = child ? "the compiler cannot prove that the child writes only to data it created" : "a write may change shared data before the await";
            fix = child ? "make the change on a private copy" : wait; break;
        case TC_IROP_ARRAY_SLICE: case TC_IROP_ARRAY_CONCAT: case TC_IROP_ARRAY_CONTAINS: case TC_IROP_ARRAY_INDEX_OF:
            why = "the compiler cannot track shared references through this array operation"; break;
        case TC_IROP_PROC_AWAIT: why = "a branch may skip the blocking await"; fix = "await on every path before branching"; break;
        case TC_IROP_MOV: why = "the compiler loses track of an alias after a branch"; fix = local; break;
        case TC_IROP_JMP: case TC_IROP_BR: case TC_IROP_FOR_LOOP: case TC_IROP_FOR_PREP: case TC_IROP_ISTC: case TC_IROP_ISFC:
            why = "the compiler cannot follow the loop to a guaranteed await";
            fix = "await within each iteration or use process.awaitAll on a local handle array"; break;
        case TC_IROP_ARENA_BEGIN: case TC_IROP_ARENA_END: why = "the proof does not cover building a channel message"; break;
        case TC_IROP_SELECT_BEGIN: case TC_IROP_SELECT_ADD_SEND: case TC_IROP_SELECT_ADD_RECV: case TC_IROP_SELECT_WAIT:
            why = "the proof does not cover select"; break;
        case TC_IROP_IS_CLASS: case TC_IROP_HAS_METHOD: why = "the proof does not cover this type test"; break;
        case TC_IROP_PROC_KILL: why = "the proof does not cover a process kill"; break;
        case TC_IROP_PROC_NOTIFY: why = "the proof does not cover notify"; break;
        case TC_IROP_CORO_ALLOC: case TC_IROP_CORO_RESUME: case TC_IROP_CORO_STATE: case TC_IROP_YIELD:
            why = "the proof does not cover this coroutine operation"; break;
        case TC_IROP_CLOSE_ON_DROP: why = "the proof cannot follow the deferred channel close"; break;
        default: why = "the compiler cannot establish that this operation leaves shared data unchanged"; break;
        }
    }
    if (!why) return;
    if (!child && in && in->op == TC_IROP_FFI_CALL) { target = in->ffi_method; len = in->ffi_methodlen; }
    else if (!child && in && in->op == TC_IROP_CALL) { target = in->name; len = in->namelen; }
    if (!len) { target = where->name; len = where->namelen; }
    const char *path = in && in->file ? in->file : (where->file ? where->file : site->file);
    const tc_ir_func *worker = child && ctx->spawn_bad >= 0 ? ctx->prog->funcs[ctx->spawn_bad] : NULL;
    const char *origin = worker && worker != where && worker->file && strcmp(worker->file, path) ? worker->file : "";
    unsigned line = in && in->line ? in->line : where->line;
    int helper = worker && worker != where ? where->namelen : 0;
    size_t cap = strlen(path) + strlen(origin) + (size_t)len + (size_t)helper + 512;
    char *text = tc_arena_alloc(ctx->prog->arena, cap);
    snprintf(text, cap, "this spawn takes the run-time sharing path\n  because: %s (%s`%.*s`%s%s%s%.*s%s, %s, line %u)%s%s",
             why, child && sp->a != TC_VREG_NONE && ctx->spawn_bad >= 0 ? "possible target " : "",
             len, target, *origin ? " from " : "", origin,
             helper ? " via `" : "", helper, helper ? where->name : "", helper ? "`" : "",
             path, line ? line : site->line, fix ? "\n  to avoid: " : "", fix ? fix : "");
    if (!site->note) {
        site->next = *ctx->prog->spawn_notes;
        *ctx->prog->spawn_notes = site;
    }
    site->note = text;
}

static const tc_ir_instr *q_inplace_stop(const tc_ir_program *prog, int fi, int depth,
                                         unsigned char *seen, const tc_ir_func **owner) {
    if (seen[fi]) return NULL;
    seen[fi] = 1;
    const tc_ir_func *f = prog->funcs[fi];
    for (int i = 0; i < f->ncode; i++) {
        const tc_ir_instr *in = &f->code[i];
        switch (in->op) {
        case TC_IROP_CALL: {
            int target = resolve_func(prog, in->name, in->namelen);
            if (target < 0 || depth == 15) break;
            const tc_ir_instr *stop = q_inplace_stop(prog, target, depth + 1, seen, owner);
            if (stop) return stop;
            continue;
        }
        case TC_IROP_SPAWN: case TC_IROP_SHARED_SPAWN:
        case TC_IROP_CALL_INDIRECT: case TC_IROP_CALL_CLOSURE: case TC_IROP_CALL_METHOD:
        case TC_IROP_CORO_ALLOC: case TC_IROP_CORO_RESUME: break;
        default: continue;
        }
        *owner = f;
        return in;
    }
    return NULL;
}

static void q_explain_inplace(q_ctx *ctx, const tc_ir_instr *sp) {
    int count = ctx->prog->nfuncs;
    int *targets = calloc((size_t)count, sizeof(int) + 1);
    if (!targets) return;
    unsigned char *seen = (unsigned char *)(targets + count);
    int n = q_spawn_targets(ctx, ctx->owner, sp, targets, count);
    for (int t = 0; t < n; t++) {
        const tc_ir_func *where = NULL;
        const tc_ir_instr *in = q_inplace_stop(ctx->prog, targets[t], 0, seen, &where);
        if (!in) continue;
        ctx->spawn_bad = targets[t];
        q_explain(ctx, sp, 1, where, in);
        break;
    }
    free(targets);
}

static void quiet_build(const tc_ir_program *prog, const tc_ir_func *f, tc_isel_row *rows) {
    q_ctx state, *ctx = NULL;
    if (q_stat_on < 0) { int on = getenv("TYPEC_QUIET_STATS") != NULL; int was = -1; if (atomic_compare_exchange_strong(&q_stat_on, &was, on) && on) atexit(q_stats_print); }
    for (int i = 0; i < f->ncode; i++) {
        const tc_ir_instr *sp = &f->code[i];
        if (sp->op != TC_IROP_SPAWN) continue;
        int gives = sp->a != TC_VREG_NONE;                 /* a function value: its captures */
        for (int k = 0; k < sp->nvals && !gives; k++) gives = sp->arg_chan && sp->arg_chan[k] == 2;
        if (q_stat_on > 0) { q_stat_sites++; q_stat_ptr += gives; }
        if (prog && prog->no_spawn_proofs) {
            if (q_stat_on > 0 && gives && rows[i].fuse) q_stat_fused++;
            continue;
        }
        if (!ctx) {
            ctx = &state;
            *ctx = (q_ctx){ .prog = prog, .owner = f, .in_f = f, .self = -1, .spawn_bad = -1, .spawn_why = "" };
            ctx->census = -1;
        }
        if (q_result_plain(ctx, f, i)) {                  /* carried by PROC_START, or by the GET_RET after a PROC_RUN_AWAIT */
            if (rows[i].fuse == 1) rows[i + 1].plain = 1; else rows[i].plain = 1;
            if (q_stat_on > 0) q_stat_plain++;
        }
        int explain = gives && prog && prog->spawn_notes && sp->spawn_site;
        if (rows[i].fuse) {
            if (q_stat_on > 0 && gives) q_stat_fused++;
            if (explain) q_explain_inplace(ctx, sp);
            continue;
        }
        if (ctx->census < 0) ctx->census = getenv("TYPEC_QUIET_CENSUS") != NULL;
        if (ctx->census > 0 && gives) {
            char child[256], parent[600];
            ctx->note[0] = 0;
            int ctg[Q3_MAX];
            if (q_spawn_fns(ctx, f, sp, ctg) <= 0) {
                int nd = 0; const tc_ir_instr *d0 = NULL;
                for (int k = 0; k < f->ncode; k++) if (q_defines(&f->code[k], sp->a)) { nd++; d0 = &f->code[k]; }
                snprintf(child, sizeof child, "fnvalue:ndef=%d,defop=%d,predef=%d", nd, d0 ? (int)d0->op : -1, (int)sp->a < tc_ir_func_npredef(f));
            } else if (q_child_leaf(ctx, f, sp)) snprintf(child, sizeof child, "ok");
            else { char leaf[256]; snprintf(leaf, sizeof leaf, "%s", ctx->note); ctx->note[0] = 0; int q = q_child_quiet(ctx, sp, NULL, 0); snprintf(child, sizeof child, "%s:%s", q ? "starts-process" : "not-quiet", q ? leaf : ctx->note); }
            if (sp->dest == TC_VREG_NONE) snprintf(parent, sizeof parent, "no-handle");
            else {
                ctx->note[0] = 0;
                if (quiet_direct(ctx, f, i)) snprintf(parent, sizeof parent, "ok-direct");
                else {
                    char dn[256]; snprintf(dn, sizeof dn, "%s", ctx->note); ctx->note[0] = 0;
                    if (quiet_pool(ctx, f, i)) snprintf(parent, sizeof parent, "ok-pool");
                    else { ctx->note[0] = 0; if (quiet_detached(ctx, f, i)) snprintf(parent, sizeof parent, "ok-detached"); else snprintf(parent, sizeof parent, "%s|%s", dn, ctx->note); }
                }
            }
            fprintf(stderr, "SITE fn=%.*s at=%d child={%s} parent={%s}\n", f->namelen, f->name, i, child, parent);
            ctx->note[0] = 0;
        }
        ctx->direct_stop = NULL;
        if (sp->dest == TC_VREG_NONE) {
            if (explain) q_explain(ctx, sp, 0, NULL, NULL);
            continue;
        }
        if (!q_child_leaf(ctx, f, sp)) {
            if (explain) q_explain(ctx, sp, 1, NULL, NULL);
            if (sp->a != TC_VREG_NONE && getenv("TYPEC_QUIET_WHY"))    /* a spawn of a value: say what stopped it */
                fprintf(stderr, "QUIET-VALUE fn=%.*s spawn@%d why=%s%s%.*s\n", f->namelen, f->name, i, ctx->spawn_why[0] ? ctx->spawn_why : "not understood",
                        ctx->spawn_bad >= 0 ? " target=" : "", ctx->spawn_bad >= 0 ? prog->funcs[ctx->spawn_bad]->namelen : 0, ctx->spawn_bad >= 0 ? prog->funcs[ctx->spawn_bad]->name : "");
            continue;
        }
        if (quiet_direct(ctx, f, i) || quiet_pool(ctx, f, i)) { rows[i].fuse = 2; if (q_stat_on > 0 && gives) q_stat_quiet++; }
        else if (quiet_detached(ctx, f, i)) { rows[i].fuse = 2; if (q_stat_on > 0 && gives) { q_stat_quiet++; q_stat_det++; } }
        else if (explain) q_explain(ctx, sp, 0, NULL, NULL);
    }
    if (ctx) q2_free(&ctx->groups);
}

static int op_words(const tc_ir_func *f, const uint8_t *phys, const tc_isel_row *rows, int i) {
    const tc_ir_instr *in = &f->code[i];
    if (rows && rows[i].kind == ISEL_DELETED) return 0;   /* TC_OPT_ISEL: folded into the next instruction's word */
    switch (in->op) {
        case TC_IROP_LABEL: return 0;
        case TC_IROP_MOV:                       /* self-move after allocation = no-op (null bit included:
                                                 * same register ⇒ same BNT bit) — elided in BOTH passes */
            if (phys && in->dest != TC_VREG_NONE && in->a != TC_VREG_NONE &&
                phys[in->dest] == phys[in->a]) return 0;
            return 1;
        case TC_IROP_JMP:   return 1;
        case TC_IROP_ISTC: case TC_IROP_ISFC: return 3;   /* test-and-copy + JMP rhs + JMP end */
        case TC_IROP_BR:    return br_fallthrough(f, i) ? 2 : 3;   /* one JMP elided when a target falls through */
        case TC_IROP_CALL: {   /* args (+CLR_NULL per non-null nullable arg) + FS_CALL + tuple result MOVs */
            int extra = 0; if (in->arg_nb) for (int k = 0; k < in->nvals; k++) if (in->arg_nb[k] == 2) extra++;
            { int dx = 0; if (in->dest_nb && in->ndests > 1) for (int k = 0; k < in->ndests; k++) if (in->dest_nb[k] == 2) dx++;
              return in->nvals + extra + 1 + (in->ndests > 1 ? in->ndests + dx : 0); }
        }
        case TC_IROP_CALL_METHOD: {   /* CLASS_GET_METHOD_I + arg MOVs (+CLR_NULL per nb==2) + FS_CALL_R (+ tuple copy-out) */
            int extra = 0; if (in->arg_nb) for (int k = 0; k < in->nvals; k++) if (in->arg_nb[k] == 2) extra++;
            { int dx = 0; if (in->dest_nb && in->ndests > 1) for (int k = 0; k < in->ndests; k++) if (in->dest_nb[k] == 2) dx++;
              return in->nvals + extra + 2 + (in->ndests > 1 ? in->ndests + dx : 0); }
        }
        case TC_IROP_FUNC_REF: return (rows && rows[i].fuse == 2) ? 0 : 1 + in->nvals;   /* CLOSURE_ALLOC + PUSH_ENV per capture; fused into MB_POST: none */
        case TC_IROP_CALL_INDIRECT: {  /* arg MOVs + FS_CALL_CL (+ tuple copy-out, as CALL does) */
            int dx = 0; if (in->dest_nb && in->ndests > 1) for (int k = 0; k < in->ndests; k++) if (in->dest_nb[k] == 2) dx++;
            int ax = 0; if (in->arg_nb) for (int k = 0; k < in->nvals; k++) if (in->arg_nb[k] == 2) ax++;
            return in->nvals + ax + 1 + (in->ndests > 1 ? in->ndests + dx : 0);
        }
        case TC_IROP_FFI_CALL: return in->nvals + 1 + in->ndests;   /* arg MOVs + FFI_CALL_D + result MOV(s) */
        case TC_IROP_CORO_ALLOC: return in->a != TC_VREG_NONE ? 1 : 2 + in->nvals;   /* (CLOSURE_ALLOC + PUSH_ENV per capture +) CORO_ALLOC_FROM */
        case TC_IROP_YIELD: if (in->nvals > 1) { int extra = 0;   /* tuple yield: MOV per value (+CLR_NULL) + CORO_YIELD */
                                if (in->arg_nb) for (int k = 0; k < in->nvals; k++) if (in->arg_nb[k] == 2) extra++;
                                return in->nvals + extra + 1 + in->ndests; }
                            return 1 + in->ndests + (in->a != TC_VREG_NONE ? 1 : 0) + (((in->nb & 3) == 1) ? 1 : 0);   /* (MOV)(+CLR_NULL) + CORO_YIELD */
        case TC_IROP_CORO_RESUME: return in->nvals + 1 + (in->ndests > 1 ? in->ndests : 1);   /* SET_ARG(_NB) per arg + CORO_CALL + GET_RET(_NB) per result */
        case TC_IROP_IS_CLASS: case TC_IROP_HAS_METHOD: return 5; /* skip-if test + bool materialize */
        case TC_IROP_SPAWN:   /* PROC_SPAWN + args [+LINK_CHILD] + PROC_START; fused, the next instruction's PROC_RUN_AWAIT replaces PROC_START */
            return (rows && rows[i].fuse == 1 ? 1 : 2) + in->nvals + (in->imm ? 1 : 0);
        case TC_IROP_TAILREC: {                            /* arg MOVs (+CLR_NULL for nb==2) + TAILREC */
            int extra = 0; if (in->arg_nb) for (int k = 0; k < in->nvals; k++) if (in->arg_nb[k] == 2) extra++;
            return in->nvals + extra + 1;
        }
        case TC_IROP_PROC_AWAIT: return 2;                /* PROC_AWAIT + PROC_GET_RET */
        case TC_IROP_PROC_GET_ERR: return 1;
        case TC_IROP_PROC_KILL: return 1;
        case TC_IROP_EXIT: return 1;                        /* EXIT A */
        case TC_IROP_FOR_PREP: return for_triple(in, phys) ? 1 : 2;   /* FORI | LT + JMP end */
        case TC_IROP_FOR_LOOP: return for_triple(in, phys) ? 1 : 3;   /* FORL | ADD + GE + JMP body */
        case TC_IROP_PROC_SELF: case TC_IROP_PROC_YIELD: case TC_IROP_CLOSE_ON_DROP:
        case TC_IROP_PROC_NOTIFY:
        case TC_IROP_ASK_TOKEN: return (rows && rows[i].fuse == 3) ? 0 : 1;   /* fused into ASK: ASK mints it */
        case TC_IROP_ARENA_BEGIN: case TC_IROP_ARENA_END:
        case TC_IROP_ASK_REPLY: case TC_IROP_ASK_WAIT:
            return 1;
        case TC_IROP_SHARED_SPAWN: return 2;             /* SHARED_SPAWN + its flags word */
        case TC_IROP_CHAN_SEND:   /* +CHAN_CH_PREFIX for an object payload; MB_POST: op + const index + capture words */
            if (rows && rows[i].fuse >= 2) return 2 + (f->code[i - 1].nvals + 3) / 4;   /* MB_POST or ASK */
            return 1 + (((in->imm >> 1) & 7) ? 1 : 0);
        case TC_IROP_CHAN_NEW: case TC_IROP_CHAN_RECV: case TC_IROP_CHAN_CLOSE: return 1;
        case TC_IROP_SELECT_ADD_SEND: return 1 + ((in->imm & 3) != 0);   /* +CHAN_CH_PREFIX for a nullable-basic or a copied payload */
        case TC_IROP_SELECT_BEGIN: case TC_IROP_SELECT_ADD_RECV: case TC_IROP_SELECT_WAIT: return 1;
        case TC_IROP_RET: {   /* +CLR_NULL for non-null nullable return; tuple values may add their own */
            if (in->nvals > 1) { int extra = 0;
                if (in->arg_nb) for (int k = 0; k < in->nvals; k++) if (in->arg_nb[k] == 2) extra++;
                return in->nvals + extra + 1; }
            return 1 + ((in->nb & 3) == 1 ? 1 : 0);
        }
        case TC_IROP_NEG: case TC_IROP_NOT: case TC_IROP_CAST: case TC_IROP_GLOBAL_GET: case TC_IROP_GLOBAL_SET: return 1;
        case TC_IROP_ARRAY_SLICE: return 3;               /* MOV start + MOV end + ARRAY_SLICE */
        case TC_IROP_ARRAY_ALLOC: case TC_IROP_ARRAY_GET: case TC_IROP_ARRAY_SET: case TC_IROP_ARRAY_LENGTH:
        case TC_IROP_ARRAY_PUSH: case TC_IROP_ARRAY_POP:
        case TC_IROP_ARRAY_RESIZE_V: case TC_IROP_PROC_PID:
        case TC_IROP_ARRAY_RESIZE: case TC_IROP_ARRAY_INSERT: case TC_IROP_ARRAY_REMOVE:
        case TC_IROP_ARRAY_CONCAT: case TC_IROP_ARRAY_COPYFROM:
        case TC_IROP_ARRAY_INDEX_OF: case TC_IROP_ARRAY_CONTAINS:
        case TC_IROP_CORO_STATE:
        case TC_IROP_THROW:
        case TC_IROP_STRUCT_ALLOC: case TC_IROP_STRUCT_GET: case TC_IROP_STRUCT_SET:
        case TC_IROP_CLASS_ALLOC: case TC_IROP_CLASS_GET: case TC_IROP_CLASS_SET:
            return 1;
        case TC_IROP_STR_OP:      return (((int)in->imm >> 6) & 0x3) ? 2 : 1;   /* binary: MOV + STR_OP */
        case TC_IROP_CONST_INT:   /* small → MOV_RI; wide → MOV_RK_64 (both one word) */
        case TC_IROP_CONST_FLOAT: /* IEEE bits via MOV_RK_32/64 (one word) */
        case TC_IROP_STR_FROM_BYTES:
        case TC_IROP_STR_CONST:   /* STR_ALLOC (one word) */
        case TC_IROP_STR_CAT:     /* STR_CAT_*_R (one word) */
        case TC_IROP_CONST_BOOL:
        case TC_IROP_CONST_NULL: case TC_IROP_CLEAR_NULL: case TC_IROP_IS_NULL: case TC_IROP_PTR_EQ:
        case TC_IROP_ADD: case TC_IROP_SUB: case TC_IROP_MUL: case TC_IROP_DIV:
        case TC_IROP_MOD: case TC_IROP_SHL: case TC_IROP_SHR:
        case TC_IROP_BAND: case TC_IROP_BOR: case TC_IROP_BXOR:
            return 1;
        default:
            if (is_cmp(in->op)) return folded_cmp(f, i) ? 0 : 5;   /* folded into a br, or materialize bool in 5 words */
            return 0;                                /* method calls / aggregates not yet emitted: later slices */
    }
}

/* Pointer-ness of a vreg, for closure-env pushes (PUSH_ENV vs PUSH_ENV_PTR — the ptr
 * variant sets the closure's ptr flag + GC write barrier, so getting this wrong corrupts
 * the heap). Params and upvalues carry declared types in f->params[0..nparams+nupvals);
 * any other vreg takes the type stamped on the instruction that defines it. */
static int vreg_is_ptr(const tc_ir_func *f, tc_vreg v) {
    if (v == TC_VREG_NONE) return 0;
    if ((int)v < f->nparams + f->nupvals) return f->params[v].type.tag == TC_IRT_PTR;
    for (int i = 0; i < f->ncode; i++) {
        const tc_ir_instr *in = &f->code[i];
        if (in->dest == v) return tc_ir_dest_type(in).tag == TC_IRT_PTR;
        for (int k = 0; k < in->ndests; k++) if (in->dests[k] == v)
            return (in->desttypes ? in->desttypes[k] : in->type).tag == TC_IRT_PTR;
    }
    return 0;
}

/* A `when` expression: the fused post at i, i + 1 whose last capture is an ASK_TOKEN's token,
 * followed by the ASK_WAIT on that token and the post's status. The post becomes ASK, which
 * mints the token and runs the ASK_WAIT inline; the ASK_TOKEN emits nothing (fuse = 3 on the
 * ASK_TOKEN and the send). The token feeds nothing else, so nothing reads it before ASK. */
static void ask_fuse(const tc_ir_func *f, tc_isel_row *rows, int i) {
    const tc_ir_instr *fr = &f->code[i], *sd = &f->code[i + 1];
    if (fr->nvals < 1 || i + 2 >= f->ncode) return;
    tc_vreg tok = fr->vals[fr->nvals - 1];
    const tc_ir_instr *wt = &f->code[i + 2];
    if (wt->op != TC_IROP_ASK_WAIT || wt->a != tok || wt->b != sd->dest || sd->dest == TC_VREG_NONE) return;
    int def = -1, uses = 0;
    for (int j = 0; j < f->ncode; j++) {
        const tc_ir_instr *u = &f->code[j];
        if (u->op == TC_IROP_ASK_TOKEN && u->dest == tok) { if (def >= 0) return; def = j; }
        else if (u->dest == tok) return;
        for (int k = 0; k < u->ndests; k++) if (u->dests[k] == tok) return;
        if (u->a == tok || u->b == tok || u->c == tok) uses++;
        for (int k = 0; k < u->nvals; k++) if (u->vals[k] == tok) uses++;
    }
    if (def < 0 || def > i || uses != 2 || rows[def].fuse || rows[def].kind != ISEL_NONE) return;
    rows[def].fuse = 3;
    rows[i + 1].fuse = 3;
}

/* TC_OPT_MBPOST: a `when` body built as an image (FUNC_REF imm 1, all captures scalars) and sent
 * by the very next instruction, a CHAN_SEND under the closure prefix, is one MB_POST: the VM
 * copies the captures from their registers straight into a mailbox slot. The two are adjacent,
 * so the capture registers still hold their values at the send. The image register is then
 * never written, so the GC map drops it (dead_vreg). fuse = 2 on both rows. */
static void mbpost_build(const tc_ir_func *f, tc_isel_row *rows) {
    if (!tc_opt_enabled(TC_OPT_MBPOST)) return;
    for (int i = 0; i + 1 < f->ncode; i++) {
        const tc_ir_instr *fr = &f->code[i], *sd = &f->code[i + 1];
        if (fr->op != TC_IROP_FUNC_REF || fr->imm != 1 || fr->dest == TC_VREG_NONE) continue;
        if (sd->op != TC_IROP_CHAN_SEND || (sd->imm & 1) || ((sd->imm >> 1) & 7) != 4 || sd->b != fr->dest) continue;
        if (rows[i].kind != ISEL_NONE || rows[i + 1].kind != ISEL_NONE || rows[i].fuse || rows[i + 1].fuse) continue;
        if (fr->nvals > 255) continue;
        int scalars = 1;
        for (int ci = 0; ci < fr->nvals; ci++) if (vreg_is_ptr(f, fr->vals[ci])) { scalars = 0; break; }
        if (!scalars) continue;
        int other_use = 0;                               /* the image must feed this send only */
        for (int j = 0; j < f->ncode && !other_use; j++) {
            if (j == i + 1) continue;
            const tc_ir_instr *u = &f->code[j];
            if (u->a == fr->dest || u->b == fr->dest || u->c == fr->dest) other_use = 1;
            for (int k = 0; k < u->nvals && !other_use; k++) if (u->vals[k] == fr->dest) other_use = 1;
        }
        if (other_use) continue;
        rows[i].fuse = 2;
        rows[i + 1].fuse = 2;
        ask_fuse(f, rows, i);
        i++;
    }
}

/* Jump islands. A JMP / FORI / FORL displacement is a signed 16-bit field. When a function's
 * branch reaches farther, islands are inserted at IR instruction boundaries (no skip-test
 * crosses one), about every ISLAND_STRIDE words: a JMP over the island, then one JMP per far
 * label, each jumping to the next island toward its label, the last one to the label. A far
 * branch jumps to the first island on its way. A word at an island site moves past the
 * island, so labels and safepoints keep their instruction. Functions whose branches all fit
 * are left as they are. */
enum { ISLAND_STRIDE = 8192, ISLAND_MAX = 8192 };

static int jfits(int j) { return j >= -32768 && j <= 32767; }

static int island_pos(int w, const int *site, const int *pre, int ns) {   /* old word -> new word */
    int lo = 0, hi = ns;                                                   /* sites at or before w */
    while (lo < hi) { int m = (lo + hi) / 2; if (site[m] <= w) lo = m + 1; else hi = m; }
    return w + pre[lo];
}

static int far_jumps(const tc_ir_func *f, uint32_t *out, int outcap, int *n_io, const int *ir_word,
                     const int *label_word, const int *fx_at, const int *fx_lbl, int nfx,
                     int *safept_word, int *safept_word2) {
    int n = *n_io, too_far = 0;
    for (int k = 0; k < nfx && !too_far; k++) too_far = !jfits(label_word[fx_lbl[k]] - (fx_at[k] + 1));
    if (!too_far) return 0;
    int nl = f->nlabels, ns = 0, rc = -1, total = 0;
    int *site = (int *)malloc(sizeof(int) * (size_t)(n / ISLAND_STRIDE + 2));
    int *lo = (int *)malloc(sizeof(int) * (size_t)nl), *hi = (int *)malloc(sizeof(int) * (size_t)nl);
    int *off = (int *)malloc(sizeof(int) * (size_t)nl);
    int *cnt = NULL, *pre = NULL, *slot = NULL; uint32_t *old = NULL;
    if (!site || !lo || !hi || !off) goto done;
    for (int i = 0, next = ISLAND_STRIDE; i < f->ncode; i++)
        if (ir_word[i] >= next && ir_word[i] < n) { site[ns++] = ir_word[i]; next = ir_word[i] + ISLAND_STRIDE; }
    for (int l = 0; l < nl; l++) { lo[l] = ns; hi[l] = -1; }
    for (int k = 0; k < nfx; k++) {                  /* the islands each far branch crosses */
        int s = fx_at[k], l = fx_lbl[k], t = label_word[l];
        if (t - (s + 1) <= ISLAND_STRIDE && t - (s + 1) >= -ISLAND_STRIDE) continue;
        for (int j = 0; j < ns; j++)
            if (t > s ? (site[j] > s && site[j] <= t) : (site[j] > t && site[j] <= s)) {
                if (j < lo[l]) lo[l] = j;
                if (j > hi[l]) hi[l] = j;
            }
    }
    cnt = (int *)calloc((size_t)ns + 1, sizeof(int));
    pre = (int *)calloc((size_t)ns + 1, sizeof(int));
    for (int l = 0; l < nl; l++) if (lo[l] <= hi[l]) total += hi[l] - lo[l] + 1;
    slot = (int *)malloc(sizeof(int) * (size_t)(total + 1));
    old = (uint32_t *)malloc(sizeof(uint32_t) * (size_t)(n + 1));
    if (!cnt || !pre || !slot || !old) goto done;
    for (int l = 0, at = 0; l < nl; l++) {
        off[l] = at;
        if (lo[l] <= hi[l]) for (int j = lo[l]; j <= hi[l]; j++) slot[at++] = cnt[j]++;
    }
    for (int j = 0; j < ns; j++) {
        if (cnt[j] + 1 > ISLAND_MAX) goto too_large;
        pre[j + 1] = pre[j] + (cnt[j] ? cnt[j] + 1 : 0);
    }
    if (n + pre[ns] > outcap) { rc = -2 - (n + pre[ns]); goto done; }
    memcpy(old, out, sizeof(uint32_t) * (size_t)n);
    #define NEWPOS(w) island_pos((w), site, pre, ns)
    #define ISLAND(j) (site[j] + pre[j])                          /* new word of island j's guard JMP */
    #define SETJ(at, target) do { int jj_ = (target) - ((at) + 1); if (!jfits(jj_)) goto too_large; \
            out[at] = (out[at] & 0xFFFFu) | (((uint32_t)(jj_ + TV_BCBIAS_J) & 0xFFFFu) << 16); } while (0)
    for (int w = 0, j = 0, d = 0; w < n; w++) {
        if (j < ns && site[j] == w) {
            if (cnt[j]) { out[d] = tv_make_aj(TV_JMP, 0, cnt[j]); d += cnt[j] + 1; }
            j++;
        }
        out[d++] = old[w];
    }
    for (int l = 0; l < nl; l++) {                    /* island slots: on to the next island, or the label */
        if (lo[l] > hi[l]) continue;
        int t = label_word[l];
        for (int j = lo[l]; j <= hi[l]; j++) {
            int at = ISLAND(j) + 1 + slot[off[l] + j - lo[l]];
            out[at] = tv_make_aj(TV_JMP, 0, 0);
            int nx = site[j] <= t ? j + 1 : j - 1;
            int via = nx >= lo[l] && nx <= hi[l] && (site[j] <= t ? site[nx] <= t : site[nx] > t);
            SETJ(at, via ? ISLAND(nx) + 1 + slot[off[l] + nx - lo[l]] : NEWPOS(t));
        }
    }
    for (int k = 0; k < nfx; k++) {
        int s = fx_at[k], l = fx_lbl[k], t = label_word[l], at = NEWPOS(s), first = -1;
        if (t - (s + 1) > ISLAND_STRIDE || t - (s + 1) < -ISLAND_STRIDE)
            for (int j = 0; j < ns; j++)
                if (t > s ? (site[j] > s && site[j] <= t) : (site[j] > t && site[j] <= s)) {
                    if (t > s) { first = j; break; }
                    first = j;                                    /* backward: the last site at or before s */
                }
        SETJ(at, first >= 0 ? ISLAND(first) + 1 + slot[off[l] + first - lo[l]] : NEWPOS(t));
    }
    for (int i = 0; i < f->ncode; i++) {
        if (safept_word && safept_word[i] >= 0) safept_word[i] = NEWPOS(safept_word[i]);
        if (safept_word2 && safept_word2[i] >= 0) safept_word2[i] = NEWPOS(safept_word2[i]);
    }
    #undef NEWPOS
    #undef ISLAND
    #undef SETJ
    *n_io = n + pre[ns];
    rc = 1;
    goto done;
too_large:
    tc_diag_print(TC_RULE_TCE900, "function '%.*s' is too large: a branch cannot reach its target "
                  "through jump islands (%d words) -- split the function\n", f->namelen, f->name, n);
    rc = -1;
done:
    free(site); free(lo); free(hi); free(off); free(cnt); free(pre); free(slot); free(old);
    return rc;
}

const int *tc_emit_struct_map = NULL, *tc_emit_class_map = NULL;

int tc_emit_func(const tc_ir_func *f, const uint8_t *phys, uint32_t *out, int outcap,
                 tc_constpool *cp, int caller_mr, const tc_ir_program *prog, int struct_base, int class_base, int str_base,
                 int *safept_word, int *safept_word2, uint8_t *dead_vreg) {
    #define P(r) ((r) == TC_VREG_NONE ? 0 : phys[r])
    #define SAFEPT() do { if (safept_word) safept_word[i] = n; } while (0)   /* current word = the safepoint opcode */
    /* a SECOND safepoint for the same IR instruction — for a multi-word lowering whose later
     * word is the one typev records as `gc_saved_pc` */
    #define SAFEPT2() do { if (safept_word2) safept_word2[i] = n; } while (0)
    int nk0 = cp->nk;
    int wbase = caller_mr + 3;   /* arg window base = FRAME_STRIDE(caller_mr) = mr + 1 + 2 link slots */
    /* Every register operand is masked to 8 bits by tv_make_abc (tc_emit.h),
     * so a window slot past r255 does not fail -- it silently wraps onto a
     * LOW register and the call reads someone else's locals (a deep frame
     * returned 955 for 977). Refuse at emit
     * time instead, mirroring the HAS_METHOD id range check below. The op
     * list mirrors exactly the emitters that write wbase+k below; k is
     * bounded by the op's arg/dest count (slice uses two fixed slots). */
    {
        int wtop = -1;   /* highest window register any instruction will touch */
        for (int wi = 0; wi < f->ncode; wi++) {
            const tc_ir_instr *win = &f->code[wi];
            int k = -1;
            switch (win->op) {
                case TC_IROP_ARRAY_SLICE: k = 1; break;
                case TC_IROP_CALL: case TC_IROP_CALL_METHOD: case TC_IROP_CALL_INDIRECT:
                case TC_IROP_FFI_CALL: case TC_IROP_SPAWN: case TC_IROP_TAILREC: {
                    int kk = win->nvals > win->ndests ? win->nvals : win->ndests;
                    k = kk > 0 ? kk - 1 : 0;
                    break;
                }
                default: break;
            }
            if (k >= 0 && wbase + k > wtop) wtop = wbase + k;
        }
        if (wtop > 255) {
            fprintf(stderr, "typec: function '%.*s' needs too many registers for its calls: "
                            "the argument window reaches r%d (limit r255) -- "
                            "split the function or reduce live locals\n",
                    f->namelen, f->name, wtop);
            return -1;
        }
    }
    if (safept_word) for (int i = 0; i < f->ncode; i++) safept_word[i] = -1;
    if (safept_word2) for (int i = 0; i < f->ncode; i++) safept_word2[i] = -1;
    int struct_idx = struct_base;   /* next global struct-shape index for this fn's STRUCT_ALLOCs */
    int class_idx = class_base;     /* next global class-shape index for this fn's CLASS_ALLOCs */
    int str_idx = str_base;         /* next global string-pool index for this fn's STR_CONSTs */

    /* TC_OPT_ISEL: decide every fusion ONCE, up front; op_words and the emission loop both read it */
    tc_isel_row *rows = f->ncode > 0 ? (tc_isel_row *)malloc(sizeof(tc_isel_row) * (size_t)f->ncode) : NULL;
    if (rows) { isel_build(f, rows); runawait_build(f, rows); quiet_build(prog, f, rows); mbpost_build(f, rows); }   /* isel first: it clears the table */
    if (dead_vreg) {                                     /* the GC map must not name a register nothing writes */
        for (int v = 0; v < (int)f->nregs; v++) dead_vreg[v] = 0;
        if (rows) for (int i = 0; i < f->ncode; i++)
            if (rows[i].kind == ISEL_DELETED && f->code[i].dest != TC_VREG_NONE && (int)f->code[i].dest < (int)f->nregs) dead_vreg[f->code[i].dest] = 1;
        if (rows) for (int i = 0; i < f->ncode; i++)        /* TC_OPT_MBPOST: the fused image is never built */
            if (rows[i].fuse == 2 && f->code[i].op == TC_IROP_FUNC_REF && (int)f->code[i].dest < (int)f->nregs) dead_vreg[f->code[i].dest] = 1;
    }

    /* pass 1: word offset of each label */
    int *label_word = f->nlabels > 0 ? (int *)malloc(sizeof(int) * (size_t)f->nlabels) : NULL;
    int predicted = 0;
    for (int i = 0; i < f->nlabels; i++) label_word[i] = 0;
    { int w = 0;
      for (int i = 0; i < f->ncode; i++) {
          if (f->code[i].op == TC_IROP_LABEL && f->code[i].imm >= 0 && f->code[i].imm < f->nlabels)
              label_word[f->code[i].imm] = w;
          w += op_words(f, phys, rows, i);
      }
      predicted = w; }
    if (predicted > outcap) { free(label_word); free(rows); return -2 - predicted; }

    int n = 0;
    int mbpost_k = -1;   /* TC_OPT_MBPOST: the const index of the body the next send posts */
    int *ir_word = (int *)malloc(sizeof(int) * (size_t)(f->ncode + 1));   /* first word of each instruction */
    int *fx_at = NULL, *fx_lbl = NULL, nfx = 0, capfx = 0;              /* every label-relative branch word */
    #define EMIT(w) do { if (n < outcap) out[n] = (w); n++; } while (0)
    #define EMIT_TUPLE_RESULTS(ins) do { \
        for (int di = 0; di < (ins)->ndests; di++) { \
            int nb = (ins)->dest_nb ? (ins)->dest_nb[di] : 0; \
            int dst = P((ins)->dests[di]); \
            EMIT(tv_make_abc(nb == 1 ? TV_MOV_RR_N : TV_MOV_RR, dst, wbase + di, 0)); \
            if (nb == 2) EMIT(tv_make_ad(TV_CLR_NULL, dst, 0)); \
        } \
    } while (0)
    #define FIXUP(lbl) do { if (nfx == capfx) { capfx = capfx ? capfx * 2 : 64; \
            fx_at = (int *)realloc(fx_at, sizeof(int) * (size_t)capfx); fx_lbl = (int *)realloc(fx_lbl, sizeof(int) * (size_t)capfx); } \
            fx_at[nfx] = n; fx_lbl[nfx] = (lbl); nfx++; } while (0)
    #define JMP_TO(lbl) do { FIXUP(lbl); EMIT(tv_make_aj(TV_JMP, 0, (label_word[(lbl)] - (n + 1)))); } while (0)   /* j relative to incremented pc */

    for (int i = 0; i < f->ncode; i++) {
        const tc_ir_instr *in = &f->code[i];
        int ao;
        ir_word[i] = n;
        if (rows && rows[i].kind == ISEL_DELETED) {      /* TC_OPT_ISEL: this CONST lives in a later word's byte */
            /* the consumer is the next row, or the one after when the next is the other CONST of an II */
            int ci = (i + 1 < f->ncode && rows[i + 1].kind != ISEL_DELETED && rows[i + 1].kind != ISEL_NONE) ? i + 1
                   : (i + 2 < f->ncode && rows[i + 2].kind >= ISEL_IMM_B &&
                      (f->code[i + 1].op == TC_IROP_CONST_INT || f->code[i + 1].op == TC_IROP_CONST_BOOL)) ? i + 2 : -1;
            const tc_ir_instr *u = ci >= 0 ? &f->code[ci] : NULL;
            int bad = !u || in->dest == TC_VREG_NONE || (int)in->dest < tc_ir_func_npredef(f);
            if (!bad && u->op == TC_IROP_STR_CAT) {
                bad = rows[ci].kind != ISEL_IMM_K || (int)u->imm < 0 || (int)u->imm > 4 || ((int)u->imm == 0) != (in->op == TC_IROP_STR_CONST);
                if (!bad && in->op == TC_IROP_STR_CONST) rows[ci].k = str_idx++;   /* the literal keeps its string-table slot */
            } else if (!bad && is_array_consumer(u->op)) {
                int kd = rows[ci].kind;
                int form = kd == ISEL_IMM_B ? array_form(u, 'B') : kd == ISEL_IMM_C ? array_form(u, 'C') : kd == ISEL_IMM_BC ? array_form(u, 'X') : -1;
                bad = form < 0 || rows[ci].k < 0 || rows[ci].k > 255 || (kd == ISEL_IMM_BC && (rows[ci].k2 < 0 || rows[ci].k2 > 255));
            } else if (!bad) {
                bad = (rows[ci].kind != ISEL_IMM_B && rows[ci].kind != ISEL_IMM_A) || consumer_ri(u) < 0 ||
                      (rows[ci].kind == ISEL_IMM_A && !is_commutative(u->op)) ||
                      !ri_encodes(consumer_ri(u), (int64_t)rows[ci].k);
            }
            if (bad) {
                tc_diag_print(TC_RULE_TCE900, "isel table inconsistent at instruction %d of '%.*s'\n", i, f->namelen, f->name);
                free(label_word); free(rows);
                return -1;
            }
            continue;
        }
        switch (in->op) {
            case TC_IROP_LABEL: break;
            case TC_IROP_JMP:
                if (in->imm >= 0 && in->imm < f->nlabels) JMP_TO((int)in->imm);
                break;
            case TC_IROP_BR: {
                /* fold a preceding compare into a test-and-skip; else ISTRUE the bool cond */
                const tc_ir_instr *pc = (i > 0 && is_cmp(f->code[i - 1].op) && f->code[i - 1].dest == in->a) ? &f->code[i - 1] : NULL;
                int ft = br_fallthrough(f, i);
                if (ft == 1) {   /* false target falls through: inverted test skips the true-JMP on false */
                    if (pc && inv_cmp_safe(pc)) EMIT(cmp_word(pc, i - 1, rows, phys, 1));
                    else EMIT(tv_make_abc(TV_ISFALSE, P(in->a), 0, 0));
                    JMP_TO(in->label_true);
                    break;
                }
                if (ft == 2) {   /* true target falls through: normal test skips the false-JMP on true */
                    if (pc) EMIT(cmp_word(pc, i - 1, rows, phys, 0));
                    else      EMIT(tv_make_abc(TV_ISTRUE, P(in->a), 0, 0));
                    JMP_TO(in->label_false);
                    break;
                }
                if (pc) EMIT(cmp_word(pc, i - 1, rows, phys, 0));   /* if cmp → skip next */
                else      EMIT(tv_make_abc(TV_ISTRUE, P(in->a), 0, 0));                                     /* if cond → skip next */
                JMP_TO(in->label_false);                                                                   /* (cond false) */
                JMP_TO(in->label_true);                                                                    /* (cond true, skipped above) */
                break;
            }
            case TC_IROP_ISTC:
            case TC_IROP_ISFC:
                /* copied (operand decides) ⇒ VM skips the next word ⇒ lands on JMP end */
                EMIT(tv_make_abc(in->op == TC_IROP_ISTC ? TV_ISTC : TV_ISFC, P(in->dest), P(in->a), 0));
                JMP_TO(in->label_false);                          /* not copied → evaluate the RHS */
                JMP_TO(in->label_true);                           /* copied → past the RHS */
                break;
            case TC_IROP_MOV:   /* imm=1 → MOV_RR_N (copy the BNT null bit too) */
                if (in->dest != TC_VREG_NONE && in->a != TC_VREG_NONE &&
                    P(in->dest) == P(in->a)) break;               /* self-move: elided (matches op_words) */
                EMIT(tv_make_abc(in->imm ? TV_MOV_RR_N : TV_MOV_RR, P(in->dest), P(in->a), 0));
                break;
            case TC_IROP_CONST_NULL:   /* nullable = null: R[dst]=0 + set null bit */
                EMIT(tv_make_ad(TV_MOV_NULL, P(in->dest), 0));
                break;
            case TC_IROP_CLEAR_NULL:    /* mark R[dst] non-null (value already stored) */
                EMIT(tv_make_ad(TV_CLR_NULL, P(in->dest), 0));
                break;
            case TC_IROP_IS_NULL:       /* R[dst] = (null bit of src ? 1 : 0) */
                EMIT(tv_make_abc(TV_IS_NULL, P(in->dest), P(in->a), 0));
                break;
            case TC_IROP_PTR_EQ:        /* R[dst] = native pointers of wrappers a and b equal */
                EMIT(tv_make_abc(TV_UOBJ_EQ, P(in->dest), P(in->a), P(in->b)));
                break;
            case TC_IROP_CONST_INT:
                if (in->imm >= -32768 && in->imm <= 32767)
                    EMIT(tv_make_ad(TV_MOV_RI, P(in->dest), (int)in->imm & 0xFFFF));   /* MOV_RI sign-extends imm16 */
                else { int k = tc_constpool_add64(cp, (uint64_t)in->imm);              /* wide → full 64-bit const */
                       EMIT(tv_make_ad(TV_MOV_RK_64, P(in->dest), k)); }
                break;
            case TC_IROP_CONST_BOOL:
                EMIT(tv_make_ad(TV_MOV_RI, P(in->dest), in->imm ? 1 : 0));
                break;
            case TC_IROP_STR_CONST:                               /* load string literal: pool index via const pool */
                SAFEPT();
                EMIT(tv_make_ad(TV_STR_ALLOC, P(in->dest), tc_constpool_add32(cp, (uint32_t)str_idx++)));
                break;
            case TC_IROP_STR_FROM_BYTES:
                SAFEPT();                                         /* STR_BALLOC allocates */
                EMIT(tv_make_abc(TV_STR_BALLOC, P(in->dest), P(in->a), (uint32_t)in->imm));
                break;
            case TC_IROP_STR_OP: {                                /* A=(mode<<6)|sub, B=dst, C=src/arg */
                int mode = ((int)in->imm >> 6) & 0x3, sub = (int)in->imm & 0x3F;
                if (mode == 0) {                                  /* unary: R[dst] = op(R[src]) */
                    SAFEPT();
                    EMIT(tv_make_abc(TV_STR_OP, sub, P(in->dest), P(in->a)));
                } else {                                          /* binary: R[dst]=op(R[dst],arg); seed dst with str */
                    EMIT(tv_make_abc(TV_MOV_RR, P(in->dest), P(in->a), 0));
                    SAFEPT();
                    EMIT(tv_make_abc(TV_STR_OP, (mode << 6) | sub, P(in->dest), P(in->b)));
                }
                break;
            }
            case TC_IROP_STR_CAT: {                               /* A=dst, B=lhs, C=rhs (opcode by rhs-type variant) */
                SAFEPT();
                int co = str_cat_op((int)in->imm, rows && rows[i].kind == ISEL_IMM_K);
                if (co < 0) { tc_diag_print(TC_RULE_TCE900, "str_cat with unknown rhs variant %d in '%.*s'\n", (int)in->imm, f->namelen, f->name); free(label_word); free(rows); return -1; }
                if (rows && rows[i].kind == ISEL_IMM_K) {                    /* family C: the rhs constant lives in the pool */
                    int key;
                    switch ((int)in->imm) {
                        case 0:  key = tc_constpool_add32(cp, (uint32_t)rows[i].k); break;              /* string-table index */
                        case 1:  key = tc_constpool_add32(cp, (uint32_t)(int32_t)rows[i].k); break;     /* int32, the handler formats it */
                        case 2:  key = tc_constpool_add32(cp, (uint32_t)rows[i].k); break;              /* uint32 */
                        case 3:  key = tc_constpool_add32(cp, (uint32_t)rows[i].k); break;              /* f32 bits */
                        default: key = tc_constpool_add64(cp, (uint64_t)rows[i].k); break;              /* f64 bits, lo @ key, hi @ key+1 */
                    }
                    if (key > 255) { tc_diag_print(TC_RULE_TCE900, "str_cat pool key %d exceeds the C byte in '%.*s' (isel bound was wrong)\n", key, f->namelen, f->name); free(label_word); free(rows); return -1; }
                    isel_fired[co & 0xFF]++;
                    EMIT(tv_make_abc(co, P(in->dest), P(in->a), key));
                } else
                EMIT(tv_make_abc(co, P(in->dest), P(in->a), P(in->b)));
                break;
            }
            case TC_IROP_CONST_FLOAT:                             /* load IEEE-754 bits from the const pool */
                if (in->type.tag == TC_IRT_SCALAR && in->type.u.scalar == TC_IRS_F32) {
                    float fv = (float)in->fimm; uint32_t bits; memcpy(&bits, &fv, 4);
                    EMIT(tv_make_ad(TV_MOV_RK_32, P(in->dest), tc_constpool_add32(cp, bits)));
                } else {
                    double dv = in->fimm; uint64_t bits; memcpy(&bits, &dv, 8);
                    EMIT(tv_make_ad(TV_MOV_RK_64, P(in->dest), tc_constpool_add64(cp, bits)));
                }
                break;
            case TC_IROP_RET:
                if (in->nvals > 1) {                              /* tuple return: place values consecutively, then FS_RET */
                    int rb = caller_mr + 1;
                    /* Same arg_nb convention as CALL: a BNT value must be copied with
                     * MOV_RR_N or its null bit is dropped. A plain MOV_RR here made every
                     * nullable scalar returned inside a TUPLE come back non-null — the
                     * single-value path below already handled `in->nb`, the tuple path did
                     * not (stress: the nul_* WRONG-EXIT family). */
                    for (int i = 0; i < in->nvals; i++) {
                        int nb = in->arg_nb ? in->arg_nb[i] : 0;
                        EMIT(tv_make_abc(nb == 1 ? TV_MOV_RR_N : TV_MOV_RR, rb + i, P(in->vals[i]), 0));
                        if (nb == 2) EMIT(tv_make_ad(TV_CLR_NULL, rb + i, 0));
                    }
                    /* FS_RET does NOT carry null bits across the frame boundary — FS_RET_N
                     * does. Emitting the plain form meant every nullable scalar in a returned
                     * tuple arrived non-null even though the marshalling MOVs were right; the
                     * reference emits FS_RET_N for exactly this shape. */
                    EMIT(tv_make_ad(in->arg_nb ? TV_FS_RET_N : TV_FS_RET, rb, in->nvals & 0x7FFF));
                } else if (in->nvals == 1) {
                    int isptr = f->nrettypes > 0 && f->rettypes[0].tag == TC_IRT_PTR;
                    if (in->nb & 1) {                             /* nullable return → FS_RET_N (+CLR_NULL if non-null) */
                        if (!(in->nb & 2)) EMIT(tv_make_ad(TV_CLR_NULL, P(in->vals[0]), 0));
                        EMIT(tv_make_ad(TV_FS_RET_N, P(in->vals[0]), 1 | (isptr ? 0x8000 : 0)));
                    } else EMIT(tv_make_ad(TV_FS_RET, P(in->vals[0]), 1 | (isptr ? 0x8000 : 0)));
                } else EMIT(tv_make_ad(TV_FS_RET, 0, 0));
                break;
            case TC_IROP_ADD: case TC_IROP_SUB: case TC_IROP_MUL: case TC_IROP_DIV:
            case TC_IROP_MOD: case TC_IROP_SHL: case TC_IROP_SHR:
            case TC_IROP_BAND: case TC_IROP_BOR: case TC_IROP_BXOR:
                ao = arith_op(in->op, in->type);
                if (ao >= 0 && rows && (rows[i].kind == ISEL_IMM_B || rows[i].kind == ISEL_IMM_A)) {   /* TC_OPT_ISEL: R[a] = R[b] op imm8 */
                    int ri = arith_ri_op(ao);                         /* >= 0 by construction: consumer_ri chose it */
                    int swapped = rows[i].kind == ISEL_IMM_A;         /* stage 2b: the register operand is b, op commutative */
                    isel_fired[ri & 0xFF]++; if (swapped) isel_swapped[ri & 0xFF]++;
                    EMIT(tv_make_abc(ri, P(in->dest), P(swapped ? in->b : in->a), (int)(uint8_t)rows[i].k));
                } else if (ao >= 0) EMIT(tv_make_abc(ao, P(in->dest), P(in->a), P(in->b)));
                break;
            case TC_IROP_ARRAY_ALLOC:   /* A=dst, B=len, C=(esize<<1)|isptr */
                SAFEPT();
                EMIT(tv_make_abc(TV_ARRAY_ALLOC, P(in->dest), P(in->a), array_shape_byte(in->type) | ((in->nb & 1) ? 0x80 : 0)));   /* bit7 = nullable-scalar elems → nullbm */
                break;
            case TC_IROP_ARRAY_GET:     /* A=dst, B=arr, C=idx (NB variant loads the element's null bit) */
                if (rows && rows[i].kind == ISEL_IMM_B) {                    /* stage F: immediate index */
                    isel_fired[TV_ARRAY_GET_N_I]++;
                    EMIT(tv_make_abc(TV_ARRAY_GET_N_I, P(in->dest), P(in->a), (int)rows[i].k));
                } else
                EMIT(tv_make_abc((in->nb & 1) ? TV_ARRAY_GET_NB_R : TV_ARRAY_GET_N_R, P(in->dest), P(in->a), P(in->b)));
                break;
            case TC_IROP_ARRAY_SET: {   /* A=arr, B=idx, C=val */
                int kd = rows ? rows[i].kind : ISEL_NONE;
                if (kd == ISEL_IMM_B) {                                       /* stage F: immediate index, register value */
                    int op2 = irtype_isptr(in->type) ? TV_ARRAY_SET_PTR_RI : TV_ARRAY_SET_N_RI;
                    isel_fired[op2]++;
                    EMIT(tv_make_abc(op2, P(in->a), (int)rows[i].k, P(in->c)));
                } else if (kd == ISEL_IMM_C) {                                /* register index, immediate value */
                    isel_fired[TV_ARRAY_SET_IR]++;
                    EMIT(tv_make_abc(TV_ARRAY_SET_IR, P(in->a), P(in->b), (int)rows[i].k));
                } else if (kd == ISEL_IMM_BC) {                               /* both immediate */
                    isel_fired[TV_ARRAY_SET_II]++;
                    EMIT(tv_make_abc(TV_ARRAY_SET_II, P(in->a), (int)rows[i].k, (int)rows[i].k2));
                } else {
                int ao2 = (in->nb & 1) ? ((in->nb & 2) ? TV_ARRAY_SET_NB_RR : TV_ARRAY_SET_NB_NN_RR)   /* nullable element */
                        : (irtype_isptr(in->type) ? TV_ARRAY_SET_PTR_RR : TV_ARRAY_SET_N_RR);          /* ptr / scalar */
                EMIT(tv_make_abc(ao2, P(in->a), P(in->b), P(in->c)));
                }
                break;
            }
            case TC_IROP_ARRAY_LENGTH:  /* A=dst, B=arr */
                EMIT(tv_make_abc(TV_ARRAY_LENGTH, P(in->dest), P(in->a), 0));
                break;
            case TC_IROP_ARRAY_SLICE:   /* A=dst, B=src, C=start (C,C+1=start,end); start/end in window slots */
                EMIT(tv_make_abc(TV_MOV_RR, wbase, P(in->b), 0));
                EMIT(tv_make_abc(TV_MOV_RR, wbase + 1, P(in->c), 0));
                SAFEPT();
                EMIT(tv_make_abc(TV_ARRAY_SLICE, P(in->dest), P(in->a), wbase));
                break;
            case TC_IROP_ARRAY_PUSH:    /* A=arr, B=val (may grow → alloc) */
                SAFEPT();
                EMIT(tv_make_abc(TV_ARRAY_PUSH, P(in->a), P(in->b), 0));
                break;
            case TC_IROP_ARRAY_POP:     /* A=dst, B=arr */
                EMIT(tv_make_abc(TV_ARRAY_POP, P(in->dest), P(in->a), 0));
                break;
            case TC_IROP_ARRAY_RESIZE:  /* A=arr, B=newLen (may grow → alloc) */
                SAFEPT();
                if (rows && rows[i].kind == ISEL_IMM_B) { isel_fired[TV_ARRAY_EXTEND_I]++; EMIT(tv_make_abc(TV_ARRAY_EXTEND_I, P(in->a), (int)rows[i].k, 0)); }
                else EMIT(tv_make_abc(TV_ARRAY_EXTEND_R, P(in->a), P(in->b), 0));
                break;
            case TC_IROP_ARRAY_RESIZE_V:  /* A=arr, B=newLen, C=prototype (fills new slots) */
                SAFEPT();
                EMIT(tv_make_abc(TV_ARRAY_EXTEND_V, P(in->a), P(in->b), P(in->c)));
                break;
            case TC_IROP_PROC_PID:
                EMIT(tv_make_abc(TV_PROC_PID, P(in->dest), P(in->a), 0));
                break;
            case TC_IROP_PROC_SELF:
                EMIT(tv_make_ad(TV_PROC_SELF, P(in->dest), 0));
                break;
            case TC_IROP_PROC_YIELD:
                EMIT(tv_make_ad(TV_PROC_YIELD, 0, 0));
                break;
            case TC_IROP_EXIT:                                  /* `process.exit(code)` */
                EMIT(tv_make_abc(TV_EXIT, P(in->a), 0, 0));
                break;
            case TC_IROP_FOR_PREP: {                            /* family B entry test: skip the loop if !(idx < limit) */
                int sg = for_signed(in);
                if (sg < 0) { tc_diag_print(TC_RULE_TCE900, "for_prep on a non-integer loop variable in '%.*s'\n", f->namelen, f->name); free(label_word); free(rows); return -1; }
                if (for_triple(in, phys)) {
                    int op = sg ? TV_FORII : TV_FORIU; isel_fired[op & 0xFF]++;
                    FIXUP(in->label_false);
                    EMIT(tv_make_aj(op, P(in->a), (label_word[in->label_false] - (n + 1))));
                } else {                                        /* classic: `idx < limit` skips the exit jump */
                    EMIT(tv_make_abc(sg ? TV_LT_I : TV_LT_U, P(in->a), P(in->b), 0));
                    JMP_TO(in->label_false);
                }
                break;
            }
            case TC_IROP_FOR_LOOP: {                            /* family B back-edge: idx += step; if (idx < limit) goto body */
                int sg = for_signed(in);
                if (sg < 0) { tc_diag_print(TC_RULE_TCE900, "for_loop on a non-integer loop variable in '%.*s'\n", f->namelen, f->name); free(label_word); free(rows); return -1; }
                if (for_triple(in, phys)) {
                    int op = sg ? TV_FORLI : TV_FORLU; isel_fired[op & 0xFF]++;
                    FIXUP(in->label_true);
                    EMIT(tv_make_aj(op, P(in->a), (label_word[in->label_true] - (n + 1))));
                } else {                                        /* classic: add, then `idx >= limit` skips the back jump */
                    EMIT(tv_make_abc(TV_ADD_IU_RR, P(in->a), P(in->a), P(in->c)));
                    EMIT(tv_make_abc(sg ? TV_GE_I : TV_GE_U, P(in->a), P(in->b), 0));
                    JMP_TO(in->label_true);
                }
                break;
            }
            case TC_IROP_PROC_NOTIFY:        /* A=handle, B=chan, C=status dst */
                EMIT(tv_make_abc(TV_PROC_NOTIFY, P(in->a), P(in->b), P(in->dest)));
                break;
            case TC_IROP_ARENA_BEGIN:
                EMIT(tv_make_abc(TV_ARENA_BEGIN, P(in->a), 0, 1)); break;
            case TC_IROP_ARENA_END:
                EMIT(tv_make_abc(TV_ARENA_END, P(in->dest), P(in->a), (unsigned)in->imm)); break;
            case TC_IROP_ASK_TOKEN:          /* A=token dst; fused into ASK: ASK mints it */
                if (rows && rows[i].fuse == 3) break;
                EMIT(tv_make_abc(TV_ASK_TOKEN, P(in->dest), 0, 0));
                break;
            case TC_IROP_CLOSE_ON_DROP:      /* A=object, B=channel */
                EMIT(tv_make_abc(TV_CLOSE_ON_DROP, P(in->a), P(in->b), 0));
                break;
            case TC_IROP_ASK_REPLY:          /* A=token, B=value, C=how it crosses: 0 scalar, 1 nullable scalar,
                                              * 2 exported object, 3 channel */
                EMIT(tv_make_abc(TV_ASK_REPLY, P(in->a), P(in->b), (unsigned)(in->imm & 3)));
                break;
            case TC_IROP_SHARED_SPAWN:       /* A=dst, B=mailbox receiver, C=thunk; word 2: pointer value */
                SAFEPT();                                /* it allocates the handle: typev maps word 0 */
                EMIT(tv_make_abc(TV_SHARED_SPAWN, P(in->dest), P(in->a), P(in->b)));
                EMIT((uint32_t)(in->imm & 1));
                break;
            case TC_IROP_ASK_WAIT:           /* A=token, B=value dst, C=the post's status; parks like a receive */
                SAFEPT();
                EMIT(tv_make_abc(TV_ASK_WAIT, P(in->a), P(in->dest), P(in->b)));
                break;
            case TC_IROP_ARRAY_INSERT:  /* A=arr, B=idx, C=val (may grow → alloc) */
                SAFEPT();
                EMIT(tv_make_abc(TV_ARRAY_INSERT, P(in->a), P(in->b), P(in->c)));
                break;
            case TC_IROP_ARRAY_REMOVE:  /* A=dst, B=arr, C=idx */
                EMIT(tv_make_abc(TV_ARRAY_REMOVE, P(in->dest), P(in->a), P(in->b)));
                break;
            case TC_IROP_ARRAY_CONCAT:  /* A=dst, B=lhs, C=rhs (allocates the result) */
                SAFEPT();
                EMIT(tv_make_abc(TV_ARRAY_CONCAT, P(in->dest), P(in->a), P(in->b)));
                break;
            case TC_IROP_ARRAY_COPYFROM: /* A=dst arr, B=src arr, C=start (in-place blit; traps on overflow) */
                EMIT(tv_make_abc(TV_ARRAY_EXTEND_FROM, P(in->a), P(in->b), P(in->c)));
                break;
            case TC_IROP_ARRAY_INDEX_OF: /* A=dst, B=arr, C=needle (max-uint = not found) */
                EMIT(tv_make_abc(TV_ARRAY_INDEX_OF, P(in->dest), P(in->a), P(in->b)));
                break;
            case TC_IROP_ARRAY_CONTAINS: /* A=dst, B=arr, C=needle */
                EMIT(tv_make_abc(TV_ARRAY_CONTAINS, P(in->dest), P(in->a), P(in->b)));
                break;
            case TC_IROP_THROW:         /* A=error-message string reg (trap; never returns) */
                /* A safepoint even though THROW itself allocates nothing: it is the process'
                 * LAST pc, and typev keeps the message as a bare `error_msg` pointer until
                 * handle_completion copies it out. Any GC in that window probes the map here,
                 * and with no entry the whole frame goes unscanned — so the only other
                 * reference, the message register, is not a root either and the string is
                 * collected before it can be copied. */
                SAFEPT();
                EMIT(tv_make_abc(TV_THROW, P(in->a), (uint8_t)in->imm, 0));
                break;
            case TC_IROP_CORO_STATE:    /* A=dst, B=coroutine */
                EMIT(tv_make_abc(TV_CORO_STATE, P(in->dest), P(in->a), 0));
                break;
            case TC_IROP_STRUCT_ALLOC: {   /* A=dst, D=K(shape id) */
                int k = tc_constpool_add32(cp, (uint32_t)(tc_emit_struct_map ? tc_emit_struct_map[struct_idx++] : struct_idx++));
                SAFEPT();
                EMIT(tv_make_ad(TV_STRUCT_ALLOC_I, P(in->dest), k));
                break;
            }
            case TC_IROP_STRUCT_GET:    /* A=dst, B=struct, C=slot (NB variant loads the field's null bit) */
                EMIT(tv_make_abc((in->nb & 1) ? TV_STRUCT_GET_NB_I : TV_STRUCT_GET_I, P(in->dest), P(in->a), (int)in->imm));
                break;
            case TC_IROP_STRUCT_SET: {  /* A=val, B=struct, C=slot */
                int so = (in->nb & 1) ? ((in->nb & 2) ? TV_STRUCT_SET_NB_I : TV_STRUCT_SET_NB_NN_I)   /* nullable field */
                       : (irtype_isptr(in->type) ? TV_STRUCT_SET_PTR_RI : TV_STRUCT_SET_I);           /* ptr / scalar */
                EMIT(tv_make_abc(so, P(in->b), P(in->a), (int)in->imm));
                break;
            }
            case TC_IROP_CLASS_ALLOC: {   /* A=dst, D=K(shape id) */
                int k = tc_constpool_add32(cp, (uint32_t)(tc_emit_class_map ? tc_emit_class_map[class_idx++] : class_idx++));
                SAFEPT();
                EMIT(tv_make_ad(TV_CLASS_ALLOC, P(in->dest), k));
                break;
            }
            case TC_IROP_CLASS_GET:     /* A=dst, B=class, C=field index (NB variant loads the field's null bit) */
                EMIT(tv_make_abc((in->nb & 1) ? TV_CLASS_GET_NB_I : TV_CLASS_GET_I, P(in->dest), P(in->a), (int)in->imm));
                break;
            case TC_IROP_CLASS_SET: {   /* A=val, B=class, C=field index (CLASS_SET_I auto-barriers ptr fields) */
                int co = (in->nb & 1) ? ((in->nb & 2) ? TV_CLASS_SET_NB_I : TV_CLASS_SET_NB_NN_I) : TV_CLASS_SET_I;
                EMIT(tv_make_abc(co, P(in->b), P(in->a), (int)in->imm));
                break;
            }
            case TC_IROP_CALL: {
                /* place args at the callee's R0.. (caller window above mr + link slots);
                 * arg_nb: 1 = MOV_RR_N (copy null bit), 2 = MOV_RR + CLR_NULL (nullable param, non-null value) */
                for (int ai = 0; ai < in->nvals; ai++) {
                    int nb = in->arg_nb ? in->arg_nb[ai] : 0;
                    EMIT(tv_make_abc(nb == 1 ? TV_MOV_RR_N : TV_MOV_RR, wbase + ai, P(in->vals[ai]), 0));
                    if (nb == 2) EMIT(tv_make_ad(TV_CLR_NULL, wbase + ai, 0));
                }
                int fidx = resolve_func(prog, in->name, in->namelen);
                if (fidx < 0) { tc_diag_print(TC_RULE_TCE900, "call to unresolved function '%.*s' — no lowering target\n", in->namelen, in->name); { free(label_word); free(rows); return -1; } }
                int k = tc_constpool_add32(cp, (uint32_t)fidx);
                if (in->ndests > 1) {                                 /* tuple result: land at window base, copy out */
                    SAFEPT();
                    EMIT(tv_make_ad(TV_FS_CALL, wbase, k));
                    EMIT_TUPLE_RESULTS(in);
                } else {
                    int destr = in->ndests > 0 ? P(in->dests[0]) : 0; /* single result lands here on FS_RET */
                    SAFEPT();
                    EMIT(tv_make_ad(TV_FS_CALL, destr, k));
                }
                break;
            }
            /* Closures — the reference-matching lowering: every function VALUE is a closure
             * (CLOSURE_ALLOC, captures appended via CLOSURE_PUSH_ENV[_PTR]) and every indirect
             * call is FS_CALL_CL, which injects the env at callee regs [offset..offset+envsize-1]
             * with offset = the callee's nparams (regalloc pins upvalue vregs right after params). */
            case TC_IROP_FUNC_REF: {
                int fr = resolve_func(prog, in->name, in->namelen);
                if (fr < 0) { tc_diag_print(TC_RULE_TCE900, "reference to unresolved function '%.*s' — no lowering target\n", in->namelen, in->name); { free(label_word); free(rows); return -1; } }
                const tc_ir_func *callee = prog->funcs[fr];
                if (in->nvals != callee->nupvals) {
                    fprintf(stderr, "typec: internal: closure '%.*s' pushes %d captures but callee expects %d upvalues\n",
                            in->namelen, in->name, in->nvals, callee->nupvals);
                    { free(label_word); free(rows); return -1; }
                }
                int k = tc_constpool_add32(cp, (uint32_t)fr);                       /* const[-k] = func idx */
                tc_constpool_add32(cp, (uint32_t)in->nvals | ((uint32_t)callee->nparams << 8));   /* const[-(k+1)] = envsize | offset<<8 */
                /* A `when` body (imm 1) whose captures are all scalars is built as an image, outside
                 * the heap: the channel carries it as is and the owner refills its resident closure
                 * from it (vm_asm.c). A pointer capture (a string, a handle) keeps the closure. */
                int as_image = in->imm == 1;
                for (int ci = 0; as_image && ci < in->nvals; ci++)
                    if (vreg_is_ptr(f, in->vals[ci])) as_image = 0;
                if (rows && rows[i].fuse == 2) { mbpost_k = k; break; }   /* TC_OPT_MBPOST: the next send posts it */
                if (as_image) {
                    EMIT(tv_make_ad(TV_IMG_ALLOC, P(in->dest), k));
                    for (int ci = 0; ci < in->nvals; ci++)
                        EMIT(tv_make_abc(TV_IMG_PUSH, P(in->dest), P(in->vals[ci]), 0));
                    break;
                }
                SAFEPT();
                EMIT(tv_make_ad(TV_CLOSURE_ALLOC, P(in->dest), k));
                for (int ci = 0; ci < in->nvals; ci++)
                    EMIT(tv_make_abc(vreg_is_ptr(f, in->vals[ci]) ? TV_CLOSURE_PUSH_ENV_PTR : TV_CLOSURE_PUSH_ENV,
                                     P(in->dest), P(in->vals[ci]), 0));
                break;
            }
            case TC_IROP_CALL_INDIRECT: {
                for (int ai = 0; ai < in->nvals; ai++) {          /* arg_nb as for TC_IROP_CALL */
                    int nb = in->arg_nb ? in->arg_nb[ai] : 0;
                    EMIT(tv_make_abc(nb == 1 ? TV_MOV_RR_N : TV_MOV_RR, wbase + ai, P(in->vals[ai]), 0));
                    if (nb == 2) EMIT(tv_make_ad(TV_CLR_NULL, wbase + ai, 0));
                }
                if (in->ndests > 1) {
                    /* Tuple result: land the whole window at wbase and copy each element out, the
                     * same shape TC_IROP_CALL uses. This case used to name dests[0] as the single
                     * destination and stop, so every element past the first was silently dropped
                     * and no null bit was applied — `return g(x)` forwarding a lambda's (uint,uint)
                     * yielded 0 for the second element at both opt levels, with no diagnostic.
                     * The size estimate above agreed the MOVs
                     * were never meant to exist, so both had to move together. */
                    SAFEPT();
                    EMIT(tv_make_abc(TV_FS_CALL_CL, wbase, P(in->a), 0));   /* A=window base, B=closure */
                    EMIT_TUPLE_RESULTS(in);
                } else {
                    int destr = in->ndests > 0 ? P(in->dests[0]) : 0;
                    SAFEPT();
                    EMIT(tv_make_abc(TV_FS_CALL_CL, destr, P(in->a), 0));   /* A=dest, B=closure reg */
                }
                break;
            }
            case TC_IROP_FFI_CALL: {   /* args at window base; FFI_CALL_D reads/writes R[base..], D=table index */
                for (int ai = 0; ai < in->nvals; ai++)
                    EMIT(tv_make_abc(TV_MOV_RR, wbase + ai, P(in->vals[ai]), 0));
                SAFEPT();
                int fidx = tc_ir_ffi_intern((tc_ir_program *)prog, in->name, in->namelen, in->ffi_method, in->ffi_methodlen, (int)in->imm, in->nvals, in->ndests);
                EMIT(tv_make_ad(TV_FFI_CALL_D, wbase, fidx & 0xFFFF));
                for (int di = 0; di < in->ndests; di++)    /* result(s) land at base.. — copy out */
                    EMIT(tv_make_abc(TV_MOV_RR, P(in->dests[di]), wbase + di, 0));
                break;
            }
            case TC_IROP_CORO_ALLOC: {   /* coroutine over a cfn = closure(cfn) + CORO_ALLOC_FROM (env injected on first CORO_CALL) */
                if (in->a != TC_VREG_NONE) {                      /* a cfn value already is the closure */
                    SAFEPT();
                    EMIT(tv_make_abc(TV_CORO_ALLOC_FROM, P(in->dest), P(in->a), 0));
                    break;
                }
                int fidx = resolve_func(prog, in->name, in->namelen);
                if (fidx < 0) { tc_diag_print(TC_RULE_TCE900, "'coro' over unresolved function '%.*s'\n", in->namelen, in->name); { free(label_word); free(rows); return -1; } }
                const tc_ir_func *ccf = prog->funcs[fidx];
                if (in->nvals != ccf->nupvals) {
                    fprintf(stderr, "typec: internal: coroutine closure '%.*s' pushes %d captures but callee expects %d upvalues\n",
                            in->namelen, in->name, in->nvals, ccf->nupvals);
                    { free(label_word); free(rows); return -1; }
                }
                int k = tc_constpool_add32(cp, (uint32_t)fidx);   /* const[-k] = func_idx */
                tc_constpool_add32(cp, (uint32_t)in->nvals | ((uint32_t)ccf->nparams << 8));   /* const[-(k+1)] = envsize | offset<<8 */
                SAFEPT();
                EMIT(tv_make_ad(TV_CLOSURE_ALLOC, P(in->dest), k));
                for (int ci = 0; ci < in->nvals; ci++)
                    EMIT(tv_make_abc(vreg_is_ptr(f, in->vals[ci]) ? TV_CLOSURE_PUSH_ENV_PTR : TV_CLOSURE_PUSH_ENV,
                                     P(in->dest), P(in->vals[ci]), 0));
                SAFEPT2();   /* CORO_ALLOC_FROM allocates AND sets gc_saved_pc; the earlier SAFEPT()
                              * belongs to CLOSURE_ALLOC's word and a second SAFEPT() would silently
                              * overwrite it, leaving that word mapless. */
                EMIT(tv_make_abc(TV_CORO_ALLOC_FROM, P(in->dest), P(in->dest), 0));   /* a=b=dest: reads closure, writes coro */
                break;
            }
            case TC_IROP_YIELD:   /* place value at the top register (maxReg), then suspend (nb: carry null bit) */
                if (in->nvals > 1) {                              /* tuple yield: the top N regs, maxReg-N+1 .. maxReg (reserved in tc_tvbc.c) */
                    int rb = caller_mr - in->nvals + 1;
                    for (int i = 0; i < in->nvals; i++) {         /* arg_nb as for a tuple RET: 1 = carry the bit, 2 = clear it */
                        int nb = in->arg_nb ? in->arg_nb[i] : 0;
                        EMIT(tv_make_abc(nb == 1 ? TV_MOV_RR_N : TV_MOV_RR, rb + i, P(in->vals[i]), 0));
                        if (nb == 2) EMIT(tv_make_ad(TV_CLR_NULL, rb + i, 0));
                    }
                } else if (in->a != TC_VREG_NONE) {
                    if (in->nb & 1) {                             /* nullable yield */
                        EMIT(tv_make_abc((in->nb & 2) ? TV_MOV_RR_N : TV_MOV_RR, caller_mr, P(in->a), 0));
                        if (!(in->nb & 2)) EMIT(tv_make_ad(TV_CLR_NULL, caller_mr, 0));
                    } else EMIT(tv_make_abc(TV_MOV_RR, caller_mr, P(in->a), 0));
                }
                SAFEPT();
                /* `return` terminates: CORO_RETURN = "same as yield but marks finished" (typev.c) */
                EMIT(tv_make_abc(in->imm ? TV_CORO_RETURN : TV_CORO_YIELD, 0, 0, 0));
                for (int j = 0; j < in->ndests; j++)              /* resumed: the inputs sit in the parameter slots */
                    EMIT(tv_make_abc((in->dest_nb && in->dest_nb[j]) ? TV_MOV_RR_N : TV_MOV_RR, P(in->dests[j]), (unsigned)j, 0));
                break;
            case TC_IROP_CORO_RESUME:   /* args into the coroutine's param slots, CORO_CALL (resume), then read the topmost result */
                for (int k = 0; k < in->nvals; k++)   /* slot k = param k of the coroutine's fn; _NB when the arg carries a null bit */
                    EMIT(tv_make_abc((in->arg_nb && in->arg_nb[k]) ? TV_CORO_SET_ARG_NB : TV_CORO_SET_ARG, P(in->a), P(in->vals[k]), (unsigned)k));
                SAFEPT();
                EMIT(tv_make_abc(TV_CORO_CALL, P(in->a), 0, 0));
                if (in->ndests > 1)                               /* tuple yield: result j sits at top-offset N-1-j; dest_nb as for a CALL */
                    for (int j = 0; j < in->ndests; j++)
                        EMIT(tv_make_abc((in->dest_nb && in->dest_nb[j]) ? TV_CORO_GET_RET_NB : TV_CORO_GET_RET_R,
                                         P(in->dests[j]), (unsigned)(in->ndests - 1 - j), 0));
                else
                    EMIT(tv_make_abc((in->nb & 1) ? TV_CORO_GET_RET_NB : TV_CORO_GET_RET_R, P(in->dest), 0, 0));
                break;
            case TC_IROP_IS_CLASS: case TC_IROP_HAS_METHOD: {   /* materialize bool from a skip-if-match test */
                int d = P(in->dest);
                if (in->op == TC_IROP_IS_CLASS) {
                    int uid = tc_ir_class_uid((tc_ir_program *)prog, in->name, in->namelen);   /* resolve here (sequential) */
                    EMIT(tv_make_ad(TV_OP_INTERFACE_IS_C_I, P(in->a), uid & 0xFFFF));
                } else {                                          /* imm = the method's NAME id (u16 operand) */
                    if (in->imm < 0 || in->imm > 0xFFFF) { fprintf(stderr, "typec: internal: method name id %lld does not fit HAS_METHOD's operand\n", (long long)in->imm); { free(label_word); free(rows); return -1; } }
                    EMIT(tv_make_ad(TV_OP_I_HAS_M_I, P(in->a), (unsigned)in->imm));
                }
                /* 5-word form (not MOV_RI 1 / OP / MOV_RI 0): dest may share a's physical register,
                 * and writing it before the test would clobber the object under test */
                EMIT(tv_make_aj(TV_JMP, 0, 2));                   /* no → +2 to dest=0 */
                EMIT(tv_make_ad(TV_MOV_RI, d, 1));               /* is-a → dest=1 */
                EMIT(tv_make_aj(TV_JMP, 0, 1));
                EMIT(tv_make_ad(TV_MOV_RI, d, 0));
                break;
            }
            case TC_IROP_SPAWN: {   /* PROC_SPAWN(dst, funcidx) | PROC_SPAWN_CL(dst, closure) + PROC_SET_ARG per arg */
                if (in->a != TC_VREG_NONE) {                    /* spawn of a function VALUE: the child is built from the closure,
                                                                 * its captures copied after the params (pointers foreign-ref'd) */
                    SAFEPT();
                    EMIT(tv_make_abc(TV_PROC_SPAWN_CL, P(in->dest), P(in->a), 0));
                } else {
                int fidx = resolve_func(prog, in->name, in->namelen);
                if (fidx < 0) { tc_diag_print(TC_RULE_TCE900, "'spawn' of unresolved function '%.*s'\n", in->namelen, in->name); { free(label_word); free(rows); return -1; } }
                int k = tc_constpool_add32(cp, (uint32_t)fidx);
                SAFEPT();
                EMIT(tv_make_ad(TV_PROC_SPAWN, P(in->dest), k));
                }
                for (int i = 0; i < in->nvals; i++)
                    EMIT(tv_make_abc(in->arg_chan && in->arg_chan[i] == 1 ? TV_PROC_SET_ARG_CHAN
                                   : in->arg_chan && in->arg_chan[i] == 2 ? TV_PROC_SET_ARG_PTR
                                   : in->arg_chan && in->arg_chan[i] == 3 ? TV_PROC_SET_ARG_NB
                                   : TV_PROC_SET_ARG,
                                     P(in->dest), P(in->vals[i]), i));   /* chan → _CHAN; GC ptr → _PTR (heap export); int? → _NB (null bit) */
                if (rows && rows[i].fuse == 1) break;             /* fused: the next instruction's PROC_RUN_AWAIT starts the child,
                                                                   * and carries the wrapper allocation's safepoint with it */
                SAFEPT2();                                        /* PROC_START sets typev's gc_saved_pc to ITS pc */
                EMIT(tv_make_ad(TV_PROC_START, P(in->dest), (rows && rows[i].fuse == 2 ? 2 : 0) | (rows && rows[i].plain ? 4 : 0) | (spawn_handle_unused(f, i) ? 1 : 0)));   /* start eagerly so it runs before we await/recv */
                break;
            }
            case TC_IROP_TAILREC: {   /* self tail call: marshal args to the overlap zone, reuse the frame */
                for (int ai = 0; ai < in->nvals; ai++) {
                    int nb = in->arg_nb ? in->arg_nb[ai] : 0;
                    EMIT(tv_make_abc(nb == 1 ? TV_MOV_RR_N : TV_MOV_RR, wbase + ai, P(in->vals[ai]), 0));
                    if (nb == 2) EMIT(tv_make_ad(TV_CLR_NULL, wbase + ai, 0));
                }
                int fidx = resolve_func(prog, in->name, in->namelen);
                if (fidx < 0) { tc_diag_print(TC_RULE_TCE900, "tail call to unresolved function '%.*s'\n", in->namelen, in->name); { free(label_word); free(rows); return -1; } }
                int k = tc_constpool_add32(cp, (uint32_t)fidx);
                SAFEPT();
                EMIT(tv_make_ad(TV_TAILREC, in->nvals, k));       /* no dest, no FS_RET — the VM jumps to entry */
                break;
            }
            case TC_IROP_GLOBAL_GET:  /* A=dst reg, D=global slot */
                EMIT(tv_make_ad(in->nb ? TV_MOV_RG_N : TV_MOV_RG, P(in->dest), (int)in->imm));
                break;
            case TC_IROP_GLOBAL_SET:  /* A=src reg, D=global slot */
                EMIT(tv_make_ad(in->nb ? TV_MOV_GR_N : TV_MOV_GR, P(in->a), (int)in->imm));
                break;
            case TC_IROP_CHAN_NEW:    /* A=dst, B=capacity, C=1 for a mailbox */
                SAFEPT();
                EMIT(tv_make_abc(TV_CHAN_NEW, P(in->dest), P(in->a), (unsigned)(in->imm & 1)));
                break;
            case TC_IROP_CHAN_SEND:   /* SEND: A=chan, B=status, C=value.  TRY_SEND (imm=1): A=chan, B=value, C=status */
                if (rows && rows[i].fuse >= 2) {             /* TC_OPT_MBPOST: op, const index, capture words */
                    const tc_ir_instr *fr = &f->code[i - 1];
                    int nw = (fr->nvals + 3) / 4;
                    EMIT(tv_make_abc(rows[i].fuse == 3 ? TV_ASK : TV_MB_POST, P(in->a), P(in->dest), (unsigned)fr->nvals));
                    if (nw == 0) SAFEPT();                   /* the safepoint is the last word: typev parks past all of them */
                    EMIT((uint32_t)mbpost_k);
                    for (int w = 0; w < nw; w++) {
                        uint32_t word = 0;
                        for (int j = 0; j < 4 && w * 4 + j < fr->nvals; j++)
                            word |= (uint32_t)P(fr->vals[w * 4 + j]) << (8 * j);
                        if (w == nw - 1) SAFEPT();
                        EMIT(word);
                    }
                    break;
                }
                /* An object payload goes out under CHAN_CH_PREFIX so it crosses the process
                 * boundary as a tracked export rather than a raw arena pointer.
                 * The prefix is emitted FIRST and the safepoint is recorded on the TARGET word:
                 * the VM sets resume_pc past BOTH words, so its `saved_pc - 1` GC-map probe
                 * lands on the target, exactly as for an unprefixed send. */
                if ((in->imm >> 1) & 7) EMIT(tv_make_abc(TV_CHAN_CH_PREFIX, (unsigned)(((in->imm >> 1) & 7) - 1), 0, 0));
                SAFEPT();
                EMIT((in->imm & 1) ? tv_make_abc(TV_CHAN_TRY_SEND, P(in->a), P(in->b), P(in->dest))
                                   : tv_make_abc(TV_CHAN_SEND, P(in->a), P(in->dest), P(in->b)));
                break;
            case TC_IROP_CHAN_RECV:   /* A=value dst, B=chan, C=status dst (TRY_RECV when imm=1 — same operands) */
                SAFEPT();
                EMIT(tv_make_abc(in->imm ? TV_CHAN_TRY_RECV : TV_CHAN_RECV,
                                 P(in->dests[0]), P(in->a), in->ndests > 1 ? P(in->dests[1]) : 0));
                break;
            case TC_IROP_CHAN_CLOSE:  /* A=chan */
                EMIT(tv_make_abc(TV_CHAN_CLOSE, P(in->a), 0, 0));
                break;
            case TC_IROP_SELECT_BEGIN:    /* A=handle dst, D=num cases */
                EMIT(tv_make_ad(TV_SELECT_BEGIN, P(in->dest), (int)in->imm));
                break;
            case TC_IROP_SELECT_ADD_SEND: /* A=handle, B=chan, C=value */
                if (in->imm & 1) EMIT(tv_make_abc(TV_CHAN_CH_PREFIX, 2u, 0, 0));
                else if (in->imm & 2) EMIT(tv_make_abc(TV_CHAN_CH_PREFIX, 5u, 0, 0));
                EMIT(tv_make_abc(TV_SELECT_ADD_SEND, P(in->a), P(in->b), P(in->c)));
                break;
            case TC_IROP_SELECT_ADD_RECV: /* A=handle, B=chan, C=value dst */
                EMIT(tv_make_abc(TV_SELECT_ADD_RECV, P(in->a), P(in->b), P(in->dest)));
                break;
            case TC_IROP_SELECT_WAIT:     /* A=winner dst, D=has_default flag */
                SAFEPT();
                EMIT(tv_make_ad(TV_SELECT_WAIT, P(in->dest), (int)in->imm));
                break;
            case TC_IROP_PROC_AWAIT: {   /* PROC_AWAIT (wait; process already started at spawn) + PROC_GET_RET (result) */
                int status = in->ndests > 1 ? P(in->dests[1]) : 0;
                int result = in->ndests > 0 ? P(in->dests[0]) : 0;
                SAFEPT();   /* both forms allocate the wrapper and set gc_saved_pc to THIS word */
                if (rows && rows[i].fuse)   /* fused: A=child, B=result reg, C=status. Note the operand order
                                             * differs from PROC_AWAIT — the child is in A, not B. */
                    EMIT(tv_make_abc(TV_PROC_RUN_AWAIT, P(in->a), result, status));
                else
                    EMIT(tv_make_abc(in->imm ? TV_PROC_TRY_AWAIT : TV_PROC_AWAIT, result, P(in->a), status));
                EMIT(tv_make_abc(in->type.tag == TC_IRT_PTR ? TV_PROC_GET_RET_PTR
                                 : (in->nb & 1)              ? TV_PROC_GET_RET_NB   /* nullable basic: restore the bit */
                                                             : TV_PROC_GET_RET,
                                 result, P(in->a), rows && rows[i].fuse && rows[i].plain && in->type.tag == TC_IRT_PTR ? 1 : 0));   /* ptr results are ADOPTED into this heap; C of the pointer form after a PROC_RUN_AWAIT: the result needs no walk */
                break;
            }
            case TC_IROP_PROC_GET_ERR: {   /* A=proc, B=error-code dst, C=error-msg dst */
                /* ALLOCATES: the VM copies the child's malloc'd message into THIS heap with
                 * tv_string_new_copy. Every allocating opcode must be a safepoint — a GC that
                 * lands on a pc with no map entry gets a NULL bitmap, and tvgc then skips the
                 * whole frame, so everything live in it is collected. */
                SAFEPT();
                int msg = in->ndests > 1 ? P(in->dests[1]) : 0;
                EMIT(tv_make_abc(TV_PROC_GET_ERR, P(in->a), P(in->dests[0]), msg));
                break;
            }
            case TC_IROP_PROC_KILL:   /* A=proc, B=signal */
                EMIT(tv_make_abc(TV_PROC_KILL, P(in->a), P(in->b), 0));
                break;
            case TC_IROP_CALL_METHOD: {                           /* interface virtual dispatch */
                int scratch = caller_mr + 1;                      /* funcidx temp (below the arg window; FS_CALL_R reads it before clobbering) */
                EMIT(tv_make_abc(TV_CLASS_GET_METHOD_I, scratch, P(in->a), (int)in->imm));   /* funcidx = obj.gmethods[slot] */
                for (int ai = 0; ai < in->nvals; ai++) {          /* place this + args in the window */
                    /* same BNT discipline as TC_IROP_CALL: 1 = MOV_RR_N (carry the null bit),
                     * 2 = MOV_RR + CLR_NULL (nullable param, provably non-null value). Without
                     * this, every nullable-scalar argument to a METHOD lost its null-ness and
                     * could also inherit a stale bit. */
                    int nb = in->arg_nb ? in->arg_nb[ai] : 0;
                    EMIT(tv_make_abc(nb == 1 ? TV_MOV_RR_N : TV_MOV_RR, wbase + ai, P(in->vals[ai]), 0));
                    if (nb == 2) EMIT(tv_make_ad(TV_CLR_NULL, wbase + ai, 0));
                }
                if (in->ndests > 1) {                             /* tuple result: land at window base, copy out (as CALL) */
                    SAFEPT();
                    EMIT(tv_make_abc(TV_FS_CALL_R, wbase, scratch, 0));
                    EMIT_TUPLE_RESULTS(in);
                } else {
                    int destr = in->ndests > 0 ? P(in->dests[0]) : 0;
                    SAFEPT();
                    EMIT(tv_make_abc(TV_FS_CALL_R, destr, scratch, 0));
                }
                break;
            }
            case TC_IROP_NEG: {                                   /* A=dst, B=src */
                tc_ir_type t = in->type;
                int no = (t.tag == TC_IRT_SCALAR && t.u.scalar == TC_IRS_F32) ? TV_NEG_F
                       : (t.tag == TC_IRT_SCALAR && t.u.scalar == TC_IRS_F64) ? TV_NEG_D : TV_NEG_I;
                EMIT(tv_make_abc(no, P(in->dest), P(in->a), 0));
                break;
            }
            case TC_IROP_NOT:                                     /* logical not: R[dst] = !R[src] */
                EMIT(tv_make_abc(TV_NOT, P(in->dest), P(in->a), 0));
                break;
            case TC_IROP_CAST:                                    /* numeric conversion: C = code */
                EMIT(tv_make_abc(TV_CAST, P(in->dest), P(in->a), (int)in->imm));
                break;
            case TC_IROP_CMP_LT: case TC_IROP_CMP_LE: case TC_IROP_CMP_GT:
            case TC_IROP_CMP_GE: case TC_IROP_CMP_EQ: case TC_IROP_CMP_NE: {
                if (folded_cmp(f, i)) break;                       /* the following BR emits the fused test */
                int d = P(in->dest);                                  /* materialize bool: typev compares test-and-skip */
                EMIT(cmp_word(in, i, rows, phys, 0));              /* if (a cmp b|K) skip next */
                EMIT(tv_make_aj(TV_JMP, 0, 2));                    /* false → +2 to the dest=0 store */
                EMIT(tv_make_ad(TV_MOV_RI, d, 1));                 /* true  → dest = 1 */
                EMIT(tv_make_aj(TV_JMP, 0, 1));                    /*         → skip the dest=0 store */
                EMIT(tv_make_ad(TV_MOV_RI, d, 0));                 /* dest = 0 */
                break;
            }
            default:
                break;   /* method calls / not-yet-emitted aggregates: later slices */
        }
    }
    free(rows);
    #undef EMIT_TUPLE_RESULTS
    #undef EMIT
    #undef FIXUP
    #undef JMP_TO
    #undef P
    #undef SAFEPT
    if (n != predicted) {   /* word-count model drifted from emission — labels/records are corrupt */
        tc_diag_print(TC_RULE_TCE900, "emitter word-count mismatch in '%.*s' (predicted %d, emitted %d)\n",
                f->namelen, f->name, predicted, n);
        free(label_word); free(ir_word); free(fx_at); free(fx_lbl);
        return -1;
    }
    int fr = ir_word ? (ir_word[f->ncode] = n, far_jumps(f, out, outcap, &n, ir_word, label_word, fx_at, fx_lbl, nfx, safept_word, safept_word2)) : -1;
    free(label_word); free(ir_word); free(fx_at); free(fx_lbl);
    if (fr < -1) { cp->nk = nk0; return fr; }
    if (fr < 0) return -1;
    if (cp->nk > 0xFFFF) {   /* a constant key is a 16-bit D field */
        tc_diag_print(TC_RULE_FUNCTION_CONSTANT_LIMIT, "function '%.*s' needs %d constant slots: a function holds at most 65535\n",
                      f->namelen, f->name, cp->nk);
        return -1;
    }
    return n;
}

/* TYPEC_DEBUG_ISEL=1 — read by tests/tools/isel-coverage.sh: a row that never fires over the
 * corpus is dead weight that looks like coverage, and a predicate that refuses everything is
 * invisible to diffgate (OFF and ON agree perfectly when ON does nothing). */
void tc_emit_isel_report(FILE *out) {
    static const struct { int op; const char *name; } rows[] = {
        { TV_LT_I_RI, "LT_I_RI" }, { TV_LT_U_RI, "LT_U_RI" }, { TV_GE_I_RI, "GE_I_RI" }, { TV_GE_U_RI, "GE_U_RI" },
        { TV_LE_I_RI, "LE_I_RI" }, { TV_LE_U_RI, "LE_U_RI" }, { TV_GT_I_RI, "GT_I_RI" }, { TV_GT_U_RI, "GT_U_RI" },
        { TV_EQ_IU_RI, "EQ_IU_RI" }, { TV_NE_IU_RI, "NE_IU_RI" },
        { TV_ADD_IU_RI, "ADD_IU_RI" }, { TV_SUB_IU_RI, "SUB_IU_RI" }, { TV_MUL_IU_RI, "MUL_IU_RI" },
        { TV_DIV_I_RI, "DIV_I_RI" }, { TV_DIV_U_RI, "DIV_U_RI" }, { TV_MOD_I_RI, "MOD_I_RI" }, { TV_MOD_U_RI, "MOD_U_RI" },
        { TV_SHL_RI, "SHL_RI" }, { TV_SHR_I_RI, "SHR_I_RI" }, { TV_SHR_U_RI, "SHR_U_RI" },
        { TV_BAND_RI, "BAND_RI" }, { TV_BOR_RI, "BOR_RI" }, { TV_BXOR_RI, "BXOR_RI" },
        { TV_ADD_F_RI, "ADD_F_RI" }, { TV_SUB_F_RI, "SUB_F_RI" }, { TV_MUL_F_RI, "MUL_F_RI" }, { TV_DIV_F_RI, "DIV_F_RI" }, { TV_MOD_F_RI, "MOD_F_RI" },
        { TV_ADD_D_RI, "ADD_D_RI" }, { TV_SUB_D_RI, "SUB_D_RI" }, { TV_MUL_D_RI, "MUL_D_RI" }, { TV_DIV_D_RI, "DIV_D_RI" }, { TV_MOD_D_RI, "MOD_D_RI" },
        { TV_ARRAY_GET_N_I, "ARRAY_GET_N_I" }, { TV_ARRAY_SET_N_RI, "ARRAY_SET_N_RI" }, { TV_ARRAY_SET_PTR_RI, "ARRAY_SET_PTR_RI" },
        { TV_ARRAY_SET_IR, "ARRAY_SET_IR" }, { TV_ARRAY_SET_II, "ARRAY_SET_II" }, { TV_ARRAY_EXTEND_I, "ARRAY_EXTEND_I" },
        { TV_STR_CAT_S_K, "STR_CAT_S_K" }, { TV_STR_CAT_I_K, "STR_CAT_I_K" }, { TV_STR_CAT_U_K, "STR_CAT_U_K" }, { TV_STR_CAT_F_K, "STR_CAT_F_K" }, { TV_STR_CAT_D_K, "STR_CAT_D_K" },
        { TV_FORII, "FORII" }, { TV_FORIU, "FORIU" }, { TV_FORLI, "FORLI" }, { TV_FORLU, "FORLU" },
    };
    fprintf(out, "[isel]");
    for (size_t i = 0; i < sizeof rows / sizeof rows[0]; i++) fprintf(out, " %s=%d", rows[i].name, isel_fired[rows[i].op]);
    fprintf(out, " | refused:");
    for (int r = 0; r < ISEL_R_COUNT; r++) fprintf(out, " %s=%d", isel_refused_name[r], isel_refused[r]);
    fprintf(out, " | swapped:");
    for (size_t i = 0; i < sizeof rows / sizeof rows[0]; i++) if (isel_swapped[rows[i].op]) fprintf(out, " %s=%d", rows[i].name, isel_swapped[rows[i].op]);
    fprintf(out, "\n");
}
