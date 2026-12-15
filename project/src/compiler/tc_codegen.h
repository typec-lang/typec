/**
 * tc_codegen.h - AST → IR lowering (public API).
 *
 * Lowers a type-checked module to the typed virtual-register IR (tc_ir). Reads the
 * checker's memoized expression types (tc_expr.sem) to pick IR types. Each top-level
 * non-generic function lowers independently → the program's functions are lowered in
 * parallel on the thread pool (generics are monomorphized on demand), byte-identical to
 * the serial order.
 *
 * The implementation is one module split by concern: tc_codegen.c (driver: coloring,
 * globals, jobs, mono drain, IR passes) and the tc_cg_*.c files (context, names, calls,
 * operators, data, patterns/type tests, statements, function bodies) sharing the
 * INTERNAL header tc_cg.h. Nothing in tc_cg.h is API.
 */
#ifndef TC_CODEGEN_H
#define TC_CODEGEN_H

#include "tc_ir.h"
#include "tc_ast.h"
#include "tc_sem.h"
#include "tc_check.h"

/* Collapse a frontend semantic type to its IR type. */
tc_ir_type tc_codegen_irtype(tc_sem *t);

/* Lower every top-level non-generic `fn` in the module to an IR function. The IR
 * (and the program) are allocated in `a`. `cc` must have already checked the module
 * (so expression types are memoized). */
/* `nthreads` requests parallel function lowering (<=0 = auto). Output is byte-identical
 * regardless of thread count. (Lowering is serial today; the knob is wired through for the
 * incremental multi-threading work — see the MT-* build order.) */
tc_ir_program *tc_codegen_module(tc_arena *a, tc_module *m, tc_check *cc, int nthreads);

#endif /* TC_CODEGEN_H */
