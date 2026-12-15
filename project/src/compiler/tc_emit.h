/**
 * tc_emit.h - IR → typev bytecode instruction encoding.
 *
 * Emits the 32-bit little-endian instruction words of the typev VM. The opcode numbers
 * below are an ABI: a positional enum kept in lockstep with tvbc.h and its 256-entry
 * dispatch table, verified by tests/tools/audit/opcode-drift.sh. tvbc.h is the ground truth.
 *
 * Instruction formats (tvbc.h), 32-bit word, byte0 = opcode:
 *   ABC: OP | A<<8 | C<<16 | B<<24   (gotcha: C is byte2, B is byte3 — do not transpose)
 *   AD : OP | A<<8 | D<<16           (D is u16)
 *   AJ : AD with D stored as (j + 0x8000)
 */
#ifndef TC_EMIT_H
#define TC_EMIT_H

#include "tc_ir.h"

#include <stdint.h>
#include <stdio.h>

/* verified typev opcodes (subset; see tvbc.h) */
enum {
    TV_MOV_RR = 0, TV_MOV_RI = 1, TV_MOV_RK_32 = 2, TV_MOV_RK_64 = 3, TV_MOV_RG = 4, TV_MOV_GR = 5, TV_MOV_ZERO = 6,
    TV_LT_I = 10, TV_LT_U = 11, TV_LT_F = 12, TV_LT_D = 13,
    TV_GE_I = 14, TV_GE_U = 15, TV_GE_F = 16, TV_GE_D = 17,
    TV_LE_I = 18, TV_LE_U = 19, TV_LE_F = 20, TV_LE_D = 21,
    TV_GT_I = 22, TV_GT_U = 23, TV_GT_F = 24, TV_GT_D = 25,
    TV_EQ_IU = 26, TV_EQ_F = 27, TV_EQ_D = 28, TV_NE_IU = 29, TV_NE_F = 30, TV_NE_D = 31,
    TV_EQ_S = 32, TV_NE_S = 33,                                 /* string value (in)equality (test-and-skip) */
    TV_ISTRUE = 34, TV_ISFALSE = 35,
    TV_ISTC = 36, TV_ISFC = 37,                                /* test-and-copy (LuaJIT): if R[b] truthy/falsy: R[a]=R[b], skip next */
    TV_MOV_NULL = 7, TV_CLR_NULL = 8, TV_MOV_RR_N = 9, TV_IS_NULL = 110,   /* BNT null-register ops */
    TV_STR_ALLOC = 181,
    TV_STR_BALLOC = 182,                                       /* A=dst, B=byte[] reg, C=mode (0 repair, 1 validate-or-null) */
    TV_STR_OP = 183,                                           /* A=(mode<<6)|sub, B=dst, C=src (unary mode 0) */
    /* string concat, one opcode per RHS type -- named, never `S_R + 2*variant`: the interleaved layout
     * is a coincidence of tvbc.h that a renumber would break silently. _R: C = rhs register;
     * _K: C = const-pool KEY (string index / int32 / uint32 / f32 bits / f64 lo,hi). */
    TV_STR_CAT_S_R = 184, TV_STR_CAT_S_K = 185, TV_STR_CAT_I_R = 186, TV_STR_CAT_I_K = 187,
    TV_STR_CAT_U_R = 188, TV_STR_CAT_U_K = 189, TV_STR_CAT_F_R = 190, TV_STR_CAT_F_K = 191,
    TV_STR_CAT_D_R = 192, TV_STR_CAT_D_K = 193, TV_STR_CAT_PTR_R = 194,
    TV_FFI_CALL_D = 195,                                       /* A=arg/result base reg, D=ffi table index (dispatch-verified; tvbc.h comment is stale) */
    TV_PROC_SPAWN = 203, TV_PROC_SPAWN_CL = 204, TV_PROC_SET_ARG = 205, TV_PROC_SET_ARG_CHAN = 206, TV_PROC_START = 207,   /* processes (dispatch-verified) */
    TV_EXIT = 233,                                             /* A=code reg: the calling process ends with that code (main: the program's status) */
    TV_PROC_AWAIT = 208, TV_PROC_RUN_AWAIT = 209, TV_PROC_GET_RET = 210,   /* PROC_AWAIT waits (process started eagerly); RUN_AWAIT starts+waits */
    TV_PROC_GET_ERR = 215,   /* A=proc, B=error-code dst, C=error-msg dst */
    TV_PROC_PID = 213,                                         /* A=dest, B=process handle (v20; C fallback on x86) */
    TV_TAILREC = 200,                                          /* A=nargs, D=constpool(funcidx) — frame-reusing self tail call */
    TV_ARRAY_EXTEND_V = 140,                                   /* A=arr, B=newLen, C=prototype value (fills NEW slots) */
    TV_PROC_SET_ARG_NB = 216,                                   /* A=proc, B=src, C=slot: SET_ARG + transfer the null bit cross-regfile */
    TV_PROC_GET_RET_NB = 217,                                   /* A=dst, B=proc: GET_RET + restore the null bit from the child's result_is_null */
    TV_PROC_SET_ARG_PTR = 218, TV_PROC_GET_RET_PTR = 219,   /* GC-pointer arg/ret: export/adopt across process heaps */
    TV_PROC_KILL = 214,      /* A=proc, B=signal/error code */
    TV_PROC_YIELD = 211,     /* no operands: cooperative yield (TV_PREEMPT to the scheduler; no-op standalone) */
    TV_PROC_SELF = 212,      /* A=dst (pid of the current process) */
    TV_PROC_NOTIFY = 234,    /* A=target handle, B=exit channel, C=status dst */
    TV_ASK_TOKEN = 235,      /* A=token dst */
    TV_ASK_REPLY = 236,      /* A=token, B=value, C=0 scalar, 1 nullable scalar, 2 exported object, 3 channel */
    TV_ASK_WAIT = 237,       /* A=token, B=value dst, C=the post's status */
    TV_IMG_ALLOC = 238,      /* A=dst, D=const (same pair as CLOSURE_ALLOC): a closure image outside any heap */
    TV_IMG_PUSH = 239,       /* A=image, B=value: the next upvalue */
    TV_CLOSE_ON_DROP = 240,  /* A=object, B=channel: the channel closes when the object is collected */
    TV_MB_POST = 241,        /* A=mailbox, B=status, C=captures; then the body's const index word, then the
                              * capture registers four to a word: a `when` body sent without building it */
    TV_ASK = 243,            /* MB_POST's words, the token as last capture; then its ASK_WAIT, run inline */
    TV_SHARED_SPAWN = 244,   /* A=dst, B=mailbox receiver, C=thunk; then a word: 1 when the value is a pointer */
    TV_SERVE = 242,          /* A=mailbox, B=the owner's value, C=body register; then a JMP back to it, A=status register */
    TV_ARENA_BEGIN = 245, TV_ARENA_END = 246,
    TV_MOV_RG_N = 248, TV_MOV_GR_N = 249,   /* A=reg, D=global: slot D+1 is 1 when the value is present */
    TV_UOBJ_EQ = 250,        /* A=dst, B, C = opaque<ptr> wrappers: 1 when both null or both hold the same native pointer */
    TV_PROC_TRY_AWAIT = 247, /* PROC_AWAIT's operands; a running child: status Running, result zero, its result read skipped */
    TV_CHAN_NEW = 220, TV_CHAN_SEND = 221, TV_CHAN_RECV = 222, TV_CHAN_CLOSE = 223,   /* channels (dispatch-verified) */
    TV_CHAN_TRY_RECV = 224, TV_CHAN_TRY_SEND = 225,   /* non-blocking variants (TRY_SEND operands: A=chan, B=value, C=status) */
    TV_CHAN_CH_PREFIX = 226,   /* prefix modifier for the NEXT instruction; A = mode.
                                * mode 0 = the payload IS a tv_channel (bump its refcount);
                                * mode 1 = the payload is any other GC-allocated object in the
                                * sender's per-process arena (struct/variant/class/array/string) —
                                * allocates an export handle so the sender's GC pins it in flight
                                * and the receiver holds a TRACKED foreign reference rather than a
                                * raw pointer into another process' heap. Sending such a payload
                                * WITHOUT the prefix corrupts it.
                                * mode 2 = the payload is a nullable basic: its null flag travels
                                * with the value. */
    TV_SELECT_BEGIN = 227, TV_SELECT_ADD_SEND = 228, TV_SELECT_ADD_RECV = 229, TV_SELECT_WAIT = 230,   /* select (dispatch-verified) */
    TV_NOT = 48, TV_NEG_I = 49, TV_NEG_F = 50, TV_NEG_D = 51,   /* A=dst, B=src */
    TV_CAST = 104,                                              /* A=dst, B=src, C=conversion code */
    TV_FORII = 105,                                             /* A=iter (R[a],R[a+1]=limit,R[a+2]=step), J: skip if !((i64)iter < limit) — epoch v0 */
    TV_FORIU = 106,                                             /* unsigned entry check */
    TV_FORLI = 107,                                             /* back-edge: iter+=step; if ((i64)iter<limit) pc+=J (+safepoint) */
    TV_FORLU = 108,                                             /* unsigned back-edge — typec emits none of the four yet (plan §2b) */
    TV_OP_INTERFACE_IS_C_I = 129,                               /* A=obj, D=classUid; skip next if obj is that class */
    TV_OP_I_HAS_M_I = 130,                                      /* A=obj, D=method NAME id; skip next if the class's method-name bitmap has it */
    TV_ADD_IU_RR = 52, TV_ADD_F_RR = 54, TV_ADD_D_RR = 56,
    TV_SUB_IU_RR = 58, TV_SUB_F_RR = 60, TV_SUB_D_RR = 62,
    TV_MUL_IU_RR = 64, TV_MUL_F_RR = 66, TV_MUL_D_RR = 68,
    TV_DIV_I_RR = 70, TV_DIV_U_RR = 72, TV_DIV_F_RR = 74, TV_DIV_D_RR = 76,
    TV_MOD_I_RR = 78, TV_MOD_U_RR = 80,
    TV_SHL_RR = 86, TV_SHR_I_RR = 88, TV_SHR_U_RR = 90,
    TV_BAND_RR = 94, TV_BOR_RR = 97, TV_BXOR_RR = 100,
    TV_JMP = 109,
    TV_CLASS_ALLOC = 124,                                /* A=dst, D=K(shape id via const pool) */
    TV_CLASS_GET_I = 126,                                /* A=dst, B=class, C=field index */
    TV_CLASS_SET_I = 128,                                /* A=val, B=class, C=field index (barrier auto via ptrbm) */
    TV_CLASS_GET_METHOD_I = 132,                         /* A=dst(funcidx), B=class, C=method slot (immediate; 124 is the _R variant) */
    TV_CLASS_GET_NB_I = 133, TV_CLASS_SET_NB_I = 134, TV_CLASS_SET_NB_NN_I = 135,   /* nullable-scalar class fields */
    TV_STRUCT_GET_NB_I = 121, TV_STRUCT_SET_NB_I = 122, TV_STRUCT_SET_NB_NN_I = 123, /* nullable-scalar struct fields */
    TV_FS_CALL_R = 198,                                  /* A=dest, B=funcidx reg (indirect call) */
    TV_STRUCT_ALLOC_I = 113,                             /* A=dst, D=K(shape id via const pool) */
    TV_STRUCT_GET_I = 116,                               /* A=dst, B=struct, C=slot */
    TV_STRUCT_SET_I = 118,                               /* A=val, B=struct, C=slot (scalar) */
    TV_STRUCT_SET_PTR_RR = 119,                          /* A=val, B=struct, C=slot reg (ptr + write barrier) */
    TV_STRUCT_SET_PTR_RI = 120,                          /* A=val, B=struct, C=slot imm (ptr + write barrier) */
    TV_ARRAY_ALLOC = 136, TV_ARRAY_LENGTH = 137,         /* ALLOC: A=dst,B=len,C=(esize<<1)|isptr */
    TV_ARRAY_PUSH = 156, TV_ARRAY_POP = 157,             /* PUSH: A=arr,B=val.  POP: A=dst,B=arr */
    TV_ARRAY_SLICE = 142,                                /* A=dst, B=src, C=start reg (C,C+1 = start,end) */
    TV_ARRAY_EXTEND_R = 138,                             /* resize: A=arr, B=newLen reg (may grow → alloc) */
    TV_ARRAY_EXTEND_FROM = 141,                          /* copyFrom: A=dst arr, B=src arr, C=start idx */
    TV_ARRAY_INSERT = 158, TV_ARRAY_REMOVE = 159,        /* INSERT: A=arr,B=idx,C=val.  REMOVE: A=dst,B=arr,C=idx */
    TV_ARRAY_CONCAT = 160,                               /* A=dst, B=arr1, C=arr2 (allocates) */
    TV_ARRAY_INDEX_OF = 161, TV_ARRAY_CONTAINS = 162,    /* A=dst, B=arr, C=needle val */
    TV_ARRAY_GET_N_R = 143,                              /* A=dst, B=arr, C=idx */
    TV_ARRAY_SET_N_RR = 145,                             /* A=arr, B=idx, C=val (scalar) */
    TV_ARRAY_SET_PTR_RR = 151,                           /* A=arr, B=idx, C=val (ptr + write barrier) */
    TV_ARRAY_GET_NB_R = 153, TV_ARRAY_SET_NB_RR = 154, TV_ARRAY_SET_NB_NN_RR = 155,   /* nullable-scalar elements */
    TV_CLOSURE_ALLOC = 163,                                    /* A=dst, D=K(func idx @ -D, packed(envsize|offset<<8) @ -(D+1)) */
    TV_CORO_SET_ARG = 177, TV_CORO_SET_ARG_NB = 178,   /* A=coro, B=src, C=param slot (before CORO_CALL) */
    TV_CORO_ALLOC_FROM = 168, TV_CORO_CALL = 170, TV_CORO_YIELD = 171, TV_CORO_GET_RET_R = 176, TV_CORO_GET_RET_NB = 179,   /* coroutines (dispatch-verified) */
    TV_THROW = 232,                                            /* A=error-message string reg, B=exit code (0: a `throw`) */
    TV_MOD_F_RR = 82, TV_MOD_D_RR = 84,                        /* float / double modulo (fmod semantics) */
    TV_CORO_STATE = 169,                                       /* A=dst, B=coroutine (state 0..3 as u64) */
    TV_CORO_RETURN = 172,                                      /* terminating yield: same as YIELD but marks Completed */
    TV_CLOSURE_PUSH_ENV = 164,                                 /* A=closure, B=value (append upvalue; copies BNT bit) */
    TV_CLOSURE_PUSH_ENV_PTR = 165,                             /* A=closure, B=ptr value (ptr flag + GC write barrier) */
    TV_FS_CALL = 197, TV_FS_CALL_CL = 199, TV_FS_RET = 201, TV_FS_RET_N = 202,  /* _N carries the return null bit */
    /* Immediate / constant-pool forms selected by TC_OPT_ISEL (tc_emit.c). _RI: C = 8-bit
     * immediate, SIGN-extended except DIV_U/MOD_U/shifts (zero-extended; shifts mask & 63);
     * _RK: D = const-pool key, and the op is IN PLACE (R[a] op= K — no B operand). Values are
     * positional in tvbc.h/dispatch.h and verified against both by
     * tests/tools/audit/opcode-drift.sh. Pairings are explicit switches in tc_emit.c — never
     * arithmetic on these numbers: LT_I+1 is LT_U. */
    TV_LT_I_RI = 38, TV_LT_U_RI = 39, TV_GE_I_RI = 40, TV_GE_U_RI = 41,
    TV_LE_I_RI = 42, TV_LE_U_RI = 43, TV_GT_I_RI = 44, TV_GT_U_RI = 45,
    TV_EQ_IU_RI = 46, TV_NE_IU_RI = 47,
    TV_ADD_IU_RI = 53, TV_ADD_F_RI = 55, TV_ADD_D_RI = 57,
    TV_SUB_IU_RI = 59, TV_SUB_F_RI = 61, TV_SUB_D_RI = 63,
    TV_MUL_IU_RI = 65, TV_MUL_F_RI = 67, TV_MUL_D_RI = 69,
    TV_DIV_I_RI = 71, TV_DIV_U_RI = 73, TV_DIV_F_RI = 75, TV_DIV_D_RI = 77,
    TV_MOD_I_RI = 79, TV_MOD_U_RI = 81, TV_MOD_F_RI = 83, TV_MOD_D_RI = 85,
    TV_SHL_RI = 87, TV_SHR_I_RI = 89, TV_SHR_U_RI = 91,
    TV_BAND_RI = 95, TV_BAND_RK = 96, TV_BOR_RI = 98, TV_BOR_RK = 99, TV_BXOR_RI = 101, TV_BXOR_RK = 102,
    /* Immediate-INDEX array forms (isel stage F): the index or the value rides the C/B byte, zero-extended
     * (0..255); bounds are still checked at runtime and the pointer store keeps its write barrier. */
    TV_ARRAY_GET_N_I = 144,                             /* A=dst, B=arr, C=index (imm) */
    TV_ARRAY_SET_N_RI = 146, TV_ARRAY_SET_PTR_RI = 152,   /* A=arr, B=index (imm), C=val reg; PTR keeps the barrier */
    TV_ARRAY_SET_IR = 148,                              /* A=arr, B=index reg, C=value (imm, zero-extended) */
    TV_ARRAY_SET_II = 149,                              /* A=arr, B=index (imm), C=value (imm) */
    TV_ARRAY_EXTEND_I = 139                            /* A=arr, B=new length (imm) -- allocates: a safepoint */
};

