
#include "tvdisasm.h"
#include "tvbc.h"
#include "tv_str_ops.h"
#include "tvloader.h"
#include <stdio.h>
#include <inttypes.h>
#include <string.h>


int tv_disasm_show_gcmaps = 0;

struct tv_opinfo;
typedef void (*disasm_print_fn)(uint8_t a, uint8_t b, uint8_t c, uint16_t d,
                                tv_loaded_program* prog, tv_loaded_function* fn,
                                uint32_t pc, uint8_t op);


static void print_ar_br_cr(uint8_t a, uint8_t b, uint8_t c, uint16_t d,
                            tv_loaded_program* prog, tv_loaded_function* fn,
                            uint32_t pc, uint8_t op) {
    (void)d; (void)prog; (void)fn; (void)pc; (void)op;
    printf("r%-3u  r%-3u  r%-3u", a, b, c);
}

static void print_ar_br_ci(uint8_t a, uint8_t b, uint8_t c, uint16_t d,
                            tv_loaded_program* prog, tv_loaded_function* fn,
                            uint32_t pc, uint8_t op) {
    (void)d; (void)prog; (void)fn; (void)pc; (void)op;
    printf("r%-3u  r%-3u  #%-3d", a, b, (int8_t)c);
}

static void print_ar_br_ck(uint8_t a, uint8_t b, uint8_t c, uint16_t d,
                            tv_loaded_program* prog, tv_loaded_function* fn,
                            uint32_t pc, uint8_t op) {
    (void)d; (void)pc; (void)op;
    uint32_t val = TV_FN_KBASE(prog, fn)[-(int32_t)c];
    printf("r%-3u  r%-3u  K[%u]=%u", a, b, c, val);
}

static void print_ar_bk_ci(uint8_t a, uint8_t b, uint8_t c, uint16_t d,
                            tv_loaded_program* prog, tv_loaded_function* fn,
                            uint32_t pc, uint8_t op) {
    (void)d; (void)pc; (void)op;
    uint32_t val = TV_FN_KBASE(prog, fn)[-(int32_t)b];
    printf("r%-3u  K[%u]=%u  #%-3d", a, b, val, (int8_t)c);
}

static void print_ar_bk_cr(uint8_t a, uint8_t b, uint8_t c, uint16_t d,
                            tv_loaded_program* prog, tv_loaded_function* fn,
                            uint32_t pc, uint8_t op) {
    (void)d; (void)pc; (void)op;
    uint32_t val = TV_FN_KBASE(prog, fn)[-(int32_t)b];
    printf("r%-3u  K[%u]=%u  r%-3u", a, b, val, c);
}

static void print_ar_br_cu(uint8_t a, uint8_t b, uint8_t c, uint16_t d,
                            tv_loaded_program* prog, tv_loaded_function* fn,
                            uint32_t pc, uint8_t op) {
    (void)d; (void)prog; (void)fn; (void)pc; (void)op;
    printf("r%-3u  r%-3u  #%-3u", a, b, c);
}

static void print_ar_bu_cr(uint8_t a, uint8_t b, uint8_t c, uint16_t d,
                            tv_loaded_program* prog, tv_loaded_function* fn,
                            uint32_t pc, uint8_t op) {
    (void)d; (void)prog; (void)fn; (void)pc; (void)op;
    printf("r%-3u  #%-3u  r%-3u", a, b, c);
}

static void print_ar_bu_cu(uint8_t a, uint8_t b, uint8_t c, uint16_t d,
                            tv_loaded_program* prog, tv_loaded_function* fn,
                            uint32_t pc, uint8_t op) {
    (void)d; (void)prog; (void)fn; (void)pc; (void)op;
    printf("r%-3u  #%-3u  #%-3u", a, b, c);
}

static void print_ad(uint8_t a, uint8_t b, uint8_t c, uint16_t d,
                     tv_loaded_program* prog, tv_loaded_function* fn,
                     uint32_t pc, uint8_t op) {
    (void)b; (void)c; (void)prog; (void)fn; (void)pc; (void)op;
    printf("r%-3u  d=%-5u", a, d);
}

static void print_aj(uint8_t a, uint8_t b, uint8_t c, uint16_t d,
                     tv_loaded_program* prog, tv_loaded_function* fn,
                     uint32_t pc, uint8_t op) {
    (void)b; (void)c; (void)prog; (void)fn; (void)op;
    int16_t j = (int16_t)(d - BCBIAS_J);
    printf("r%-3u  j=%-5d", a, j);
    printf("  ; -> pc %d", (int)pc + 1 + j);
}

static void print_none(uint8_t a, uint8_t b, uint8_t c, uint16_t d,
                       tv_loaded_program* prog, tv_loaded_function* fn,
                       uint32_t pc, uint8_t op) {
    (void)a; (void)b; (void)c; (void)d; (void)prog; (void)fn; (void)pc; (void)op;
}

typedef struct {
    const char* name;
    disasm_print_fn print;
} tv_opinfo;

