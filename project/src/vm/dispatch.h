
#ifndef _TV_DISPATCH_H
#define _TV_DISPATCH_H

#include "tv_compat.h"
#include "tvbc.h"
#include "typev.h"
#include <math.h>
#include "tvgc.h"

#ifndef TV_USE_COMPUTED_GOTO
  #if defined(__GNUC__) || defined(__clang__) || defined(__INTEL_COMPILER)
    #define TV_USE_COMPUTED_GOTO 1
  #else
    #define TV_USE_COMPUTED_GOTO 0
  #endif
#endif

#if TV_USE_COMPUTED_GOTO

#define DISPATCH_TABLE                                              \
  static const void* dispatch_table[] = {                           \
 \
    &&L_MOV_RR, &&L_MOV_RI, &&L_MOV_RK_32, &&L_MOV_RK_64, \
    &&L_MOV_RG, &&L_MOV_GR, &&L_MOV_ZERO, &&L_MOV_NULL, \
    &&L_CLR_NULL, &&L_MOV_RR_N, &&L_LT_I, &&L_LT_U, \
    &&L_LT_F, &&L_LT_D, &&L_GE_I, &&L_GE_U, \
    &&L_GE_F, &&L_GE_D, &&L_LE_I, &&L_LE_U, \
    &&L_LE_F, &&L_LE_D, &&L_GT_I, &&L_GT_U, \
    &&L_GT_F, &&L_GT_D, &&L_EQ_IU, &&L_EQ_F, \
    &&L_EQ_D, &&L_NE_IU, &&L_NE_F, &&L_NE_D, \
    &&L_EQ_S, &&L_NE_S, &&L_ISTRUE, &&L_ISFALSE, \
    &&L_ISTC, &&L_ISFC, &&L_LT_I_RI, &&L_LT_U_RI, \
    &&L_GE_I_RI, &&L_GE_U_RI, &&L_LE_I_RI, &&L_LE_U_RI, \
    &&L_GT_I_RI, &&L_GT_U_RI, &&L_EQ_IU_RI, &&L_NE_IU_RI, \
    &&L_NOT, &&L_NEG_I, &&L_NEG_F, &&L_NEG_D, \
    &&L_ADD_IU_RR, &&L_ADD_IU_RI, &&L_ADD_F_RR, &&L_ADD_F_RI, \
    &&L_ADD_D_RR, &&L_ADD_D_RI, &&L_SUB_IU_RR, &&L_SUB_IU_RI, \
    &&L_SUB_F_RR, &&L_SUB_F_RI, &&L_SUB_D_RR, &&L_SUB_D_RI, \
    &&L_MUL_IU_RR, &&L_MUL_IU_RI, &&L_MUL_F_RR, &&L_MUL_F_RI, \
    &&L_MUL_D_RR, &&L_MUL_D_RI, &&L_DIV_I_RR, &&L_DIV_I_RI, \
    &&L_DIV_U_RR, &&L_DIV_U_RI, &&L_DIV_F_RR, &&L_DIV_F_RI, \
    &&L_DIV_D_RR, &&L_DIV_D_RI, &&L_MOD_I_RR, &&L_MOD_I_RI, \
    &&L_MOD_U_RR, &&L_MOD_U_RI, &&L_MOD_F_RR, &&L_MOD_F_RI, \
    &&L_MOD_D_RR, &&L_MOD_D_RI, &&L_SHL_RR, &&L_SHL_RI, \
    &&L_SHR_I_RR, &&L_SHR_I_RI, &&L_SHR_U_RR, &&L_SHR_U_RI, \
    &&L_AND_RR, &&L_OR_RR, &&L_BAND_RR, &&L_BAND_RI, \
    &&L_BAND_RK, &&L_BOR_RR, &&L_BOR_RI, &&L_BOR_RK, \
    &&L_BXOR_RR, &&L_BXOR_RI, &&L_BXOR_RK, &&L_BNOT, \
    &&L_CAST, &&L_FORII, &&L_FORIU, &&L_FORLI, &&L_FORLU, &&L_JMP, \
    &&L_IS_NULL, &&L_IS_NOT_NULL, &&L_PREFIX_F, &&L_STRUCT_ALLOC_I, \
    &&L_STRUCT_ALLOC_R, &&L_STRUCT_GET_R, &&L_STRUCT_GET_I, &&L_STRUCT_SET_R, \
    &&L_STRUCT_SET_I, &&L_STRUCT_SET_PTR_RR, &&L_STRUCT_SET_PTR_RI, &&L_STRUCT_GET_NB_I, \
    &&L_STRUCT_SET_NB_I, &&L_STRUCT_SET_NB_NN_I, &&L_CLASS_ALLOC, &&L_CLASS_GET_R, \
    &&L_CLASS_GET_I, &&L_CLASS_SET_R, &&L_CLASS_SET_I, &&L_OP_INTERFACE_IS_C_I, \
    &&L_OP_I_HAS_M_I, &&L_CLASS_GET_METHOD_R, &&L_CLASS_GET_METHOD_I, &&L_CLASS_GET_NB_I, \
    &&L_CLASS_SET_NB_I, &&L_CLASS_SET_NB_NN_I, &&L_ARRAY_ALLOC, &&L_ARRAY_LENGTH, \
    &&L_ARRAY_EXTEND_R, &&L_ARRAY_EXTEND_I, &&L_ARRAY_EXTEND_V, &&L_ARRAY_EXTEND_FROM, &&L_ARRAY_SLICE, \
    &&L_ARRAY_GET_N_R, &&L_ARRAY_GET_N_I, &&L_ARRAY_SET_N_RR, &&L_ARRAY_SET_N_RI, \
    &&L_ARRAY_SET_RK, &&L_ARRAY_SET_IR, &&L_ARRAY_SET_II, &&L_ARRAY_SET_IK, \
    &&L_ARRAY_SET_PTR_RR, &&L_ARRAY_SET_PTR_RI, &&L_ARRAY_GET_NB_R, &&L_ARRAY_SET_NB_RR, \
    &&L_ARRAY_SET_NB_NN_RR, &&L_ARRAY_PUSH, &&L_ARRAY_POP, &&L_ARRAY_INSERT, \
    &&L_ARRAY_REMOVE, &&L_ARRAY_CONCAT, &&L_ARRAY_INDEX_OF, &&L_ARRAY_CONTAINS, \
    &&L_CLOSURE_ALLOC, &&L_CLOSURE_PUSH_ENV, &&L_CLOSURE_PUSH_ENV_PTR, &&L_CLOSURE_CALL, \
    &&L_CORO_ALLOC, &&L_CORO_ALLOC_FROM, &&L_CORO_STATE, &&L_CORO_CALL, \
    &&L_CORO_YIELD, &&L_CORO_RETURN, &&L_CORO_RESET, &&L_CORO_FINISH, \
    &&L_CORO_FN_ALLOC, &&L_CORO_GET_RET_R, &&L_CORO_SET_ARG, &&L_CORO_SET_ARG_NB, \
    &&L_CORO_GET_RET_NB, &&L_STR_EALLOC, &&L_STR_ALLOC, &&L_STR_BALLOC, \
    &&L_STR_OP, &&L_STR_CAT_S_R, &&L_STR_CAT_S_K, &&L_STR_CAT_I_R, \
    &&L_STR_CAT_I_K, &&L_STR_CAT_U_R, &&L_STR_CAT_U_K, &&L_STR_CAT_F_R, \
    &&L_STR_CAT_F_K, &&L_STR_CAT_D_R, &&L_STR_CAT_D_K, &&L_STR_CAT_PTR_R, \
    &&L_FFI_CALL_D, &&L_FFI_CLOSE, &&L_FS_CALL, \
    &&L_FS_CALL_R, &&L_FS_CALL_CL, &&L_TAILREC, &&L_FS_RET, \
    &&L_FS_RET_N, &&L_PROC_SPAWN, &&L_PROC_SPAWN_CL, &&L_PROC_SET_ARG, \
    &&L_PROC_SET_ARG_CHAN, &&L_PROC_START, &&L_PROC_AWAIT, &&L_PROC_RUN_AWAIT, \
    &&L_PROC_GET_RET, &&L_PROC_YIELD, &&L_PROC_SELF, &&L_PROC_PID, \
    &&L_PROC_KILL, &&L_PROC_GET_ERR, \
    &&L_PROC_SET_ARG_NB, &&L_PROC_GET_RET_NB, &&L_PROC_SET_ARG_PTR, &&L_PROC_GET_RET_PTR, \
    &&L_CHAN_NEW, &&L_CHAN_SEND, &&L_CHAN_RECV, &&L_CHAN_CLOSE, \
    &&L_CHAN_TRY_RECV, &&L_CHAN_TRY_SEND, &&L_CHAN_CH_PREFIX, &&L_SELECT_BEGIN, \
    &&L_SELECT_ADD_SEND, &&L_SELECT_ADD_RECV, &&L_SELECT_WAIT, &&L_REACTOR_WAIT, \
    &&L_THROW, &&L_EXIT, &&L_PROC_NOTIFY, \
    &&L_ASK_TOKEN, &&L_ASK_REPLY, &&L_ASK_WAIT, &&L_IMG_ALLOC, \
    &&L_IMG_PUSH, &&L_CLOSE_ON_DROP, \
    &&L_MB_POST, &&L_SERVE, &&L_ASK, &&L_SHARED_SPAWN, \
    &&L_ARENA_BEGIN, &&L_ARENA_END, &&L_PROC_TRY_AWAIT, &&L_MOV_RG_N, \
    &&L_MOV_GR_N, &&L_UOBJ_EQ, \
    /* TV_BC_COUNT to 255: free values, all traps */ \
    &&L_CORRUPTION, &&L_CORRUPTION, &&L_CORRUPTION, &&L_CORRUPTION, &&L_CORRUPTION, \
  };                                                                \
  _Static_assert(TV_BC_COUNT + 5 == 256 &&                        \
                 sizeof dispatch_table == 256 * sizeof(void*),      \
                 "dispatch_table: one entry per opcode, then a trap per free value");