#define TV_BCBIAS_J 0x8000

/* 32-bit instruction-word builders (tvbc.h make_abc/make_ad/make_aj) */
static inline uint32_t tv_make_abc(uint32_t op, uint32_t a, uint32_t b, uint32_t c) {
    return (op & 0xFF) | ((a & 0xFF) << 8) | ((c & 0xFF) << 16) | ((b & 0xFF) << 24);
}
static inline uint32_t tv_make_ad(uint32_t op, uint32_t a, uint32_t d) {
    return (op & 0xFF) | ((a & 0xFF) << 8) | ((d & 0xFFFF) << 16);
}
static inline uint32_t tv_make_aj(uint32_t op, uint32_t a, int32_t j) {
    return tv_make_ad(op, a, (uint32_t)(j + TV_BCBIAS_J));
}

/* Per-function constant pool. Slots are referenced by a 1-based key `k` (the D operand of
 * MOV_RK/FS_CALL): the VM reads `const_base[-k]`. The loader lays out `[constPool | code]`
 * with `base = mem + nk`, so key `k` ↔ file slot `nk - k`; thus the file pool is the key
 * list emitted in REVERSE (`tc_constpool_write`). 64-bit consts take two keys: lo @ k, hi @ k+1. */
typedef struct { uint32_t *k; int nk, cap; } tc_constpool;

