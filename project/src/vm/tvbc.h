#ifndef TV_BC_H
#define TV_BC_H

#include <stdint.h>
#include <stdbool.h>


typedef uint32_t tv_instruction;

#define BCBIAS_J	0x8000

#define bc_op(i)	((uint8_t)((i)&0xff))
#define bc_a(i)		((uint8_t)(((i)>>8)&0xff))
#define bc_b(i)		((uint8_t)((i)>>24))
#define bc_c(i)		((uint8_t)(((i)>>16)&0xff))
#define bc_d(i)		((uint16_t)((i)>>16))

#define make_abc(op, a, b, c) \
    (((uint32_t)(op) & 0xFF) | ((uint32_t)(a) << 8) | \
     ((uint32_t)(c) << 16) | ((uint32_t)(b) << 24))

#define make_ad(op, a, d) \
    (((uint32_t)(op) & 0xFF) | ((uint32_t)(a) << 8) | ((uint32_t)(d) << 16))

#define make_aj(op, a, d) \
    (((uint32_t)(op) & 0xFF) | ((uint32_t)(a) << 8) | \
     ((uint32_t)((d)+BCBIAS_J) << 16))

typedef enum TVBC {

    MOV_RR = 0,
    MOV_RI,
    MOV_RK_32,
    MOV_RK_64,
    MOV_RG,
    MOV_GR,
    MOV_ZERO,
    MOV_NULL,
    CLR_NULL,
    MOV_RR_N,

    LT_I,
    LT_U,
    LT_F,
    LT_D,
    GE_I,
    GE_U,
    GE_F,
    GE_D,
    LE_I,
    LE_U,
    LE_F,
    LE_D,
    GT_I,
    GT_U,
    GT_F,
    GT_D,
    EQ_IU,
    EQ_F,
    EQ_D,
    NE_IU,
    NE_F,
    NE_D,
    EQ_S,
    NE_S,
    ISTRUE,
    ISFALSE,
    ISTC,
    ISFC,

    LT_I_RI,
    LT_U_RI,
    GE_I_RI,
    GE_U_RI,
    LE_I_RI,
    LE_U_RI,
    GT_I_RI,
    GT_U_RI,
    EQ_IU_RI,
    NE_IU_RI,

    NOT,
    NEG_I,
    NEG_F,
    NEG_D,

    ADD_IU_RR,
    ADD_IU_RI,
    ADD_F_RR,
    ADD_F_RI,
    ADD_D_RR,
    ADD_D_RI,
    SUB_IU_RR,
    SUB_IU_RI,
    SUB_F_RR,
    SUB_F_RI,
    SUB_D_RR,
    SUB_D_RI,
    MUL_IU_RR,
    MUL_IU_RI,
    MUL_F_RR,
    MUL_F_RI,
    MUL_D_RR,
    MUL_D_RI,
    DIV_I_RR,
    DIV_I_RI,
    DIV_U_RR,
    DIV_U_RI,
    DIV_F_RR,
    DIV_F_RI,
    DIV_D_RR,
    DIV_D_RI,
    MOD_I_RR,
    MOD_I_RI,
    MOD_U_RR,
    MOD_U_RI,
    MOD_F_RR,
    MOD_F_RI,
    MOD_D_RR,
    MOD_D_RI,

    SHL_RR,
    SHL_RI,
    SHR_I_RR,
    SHR_I_RI,
    SHR_U_RR,
    SHR_U_RI,

    AND_RR,
    OR_RR,

    BAND_RR,
    BAND_RI,
    BAND_RK,
    BOR_RR,
    BOR_RI,
    BOR_RK,
    BXOR_RR,
    BXOR_RI,
    BXOR_RK,
    BNOT,

    CAST,

    FORII,
    FORIU,
    FORLI,
    FORLU,
    JMP,
    IS_NULL,
    IS_NOT_NULL,

    PREFIX_F,

    STRUCT_ALLOC_I,
    STRUCT_ALLOC_R,
    STRUCT_GET_R,
    STRUCT_GET_I,
    STRUCT_SET_R,
    STRUCT_SET_I,
    STRUCT_SET_PTR_RR,
    STRUCT_SET_PTR_RI,

    STRUCT_GET_NB_I,
    STRUCT_SET_NB_I,
    STRUCT_SET_NB_NN_I,

    CLASS_ALLOC,
    CLASS_GET_R,
    CLASS_GET_I,
    CLASS_SET_R,
    CLASS_SET_I,
    OP_INTERFACE_IS_C_I,
    OP_I_HAS_M_I,
    CLASS_GET_METHOD_R,
    CLASS_GET_METHOD_I,

    CLASS_GET_NB_I,
    CLASS_SET_NB_I,
    CLASS_SET_NB_NN_I,

    ARRAY_ALLOC,
    ARRAY_LENGTH,
    ARRAY_EXTEND_R,
    ARRAY_EXTEND_I,
    ARRAY_EXTEND_V,
    ARRAY_EXTEND_FROM,
    ARRAY_SLICE,
    ARRAY_GET_N_R,
    ARRAY_GET_N_I,
    ARRAY_SET_N_RR,
    ARRAY_SET_N_RI,
    ARRAY_SET_RK,
    ARRAY_SET_IR,
    ARRAY_SET_II,
    ARRAY_SET_IK,
    ARRAY_SET_PTR_RR,
    ARRAY_SET_PTR_RI,

    ARRAY_GET_NB_R,
    ARRAY_SET_NB_RR,
    ARRAY_SET_NB_NN_RR,

    ARRAY_PUSH,
    ARRAY_POP,
    ARRAY_INSERT,
    ARRAY_REMOVE,
    ARRAY_CONCAT,
    ARRAY_INDEX_OF,
    ARRAY_CONTAINS,

    CLOSURE_ALLOC,
    CLOSURE_PUSH_ENV,
    CLOSURE_PUSH_ENV_PTR,
    CLOSURE_CALL,

    CORO_ALLOC,
    CORO_ALLOC_FROM,
    CORO_STATE,
    CORO_CALL,
    CORO_YIELD,
    CORO_RETURN,
    CORO_RESET,
    CORO_FINISH,
    CORO_FN_ALLOC,
    CORO_GET_RET_R,
    CORO_SET_ARG,

    CORO_SET_ARG_NB,
    CORO_GET_RET_NB,

    STR_EALLOC,
    STR_ALLOC,
    STR_BALLOC,
    STR_OP,
    STR_CAT_S_R,
    STR_CAT_S_K,
    STR_CAT_I_R,
    STR_CAT_I_K,
    STR_CAT_U_R,
    STR_CAT_U_K,
    STR_CAT_F_R,
    STR_CAT_F_K,
    STR_CAT_D_R,
    STR_CAT_D_K,
    STR_CAT_PTR_R,

    FFI_CALL_D,
    FFI_CLOSE,

    FS_CALL,
    FS_CALL_R,
    FS_CALL_CL,

    TAILREC,

    FS_RET,
    FS_RET_N,

    PROC_SPAWN,
    PROC_SPAWN_CL,
    PROC_SET_ARG,
    PROC_SET_ARG_CHAN,
    PROC_START,
    PROC_AWAIT,
    PROC_RUN_AWAIT,
    PROC_GET_RET,
    PROC_YIELD,
    PROC_SELF,
    PROC_PID,
    PROC_KILL,
    PROC_GET_ERR,

    PROC_SET_ARG_NB,
    PROC_GET_RET_NB,
    PROC_SET_ARG_PTR,
    PROC_GET_RET_PTR,

    CHAN_NEW,
    CHAN_SEND,
    CHAN_RECV,
    CHAN_CLOSE,
    CHAN_TRY_RECV,
    CHAN_TRY_SEND,
    CHAN_CH_PREFIX,

    SELECT_BEGIN,
    SELECT_ADD_SEND,
    SELECT_ADD_RECV,
    SELECT_WAIT,

    REACTOR_WAIT,

    THROW,
    EXIT,

    PROC_NOTIFY,

    ASK_TOKEN,          /* A = dst: a reply token for this process (pid, generation) */
    ASK_REPLY,          /* A = token, B = value, C = 0 scalar, 1 nullable scalar, 2 exported object, 3 channel:
                         * answer the token's process */
    ASK_WAIT,           /* A = token, B = dst, C = the post's status: park until the answer arrives */

    IMG_ALLOC,          /* A = dst, D = const: a closure image (func, envsize, offset) outside any heap */
    IMG_PUSH,           /* A = image, B = value: the next upvalue, with its null bit */
    CLOSE_ON_DROP,      /* A = object, B = channel: the channel closes when the object is collected */

    MB_POST,            /* A = mailbox, B = status, C = captures; then the body's const index, then the
                         * capture registers four to a word: a `when` body sent without an image */
    SERVE,              /* A = the owned mailbox, B = the owner's value, C = the body register; always followed
                         * by a JMP back to it whose A field is the status register: take the next body and call
                         * it with R[B], the body returning to the JMP; once the mailbox is closed and drained,
                         * go on past both words */
    ASK,                /* MB_POST's words, the reply token as the last capture, always followed by the
                         * ASK_WAIT on that token: mint the token, post the body, then wait inline and go on
                         * past the ASK_WAIT; a post that parks resumes at the ASK_WAIT */
    SHARED_SPAWN,       /* A = dst, B = the mailbox's receiver, C = the thunk; the next word: 1 when the value
                         * is a pointer. Spawns the owner (the VM's own entry) owning the mailbox, starts it,
                         * and puts its process handle in A */

    ARENA_BEGIN,       /* A=channel when C=1; switch to a message allocation context */
    ARENA_END,         /* A=envelope dst, B=result, C=nullable scalar */
    PROC_TRY_AWAIT,    /* A = result register, B = handle, C = status dst; always followed by its PROC_GET_RET*:
                        * a finished child answers as PROC_AWAIT, a running one Running with A zeroed, past both words */
    MOV_RG_N,          /* A = dst, D = global: R[A] = G[D], null bit clear when G[D+1] is non-zero */
    MOV_GR_N,          /* A = src, D = global: G[D] = R[A], G[D+1] = 1 when R[A] is not null */
    UOBJ_EQ,           /* A = dst, B, C = opaque<ptr> wrappers: R[A] = 1 when both are null or both hold the
                        * same native pointer, else 0; never faults on a null wrapper */
    TV_BC_COUNT,        /* the number of opcodes: every value from here to 255 is free, and traps */
    CORRUPTION_255 = 255,
} tv_bc;

#endif