static const tv_opinfo opinfo[] = {
    [MOV_RR]       = { "MOV_RR",       print_ar_br_cr },
    [MOV_RI]       = { "MOV_RI",       print_ad  },
    [MOV_RK_32]    = { "MOV_RK_32",    print_ad  },
    [MOV_RK_64]    = { "MOV_RK_64",    print_ad  },
    [MOV_RG]       = { "MOV_RG",       print_ad  },
    [MOV_GR]       = { "MOV_GR",       print_ad  },
    [MOV_RG_N]     = { "MOV_RG_N",     print_ad  },
    [MOV_GR_N]     = { "MOV_GR_N",     print_ad  },
    [UOBJ_EQ]      = { "UOBJ_EQ",      print_ar_br_cr },
    [MOV_ZERO]     = { "MOV_ZERO",     print_ad  },

    [LT_I]  = { "LT_I",  print_ar_br_cr }, [LT_U]  = { "LT_U",  print_ar_br_cr },
    [LT_F]  = { "LT_F",  print_ar_br_cr }, [LT_D]  = { "LT_D",  print_ar_br_cr },
    [GE_I]  = { "GE_I",  print_ar_br_cr }, [GE_U]  = { "GE_U",  print_ar_br_cr },
    [GE_F]  = { "GE_F",  print_ar_br_cr }, [GE_D]  = { "GE_D",  print_ar_br_cr },
    [LE_I]  = { "LE_I",  print_ar_br_cr }, [LE_U]  = { "LE_U",  print_ar_br_cr },
    [LE_F]  = { "LE_F",  print_ar_br_cr }, [LE_D]  = { "LE_D",  print_ar_br_cr },
    [GT_I]  = { "GT_I",  print_ar_br_cr }, [GT_U]  = { "GT_U",  print_ar_br_cr },
    [GT_F]  = { "GT_F",  print_ar_br_cr }, [GT_D]  = { "GT_D",  print_ar_br_cr },
    [EQ_IU] = { "EQ_IU", print_ar_br_cr }, [EQ_F]  = { "EQ_F",  print_ar_br_cr },
    [EQ_D]  = { "EQ_D",  print_ar_br_cr },
    [NE_IU] = { "NE_IU", print_ar_br_cr }, [NE_F]  = { "NE_F",  print_ar_br_cr },
    [NE_D]  = { "NE_D",  print_ar_br_cr },
    [EQ_S]  = { "EQ_S",  print_ar_br_cr }, [NE_S]  = { "NE_S",  print_ar_br_cr },
    [ISTRUE]  = { "ISTRUE",  print_ar_br_cr },
    [ISFALSE] = { "ISFALSE", print_ar_br_cr },
    [ISTC]    = { "ISTC",    print_ar_br_cr },
    [ISFC]    = { "ISFC",    print_ar_br_cr },

    [LT_I_RI]  = { "LT_I_RI",  print_ar_br_ci }, [LT_U_RI]  = { "LT_U_RI",  print_ar_br_ci },
    [GE_I_RI]  = { "GE_I_RI",  print_ar_br_ci }, [GE_U_RI]  = { "GE_U_RI",  print_ar_br_ci },
    [LE_I_RI]  = { "LE_I_RI",  print_ar_br_ci }, [LE_U_RI]  = { "LE_U_RI",  print_ar_br_ci },
    [GT_I_RI]  = { "GT_I_RI",  print_ar_br_ci }, [GT_U_RI]  = { "GT_U_RI",  print_ar_br_ci },
    [EQ_IU_RI] = { "EQ_IU_RI", print_ar_br_ci }, [NE_IU_RI] = { "NE_IU_RI", print_ar_br_ci },

    [NOT]   = { "NOT",   print_ar_br_cr },
    [NEG_I] = { "NEG_I", print_ar_br_cr },
    [NEG_F] = { "NEG_F", print_ar_br_cr },
    [NEG_D] = { "NEG_D", print_ar_br_cr },

    [ADD_IU_RR] = { "ADD_IU_RR", print_ar_br_cr }, [ADD_IU_RI] = { "ADD_IU_RI", print_ar_br_ci },
    [ADD_F_RR]  = { "ADD_F_RR",  print_ar_br_cr }, [ADD_F_RI]  = { "ADD_F_RI",  print_ar_br_ci },
    [ADD_D_RR]  = { "ADD_D_RR",  print_ar_br_cr }, [ADD_D_RI]  = { "ADD_D_RI",  print_ar_br_ci },
    [SUB_IU_RR] = { "SUB_IU_RR", print_ar_br_cr }, [SUB_IU_RI] = { "SUB_IU_RI", print_ar_br_ci },
    [SUB_F_RR]  = { "SUB_F_RR",  print_ar_br_cr }, [SUB_F_RI]  = { "SUB_F_RI",  print_ar_br_ci },
    [SUB_D_RR]  = { "SUB_D_RR",  print_ar_br_cr }, [SUB_D_RI]  = { "SUB_D_RI",  print_ar_br_ci },
    [MUL_IU_RR] = { "MUL_IU_RR", print_ar_br_cr }, [MUL_IU_RI] = { "MUL_IU_RI", print_ar_br_ci },
    [MUL_F_RR]  = { "MUL_F_RR",  print_ar_br_cr }, [MUL_F_RI]  = { "MUL_F_RI",  print_ar_br_ci },
    [MUL_D_RR]  = { "MUL_D_RR",  print_ar_br_cr }, [MUL_D_RI]  = { "MUL_D_RI",  print_ar_br_ci },
    [DIV_I_RR]  = { "DIV_I_RR",  print_ar_br_cr }, [DIV_I_RI]  = { "DIV_I_RI",  print_ar_br_ci },
    [DIV_U_RR]  = { "DIV_U_RR",  print_ar_br_cr }, [DIV_U_RI]  = { "DIV_U_RI",  print_ar_br_ci },
    [DIV_F_RR]  = { "DIV_F_RR",  print_ar_br_cr }, [DIV_F_RI]  = { "DIV_F_RI",  print_ar_br_ci },
    [DIV_D_RR]  = { "DIV_D_RR",  print_ar_br_cr }, [DIV_D_RI]  = { "DIV_D_RI",  print_ar_br_ci },
    [MOD_I_RR]  = { "MOD_I_RR",  print_ar_br_cr }, [MOD_I_RI]  = { "MOD_I_RI",  print_ar_br_ci },
    [MOD_U_RR]  = { "MOD_U_RR",  print_ar_br_cr }, [MOD_U_RI]  = { "MOD_U_RI",  print_ar_br_ci },
    [MOD_F_RR]  = { "MOD_F_RR",  print_ar_br_cr }, [MOD_F_RI]  = { "MOD_F_RI",  print_ar_br_ci },
    [MOD_D_RR]  = { "MOD_D_RR",  print_ar_br_cr }, [MOD_D_RI]  = { "MOD_D_RI",  print_ar_br_ci },

    [SHL_RR]   = { "SHL_RR",   print_ar_br_cr }, [SHL_RI]   = { "SHL_RI",   print_ar_br_ci },
    [SHR_I_RR] = { "SHR_I_RR", print_ar_br_cr }, [SHR_I_RI] = { "SHR_I_RI", print_ar_br_ci },
    [SHR_U_RR] = { "SHR_U_RR", print_ar_br_cr }, [SHR_U_RI] = { "SHR_U_RI", print_ar_br_ci },

    [AND_RR] = { "AND_RR", print_ar_br_cr },
    [OR_RR]  = { "OR_RR",  print_ar_br_cr },

    [BAND_RR] = { "BAND_RR", print_ar_br_cr }, [BAND_RI] = { "BAND_RI", print_ar_br_ci },
    [BAND_RK] = { "BAND_RK", print_ar_br_ck },
    [BOR_RR]  = { "BOR_RR",  print_ar_br_cr }, [BOR_RI]  = { "BOR_RI",  print_ar_br_ci },
    [BOR_RK]  = { "BOR_RK",  print_ar_br_ck },
    [BXOR_RR] = { "BXOR_RR", print_ar_br_cr }, [BXOR_RI] = { "BXOR_RI", print_ar_br_ci },
    [BXOR_RK] = { "BXOR_RK", print_ar_br_ck },
    [BNOT]    = { "BNOT",    print_ar_br_cr },

    [CAST] = { "CAST", print_ar_br_cu },

    [FORII] = { "FORII", print_aj },
    [FORIU] = { "FORIU", print_aj },
    [FORLI] = { "FORLI", print_aj },
    [FORLU] = { "FORLU", print_aj },
    [JMP]   = { "JMP",   print_aj },

    [STRUCT_ALLOC_I] = { "STRUCT_ALLOC_I", print_ad  },
    [STRUCT_ALLOC_R] = { "STRUCT_ALLOC_R", print_ar_br_cr },
    [STRUCT_GET_R]   = { "STRUCT_GET_R",   print_ar_br_cr },
    [STRUCT_GET_I]   = { "STRUCT_GET_I",   print_ar_br_cu },
    [STRUCT_SET_R]   = { "STRUCT_SET_R",   print_ar_br_cr },
    [STRUCT_SET_I]   = { "STRUCT_SET_I",   print_ar_br_cu },

    [CLASS_ALLOC]         = { "CLASS_ALLOC",         print_ad  },
    [CLASS_GET_R]         = { "CLASS_GET_R",         print_ar_br_cr },
    [CLASS_GET_I]         = { "CLASS_GET_I",         print_ar_br_cu },
    [CLASS_SET_R]         = { "CLASS_SET_R",         print_ar_br_cr },
    [CLASS_SET_I]         = { "CLASS_SET_I",         print_ar_br_cu },
    [OP_INTERFACE_IS_C_I] = { "OP_INTERFACE_IS_C_I", print_ad  },
    [OP_I_HAS_M_I]        = { "OP_I_HAS_M_I",        print_ad  },
    [CLASS_GET_METHOD_R]  = { "CLASS_GET_METHOD_R",  print_ar_br_cr },
    [CLASS_GET_METHOD_I]  = { "CLASS_GET_METHOD_I",  print_ar_br_cu },

    [ARRAY_ALLOC]       = { "ARRAY_ALLOC",       print_ar_br_cu },
    [ARRAY_LENGTH]      = { "ARRAY_LENGTH",      print_ar_br_cr },
    [ARRAY_EXTEND_R]    = { "ARRAY_EXTEND_R",    print_ar_br_cr },
    [ARRAY_EXTEND_I]    = { "ARRAY_EXTEND_I",    print_ar_br_cr },
    [ARRAY_EXTEND_V]    = { "ARRAY_EXTEND_V",    print_ar_br_cr },
    [ARRAY_SLICE]       = { "ARRAY_SLICE",       print_ar_br_cr },
    [ARRAY_EXTEND_FROM] = { "ARRAY_EXTEND_FROM", print_ar_br_cr },
    [ARRAY_GET_N_R]     = { "ARRAY_GET_N_R",     print_ar_br_cr },
    [ARRAY_GET_N_I]     = { "ARRAY_GET_N_I",     print_ar_br_cu },
    [ARRAY_SET_N_RR]    = { "ARRAY_SET_N_RR",    print_ar_br_cr },
    [ARRAY_SET_N_RI]    = { "ARRAY_SET_N_RI",    print_ar_bu_cr },
    [ARRAY_SET_RK]      = { "ARRAY_SET_RK",      print_ar_bk_cr },
    [ARRAY_SET_IR]      = { "ARRAY_SET_IR",      print_ar_br_cu },
    [ARRAY_SET_II]      = { "ARRAY_SET_II",      print_ar_bu_cu },
    [ARRAY_SET_IK]      = { "ARRAY_SET_IK",      print_ar_bk_ci },

    [ARRAY_PUSH]        = { "ARRAY_PUSH",        print_ar_br_cr },
    [ARRAY_POP]         = { "ARRAY_POP",         print_ar_br_cr },
    [ARRAY_INSERT]      = { "ARRAY_INSERT",      print_ar_br_cr },
    [ARRAY_REMOVE]      = { "ARRAY_REMOVE",      print_ar_br_cr },
    [ARRAY_CONCAT]      = { "ARRAY_CONCAT",      print_ar_br_cr },
    [ARRAY_INDEX_OF]    = { "ARRAY_INDEX_OF",    print_ar_br_cr },
    [ARRAY_CONTAINS]    = { "ARRAY_CONTAINS",    print_ar_br_cr },

    [CLOSURE_ALLOC]        = { "CLOSURE_ALLOC",        print_ad  },
    [CLOSURE_PUSH_ENV]     = { "CLOSURE_PUSH_ENV",     print_ar_br_cr },
    [CLOSURE_PUSH_ENV_PTR] = { "CLOSURE_PUSH_ENV_PTR", print_ar_br_cr },
    [CLOSURE_CALL]         = { "CLOSURE_CALL",         print_ar_br_cr },

    [CORO_ALLOC]      = { "CORO_ALLOC",      print_ad  },
    [CORO_ALLOC_FROM] = { "CORO_ALLOC_FROM", print_ar_br_cr },
    [CORO_STATE]      = { "CORO_STATE",      print_ar_br_cr },
    [CORO_CALL]       = { "CORO_CALL",       print_ar_br_cr },
    [CORO_YIELD]      = { "CORO_YIELD",      print_ar_br_cr },
    [CORO_RETURN]     = { "CORO_RETURN",     print_ar_br_cr },
    [CORO_RESET]      = { "CORO_RESET",      print_ar_br_cr },
    [CORO_FINISH]     = { "CORO_FINISH",     print_ar_br_cr },
    [CORO_FN_ALLOC]   = { "CORO_FN_ALLOC",   print_ar_br_cr },
    [CORO_GET_RET_R]  = { "CORO_GET_RET_R",  print_ar_br_cu },

    [STR_EALLOC]    = { "STR_EALLOC",    print_ad  },
    [STR_ALLOC]     = { "STR_ALLOC",     print_ad  },
    [STR_BALLOC]    = { "STR_BALLOC",    print_ar_br_cu },
    [STR_OP]        = { "STR_OP",        print_ar_br_cr },
    [STR_CAT_S_R]   = { "STR_CAT_S_R",   print_ar_br_cr },
    [STR_CAT_S_K]   = { "STR_CAT_S_K",   print_ar_br_ck },
    [STR_CAT_I_R]   = { "STR_CAT_I_R",   print_ar_br_cr },
    [STR_CAT_I_K]   = { "STR_CAT_I_K",   print_ar_br_ck },
    [STR_CAT_U_R]   = { "STR_CAT_U_R",   print_ar_br_cr },
    [STR_CAT_U_K]   = { "STR_CAT_U_K",   print_ar_br_ck },
    [STR_CAT_F_R]   = { "STR_CAT_F_R",   print_ar_br_cr },
    [STR_CAT_F_K]   = { "STR_CAT_F_K",   print_ar_br_ck },
    [STR_CAT_D_R]   = { "STR_CAT_D_R",   print_ar_br_cr },
    [STR_CAT_D_K]   = { "STR_CAT_D_K",   print_ar_br_ck },
    [STR_CAT_PTR_R] = { "STR_CAT_PTR_R", print_ar_br_cr },

    [FFI_CLOSE] = { "FFI_CLOSE", print_ar_br_cr },

    [THROW] = { "THROW", print_ar_br_cr },
    [EXIT]  = { "EXIT",  print_ar_br_cr },

    [ARRAY_SET_PTR_RR]  = { "ARRAY_SET_PTR_RR",  print_ar_br_cr },
    [ARRAY_SET_PTR_RI]  = { "ARRAY_SET_PTR_RI",  print_ar_bu_cr },
    [STRUCT_SET_PTR_RR] = { "STRUCT_SET_PTR_RR", print_ar_br_cr },
    [STRUCT_SET_PTR_RI] = { "STRUCT_SET_PTR_RI", print_ar_br_cu },

    [CORO_SET_ARG] = { "CORO_SET_ARG", print_ar_br_cu },

    [PROC_SPAWN]       = { "PROC_SPAWN",       print_ad  },
    [PROC_SPAWN_CL]    = { "PROC_SPAWN_CL",    print_ar_br_cr },
    [PROC_SET_ARG]     = { "PROC_SET_ARG",     print_ar_br_cu },
    [PROC_SET_ARG_CHAN] = { "PROC_SET_ARG_CHAN", print_ar_br_cu },
    [PROC_START]       = { "PROC_START",       print_ad  },
    [PROC_AWAIT]       = { "PROC_AWAIT",       print_ar_br_cr },
    [PROC_TRY_AWAIT]   = { "PROC_TRY_AWAIT",   print_ar_br_cr },
    [PROC_YIELD]       = { "PROC_YIELD",       print_none },
    [PROC_SELF]        = { "PROC_SELF",        print_ad  },
    [PROC_PID]         = { "PROC_PID",         print_ar_br_cu },
    [PROC_KILL]        = { "PROC_KILL",        print_ar_br_cr },

    [CHAN_NEW]      = { "CHAN_NEW",      print_ar_br_cr },
    [CHAN_SEND]     = { "CHAN_SEND",     print_ar_br_cr },
    [CHAN_RECV]     = { "CHAN_RECV",     print_ar_br_cr },
    [CHAN_CLOSE]    = { "CHAN_CLOSE",    print_ad  },
    [CHAN_TRY_RECV] = { "CHAN_TRY_RECV", print_ar_br_cr },

    [SELECT_BEGIN]     = { "SELECT_BEGIN",     print_ad  },
    [SELECT_ADD_SEND]  = { "SELECT_ADD_SEND",  print_ar_br_cr },
    [SELECT_ADD_RECV]  = { "SELECT_ADD_RECV",  print_ar_br_cr },
    [SELECT_WAIT]      = { "SELECT_WAIT",      print_ad  },
    [PROC_GET_RET]     = { "PROC_GET_RET",     print_ar_br_cr },
    [REACTOR_WAIT]     = { "REACTOR_WAIT",     print_ar_br_cu },

    [CHAN_TRY_SEND]    = { "CHAN_TRY_SEND",    print_ar_br_cr },
    [PROC_GET_ERR]     = { "PROC_GET_ERR",     print_ar_br_cr },
    [PROC_NOTIFY]      = { "PROC_NOTIFY",      print_ar_br_cr },
    [ASK_TOKEN]        = { "ASK_TOKEN",        print_ar_br_cr },
    [ASK_REPLY]        = { "ASK_REPLY",        print_ar_br_cu },
    [ASK_WAIT]         = { "ASK_WAIT",         print_ar_br_cr },
    [IMG_ALLOC]        = { "IMG_ALLOC",        print_ad },
    [IMG_PUSH]         = { "IMG_PUSH",         print_ar_br_cr },
    [CLOSE_ON_DROP]    = { "CLOSE_ON_DROP",    print_ar_br_cr },
    [MB_POST]          = { "MB_POST",          print_ar_br_cu },
    [SERVE]            = { "SERVE",            print_ar_br_cr },
    [ASK]              = { "ASK",              print_ar_br_cu },
    [ARENA_BEGIN]      = { "ARENA_BEGIN", print_ar_br_cr },
    [ARENA_END]        = { "ARENA_END", print_ar_br_cr },
    [SHARED_SPAWN]     = { "SHARED_SPAWN",     print_ar_br_cr },

    [PROC_RUN_AWAIT] = { "PROC_RUN_AWAIT", print_ar_br_cr },

    [CHAN_CH_PREFIX] = { "CHAN_CH_PREFIX", print_none },

    [FFI_CALL_D] = { "FFI_CALL_D", print_ad  },

    [FS_CALL]    = { "FS_CALL",    print_ad  },
    [FS_CALL_R]  = { "FS_CALL_R",  print_ar_br_cr },
    [FS_CALL_CL] = { "FS_CALL_CL", print_ar_br_cr },
    [FS_RET]     = { "FS_RET",     print_ad  },

    [MOV_NULL]        = { "MOV_NULL",        print_ad  },
    [CLR_NULL]        = { "CLR_NULL",        print_ad  },
    [MOV_RR_N]        = { "MOV_RR_N",        print_ar_br_cr },
    [IS_NULL]         = { "IS_NULL",         print_ar_br_cr },
    [IS_NOT_NULL]     = { "IS_NOT_NULL",     print_ad  },
    [STRUCT_GET_NB_I]  = { "STRUCT_GET_NB_I",  print_ar_br_ci },
    [STRUCT_SET_NB_I]  = { "STRUCT_SET_NB_I",  print_ar_br_ci },
    [CLASS_GET_NB_I]   = { "CLASS_GET_NB_I",   print_ar_br_ci },
    [CLASS_SET_NB_I]   = { "CLASS_SET_NB_I",   print_ar_br_ci },
    [ARRAY_GET_NB_R]   = { "ARRAY_GET_NB_R",   print_ar_br_cr },
    [ARRAY_SET_NB_RR]  = { "ARRAY_SET_NB_RR",  print_ar_br_cr },
    [FS_RET_N]        = { "FS_RET_N",        print_ad  },
    [PROC_SET_ARG_NB]  = { "PROC_SET_ARG_NB",  print_ar_br_cu },
    [PROC_GET_RET_NB]  = { "PROC_GET_RET_NB",  print_ar_br_cr },
    [CORO_SET_ARG_NB]  = { "CORO_SET_ARG_NB",  print_ar_br_cu },
    [CORO_GET_RET_NB]  = { "CORO_GET_RET_NB",  print_ar_br_cr },
    [ARRAY_SET_NB_NN_RR] = { "ARRAY_SET_NB_NN_RR", print_ar_br_cr },
    [STRUCT_SET_NB_NN_I] = { "STRUCT_SET_NB_NN_I", print_ar_br_ci },
    [CLASS_SET_NB_NN_I]  = { "CLASS_SET_NB_NN_I",  print_ar_br_ci },

    [PROC_SET_ARG_PTR]  = { "PROC_SET_ARG_PTR",  print_ar_br_cu },
    [PROC_GET_RET_PTR]  = { "PROC_GET_RET_PTR",  print_ar_br_cr },

    [PREFIX_F]          = { "PREFIX_F",          print_none },

    [TAILREC]           = { "TAILREC",           print_ad  },

};

