/**
 * tc_regalloc.c - Loop-aware linear-scan register allocation. See tc_regalloc.h.
 *
 * TC_OPT_COALESCE adds two sound pressure reducers (both off ⇒ byte-identical to
 * the baseline allocator):
 *   1. Block-local temps skip loop widening. The baseline rule extends EVERY
 *      interval overlapping a loop across the whole loop; but a vreg whose first
 *      touch is its definition and whose whole range sits inside one basic block
 *      (no LABEL strictly after its def through its last use) executes def→uses
 *      straight-line — a previous iteration's value is unobservable, so the
 *      back-edge cannot make it live longer.
 *   2. MOV coalescing: `%t = …; %v = mov %t` where the MOV is %t's last use and
 *      %v's first touch merges both into one interval (union-find); the emitter's
 *      phys-aware self-move elision then drops the MOV word entirely.
 */

#include "tc_regalloc.h"
#include "tc_opt.h"

#include <stdlib.h>
#include <string.h>

#define TC_PHYS_REGS 256

typedef struct { int first, last; } interval;

/* widen [iv[v].first, iv[v].last] to include index `i` */
static void touch(interval *iv, int nv, tc_vreg v, int i) {
    if (v == TC_VREG_NONE || (int)v >= nv) return;
    if (i < iv[v].first) iv[v].first = i;
    if (i > iv[v].last)  iv[v].last  = i;
}

/* every vreg referenced by an instruction (defs + uses) touches index `i`;
 * fu[] additionally records each vreg's first USE index (defs excluded) */
static void scan_instr(interval *iv, int *fu, int nv, const tc_ir_instr *in, int i) {
    touch(iv, nv, in->dest, i); touch(iv, nv, in->a, i); touch(iv, nv, in->b, i); touch(iv, nv, in->c, i);
    for (int k = 0; k < in->nvals; k++)  touch(iv, nv, in->vals[k], i);
    for (int k = 0; k < in->ndests; k++) touch(iv, nv, in->dests[k], i);
    if (fu) {
        tc_vreg uses[3] = { in->a, in->b, in->c };
        for (int k = 0; k < 3; k++)
            if (uses[k] != TC_VREG_NONE && (int)uses[k] < nv && fu[uses[k]] < 0) fu[uses[k]] = i;
        for (int k = 0; k < in->nvals; k++)
            if (in->vals[k] != TC_VREG_NONE && (int)in->vals[k] < nv && fu[in->vals[k]] < 0) fu[in->vals[k]] = i;
    }
}

/* a back-edge loop [start, end]: any vreg whose interval overlaps it spans the whole
 * loop — except vregs `keep` marks as block-local (see the header comment). */
static void extend_loop(interval *iv, const unsigned char *keep, int nv, int start, int end) {
    for (int v = 0; v < nv; v++) {
        if (iv[v].last < 0) continue;
        if (keep && keep[v]) continue;
        if (iv[v].first <= end && iv[v].last >= start) {
            if (iv[v].first > start) iv[v].first = start;
            if (iv[v].last  < end)   iv[v].last  = end;
        }
    }
}

/* order vregs by interval start (insertion sort — functions are small; qsort_r is non-portable) */
static void sort_by_first(int *order, int n, const interval *iv) {
    for (int i = 1; i < n; i++) {
        int v = order[i], j = i - 1;
        while (j >= 0 && (iv[order[j]].first > iv[v].first ||
                          (iv[order[j]].first == iv[v].first && order[j] > v))) { order[j + 1] = order[j]; j--; }
        order[j + 1] = v;
    }
}

/* union-find root for coalesced vregs */
static int uf_find(int *uf, int v) {
    while (uf[v] != v) { uf[v] = uf[uf[v]]; v = uf[v]; }
    return v;
}

