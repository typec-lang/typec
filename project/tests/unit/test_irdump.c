/* Unit: the IR dump name table is POSITIONAL — it silently desyncs when the op enum
 * grows (caught live: CAST printed as "jmp" after two enum insertions). Spot-lock
 * ops across every region of the enum so any future shift fails here first. */
#include "tc_ir.h"
#include "tc_unit.h"

void suite_irdump(void) {
    T_ASSERT_EQ_S(tc_ir_op_name(TC_IROP_CONST_INT),  "const_int");
    T_ASSERT_EQ_S(tc_ir_op_name(TC_IROP_BNOT),       "bnot");
    T_ASSERT_EQ_S(tc_ir_op_name(TC_IROP_GLOBAL_GET), "global_get");
    T_ASSERT_EQ_S(tc_ir_op_name(TC_IROP_CMP_LT),     "cmp_lt");
    T_ASSERT_EQ_S(tc_ir_op_name(TC_IROP_CAST),       "cast");
    T_ASSERT_EQ_S(tc_ir_op_name(TC_IROP_JMP),        "jmp");
    T_ASSERT_EQ_S(tc_ir_op_name(TC_IROP_STR_CAT),    "str_cat");
    T_ASSERT_EQ_S(tc_ir_op_name(TC_IROP_STR_FROM_BYTES), "str_from_bytes");
    T_ASSERT_EQ_S(tc_ir_op_name(TC_IROP_ARRAY_RESIZE_V), "array_resize_v");
    T_ASSERT_EQ_S(tc_ir_op_name(TC_IROP_PROC_PID),   "proc_pid");
    T_ASSERT_EQ_S(tc_ir_op_name(TC_IROP_TAILREC),    "tailrec");
    T_ASSERT_EQ_S(tc_ir_op_name(TC_IROP_ARRAY_ALLOC),"array_alloc");
    T_ASSERT_EQ_S(tc_ir_op_name(TC_IROP_STRUCT_ALLOC),"struct_alloc");
    T_ASSERT_EQ_S(tc_ir_op_name(TC_IROP_SELECT_WAIT),"select_wait");
    T_ASSERT_EQ_S(tc_ir_op_name(TC_IROP_PROC_SELF),  "proc_self");
    T_ASSERT_EQ_S(tc_ir_op_name(TC_IROP_PROC_NOTIFY), "proc_notify");
}