static const char* get_string(tv_loaded_program* prog, uint16_t idx) {
    if (idx < prog->num_strings)
        return prog->strings[idx].data;
    return "???";
}

static const char* scalar_sub_name(uint8_t sub) {
    static const char* names[] = {
        "i8","i16","i32","i64","u8","u16","u32","u64","f32","f64","bool"
    };
    return sub <= 10 ? names[sub] : "?";
}

static const char* ptr_sub_name(uint8_t sub) {
    static const char* names[] = {
        "struct","class","array","closure","coroutine","string","variant","interface","ffi"
    };
    return sub <= 8 ? names[sub] : "?";
}

static const char* type_str(uint8_t tag, uint8_t sub) {
    if (tag == TV_TAG_VOID) return "void";
    if (tag == TV_TAG_SCALAR) return scalar_sub_name(sub);
    if (tag == TV_TAG_PTR) return ptr_sub_name(sub);
    return "?";
}

#define TV_OPINFO_COUNT (sizeof opinfo / sizeof opinfo[0])

static int disasm_instruction(tv_loaded_program* prog, tv_loaded_function* fn,
                               uint32_t pc, tv_instruction inst) {
    uint8_t op = bc_op(inst);
    uint8_t a  = bc_a(inst);

    const char* name = op < TV_OPINFO_COUNT ? opinfo[op].name : NULL;
    if (!name) {
        printf("  %4u: ??? (op=%u)\n", pc, op);
        return 0;
    }

    disasm_print_fn printer = opinfo[op].print;
    uint8_t b = bc_b(inst);
    uint8_t c = bc_c(inst);
    uint16_t d = bc_d(inst);

    printf("  %4u: %-20s", pc, name);

    if (printer) {
        printer(a, b, c, d, prog, fn, pc, op);
    }

    switch (op) {
    case MOV_RR:
        printf("  ; r%u = r%u", a, b);
        break;
    case MOV_RI:
        printf("  ; r%u = %d", a, (int16_t)d);
        break;
    case MOV_RK_32: {
        uint32_t val = TV_FN_KBASE(prog, fn)[-(int32_t)d];
        printf("  ; r%u = K[%u] = %u (0x%x)", a, d, val, val);
        break;
    }
    case MOV_RG:
    case MOV_RG_N:
        printf("  ; r%u = G[%u]", a, d);
        break;
    case MOV_GR:
    case MOV_GR_N:
        printf("  ; G[%u] = r%u", d, a);
        break;

    case EXIT:
        printf("  ; exit(r%u)", a);
        break;

    case CAST: {
        static const char* cast_sub_ops[] = {
            "i_f", "f_i", "u_f", "f_u", "i_d", "d_i",
            "u_d", "d_u", "i_u", "u_i", "f_d", "d_f"
        };
        if (c < 12) printf("  ; CAST.%s", cast_sub_ops[c]);
        else printf("  ; CAST.?(%u)", c);
        break;
    }

    case STR_OP: {
        uint8_t mode = a >> 6;
        uint8_t sub  = a & 0x3F;
        static const char* mode_names[] = { "UNARY", "BIN_R", "BIN_I", "BIN_K" };
        const char* sub_name;
        if (mode == 0)
            sub_name = tv_str_unary_name(sub);
        else
            sub_name = tv_str_binary_name(sub);
        printf("  ; [%s:%s]", mode_names[mode], sub_name ? sub_name : "?");
        break;
    }

    case STRUCT_ALLOC_I: {
        uint32_t shape_id = TV_FN_KBASE(prog, fn)[-(int32_t)d];
        printf("  ; alloc struct shape[%u]", shape_id);
        if (shape_id < prog->num_structs) {
            tv_loaded_struct_shape* sh = &prog->struct_shapes[shape_id];
            printf(" (fields=%u, tmpl=%zuB)", sh->num_fields, sh->tmpl.total_size);
        }
        break;
    }

    case CLOSURE_ALLOC: {
        uint32_t func_idx = TV_FN_KBASE(prog, fn)[-(int32_t)d];
        uint32_t packed   = TV_FN_KBASE(prog, fn)[-(int32_t)(d + 1)];
        uint8_t  env_size = packed & 0xFF;
        uint8_t  offset   = (packed >> 8) & 0xFF;
        printf("  ; closure fn[%u] envSize=%u offset=%u", func_idx, env_size, offset);
        if (func_idx < prog->num_functions) {
            uint16_t ni = prog->functions[func_idx].name_index;
            printf(" (\"%s\")", get_string(prog, ni));
        }
        break;
    }

    case CORO_SET_ARG:
        printf("  ; coro r%u slot[%u] = r%u", a, c, b);
        break;

    case PROC_SPAWN: {
        uint32_t func_idx = TV_FN_KBASE(prog, fn)[-(int32_t)d];
        printf("  ; r%u = spawn fn[%u]", a, func_idx);
        if (func_idx < prog->num_functions) {
            uint16_t ni = prog->functions[func_idx].name_index;
            printf(" (\"%s\")", get_string(prog, ni));
        }
        break;
    }
    case PROC_SPAWN_CL:
        printf("  ; r%u = spawn closure r%u", a, b);
        break;
    case PROC_SET_ARG:
        printf("  ; child r%u slot[%u] = r%u", a, c, b);
        break;
    case PROC_SET_ARG_CHAN:
        printf("  ; child r%u slot[%u] = chan r%u", a, c, b);
        break;
    case PROC_SET_ARG_PTR:
        printf("  ; child r%u slot[%u] = ptr r%u (foreign-ref)", a, c, b);
        break;
    case PROC_START:
        printf("  ; start process r%u", a);
        break;
    case PROC_AWAIT:
        printf("  ; r%u = await r%u, status -> r%u", a, b, c);
        break;
    case PROC_TRY_AWAIT:
        printf("  ; r%u = tryAwait r%u, status -> r%u", a, b, c);
        break;
    case PROC_SELF:
        printf("  ; r%u = self PID", a);
        break;
    case PROC_PID:
        printf("  ; r%u = process r%u PID", a, b);
        break;
    case PROC_KILL:
        printf("  ; kill r%u (sig=r%u)", a, b);
        break;

    case CHAN_NEW:
        printf("  ; r%u = channel(cap=r%u)", a, b);
        break;
    case CHAN_SEND:
        printf("  ; send r%u -> chan r%u, status -> r%u", c, a, b);
        break;
    case CHAN_RECV:
        printf("  ; r%u = recv chan r%u, status -> r%u", a, b, c);
        break;
    case CHAN_CLOSE:
        printf("  ; close channel r%u", a);
        break;
    case CHAN_TRY_RECV:
        printf("  ; r%u = try_recv chan r%u, status -> r%u", a, b, c);
        break;
    case CHAN_TRY_SEND:
        printf("  ; try_send r%u -> chan r%u, status -> r%u", b, a, c);
        break;

    case SELECT_BEGIN:
        printf("  ; r%u = select(%u cases)", a, d);
        break;
    case SELECT_ADD_SEND:
        printf("  ; select r%u: send r%u -> chan r%u", a, c, b);
        break;
    case SELECT_ADD_RECV:
        printf("  ; select r%u: recv chan r%u -> r%u", a, b, c);
        break;
    case SELECT_WAIT:
        printf("  ; r%u = select_wait (winner index%s)", a,
               (d & 1) ? ", has_default" : "");
        break;
    case PROC_GET_RET:
        printf("  ; r%u = process r%u ret[r%u]", a, b, c);
        break;
    case PROC_GET_RET_PTR:
        printf("  ; r%u = process r%u ret[r%u] (ptr, drains adoption)", a, b, c);
        break;
    case REACTOR_WAIT:
        printf("  ; wait fd=r%u status->r%u dir=%s", a, b,
               c == 0 ? "READ" : "WRITE");
        break;

    case PROC_GET_ERR:
        printf("  ; get_err child r%u: code->r%u, msg->r%u", a, b, c);
        break;

    case PROC_RUN_AWAIT:
        printf("  ; run_await child=r%u result->r%u status->r%u", a, b, c);
        break;

    case FFI_CALL_D:
        printf("  ; ffi_table[%u] args@r%u", d, a);
        break;

    case FS_CALL: {
        uint32_t func_idx = TV_FN_KBASE(prog, fn)[-(int32_t)d];
        printf("  ; call fn[%u] -> r%u", func_idx, a);
        if (func_idx < prog->num_functions) {
            uint16_t ni = prog->functions[func_idx].name_index;
            printf(" (\"%s\")", get_string(prog, ni));
        }
        break;
    }
    case FS_CALL_R:
        printf("  ; call fn[r%u] -> r%u", b, a);
        break;
    case FS_CALL_CL:
        printf("  ; call closure r%u -> r%u", b, a);
        break;
    case FS_RET:
        printf("  ; return");
        break;
    case TAILREC: {
        uint32_t func_idx = TV_FN_KBASE(prog, fn)[-(int32_t)d];
        printf("  ; tailrec fn[%u] (%u args)", func_idx, a);
        if (func_idx < prog->num_functions) {
            uint16_t ni = prog->functions[func_idx].name_index;
            printf(" (\"%s\")", get_string(prog, ni));
        }
        break;
    }

    default:
        break;
    }

    if (tv_disasm_show_gcmaps) {
        int is_safepoint = 0;
        switch (op) {
        case FS_CALL: case FS_CALL_R: case FS_CALL_CL:
        case FFI_CALL_D:
        case STRUCT_ALLOC_I: case STRUCT_ALLOC_R: case CLASS_ALLOC:
        case ARRAY_ALLOC:
        case CLOSURE_ALLOC:
        case CORO_ALLOC: case CORO_ALLOC_FROM:
        case STR_ALLOC: case STR_EALLOC: case STR_BALLOC:
        case STR_CAT_S_R: case STR_CAT_S_K:
        case STR_CAT_I_R: case STR_CAT_I_K:
        case STR_CAT_U_R: case STR_CAT_U_K:
        case STR_CAT_F_R: case STR_CAT_D_R:
        case STR_CAT_PTR_R:
        case STR_OP:
        case ARRAY_EXTEND_FROM:
        case PROC_SPAWN: case PROC_RUN_AWAIT:
            is_safepoint = 1;
            break;
        default:
            break;
        }
        const uint8_t* bitmap = tv_gcmap_lookup(fn, pc);
        if (bitmap || is_safepoint) {
            if (bitmap) {
                uint8_t bpe = fn->gc_map_bpe;
                printf("\n         GC_MAP: [");
                int first = 1;
                for (uint8_t byte_idx = 0; byte_idx < bpe; byte_idx++) {
                    for (uint8_t bit = 0; bit < 8; bit++) {
                        if (bitmap[byte_idx] & (1 << bit)) {
                            uint8_t reg = byte_idx * 8 + bit;
                            if (!first) printf(", ");
                            printf("r%u", reg);
                            first = 0;
                        }
                    }
                }
                if (first) printf("(none)");
                printf("] {");
                for (uint8_t b = 0; b < bpe; b++) {
                    if (b > 0) printf(" ");
                    printf("%02x", bitmap[b]);
                }
                printf("}");
            } else {
                printf("\n         GC_MAP: (missing!)");
            }
        }
    }

    if (op == MB_POST || op == ASK) {
        uint8_t ncaps = bc_c(inst);
        uint32_t extra = 1 + (uint32_t)(ncaps + 3) / 4;
        if (pc + extra < fn->code_size) {
            const uint32_t* w = &((uint32_t*)fn->base)[pc + 1];
            printf("  ; post body const %u to mailbox r%u, status -> r%u, captures:", w[0], bc_a(inst), bc_b(inst));
            for (uint8_t i = 0; i < ncaps; i++) printf(" r%u", (unsigned)(uint8_t)(w[1 + i / 4] >> (8 * (i % 4))));
        }
        printf("\n");
        return (int)extra;
    }

    if (op == SHARED_SPAWN) {
        if (pc + 1 < fn->code_size)
            printf("  ; r%u = the owner of mailbox r%u, built by thunk r%u (%s value)", bc_a(inst), bc_b(inst), bc_c(inst),
                   (((uint32_t*)fn->base)[pc + 1] & 1) ? "pointer" : "scalar");
        printf("\n");
        return 1;                                      /* the flags word */
    }

    if (op == SERVE) {                                 /* the JMP after it is listed on its own */
        if (pc + 1 < fn->code_size)
            printf("  ; serve mailbox r%u with r%u, body in r%u, status -> r%u", bc_a(inst), bc_b(inst), bc_c(inst),
                   bc_a(((uint32_t*)fn->base)[pc + 1]));
        printf("\n");
        return 0;
    }

    if (op == CHAN_CH_PREFIX && pc + 1 < fn->code_size) {
        uint32_t next = ((uint32_t*)fn->base)[pc + 1];
        uint8_t next_op = bc_op(next);
        uint8_t na = bc_a(next);
        uint8_t nb = bc_b(next);
        uint8_t nc = bc_c(next);
        const char* tgt = (next_op < TV_OPINFO_COUNT && opinfo[next_op].name)
                        ? opinfo[next_op].name : "???";
        switch (next_op) {
        case CHAN_SEND:
            printf("%-20s r%-3u  r%-3u  r%-3u  ; send chan r%u -> chan r%u, status -> r%u",
                   tgt, na, nb, nc, nc, na, nb);
            break;
        case CHAN_RECV:
            printf("%-20s r%-3u  r%-3u  r%-3u  ; r%u = recv chan from r%u, status -> r%u",
                   tgt, na, nb, nc, na, nb, nc);
            break;
        case CHAN_TRY_SEND:
            printf("%-20s r%-3u  r%-3u  r%-3u  ; try_send chan r%u -> chan r%u, status -> r%u",
                   tgt, na, nb, nc, nb, na, nc);
            break;
        case CHAN_TRY_RECV:
            printf("%-20s r%-3u  r%-3u  r%-3u  ; r%u = try_recv chan from r%u, status -> r%u",
                   tgt, na, nb, nc, na, nb, nc);
            break;
        case SELECT_ADD_SEND:
            printf("%-20s r%-3u  r%-3u  r%-3u  ; select send chan r%u -> chan r%u (ctx r%u)",
                   tgt, na, nb, nc, nc, nb, na);
            break;
        case SELECT_ADD_RECV:
            printf("%-20s r%-3u  r%-3u  r%-3u  ; select recv chan -> r%u from chan r%u (ctx r%u)",
                   tgt, na, nb, nc, nc, nb, na);
            break;
        default:
            printf("%s (INVALID TARGET)", tgt);
            break;
        }
        printf("\n");
        return 1;
    }

    printf("\n");
    return 0;
}


