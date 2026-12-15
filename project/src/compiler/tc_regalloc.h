/**
 * tc_regalloc.h - Linear-scan register allocation for IR functions.
 *
 * typev has 256 physical registers and **no spilling** (the backend must fit codegen
 * into them). This maps each function's dense virtual registers to physical registers
 * 0-255 via loop-aware linear scan over live intervals computed from the flat
 * instruction list (the IR has no SSA; CFG is implicit via label/jmp/br).
 *
 * Loop-aware: a back-edge (jmp/br to an earlier label) extends the live intervals of
 * every vreg overlapping the loop body to span the whole loop, so a value needed across
 * iterations is never freed mid-loop. Conservative (may slightly raise register pressure)
 * but correct without a full CFG/dataflow pass.
 */
#ifndef TC_REGALLOC_H
#define TC_REGALLOC_H

#include "tc_ir.h"

#include <stdint.h>

/* Assign a physical register (0-255) to each of `f`'s virtual registers. `phys` must have
 * room for `f->nregs` entries; on return phys[v] is the physical register for vreg v
 * (0 for never-referenced vregs). Returns the number of physical registers used (the high-
 * water mark), or -1 if the function needs more than 256 (would require spilling). */
int tc_regalloc_func(const tc_ir_func *f, uint8_t *phys);

#endif /* TC_REGALLOC_H */