int  tc_constpool_add32(tc_constpool *cp, uint32_t v);    /* returns key k (>=1) */
int  tc_constpool_add64(tc_constpool *cp, uint64_t v);    /* returns key k of the lo word */
void tc_constpool_free(tc_constpool *cp);

/* Emit `f`'s instructions as typev words into `out`, `outcap` words long. Returns -2 - n when `out`
 * is shorter than the n words needed (`cp` is left as it was; call again with n words), -1 on failure.
 * `phys` is the vreg→physical-register map from tc_regalloc. Wide constants are added to `cp`
 * (loaded via MOV_RK). Direct calls resolve the callee's function index via `prog` and place
 * args in the register window above `caller_mr` (typev's FRAME_STRIDE convention). `struct_base`
 * is this function's first global struct-shape index (each STRUCT_ALLOC consumes the next);
 * `class_base` likewise for CLASS_ALLOC. Otherwise returns the word count.
 * `safept_word2` (also sized f->ncode, may be NULL) carries a SECOND safepoint word for the
 * same IR instruction. A multi-word lowering can have its ALLOCATING opcode at a later word than
 * its first — `spawn` ends in PROC_START, which sets typev's `gc_saved_pc` to its OWN pc, so a
 * later collection looks the map up THERE. With no entry the lookup returns NULL and typev skips
 * the whole frame, leaving every live object in it unrooted.
 * If `safept_word` is non-NULL (sized f->ncode), it receives each instruction's GC safepoint
 * word offset (the alloc/call opcode the VM looks up during a collection), or -1 if none.
 * `dead_vreg` (sized f->nregs, may be NULL) receives a 1 for every vreg whose defining CONST
 * instruction selection deleted: its register is never written, so the GC map must not name it
 * (a deleted string literal is a POINTER vreg -- left in the bitmap it would mark whatever stale
 * word its register holds). */
extern const int *tc_emit_struct_map, *tc_emit_class_map;   /* site-ordinal → deduped shape index (set by the writer; NULL = identity) */
int tc_emit_func(const tc_ir_func *f, const uint8_t *phys, uint32_t *out, int outcap,
                 tc_constpool *cp, int caller_mr, const tc_ir_program *prog, int struct_base, int class_base, int str_base,
                 int *safept_word, int *safept_word2, uint8_t *dead_vreg);

/* TYPEC_DEBUG_ISEL=1: per-opcode counts of the immediate forms selected this process, and
 * the candidates refused by reason. Emission is sequential, so the counters are plain. */
void tc_emit_isel_report(FILE *out);

#endif /* TC_EMIT_H */