#define FETCH()     inst = *pc++

#ifdef TV_CRASH_TRACE
extern _Thread_local volatile const uint32_t* g_tv_dbg_pc;
extern _Thread_local void* volatile g_tv_dbg_core;
void tv_dbg_step(void* core, const uint32_t* curpc);
#define TV_CRASH_REC()  do { g_tv_dbg_core = (void*)core; tv_dbg_step((void*)core, pc - 1); g_tv_dbg_pc = pc - 1; } while(0)
#else
#define TV_CRASH_REC()  do {} while(0)
#endif

#define DISPATCH()  { \
    FETCH(); \
    TV_CRASH_REC(); \
    goto *dispatch_table[bc_op(inst)]; \
}

#define DISPATCH_BEGIN()  DISPATCH()

#define NEXT  do { \
    if (__builtin_expect(core->single_step, 0)) { \
        core->single_step = 0; \
        core->resume_pc = pc; \
        return TV_SINGLE_STEP; \
    } \
    DISPATCH(); \
} while(0)

#define TARGET(op) L_##op

#else

#define DISPATCH_TABLE

#define DISPATCH_BEGIN() \
  dispatch_loop: \
    FETCH(); \
    switch (bc_op(inst)) {

#define FETCH()    inst = *pc++

#define NEXT  do { \
    if (__builtin_expect(core->single_step, 0)) { \
        core->single_step = 0; \
        core->resume_pc = pc; \
        return TV_SINGLE_STEP; \
    } \
    goto dispatch_loop; \
} while(0)

#define TARGET(op) case op

#endif

static inline uint64_t get_constant_64(uint32_t* base, uint16_t offset) {
    uint32_t lo = base[-offset];
    uint32_t hi = base[-offset - 1];
    return ((uint64_t)hi << 32) | lo;
}

#endif
