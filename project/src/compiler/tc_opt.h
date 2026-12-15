/* tc_opt — the optimizer: independently-switchable, sound-by-construction passes.
 *
 * Soundness architecture (the /goal contract):
 *   1. EFFECT MODEL: every instruction is classified before any pass may touch it;
 *      TC_EFF_UNKNOWN means "hands off entirely". Conservatism costs speed, never
 *      correctness.
 *   2. IR VALIDATOR: tc_ir_validate() runs after lowering and after EVERY pass;
 *      a violation is a hard compile failure, not a warning.
 *   3. KILL SWITCHES: TYPEC_OPT env — unset = default pass set, "none" = all off,
 *      "fold,dce,..." = exactly those. Any miscompile bisects to one named pass.
 *   4. Passes must be deterministic (mt-check byte-identity holds at every level).
 *
 * IR passes run once per program at the tail of tc_codegen_module (post-merge, so
 * serial and parallel compilation see the identical sequence). Non-IR passes
 * (branch layout in tc_emit, coalescing in tc_regalloc, b01 load marks in
 * tc_codegen) live at their sites but consult the same switch registry.
 */
#ifndef TC_OPT_H
#define TC_OPT_H

#include "tc_ir.h"

/* ---- pass registry ------------------------------------------------------ */
enum {
    TC_OPT_FOLD,       /* checker-fact constant-branch folding (at lowering) */
    TC_OPT_LAYOUT,     /* jump-to-fallthrough elision (at emit) */
    TC_OPT_COALESCE,   /* move coalescing (at regalloc; activates self-move elision) */
    TC_OPT_COPYPROP,   /* straight-line copy propagation (IR pass) */
    TC_OPT_DCE,        /* dead pure code + unreachable code (IR pass) */
    TC_OPT_B01LOADS,   /* bool memory loads marked provably-0/1 (at codegen) */
    TC_OPT_CSE,        /* common-subexpression elimination (IR pass, later) */
    TC_OPT_LICM,       /* loop-invariant hoisting (IR pass, later) */
    TC_OPT_ISEL,
    TC_OPT_FORLOOP,    /* range foreach as FORI/FORL (at lowering; the allocator places the triple, the emitter selects). Default-on. */       /* constant operands folded into typev's immediate forms (at emit) */
    TC_OPT_RUNAWAIT,   /* a spawn awaited by the very next instruction as PROC_RUN_AWAIT (at emit) */
    TC_OPT_MBPOST,     /* a `when` body built as an image and sent by the very next instruction as one MB_POST (at emit) */
    TC_OPT_COUNT
};

void tc_opt_init(void);               /* eager single-threaded init — call BEFORE parallel codegen */
int  tc_opt_enabled(int pass);        /* consult the TYPEC_OPT switches */
const char *tc_opt_pass_name(int pass);
void tc_opt_set_mask(unsigned mask);  /* UNIT SUITE ONLY: pin the switch set without re-exec */

/* Run the enabled IR passes over every function; validates after each pass.
 * Returns the number of validator violations (0 = sound). */
int  tc_opt_run(tc_ir_program *p);

/* Compile-time integer evaluation with the reference's semantics (64-bit wrap, INT_MIN/-1 =
 * INT_MIN, INT_MIN%-1 = 0, shift count mod 64). NOT switchable — it defines program
 * meaning. Returns 0 when the operation must be left to the runtime (div/mod by zero,
 * non-integer op). Exposed for the unit suite; NEG ignores b. */
int  tc_opt_consteval(tc_ir_op op, int is_signed, uint64_t a, uint64_t b, uint64_t *out);

/* ---- effect model ------------------------------------------------------- */
#define TC_EFF_READ_MEM   (1u << 0)   /* reads heap state (array/field/global loads) */
#define TC_EFF_WRITE_MEM  (1u << 1)   /* writes heap state */
#define TC_EFF_OBSERVABLE (1u << 2)   /* calls, FFI, proc/chan/coroutine, throw, ret:
                                       * never removed, never reordered */
#define TC_EFF_CONTROL    (1u << 3)   /* labels, jumps, branches, ret, tailrec */
#define TC_EFF_ALLOC      (1u << 4)   /* allocates (GC-relevant: safepoint carrier) */
#define TC_EFF_NULLBIT    (1u << 5)   /* touches BNT null-bit state beyond its dest */
#define TC_EFF_UNKNOWN    (1u << 6)   /* unclassified: passes must not touch it */
/* pure = flags 0: value-producing, removable when its dest is dead */

unsigned tc_opt_effects(const tc_ir_instr *in);

/* ---- validator ---------------------------------------------------------- */
/* Structural soundness of one function's IR. On violation writes a one-line
 * description into err and returns 0. Rules: operand vregs in range +
 * linear def-before-use; label ids defined exactly once and every branch/jump
 * target exists; type tags in range; BNT ops only in has_bnt functions;
 * the function cannot fall off its end. */
int tc_ir_validate(const tc_ir_func *f, char *err, int errcap);

#endif