int tc_regalloc_func(const tc_ir_func *f, uint8_t *phys) {
    int nv = (int)f->nregs;
    if (nv <= 0) return 0;
    memset(phys, 0, (size_t)nv);
    int coalesce = tc_opt_enabled(TC_OPT_COALESCE);

    interval *iv = (interval *)malloc(sizeof(interval) * (size_t)nv);
    int *fu = coalesce ? (int *)malloc(sizeof(int) * (size_t)nv) : NULL;
    for (int v = 0; v < nv; v++) { iv[v].first = f->ncode + 1; iv[v].last = -1; if (fu) fu[v] = -1; }

    /* label id → instruction index */
    int *lbl = f->nlabels > 0 ? (int *)malloc(sizeof(int) * (size_t)f->nlabels) : NULL;
    for (int i = 0; i < f->nlabels; i++) lbl[i] = -1;
    for (int i = 0; i < f->ncode; i++)
        if (f->code[i].op == TC_IROP_LABEL && f->code[i].imm >= 0 && f->code[i].imm < f->nlabels)
            lbl[f->code[i].imm] = i;

    /* params + upvalues are live from entry (index 0) → pinned to physical 0..nparams+nupvals-1 */
    int npinned = tc_ir_func_npredef(f);
    for (int i = 0; i < npinned && i < nv; i++) iv[i].first = 0, iv[i].last = (iv[i].last < 0 ? 0 : iv[i].last);

    for (int i = 0; i < f->ncode; i++) scan_instr(iv, fu, nv, &f->code[i], i);

    /* A coroutine's parameter AND upvalue slots are rewritten on every resume — CORO_SET_ARG
     * delivers the arguments and CORO_CALL re-injects the closure env — so they stay reserved for
     * the whole body: a local that took over a dead slot's register would be clobbered by the next
     * resume (e2e coroutine_upvalue_slots). */
    if (f->is_coroutine)
        for (int i = 0; i < npinned && i < nv; i++) iv[i].last = f->ncode - 1;

    /* A spawn handle must keep its physical register to the end of the function: it is the only
     * root typev has for the wrapper, and the child writes its result through that pointer when
     * it completes. Reusing the register frees the wrapper early and the dying child then
     * corrupts whichever object took over the cell. tc_tvbc.c widens the GC map the
     * same way — the two must agree, or the map would name a register holding something else. */
    for (int i = 0; i < f->ncode; i++) {
        int d = (int)f->code[i].dest;
        if (!tc_ir_op_pins_dest_to_end(f->code[i].op)) continue;
        if (d == (int)TC_VREG_NONE || d >= nv || d < npinned) continue;
        if (iv[d].first > i) iv[d].first = i;
        iv[d].last = f->ncode - 1;
    }

    /* block-local temps: first touch is the def (fu > first) and no LABEL sits in
     * (first, last] — the range runs straight-line, so loops cannot stretch it */
    unsigned char *keep = NULL;
    if (coalesce) {
        int *nlab = (int *)malloc(sizeof(int) * (size_t)(f->ncode + 1));   /* labels among code[0..i) */
        nlab[0] = 0;
        for (int i = 0; i < f->ncode; i++) nlab[i + 1] = nlab[i] + (f->code[i].op == TC_IROP_LABEL ? 1 : 0);
        keep = (unsigned char *)calloc((size_t)nv, 1);
        for (int v = npinned; v < nv; v++) {
            if (iv[v].last < 0) continue;
            if (fu[v] >= 0 && fu[v] <= iv[v].first) continue;              /* first touch is a use → not a temp */
            if (nlab[iv[v].last + 1] != nlab[iv[v].first + 1]) continue;   /* a label inside the range */
            keep[v] = 1;
        }
        free(nlab);
    }

    /* extend across loop back-edges (jmp/br to an earlier label) */
    for (int i = 0; i < f->ncode; i++) {
        const tc_ir_instr *in = &f->code[i];
        if (in->op == TC_IROP_JMP && in->imm >= 0 && in->imm < f->nlabels && lbl[in->imm] >= 0 && lbl[in->imm] < i)
            extend_loop(iv, keep, nv, lbl[in->imm], i);
        /* ISTC/ISFC are two-target branches exactly like BR (tc_emit lowers
         * them to a conditional skip + two JMP_TOs on label_true/label_false);
         * tc_opt.c's CFG walk already treats them as BR's siblings. Omitting
         * them here meant a backward ISTC/ISFC target never widened the loop's
         * intervals -- a register reused while still live across the loop. */
        if (in->op == TC_IROP_FOR_LOOP && in->label_true >= 0 && in->label_true < f->nlabels && lbl[in->label_true] >= 0 && lbl[in->label_true] < i)
            extend_loop(iv, keep, nv, lbl[in->label_true], i);   /* FORL's back-edge is a loop like any JMP's */
        if (in->op == TC_IROP_BR || in->op == TC_IROP_ISTC || in->op == TC_IROP_ISFC) {
            if (in->label_true  >= 0 && in->label_true  < f->nlabels && lbl[in->label_true]  >= 0 && lbl[in->label_true]  < i) extend_loop(iv, keep, nv, lbl[in->label_true],  i);
            if (in->label_false >= 0 && in->label_false < f->nlabels && lbl[in->label_false] >= 0 && lbl[in->label_false] < i) extend_loop(iv, keep, nv, lbl[in->label_false], i);
        }
    }

    /* MOV coalescing: merge src into dst when the MOV is src's last touch and dst's
     * first — the classic temp-into-var copy. Pinned regs may only be merge ROOTS. */
    int *uf = NULL;
    if (coalesce) {
        uf = (int *)malloc(sizeof(int) * (size_t)nv);
        for (int v = 0; v < nv; v++) uf[v] = v;
        for (int i = 0; i < f->ncode; i++) {
            const tc_ir_instr *in = &f->code[i];
            if (in->op != TC_IROP_MOV || in->dest == TC_VREG_NONE || in->a == TC_VREG_NONE) continue;
            int d = uf_find(uf, (int)in->dest), sv = uf_find(uf, (int)in->a);
            if (d == sv) continue;
            if (sv < npinned) continue;                        /* never stretch a pinned param's slot */
            if (iv[sv].last != i || iv[d].first != i) continue;   /* only the disjoint hand-off shape */
            uf[sv] = d;                                        /* src joins dst; dst may be pinned (root) */
            if (iv[sv].first < iv[d].first) iv[d].first = iv[sv].first;
            if (iv[sv].last  > iv[d].last)  iv[d].last  = iv[sv].last;
            iv[sv].last = -1;                                  /* src no longer allocated on its own */
        }
    }

    /* FOR triples (family B): a FOR_PREP's idx/limit/step want k, k+1, k+2 for the whole loop -- the
     * VM's FORI/FORL address the three by one register. Best effort, placed before the scan: the
     * three intervals are widened to their union and the block is reserved; the scan below then
     * treats those registers as taken while the union is live. When no block fits (or the three
     * coalesced into fewer than three roots) nothing is reserved and tc_emit expands the classic
     * words instead -- correctness never depends on this succeeding. */
    unsigned char *pre = (unsigned char *)calloc((size_t)nv, 1);   /* pre-placed roots */
    int *prelist = (int *)malloc(sizeof(int) * (size_t)nv); int npre = 0;
    int maxphys = 0;
    for (int i = 0; i < f->ncode; i++) {
        const tc_ir_instr *in = &f->code[i];
        if (in->op != TC_IROP_FOR_PREP) continue;
        int r[3] = { (int)in->a, (int)in->b, (int)in->c }, ok = 1;
        for (int k = 0; k < 3; k++) {
            if (r[k] < 0 || r[k] >= nv) { ok = 0; break; }
            if (uf) r[k] = uf_find(uf, r[k]);
            if (r[k] < npinned || iv[r[k]].last < 0 || pre[r[k]]) { ok = 0; break; }
        }
        if (!ok || r[0] == r[1] || r[1] == r[2] || r[0] == r[2]) continue;
        int first = iv[r[0]].first, last = iv[r[0]].last;
        for (int k = 1; k < 3; k++) { if (iv[r[k]].first < first) first = iv[r[k]].first; if (iv[r[k]].last > last) last = iv[r[k]].last; }
        int base = -1;
        for (int b = npinned; b + 2 < TC_PHYS_REGS && base < 0; b++) {
            int clash = 0;
            for (int j = 0; j < npre && !clash; j++) {          /* another triple's block, live at the same time */
                int u = prelist[j];
                if (phys[u] >= b && phys[u] <= b + 2 && !(iv[u].last < first || last < iv[u].first)) clash = 1;
            }
            if (!clash) base = b;
        }
        if (base < 0) continue;
        for (int k = 0; k < 3; k++) {
            iv[r[k]].first = first; iv[r[k]].last = last;
            phys[r[k]] = (uint8_t)(base + k); pre[r[k]] = 1; prelist[npre++] = r[k];
        }
        if (base + 3 > maxphys) maxphys = base + 3;
    }

    /* linear scan, ordered by interval start */
    int *order = (int *)malloc(sizeof(int) * (size_t)nv); int no = 0;
    for (int v = 0; v < nv; v++) if (iv[v].last >= 0 && !pre[v]) order[no++] = v;
    sort_by_first(order, no, iv);

    int used[TC_PHYS_REGS]; memset(used, -1, sizeof used);   /* used[p] = vreg holding p, or -1 */
    int overflow = 0;
    for (int oi = 0; oi < no; oi++) {
        int v = order[oi];
        for (int p = 0; p < TC_PHYS_REGS; p++)               /* expire intervals that ended before v starts */
            if (used[p] >= 0 && iv[used[p]].last < iv[v].first) used[p] = -1;
        int p = -1;
        for (int q = 0; q < TC_PHYS_REGS; q++) {
            if (used[q] >= 0) continue;
            int taken = 0;                                    /* a reserved triple register, live at the same time */
            for (int j = 0; j < npre && !taken; j++) { int u = prelist[j]; if (phys[u] == q && !(iv[u].last < iv[v].first || iv[v].last < iv[u].first)) taken = 1; }
            if (!taken) { p = q; break; }
        }
        if (p < 0) { overflow = 1; p = 0; }                  /* no spilling: > 256 simultaneously-live */
        phys[v] = (uint8_t)p; used[p] = v;
        if (p + 1 > maxphys) maxphys = p + 1;
    }
    if (uf) for (int v = 0; v < nv; v++) phys[v] = phys[uf_find(uf, v)];   /* coalesced regs share their root's slot */

    free(iv); free(lbl); free(order); free(fu); free(keep); free(uf); free(pre); free(prelist);
    return overflow ? -1 : maxphys;
}