void tv_disasm_header(tv_loaded_program* prog) {
    printf("=== Type-V Disassembly ===\n");
    printf("version: %u, flags: 0x%04x\n", prog->version, prog->flags);
    printf("strings: %u, globals: %u, structs: %u, classes: %u, functions: %u\n",
           prog->num_strings, prog->num_globals, prog->num_structs,
           prog->num_classes, prog->num_functions);
    printf("entry: fn[%u]", prog->entry_func_index);
    if (prog->entry_func_index < prog->num_functions) {
        uint16_t ni = prog->functions[prog->entry_func_index].name_index;
        printf(" (\"%s\")", get_string(prog, ni));
    }
    printf("\n");
    printf("methodSlots: %u, methodNames: %u\n",
           prog->num_method_slots, prog->num_method_names);
}

void tv_disasm_strings(tv_loaded_program* prog) {
    if (prog->num_strings > 0) {
        printf("\n--- String Pool ---\n");
        for (uint16_t i = 0; i < prog->num_strings; i++) {
            printf("  [%u] \"%s\" (len=%u)\n", i,
                   prog->strings[i].data, prog->strings[i].length);
        }
    }
}

void tv_disasm_globals(tv_loaded_program* prog) {
    if (prog->num_globals > 0) {
        printf("\n--- Globals ---\n");
        for (uint16_t i = 0; i < prog->num_globals; i++) {
            printf("  [%u] %s (tag=%u sub=%u)\n", i,
                   type_str(prog->globals[i].type.tag, prog->globals[i].type.sub),
                   prog->globals[i].type.tag, prog->globals[i].type.sub);
        }
    }
}

void tv_disasm_structs(tv_loaded_program* prog) {
    if (prog->num_structs > 0) {
        printf("\n--- Struct Shapes (%u) ---\n", prog->num_structs);
        for (uint16_t i = 0; i < prog->num_structs; i++) {
            tv_loaded_struct_shape* sh = &prog->struct_shapes[i];
            printf("  shape[%u]: fields=%u, data_size=%u, "
                   "tmpl_size=%zu (copy=%zu)\n",
                   i, sh->num_fields, sh->data_size,
                   sh->tmpl.total_size, sh->tmpl.copy_size);

            for (uint16_t j = 0; j < sh->num_fields; j++) {
                printf("    field[%u]: byte_offset=%u, type=%s\n",
                       j, (unsigned)(j * 8),
                       type_str(sh->fields[j].type.tag, sh->fields[j].type.sub));
            }

            printf("    ptrbm: ");
            if (sh->cached_ptrbm) {
                for (uint16_t j = 0; j < sh->ptrbm_bytes; j++)
                    printf("%02x ", sh->cached_ptrbm[j]);
            } else {
                printf("(none)");
            }
            printf("\n");
        }
    }
}

void tv_disasm_classes(tv_loaded_program* prog) {
    if (prog->num_classes > 0) {
        printf("\n--- Class Shapes (%u) ---\n", prog->num_classes);
        for (uint16_t i = 0; i < prog->num_classes; i++) {
            tv_loaded_class_shape* cls = &prog->class_shapes[i];
            printf("  class[%u]: uid=%u, fields=%u, methods=%u\n",
                   i, cls->uid, cls->num_fields, cls->num_methods);
            for (uint8_t j = 0; j < cls->num_fields; j++) {
                printf("    field[%u]: localId=%u, type=%s\n",
                       j, cls->fields[j].local_field_id,
                       type_str(cls->fields[j].type.tag, cls->fields[j].type.sub));
            }
            printf("    ptrbm: %016llx %016llx %016llx %016llx\n",
                   (unsigned long long)cls->ptr_bitmap[0],
                   (unsigned long long)cls->ptr_bitmap[1],
                   (unsigned long long)cls->ptr_bitmap[2],
                   (unsigned long long)cls->ptr_bitmap[3]);
            for (uint16_t j = 0; j < cls->num_methods; j++) {
                printf("    method[%u]: id=%u -> fn[%u]\n",
                       j, cls->methods[j].method_id, cls->methods[j].func_index);
            }
        }
    }
}


void tv_disasm_function_ex(tv_loaded_program* prog, uint16_t func_idx, int show_const) {
    if (func_idx >= prog->num_functions) {
        fprintf(stderr, "Invalid function index %u\n", func_idx);
        return;
    }

    tv_loaded_function* fn = &prog->functions[func_idx];
    const char* name = get_string(prog, fn->name_index);

    printf("fn[%u] \"%s\" (params=%u, returns=%u, maxReg=%u, framesize=%u, constSlots=%u, codeSize=%u",
           func_idx, name, fn->num_params, fn->num_returns, fn->max_reg,
           fn->framesize, fn->const_pool_slots, fn->code_size);
    if (tv_disasm_show_gcmaps) {
        printf(", gcMaps=%u, bpe=%u", fn->gc_map_count, fn->gc_map_bpe);
    }
    printf(")\n");

    if (show_const && fn->const_pool_slots > 0) {
        printf("  const pool:\n");
        for (uint16_t i = 0; i < fn->const_pool_slots; i++) {
            uint32_t val = TV_FN_KBASE(prog, fn)[-(int32_t)(i + 1)];
            printf("    [%u] = %u (0x%08x)\n", i + 1, val, val);
        }
    }

    printf("  code:\n");
    uint32_t* code = (uint32_t*)fn->base;
    for (uint32_t i = 0; i < fn->code_size; i++) {
        i += disasm_instruction(prog, fn, i, code[i]);
    }
    printf("\n");
}

void tv_disasm_function(tv_loaded_program* prog, uint16_t func_idx) {
    tv_disasm_function_ex(prog, func_idx, 1);
}


void tv_disasm_list_functions(tv_loaded_program* prog) {
    for (uint16_t i = 0; i < prog->num_functions; i++) {
        tv_loaded_function* fn = &prog->functions[i];
        const char* name = get_string(prog, fn->name_index);
        printf("fn[%u]\t\"%s\"\tparams=%u\treturns=%u\tregs=%u\tframesize=%u\tcode=%u\tconst=%u\n",
               i, name, fn->num_params, fn->num_returns,
               fn->max_reg, fn->framesize, fn->code_size, fn->const_pool_slots);
    }
}


int tv_disasm_function_by_name(tv_loaded_program* prog, const char* name, int show_const) {
    for (uint16_t i = 0; i < prog->num_functions; i++) {
        const char* fn_name = get_string(prog, prog->functions[i].name_index);
        if (strcmp(fn_name, name) == 0) {
            tv_disasm_function_ex(prog, i, show_const);
            return 0;
        }
    }

    uint16_t matches[256];
    int match_count = 0;

    for (uint16_t i = 0; i < prog->num_functions; i++) {
        const char* fn_name = get_string(prog, prog->functions[i].name_index);
        if (strstr(fn_name, name) != NULL) {
            if (match_count < 256)
                matches[match_count] = i;
            match_count++;
        }
    }

    if (match_count == 1) {
        tv_disasm_function_ex(prog, matches[0], show_const);
        return 0;
    }

    if (match_count > 1) {
        fprintf(stderr, "Ambiguous function name \"%s\", %d matches:\n", name, match_count);
        int show = match_count < 256 ? match_count : 256;
        for (int i = 0; i < show; i++) {
            const char* fn_name = get_string(prog, prog->functions[matches[i]].name_index);
            fprintf(stderr, "  fn[%u] \"%s\"\n", matches[i], fn_name);
        }
        return 1;
    }

    fprintf(stderr, "No function matching \"%s\"\n", name);
    return 1;
}


void tv_disasm_program(tv_loaded_program* prog) {
    tv_disasm_header(prog);
    tv_disasm_strings(prog);
    tv_disasm_globals(prog);
    tv_disasm_structs(prog);
    tv_disasm_classes(prog);

    printf("\n--- Functions ---\n");
    for (uint16_t i = 0; i < prog->num_functions; i++) {
        tv_disasm_function(prog, i);
    }
}
