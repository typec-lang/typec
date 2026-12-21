/**
 * tc_tvbc.c - typev v18 `.tvbc` binary writer. See tc_tvbc.h.
 */

#include "tc_tvbc.h"
#include "tc_regalloc.h"
#include "tc_emit.h"

#include "tvloader.h"
#include "tv_malloc.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* IR field type → typev shape descriptor (tag, sub). Pointer fields get TV_TAG_PTR (=1)
 * so the loader marks them in the object's GC ptr-bitmap; scalar subs use the loader's
 * fixed order (i8..bool = 0..10), pointer subs its pointer order (struct..ffi = 0..8). */
static void field_tag_sub(tc_ir_type t, unsigned *tag, unsigned *sub) {
    if (t.tag == TC_IRT_PTR) {
        *tag = 1;
        int p = (int)t.u.ptr;                          /* tc_ir_ptr 0..8 line up with the loader's pointer subs, else generic */
        *sub = (p >= 0 && p <= 8) ? (unsigned)p : 0;
        return;
    }
    if (t.tag == TC_IRT_VOID) { *tag = 2; *sub = 0; return; }
    *tag = 0;
    switch (t.u.scalar) {
        case TC_IRS_I64:  *sub = 3;  break;
        case TC_IRS_U64:  *sub = 7;  break;
        case TC_IRS_I8:   *sub = 0;  break;
        case TC_IRS_U8:   *sub = 4;  break;
        case TC_IRS_F32:  *sub = 8;  break;
        case TC_IRS_F64:  *sub = 9;  break;
        case TC_IRS_BOOL: *sub = 10; break;
        default:          *sub = 3;  break;
    }
}

static void alloc_field(const tc_ir_instr *alloc, int fld, unsigned *tag, unsigned *sub) {
    if (alloc && alloc->field_types) field_tag_sub(alloc->field_types[fld], tag, sub);
    else { *tag = 0; *sub = 3; }
}

/* ---- little-endian growing byte buffer -------------------------------- */
typedef struct { unsigned char *p; size_t n, cap; } buf;
static void bput(buf *b, const void *d, size_t k) {
    if (b->n + k > b->cap) { b->cap = (b->n + k) * 2 + 64; b->p = (unsigned char *)realloc(b->p, b->cap); }
    memcpy(b->p + b->n, d, k); b->n += k;
}
static void w8(buf *b, unsigned v)  { unsigned char t = (unsigned char)v; bput(b, &t, 1); }
static void w16(buf *b, unsigned v) { unsigned char t[2] = { (unsigned char)v, (unsigned char)(v >> 8) }; bput(b, t, 2); }
static void w32(buf *b, uint32_t v) { unsigned char t[4] = { (unsigned char)v, (unsigned char)(v >> 8), (unsigned char)(v >> 16), (unsigned char)(v >> 24) }; bput(b, t, 4); }

/* Is this IR pointer kind a GC-HEAP object, i.e. safe to hand to tvgc_mark_object?
 * Channels (and their sender/receiver views) are `calloc`'d by tv_channel_create and carry no
 * tv_obj_header — they are refcounted, not collected. FFI handles are opaque host pointers.
 * Marking either is not merely useless: arena resolution is a RANGE check over the arena
 * cage, so a malloc'd address that happens to fall inside that range is read as an object
 * header. The Langium reference marks neither; we did. Process handles DO
 * have a header (tv_proc_wrapper.header) and stay marked. */
static int ir_ptr_is_gc(tc_ir_ptr p) {
    switch (p) {
        /* Channels are native refcounted objects — never GC cells. FFI handles
         * (TC_IRP_FFI / opaque-with-pointer) ARE GC cells: the VM wraps every
         * plugin object in a heap UOBJ whose finalizer frees the native side,
         * so a register holding one must be in the GC map or the collector
         * frees the native memory under the plugin. */
        case TC_IRP_CHANNEL: case TC_IRP_SENDER: case TC_IRP_RECEIVER: return 0;
        default: return 1;
    }
}

/* Number of GC-map safepoint entries the function will emit. */
static int gc_safepoint_count(const tc_ir_func *f, const int *safept_word, const int *safept_word2) {
    int nc = f->ncode, count = 0;
    for (int i = 0; i < nc; i++) { if (safept_word[i] >= 0) count++; if (safept_word2 && safept_word2[i] >= 0) count++; }
    return count;
}

/* Fill `out` with the per-function GC-map entries: per safepoint [pcOffset:u32 LE, bitmap:u8[bpe]]
 * with bpe = ceil((maxreg+1)/8). Bit r set => physical reg r holds a live GC pointer at that pc.
 * `out` must be sized gc_safepoint_count()*(4+bpe); the caller writes the count separately.
 * Liveness is the [first-def, last-use] interval per vreg (an over-approximation, always GC-safe);
 * params/upvalues are live from entry. Entries are naturally pc-sorted (word offsets rise with i). */
static void build_gc_map_entries(const tc_ir_func *f, const uint8_t *pmap, int maxreg, const int *safept_word, const int *safept_word2, const uint8_t *dead_vreg, unsigned char *out) {
    int nregs = (int)f->nregs, nc = f->ncode;

    int *first = (int *)malloc(sizeof(int) * (size_t)nregs);
    int *last  = (int *)malloc(sizeof(int) * (size_t)nregs);
    char *isptr = (char *)calloc((size_t)nregs, 1);
    for (int v = 0; v < nregs; v++) { first[v] = nc; last[v] = -1; }
    for (int v = 0; v < f->nparams + f->nupvals && v < nregs; v++) {               /* params + upvals: live from entry */
        first[v] = 0;
        if (f->params[v].type.tag == TC_IRT_PTR && ir_ptr_is_gc(f->params[v].type.u.ptr))
            isptr[v] = 1;                                                          /* upval types live in params[nparams..] */
    }

    #define DEF(r, ptr) do { int d_ = (r); if (d_ != (int)TC_VREG_NONE && d_ < nregs) { \
        if (first[d_] > i) { first[d_] = i; } \
        if (last[d_] < i) { last[d_] = i; } \
        if (ptr) { isptr[d_] = 1; } } } while (0)
    #define USE(r) do { int u_ = (r); if (u_ != (int)TC_VREG_NONE && u_ < nregs) { \
        if (first[u_] > i) { first[u_] = i; } \
        if (last[u_] < i) { last[u_] = i; } \
 } } while (0)
    for (int i = 0; i < nc; i++) {
        const tc_ir_instr *in = &f->code[i];
        tc_ir_type dty = tc_ir_dest_type(in);
        int defptr = dty.tag == TC_IRT_PTR && ir_ptr_is_gc(dty.u.ptr);
        DEF((int)in->dest, defptr);
        for (int k = 0; k < in->ndests; k++)                    /* a multi-dest op may be MIXED-type */
            DEF((int)in->dests[k], in->desttypes
                    ? (in->desttypes[k].tag == TC_IRT_PTR && ir_ptr_is_gc(in->desttypes[k].u.ptr))
                    : defptr);
        USE((int)in->a); USE((int)in->b); USE((int)in->c);
        for (int k = 0; k < in->nvals; k++) USE((int)in->vals[k]);
    }
    #undef DEF
    #undef USE

    /* A spawn handle stays a root to the end of the function — the wrapper lives in OUR heap but
     * the CHILD writes to it on completion, and the register file is the only place typev roots
     * it from. tc_regalloc.c pins the same vreg's physical register over the same range, so this
     * bit always names the wrapper and never a later occupant. */
    for (int i = 0; i < nc; i++) {
        int d = (int)f->code[i].dest;
        if (!tc_ir_op_pins_dest_to_end(f->code[i].op)) continue;
        if (d == (int)TC_VREG_NONE || d >= nregs) continue;
        if (first[d] > i) first[d] = i;
        last[d] = nc - 1;
    }

    /* NOTE: mirroring tc_regalloc's block-local carve-out HERE was tried and
     * abandoned — it under-marks and collects live objects (e2e 207 -> 201). GC liveness is not
     * allocation liveness: the allocator only needs to know when a register is free to REUSE,
     * while the collector needs every register that can still be READ. Widening stays total. */

    /* Extend intervals across loop back-edges (mirrors tc_regalloc): a value used
     * early in a loop body is STILL LIVE at every later safepoint in that loop —
     * without this, a GC at a later in-loop safepoint collects it (e.g. a string
     * used only as an FFI arg before an allocating STR_CAT in the same body). */
    {
        int nlab = f->nlabels;
        int *lbl = nlab > 0 ? (int *)malloc(sizeof(int) * (size_t)nlab) : NULL;
        for (int i = 0; i < nlab; i++) lbl[i] = -1;
        for (int i = 0; i < nc; i++)
            if (f->code[i].op == TC_IROP_LABEL && f->code[i].imm >= 0 && f->code[i].imm < nlab)
                lbl[f->code[i].imm] = i;
        for (int i = 0; i < nc; i++) {
            const tc_ir_instr *in = &f->code[i];
            int tgt = -1, tgt2 = -1;
            if (in->op == TC_IROP_JMP && in->imm >= 0 && in->imm < nlab) tgt = lbl[in->imm];
            /* FOR_LOOP (family B) is a back-edge too -- FORL jumps to the body label. tc_regalloc
             * widens intervals across it; this walk must as well, or a pointer whose last textual
             * use precedes an allocation in the loop body leaves the map at that safepoint and is
             * freed while the loop still needs it (the OFF-vs-ON gate under gcstress: 18 programs). */
            if (in->op == TC_IROP_FOR_LOOP && in->label_true >= 0 && in->label_true < nlab) tgt = lbl[in->label_true];
            /* ISTC/ISFC: two-target branches like BR (see tc_regalloc.c) --
             * this loop-span walk must mirror the regalloc widening exactly,
             * or the GC map disagrees with the allocator about liveness. */
            if (in->op == TC_IROP_BR || in->op == TC_IROP_ISTC || in->op == TC_IROP_ISFC) {
                if (in->label_true >= 0 && in->label_true < nlab)  tgt  = lbl[in->label_true];
                if (in->label_false >= 0 && in->label_false < nlab) tgt2 = lbl[in->label_false];
            }
            for (int t = 0; t < 2; t++) {
                int lt = t == 0 ? tgt : tgt2;
                if (lt < 0 || lt >= i) continue;               /* back-edges only */
                for (int v = 0; v < nregs; v++) {
                    if (last[v] < 0) continue;
                    if (first[v] <= i && last[v] >= lt) {      /* overlaps the loop → spans it */
                        if (first[v] > lt) first[v] = lt;
                        if (last[v] < i)   last[v] = i;
                    }
                }
            }
        }
        free(lbl);
    }

    int bpe = (maxreg + 1 + 7) / 8;
    int dbg = getenv("TYPEC_DEBUG_GCMAP") != NULL;   /* hoisted: this loop runs per safepoint */
    if (dbg && getenv("TYPEC_DEBUG_GCMAP")[0] == '2') {   /* =2: per-vreg liveness table */
        fprintf(stderr, "[gcmap] fn %.*s nregs=%d\n", (int)f->namelen, f->name, nregs);
        for (int v = 0; v < nregs; v++)
            if (last[v] >= 0 || first[v] < nc)
                fprintf(stderr, "[gcmap]   v%d phys=r%d isptr=%d [%d,%d]%s\n",
                        v, pmap[v], isptr[v], first[v], last[v], (dead_vreg && dead_vreg[v]) ? " dead(isel)" : "");
    }
    /* One sweep over i: a GC-pointer vreg enters the map at first[v] and leaves it after last[v].
     * cnt[r] counts the vregs live in physical register r, so bit r is set while cnt[r] > 0. */
    int *enter = (int *)malloc(sizeof(int) * (size_t)(nc + 1));
    int *leave = (int *)malloc(sizeof(int) * (size_t)(nc + 1));
    int *next_enter = (int *)malloc(sizeof(int) * (size_t)(nregs > 0 ? nregs : 1));
    int *next_leave = (int *)malloc(sizeof(int) * (size_t)(nregs > 0 ? nregs : 1));
    int cnt[256] = {0};
    for (int i = 0; i <= nc; i++) { enter[i] = -1; leave[i] = -1; }
    for (int v = 0; v < nregs; v++) {
        if (!isptr[v] || first[v] > last[v]) continue;
        if (dead_vreg && dead_vreg[v]) continue;   /* isel deleted its CONST: the register is never written -- a deleted
                                                    * string literal would otherwise mark whatever stale word sits there */
        if (pmap[v] > maxreg) continue;
        next_enter[v] = enter[first[v]];    enter[first[v]] = v;
        next_leave[v] = leave[last[v] + 1]; leave[last[v] + 1] = v;
    }
    unsigned char *bm = (unsigned char *)calloc((size_t)bpe, 1);
    size_t o = 0;
    for (int i = 0; i < nc; i++) {
        for (int v = leave[i]; v >= 0; v = next_leave[v]) {
            int r = pmap[v];
            if (--cnt[r] == 0) bm[r >> 3] &= (unsigned char)~(1u << (r & 7));
        }
        for (int v = enter[i]; v >= 0; v = next_enter[v]) {
            int r = pmap[v];
            if (cnt[r]++ == 0) bm[r >> 3] |= (unsigned char)(1u << (r & 7));
        }
        if (safept_word[i] < 0 && !(safept_word2 && safept_word2[i] >= 0)) continue;
        /* NOTE: excluding a register this instruction only WRITES was tried here —
         * the theory being that the collector runs BEFORE the write, so the register still holds
         * its previous occupant. It under-marks: the six coroutine e2e tests collect live objects
         * with it applied. Left marked, which is the GC-safe direction. */
        /* Both words of the SAME IR instruction share its liveness, and word2 > word1 while
         * both rise with i — so emitting them in this order keeps the whole table sorted by pc,
         * which tv_gcmap_lookup's binary search requires. */
        for (int pass = 0; pass < 2; pass++) {
            int w = pass == 0 ? safept_word[i] : (safept_word2 ? safept_word2[i] : -1);
            if (w < 0) continue;
            if (dbg) {                              /* TYPEC_DEBUG_GCMAP=1: which phys regs hold live GC ptrs per safepoint */
                fprintf(stderr, "[gcmap] i=%d word=%d regs:", i, w);
                for (int r = 0; r <= maxreg; r++) if (bm[r >> 3] & (1u << (r & 7))) fprintf(stderr, " r%d", r);
                fprintf(stderr, "\n");
            }
            out[o++] = (unsigned char)w;                 /* pcOffset u32 LE */
            out[o++] = (unsigned char)((uint32_t)w >> 8);
            out[o++] = (unsigned char)((uint32_t)w >> 16);
            out[o++] = (unsigned char)((uint32_t)w >> 24);
            for (int q = 0; q < bpe; q++) out[o++] = bm[q];
        }
    }
    free(bm); free(enter); free(leave); free(next_enter); free(next_leave);
    free(first); free(last); free(isptr);
}

/* Byte-buffer form: gcMapCount:u16 then the entries. */
static void write_gc_maps(buf *b, const tc_ir_func *f, const uint8_t *pmap, int maxreg, const int *safept_word, const int *safept_word2, const uint8_t *dead_vreg) {
    int count = gc_safepoint_count(f, safept_word, safept_word2);
    w16(b, (unsigned)count);
    if (count == 0) return;
    int bpe = (maxreg + 1 + 7) / 8;
    unsigned char *tmp = (unsigned char *)malloc((size_t)count * (size_t)(4 + bpe));
    build_gc_map_entries(f, pmap, maxreg, safept_word, safept_word2, dead_vreg, tmp);
    bput(b, tmp, (size_t)count * (size_t)(4 + bpe));
    free(tmp);
}

/* After every site's ordinal is fixed: the shapes only native code allocates. */
static void append_native_shapes(const tc_ir_program *prog, const tc_ir_instr ***allocs, int *n, int *cap) {
    for (int i = 0; i < prog->nfuncs; i++) {
        const tc_ir_func *f = prog->funcs[i];
        for (int c = 0; c < f->ncode; c++) {
            if (f->code[c].op != TC_IROP_FFI_CALL) continue;
            for (int s = 0; s < f->code[c].nshapes; s++) {
                if (*n == *cap) { *cap = *cap ? *cap * 2 : 8; *allocs = (const tc_ir_instr **)realloc(*allocs, sizeof(tc_ir_instr *) * (size_t)*cap); }
                (*allocs)[(*n)++] = f->code[c].shapes[s];
            }
        }
    }
}

int tc_tvbc_build(const tc_ir_program *prog, unsigned char **out_data, size_t *out_size) {
    int nf = prog->nfuncs;
    int entry = 0;
    for (int i = 0; i < nf; i++)
        if (prog->funcs[i]->is_entry) { entry = i; break; }
    if (entry == 0 && nf > 0 && !prog->funcs[0]->is_entry)
        for (int i = 0; i < nf; i++)
            if (prog->funcs[i]->namelen == 4 && memcmp(prog->funcs[i]->name, "main", 4) == 0) { entry = i; break; }

    /* pre-pass: one struct/class shape per STRUCT_ALLOC/CLASS_ALLOC, in function order (no dedup yet) */
    int *func_struct_base = (int *)malloc(sizeof(int) * (size_t)(nf > 0 ? nf : 1));
    int *func_class_base  = (int *)malloc(sizeof(int) * (size_t)(nf > 0 ? nf : 1));
    int *func_str_base    = (int *)malloc(sizeof(int) * (size_t)(nf > 0 ? nf : 1));
    const tc_ir_instr **struct_allocs = NULL; int nshapes = 0, scap = 0;
    int *class_nfields = NULL; const tc_ir_instr **class_allocs = NULL; int nclasses = 0, ccap = 0;
    const tc_ir_instr **strs = NULL; int nstrs = 0, strcap = 0;     /* string-literal pool entries */
    for (int i = 0; i < nf; i++) {
        func_struct_base[i] = nshapes;
        func_class_base[i]  = nclasses;
        func_str_base[i]    = nstrs;
        const tc_ir_func *f = prog->funcs[i];
        for (int c = 0; c < f->ncode; c++) {
            if (f->code[c].op == TC_IROP_STR_CONST) {
                if (nstrs == strcap) { strcap = strcap ? strcap * 2 : 8; strs = (const tc_ir_instr **)realloc(strs, sizeof(tc_ir_instr *) * (size_t)strcap); }
                strs[nstrs++] = &f->code[c];
            }
            if (f->code[c].op == TC_IROP_STRUCT_ALLOC) {
                if (nshapes == scap) { scap = scap ? scap * 2 : 8; struct_allocs = (const tc_ir_instr **)realloc(struct_allocs, sizeof(tc_ir_instr *) * (size_t)scap); }
                struct_allocs[nshapes++] = &f->code[c];
            } else if (f->code[c].op == TC_IROP_CLASS_ALLOC) {
                if (nclasses == ccap) { ccap = ccap ? ccap * 2 : 8;
                    class_nfields = (int *)realloc(class_nfields, sizeof(int) * (size_t)ccap);
                    class_allocs = (const tc_ir_instr **)realloc(class_allocs, sizeof(tc_ir_instr *) * (size_t)ccap); }
                int nfld = (int)f->code[c].imm; class_nfields[nclasses] = nfld < 0 ? 0 : nfld;
                class_allocs[nclasses++] = &f->code[c];
            }
        }
    }
    append_native_shapes(prog, &struct_allocs, &nshapes, &scap);

    /* ---- shape dedup (Rock 3): identical shapes share one table entry -----
     * Struct shapes are keyed by (nfld, per-field tag/sub/flag); class shapes by
     * class NAME (uid, fields, and method table all derive from it). Canonical =
     * first occurrence, so output stays deterministic. smap/cmap translate each
     * alloc SITE's ordinal to its deduped table index (consumed by tc_emit_func). */
    int *smap = (int *)malloc(sizeof(int) * (size_t)(nshapes > 0 ? nshapes : 1));
    int *scanon = (int *)malloc(sizeof(int) * (size_t)(nshapes > 0 ? nshapes : 1));
    int nscanon = 0;
    for (int s = 0; s < nshapes; s++) {
        int hit = -1;
        int nfa = (int)struct_allocs[s]->imm; if (nfa < 0) nfa = 0;
        for (int q = 0; q < nscanon && hit < 0; q++) {
            const tc_ir_instr *o = struct_allocs[scanon[q]];
            int nfb = (int)o->imm; if (nfb < 0) nfb = 0;
            if (nfa != nfb) continue;
            int same = 1;
            for (int fld = 0; fld < nfa && same; fld++) {
                unsigned ta, sa, tb, sb2;
                alloc_field(struct_allocs[s], fld, &ta, &sa);
                alloc_field(o, fld, &tb, &sb2);
                unsigned fa = struct_allocs[s]->field_null && struct_allocs[s]->field_null[fld] ? 1u : 0u;
                unsigned fb = o->field_null && o->field_null[fld] ? 1u : 0u;
                if (ta != tb || sa != sb2 || fa != fb) same = 0;
            }
            if (same) hit = q;
        }
        if (hit < 0) { scanon[nscanon] = s; hit = nscanon++; }
        smap[s] = hit;
    }
    int *cmap = (int *)malloc(sizeof(int) * (size_t)(nclasses > 0 ? nclasses : 1));
    int *ccanon = (int *)malloc(sizeof(int) * (size_t)(nclasses > 0 ? nclasses : 1));
    int nccanon = 0;
    for (int s = 0; s < nclasses; s++) {
        int hit = -1;
        const tc_ir_instr *in = class_allocs[s];
        for (int q = 0; q < nccanon && hit < 0; q++) {
            const tc_ir_instr *o = class_allocs[ccanon[q]];
            if (in->namelen == o->namelen && in->name && o->name &&
                memcmp(in->name, o->name, (size_t)in->namelen) == 0) hit = q;
        }
        if (hit < 0) { ccanon[nccanon] = s; hit = nccanon++; }
        cmap[s] = hit;
    }

    /* FFI pre-pass: lowering leaves FFI_CALL indices unresolved (order-independent), so intern every
     * FFI call here in function order — deterministic — populating prog->ffi before the table reads it. */
    for (int fi = 0; fi < nf; fi++) {
        const tc_ir_func *fn = prog->funcs[fi];
        for (int c = 0; c < fn->ncode; c++)
            if (fn->code[c].op == TC_IROP_FFI_CALL) {
                const tc_ir_instr *in = &fn->code[c];
                tc_ir_ffi_intern((tc_ir_program *)prog, in->name, in->namelen, in->ffi_method, in->ffi_methodlen, (int)in->imm, in->nvals, in->ndests > 0 ? 1 : 0);
            }
    }

    /* FFI: distinct library AND method names become extra string-pool entries (appended after the
     * string literals); each FFI table entry references its lib and method by those string indices. */
    const char **ffi_libs = NULL; int *ffi_liblens = NULL; int n_ffi_libs = 0;
    int *ffi_entry_stridx  = prog->nffi > 0 ? (int *)malloc(sizeof(int) * (size_t)prog->nffi) : NULL;
    int *ffi_entry_mstridx = prog->nffi > 0 ? (int *)malloc(sizeof(int) * (size_t)prog->nffi) : NULL;
    for (int i = 0; i < prog->nffi; i++) {
        int found = -1;
        for (int j = 0; j < n_ffi_libs; j++)
            if (ffi_liblens[j] == prog->ffi[i].liblen && memcmp(ffi_libs[j], prog->ffi[i].lib, (size_t)prog->ffi[i].liblen) == 0) { found = j; break; }
        if (found < 0) {
            ffi_libs = (const char **)realloc(ffi_libs, sizeof(char *) * (size_t)(n_ffi_libs + 1));
            ffi_liblens = (int *)realloc(ffi_liblens, sizeof(int) * (size_t)(n_ffi_libs + 1));
            ffi_libs[n_ffi_libs] = prog->ffi[i].lib; ffi_liblens[n_ffi_libs] = prog->ffi[i].liblen;
            found = n_ffi_libs++;
        }
        ffi_entry_stridx[i] = nstrs + found;
        int mfound = -1;
        for (int j = 0; j < n_ffi_libs; j++)
            if (prog->ffi[i].method && ffi_libs[j] && ffi_liblens[j] == prog->ffi[i].methodlen && memcmp(ffi_libs[j], prog->ffi[i].method, (size_t)prog->ffi[i].methodlen) == 0) { mfound = j; break; }
        if (mfound < 0) {
            ffi_libs = (const char **)realloc(ffi_libs, sizeof(char *) * (size_t)(n_ffi_libs + 1));
            ffi_liblens = (int *)realloc(ffi_liblens, sizeof(int) * (size_t)(n_ffi_libs + 1));
            ffi_libs[n_ffi_libs] = prog->ffi[i].method; ffi_liblens[n_ffi_libs] = prog->ffi[i].methodlen;
            mfound = n_ffi_libs++;
        }
        ffi_entry_mstridx[i] = nstrs + mfound;
    }
    int total_strings = nstrs + n_ffi_libs;

    buf b = { 0 };
    /* 8.1 Header (26 bytes) */
    w32(&b, 0x54564243u);          /* magic "TVBC" */
    w16(&b, TVBC_VERSION);         /* version — single source of truth is TVBC_VERSION in tvloader.h */
    w16(&b, 0);                    /* flags */
    w16(&b, (unsigned)total_strings);   /* numStrings (literals + FFI lib names) */
    w16(&b, (unsigned)prog->nglobals); /* numGlobals */
    w16(&b, (unsigned)nscanon);    /* numStructs (deduped) */
    w16(&b, (unsigned)nccanon);    /* numClasses (deduped) */
    w16(&b, (unsigned)nf);         /* numFunctions */
    w16(&b, (unsigned)entry);      /* entryFuncIndex */
    w16(&b, (unsigned)prog->num_method_slots);   /* numMethodSlots */
    w16(&b, 0);                    /* numMethodNames */
    w16(&b, (unsigned)prog->nffi); /* numFFITableEntries */
    /* 8.2 String pool — per string: length:u32 then UTF-8 bytes (no NUL); FFI lib names appended */
    for (int s = 0; s < nstrs; s++) {
        int len = strs[s]->namelen < 0 ? 0 : strs[s]->namelen;
        w32(&b, (uint32_t)len);
        for (int j = 0; j < len; j++) w8(&b, (unsigned char)strs[s]->name[j]);
    }
    for (int s = 0; s < n_ffi_libs; s++) {
        w32(&b, (uint32_t)ffi_liblens[s]);
        for (int j = 0; j < ffi_liblens[s]; j++) w8(&b, (unsigned char)ffi_libs[s][j]);
    }
    for (int i = 0; i < prog->nglobals; i++) {   /* 8.3 globals: (tag, sub) per slot — ptr slots first (GC prefix roots) */
        unsigned tag, sub; field_tag_sub(prog->globals[i].type, &tag, &sub);
        w8(&b, tag); w8(&b, sub);
    }

    /* 8.4 Struct shapes — one slot per field, in order; loader derives the GC ptrbm from PTR-tagged fields */
    for (int sq = 0; sq < nscanon; sq++) {
        int s = scanon[sq];
        int nfld = (int)struct_allocs[s]->imm; if (nfld < 0) nfld = 0;
        if (nfld > 255) {
            fprintf(stderr, "typec: struct shape %d has %d fields (max 255)\n", sq, nfld);
            free(b.p);
            return 1;
        }
        w16(&b, (unsigned)nfld);               /* numFields */
        for (int fld = 0; fld < nfld; fld++) {
            unsigned tag, sub; alloc_field(struct_allocs[s], fld, &tag, &sub);
            unsigned flag = struct_allocs[s]->field_null && struct_allocs[s]->field_null[fld] ? 0x01u : 0u;   /* FIELD_FLAG_NULLABLE */
            w8(&b, tag); w8(&b, sub); w8(&b, flag);
        }
    }

    /* 8.5 Class shapes — typed fields, method table (color → funcIndex), explicit ptr_bitmap for GC */
    for (int sq = 0; sq < nccanon; sq++) {
        int s = ccanon[sq];
        int nfld = class_nfields[s];
        const char *cname = class_allocs[s]->name; int cnamelen = class_allocs[s]->namelen;
        enum { MAX_CLASS_METHODS = 256 };
        uint16_t mids[MAX_CLASS_METHODS], mfis[MAX_CLASS_METHODS]; int nm = 0;   /* this class's methods (slot, funcIndex) */
        const char *mnames_of[MAX_CLASS_METHODS]; int mnamelens_of[MAX_CLASS_METHODS];   /* …and their names (for the name-id bitmap) */
        if (cname) for (int fi = 0; fi < nf; fi++) {
            const tc_ir_func *mf = prog->funcs[fi];
            if (mf->namelen > cnamelen + 1 && memcmp(mf->name, cname, (size_t)cnamelen) == 0 && mf->name[cnamelen] == '.') {
                int color = tc_ir_method_slot(prog, mf->name + cnamelen + 1, mf->namelen - cnamelen - 1);
                if (color < 0) continue;
                if (nm == MAX_CLASS_METHODS) {                 /* a silently truncated method table is a wrong binary */
                    fprintf(stderr, "typec: class '%.*s' has more than %d methods — refusing to emit\n", cnamelen, cname, MAX_CLASS_METHODS);
                    return 1;
                }
                mids[nm] = (uint16_t)color; mfis[nm] = (uint16_t)fi; mnames_of[nm] = mf->name + cnamelen + 1; mnamelens_of[nm] = mf->namelen - cnamelen - 1; nm++;
            }
        }
        int nown = nm;
        if (cname) for (int ai = 0; ai < prog->nmaliases; ai++) {   /* interface→implementation aliases: slot(ikey) → the ckey function */
            int cl = prog->maliases[ai].clslen;
            if (!(cnamelen == cl || (!prog->maliases[ai].exact && cnamelen > cl && cname[cl] == '$')) || memcmp(cname, prog->maliases[ai].cls, (size_t)cl) != 0) continue;
            int impl = -1, held = 0;
            for (int mi = nown; mi < nm && !held; mi++)
                held = mnamelens_of[mi] == prog->maliases[ai].ikeylen && memcmp(mnames_of[mi], prog->maliases[ai].ikey, (size_t)mnamelens_of[mi]) == 0;
            if (held) continue;
            for (int mi = 0; mi < nm && impl < 0; mi++)
                if (mnamelens_of[mi] == prog->maliases[ai].ckeylen && memcmp(mnames_of[mi], prog->maliases[ai].ckey, (size_t)mnamelens_of[mi]) == 0) impl = mi;
            int color = tc_ir_method_slot(prog, prog->maliases[ai].ikey, prog->maliases[ai].ikeylen);
            if (impl < 0 || color < 0) {
                fprintf(stderr, "typec: internal: class '%.*s' has no function for aliased method '%.*s' -> '%.*s'\n",
                        cnamelen, cname, prog->maliases[ai].ikeylen, prog->maliases[ai].ikey, prog->maliases[ai].ckeylen, prog->maliases[ai].ckey);
                return 1;
            }
            if (nm == MAX_CLASS_METHODS) { fprintf(stderr, "typec: class '%.*s' has more than %d methods — refusing to emit\n", cnamelen, cname, MAX_CLASS_METHODS); return 1; }
            mids[nm] = (uint16_t)color; mfis[nm] = mfis[impl]; mnames_of[nm] = prog->maliases[ai].ikey; mnamelens_of[nm] = prog->maliases[ai].ikeylen; nm++;
        }
        w32(&b, (uint32_t)tc_ir_class_uid((tc_ir_program *)prog, cname, cnamelen));   /* stable uid by class name (for `as?`) */
        w8(&b, (unsigned)nfld);                /* numFields */
        w16(&b, (unsigned)nm);                 /* numMethods */
        uint64_t ptrbm[4] = { 0, 0, 0, 0 };
        for (int fld = 0; fld < nfld; fld++) {
            unsigned tag, sub; alloc_field(class_allocs[s], fld, &tag, &sub);
            unsigned flag = class_allocs[s]->field_null && class_allocs[s]->field_null[fld] ? 0x01u : 0u;   /* FIELD_FLAG_NULLABLE */
            w8(&b, (unsigned)fld); w8(&b, tag); w8(&b, sub); w8(&b, flag);
            if (tag == 1 && fld < 256) ptrbm[fld / 64] |= (uint64_t)1 << (fld % 64);
        }
        for (int mi = 0; mi < nm; mi++) { w16(&b, mids[mi]); w16(&b, mfis[mi]); }
        {   /* method-name bitmap over NAME ids (OP_I_HAS_M_I's operand): the runtime side of a structural
             * `x is Iface` test on an interface-typed value. Name ids, not colors — two names that never
             * share a class may share a color, and the test must not conflate them */
            int bmcap = (prog->nmnames + 63) / 64;             /* sized to the whole name universe (VM: u16 word count) */
            if (bmcap > 0xFFFF) {
                fprintf(stderr, "typec: method-name universe (%d names) exceeds the class-shape bitmap capacity — refusing to emit\n", prog->nmnames);
                return 1;
            }
            uint64_t *mbm = bmcap ? (uint64_t *)calloc((size_t)bmcap, sizeof(uint64_t)) : NULL; int nwords = 0;
            for (int mi = 0; mi < nm; mi++) {
                int mid = tc_ir_method_name_id(prog, mnames_of[mi], mnamelens_of[mi]);
                if (mid < 0 || mid / 64 >= bmcap) {            /* every emitted method name is in the universe by construction */
                    fprintf(stderr, "typec: internal: method '%.*s' of class '%.*s' has no name id\n", mnamelens_of[mi], mnames_of[mi], cnamelen, cname);
                    free(mbm); return 1;
                }
                mbm[mid / 64] |= (uint64_t)1 << (mid % 64); if (mid / 64 + 1 > nwords) nwords = mid / 64 + 1;
            }
            w16(&b, (unsigned)nwords);         /* methodNameBmSize (u64 words) */
            for (int j = 0; j < nwords; j++) { w32(&b, (uint32_t)mbm[j]); w32(&b, (uint32_t)(mbm[j] >> 32)); }
            free(mbm);
        }
        for (int j = 0; j < 4; j++) { w32(&b, (uint32_t)ptrbm[j]); w32(&b, (uint32_t)(ptrbm[j] >> 32)); }   /* 4×u64 lo/hi */
    }

    /* 8.6 Functions */
    tc_emit_struct_map = smap; tc_emit_class_map = cmap;      /* site ordinal → deduped shape index */
    for (int i = 0; i < nf; i++) {
        const tc_ir_func *f = prog->funcs[i];
        uint8_t phys[1] = { 0 };
        uint8_t *pmap = f->nregs ? (uint8_t *)malloc(f->nregs) : phys;
        int np = tc_regalloc_func(f, pmap);
        if (np < 0) {                                           /* >256 simultaneously-live values — no spilling by design */
            fprintf(stderr, "typec: function '%.*s' exceeds the 256-register budget (%d vregs live)\n",
                    f->namelen, f->name, (int)f->nregs);
            if (pmap != phys) free(pmap);
            return 1;
        }
        int maxreg = np > 0 ? np - 1 : 0;
        if (maxreg < f->nparams - 1) maxreg = f->nparams - 1;   /* params occupy regs 0..nparams-1 */
        if (maxreg < f->nrettypes - 1) maxreg = f->nrettypes - 1;
        if (maxreg < 0) maxreg = 0;
        if (f->is_coroutine)                                    /* reserve the top slot(s) for the yield result(s) (CORO_YIELD/GET_RET) */
            maxreg += f->nrettypes > 1 ? f->nrettypes : 1;
        if (maxreg > 255) {                                     /* maxReg is a u8: the yield window must fit the budget too */
            fprintf(stderr, "typec: coroutine '%.*s' exceeds the 256-register budget once its yield window is reserved (maxreg %d)\n",
                    f->namelen, f->name, maxreg);
            if (pmap != phys) free(pmap);
            return 1;
        }

        int max_nargs = 0, max_nrets = 0;                       /* largest call arg-window + tuple result count */
        for (int c = 0; c < f->ncode; c++) {
            tc_ir_op o = f->code[c].op;
            if (o == TC_IROP_CALL || o == TC_IROP_CALL_INDIRECT || o == TC_IROP_CALL_METHOD || o == TC_IROP_FFI_CALL) {   /* all put args in the window */
                if (f->code[c].nvals > max_nargs) max_nargs = f->code[c].nvals;
                if (f->code[c].ndests > max_nargs) max_nargs = f->code[c].ndests;   /* results land in the window */
            }
            if (o == TC_IROP_ARRAY_SLICE && max_nargs < 2) max_nargs = 2;   /* start/end in window[0..1] */
            if (o == TC_IROP_RET && f->code[c].nvals > max_nrets) max_nrets = f->code[c].nvals;
        }
        if (max_nrets > max_nargs) max_nargs = max_nrets;       /* return scratch at maxReg+1.. also fits in the margin */

        tc_constpool cp = { 0 };
        uint32_t *words = (uint32_t *)malloc(sizeof(uint32_t) * (size_t)(f->ncode * 4 + 16));
        int *safept  = f->ncode ? (int *)malloc(sizeof(int) * (size_t)f->ncode) : NULL;
        int *safept2 = f->ncode ? (int *)malloc(sizeof(int) * (size_t)f->ncode) : NULL;   /* second word of a multi-word lowering */
        uint8_t *dead = f->nregs ? (uint8_t *)calloc((size_t)f->nregs, 1) : NULL;        /* vregs isel deleted: kept out of the GC map */
        int nw = tc_emit_func(f, pmap, words, f->ncode * 4 + 16, &cp, maxreg, prog, func_struct_base[i], func_class_base[i], func_str_base[i], safept, safept2, dead);
        while (nw < -1) {
            uint32_t *grown = (uint32_t *)realloc(words, sizeof(uint32_t) * (size_t)(-nw - 2));
            if (!grown) { nw = -1; break; }
            words = grown;
            nw = tc_emit_func(f, pmap, words, -nw - 2, &cp, maxreg, prog, func_struct_base[i], func_class_base[i], func_str_base[i], safept, safept2, dead);
        }
        if (nw < 0) {                          /* unresolved callee etc. — hard failure, never a bogus binary */
            fprintf(stderr, "typec: emission failed in '%.*s'\n", f->namelen, f->name);
            free(words); free(safept); free(safept2); free(dead); tc_constpool_free(&cp);
            if (pmap != phys) free(pmap);
            return 1;                          /* remaining buffers are process-lifetime; the build aborts */
        }

        w16(&b, 0xFFFF);                       /* nameIndex (none) */
        w16(&b, (unsigned)cp.nk);              /* constPoolSlots */
        w32(&b, (uint32_t)nw);                 /* codeSize */
        w8(&b, (unsigned)f->nparams);          /* numParams */
        w8(&b, (unsigned)f->nrettypes);        /* numReturns */
        w8(&b, (unsigned)((f->is_coroutine ? 0x01 : 0) | (f->is_ask_body ? 0x02 : 0)));   /* flags: TV_FUNC_COROUTINE, TV_FUNC_ASK_BODY */
        w8(&b, (unsigned)maxreg);              /* maxReg (own allocated regs; window is above it) */
        {   /* TYPEC_DEBUG_PHYS=<fn>: the vreg -> physical-register map, for chasing clobbers */
            const char *want = getenv("TYPEC_DEBUG_PHYS");
            if (want && f->namelen == (int)strlen(want) && memcmp(f->name, want, (size_t)f->namelen) == 0)
                for (int v = 0; v < (int)f->nregs; v++) fprintf(stderr, "[phys] %%%d -> r%d\n", v, pmap[v]);
        }
        if (getenv("TYPEC_DEBUG_FUNCS")) {
            int spc = 0; if (safept) for (int c2 = 0; c2 < f->ncode; c2++) if (safept[c2] >= 0) spc++;
            fprintf(stderr, "[func %d] '%.*s' nw=%d cp=%d maxreg=%d window=%d params=%d rets=%d coro=%d safepts=%d\n",
                    i, f->namelen, f->name, nw, cp.nk, maxreg, max_nargs, f->nparams, f->nrettypes, (int)f->is_coroutine, spc);
        }
        if (maxreg + 3 + max_nargs > 512) {            /* sane bound: a frame can never exceed 256 regs + window */
            fprintf(stderr, "typec: function '%.*s' computed an absurd framesize (%d = maxreg %d + window %d) — refusing to emit\n",
                    f->namelen, f->name, maxreg + 3 + max_nargs, maxreg, max_nargs);
            if (pmap != phys) free(pmap);
            return 1;
        }
        w32(&b, (uint32_t)(maxreg + 3 + max_nargs));   /* framesize: own regs + 2 link slots + arg window */
        if (getenv("TYPEC_DEBUG_GCMAP")) fprintf(stderr, "[gcfn] %d\n", i);   /* block marker: maps below belong to fn[i] */
        if (safept) write_gc_maps(&b, f, pmap, maxreg, safept, safept2, dead);   /* gcMapCount + safepoint bitmaps */
        else w16(&b, 0);
        w8(&b, (unsigned)f->has_bnt);          /* has_bnt: VM allocates reg null-bits if any fn sets it */
        for (int s = 0; s < cp.nk; s++) w32(&b, cp.k[cp.nk - 1 - s]);   /* const pool: forward in file = key list reversed */
        for (int w = 0; w < nw; w++) w32(&b, words[w]);                 /* code (after const pool) */

        tc_constpool_free(&cp);
        free(words);
        free(safept); free(safept2); free(dead);
        if (pmap != phys) free(pmap);
    }

    if (getenv("TYPEC_DEBUG_ISEL")) tc_emit_isel_report(stderr);   /* which immediate forms fired, and what was refused */

    /* 8.7 FFI table — per entry: libNameStrIdx:u16, methodOrdinal:u8, flags:u8, nargs:u8, nrets:u8, methodNameStrIdx:u16 */
    for (int i = 0; i < prog->nffi; i++) {
        w16(&b, (unsigned)ffi_entry_stridx[i]);
        w8(&b, (unsigned)prog->ffi[i].ordinal);
        w8(&b, 0);                             /* flags (resolved at load time) */
        w8(&b, (unsigned)prog->ffi[i].nargs);
        w8(&b, (unsigned)prog->ffi[i].nrets);
        w16(&b, (unsigned)ffi_entry_mstridx[i]);   /* method name string index (loader name-match) */
    }

    /* 8.8 Shape-sets pool + per-function shape descriptors (v18 always present) */
    w16(&b, 0);                                /* numShapeSets */
    for (int i = 0; i < nf; i++) w16(&b, 0);   /* nShapeDescs per function */

    tc_emit_struct_map = NULL; tc_emit_class_map = NULL;
    free(smap); free(scanon); free(cmap); free(ccanon);
    free(func_struct_base); free(struct_allocs); free(func_class_base); free(class_nfields); free(class_allocs); free(func_str_base); free(strs);
    free(ffi_libs); free(ffi_liblens); free(ffi_entry_stridx); free(ffi_entry_mstridx);

    *out_data = b.p;                           /* caller owns it; free() when done */
    *out_size = b.n;
    return 0;
}

int tc_tvbc_write(const tc_ir_program *prog, const char *path) {
    unsigned char *data = NULL;
    size_t size = 0;
    int rc = tc_tvbc_build(prog, &data, &size);
    if (rc != 0) return rc;

    FILE *fp = fopen(path, "wb");
    if (!fp) { free(data); return 1; }
    size_t wrote = fwrite(data, 1, size, fp);
    fclose(fp);
    free(data);
    return wrote == size ? 0 : 2;
}

/* Build the VM-ready tv_loaded_program directly from the compiler IR — no byte round trip.
 * Same IR walking as tc_tvbc_build, but every field is written into the loaded structure and
 * every array is allocated with the VM allocator (so tv_program_free owns it). On success
 * *out_prog is a heap tv_loaded_program the caller frees with tv_program_free. */
int tc_tvbc_build_program(const tc_ir_program *prog, tv_loaded_program **out_prog) {
    int nf = prog->nfuncs;
    int entry = 0;
    for (int i = 0; i < nf; i++)
        if (prog->funcs[i]->is_entry) { entry = i; break; }
    if (entry == 0 && nf > 0 && !prog->funcs[0]->is_entry)
        for (int i = 0; i < nf; i++)
            if (prog->funcs[i]->namelen == 4 && memcmp(prog->funcs[i]->name, "main", 4) == 0) { entry = i; break; }

    int *func_struct_base = (int *)malloc(sizeof(int) * (size_t)(nf > 0 ? nf : 1));
    int *func_class_base  = (int *)malloc(sizeof(int) * (size_t)(nf > 0 ? nf : 1));
    int *func_str_base    = (int *)malloc(sizeof(int) * (size_t)(nf > 0 ? nf : 1));
    const tc_ir_instr **struct_allocs = NULL; int nshapes = 0, scap = 0;
    int *class_nfields = NULL; const tc_ir_instr **class_allocs = NULL; int nclasses = 0, ccap = 0;
    const tc_ir_instr **strs = NULL; int nstrs = 0, strcap = 0;
    for (int i = 0; i < nf; i++) {
        func_struct_base[i] = nshapes;
        func_class_base[i]  = nclasses;
        func_str_base[i]    = nstrs;
        const tc_ir_func *f = prog->funcs[i];
        for (int c = 0; c < f->ncode; c++) {
            if (f->code[c].op == TC_IROP_STR_CONST) {
                if (nstrs == strcap) { strcap = strcap ? strcap * 2 : 8; strs = (const tc_ir_instr **)realloc(strs, sizeof(tc_ir_instr *) * (size_t)strcap); }
                strs[nstrs++] = &f->code[c];
            }
            if (f->code[c].op == TC_IROP_STRUCT_ALLOC) {
                if (nshapes == scap) { scap = scap ? scap * 2 : 8; struct_allocs = (const tc_ir_instr **)realloc(struct_allocs, sizeof(tc_ir_instr *) * (size_t)scap); }
                struct_allocs[nshapes++] = &f->code[c];
            } else if (f->code[c].op == TC_IROP_CLASS_ALLOC) {
                if (nclasses == ccap) { ccap = ccap ? ccap * 2 : 8;
                    class_nfields = (int *)realloc(class_nfields, sizeof(int) * (size_t)ccap);
                    class_allocs = (const tc_ir_instr **)realloc(class_allocs, sizeof(tc_ir_instr *) * (size_t)ccap); }
                int nfld = (int)f->code[c].imm; class_nfields[nclasses] = nfld < 0 ? 0 : nfld;
                class_allocs[nclasses++] = &f->code[c];
            }
        }
    }
    append_native_shapes(prog, &struct_allocs, &nshapes, &scap);

    int *smap = (int *)malloc(sizeof(int) * (size_t)(nshapes > 0 ? nshapes : 1));
    int *scanon = (int *)malloc(sizeof(int) * (size_t)(nshapes > 0 ? nshapes : 1));
    int nscanon = 0;
    for (int s = 0; s < nshapes; s++) {
        int hit = -1;
        int nfa = (int)struct_allocs[s]->imm; if (nfa < 0) nfa = 0;
        for (int q = 0; q < nscanon && hit < 0; q++) {
            const tc_ir_instr *o = struct_allocs[scanon[q]];
            int nfb = (int)o->imm; if (nfb < 0) nfb = 0;
            if (nfa != nfb) continue;
            int same = 1;
            for (int fld = 0; fld < nfa && same; fld++) {
                unsigned ta, sa, tb, sb2;
                alloc_field(struct_allocs[s], fld, &ta, &sa);
                alloc_field(o, fld, &tb, &sb2);
                unsigned fa = struct_allocs[s]->field_null && struct_allocs[s]->field_null[fld] ? 1u : 0u;
                unsigned fb = o->field_null && o->field_null[fld] ? 1u : 0u;
                if (ta != tb || sa != sb2 || fa != fb) same = 0;
            }
            if (same) hit = q;
        }
        if (hit < 0) { scanon[nscanon] = s; hit = nscanon++; }
        smap[s] = hit;
    }
    int *cmap = (int *)malloc(sizeof(int) * (size_t)(nclasses > 0 ? nclasses : 1));
    int *ccanon = (int *)malloc(sizeof(int) * (size_t)(nclasses > 0 ? nclasses : 1));
    int nccanon = 0;
    for (int s = 0; s < nclasses; s++) {
        int hit = -1;
        const tc_ir_instr *in = class_allocs[s];
        for (int q = 0; q < nccanon && hit < 0; q++) {
            const tc_ir_instr *o = class_allocs[ccanon[q]];
            if (in->namelen == o->namelen && in->name && o->name &&
                memcmp(in->name, o->name, (size_t)in->namelen) == 0) hit = q;
        }
        if (hit < 0) { ccanon[nccanon] = s; hit = nccanon++; }
        cmap[s] = hit;
    }

    for (int fi = 0; fi < nf; fi++) {
        const tc_ir_func *fn = prog->funcs[fi];
        for (int c = 0; c < fn->ncode; c++)
            if (fn->code[c].op == TC_IROP_FFI_CALL) {
                const tc_ir_instr *in = &fn->code[c];
                tc_ir_ffi_intern((tc_ir_program *)prog, in->name, in->namelen, in->ffi_method, in->ffi_methodlen, (int)in->imm, in->nvals, in->ndests > 0 ? 1 : 0);
            }
    }

    const char **ffi_libs = NULL; int *ffi_liblens = NULL; int n_ffi_libs = 0;
    int *ffi_entry_stridx  = prog->nffi > 0 ? (int *)malloc(sizeof(int) * (size_t)prog->nffi) : NULL;
    int *ffi_entry_mstridx = prog->nffi > 0 ? (int *)malloc(sizeof(int) * (size_t)prog->nffi) : NULL;
    for (int i = 0; i < prog->nffi; i++) {
        int found = -1;
        for (int j = 0; j < n_ffi_libs; j++)
            if (ffi_liblens[j] == prog->ffi[i].liblen && memcmp(ffi_libs[j], prog->ffi[i].lib, (size_t)prog->ffi[i].liblen) == 0) { found = j; break; }
        if (found < 0) {
            ffi_libs = (const char **)realloc(ffi_libs, sizeof(char *) * (size_t)(n_ffi_libs + 1));
            ffi_liblens = (int *)realloc(ffi_liblens, sizeof(int) * (size_t)(n_ffi_libs + 1));
            ffi_libs[n_ffi_libs] = prog->ffi[i].lib; ffi_liblens[n_ffi_libs] = prog->ffi[i].liblen;
            found = n_ffi_libs++;
        }
        ffi_entry_stridx[i] = nstrs + found;
        int mfound = -1;
        for (int j = 0; j < n_ffi_libs; j++)
            if (prog->ffi[i].method && ffi_libs[j] && ffi_liblens[j] == prog->ffi[i].methodlen && memcmp(ffi_libs[j], prog->ffi[i].method, (size_t)prog->ffi[i].methodlen) == 0) { mfound = j; break; }
        if (mfound < 0) {
            ffi_libs = (const char **)realloc(ffi_libs, sizeof(char *) * (size_t)(n_ffi_libs + 1));
            ffi_liblens = (int *)realloc(ffi_liblens, sizeof(int) * (size_t)(n_ffi_libs + 1));
            ffi_libs[n_ffi_libs] = prog->ffi[i].method; ffi_liblens[n_ffi_libs] = prog->ffi[i].methodlen;
            mfound = n_ffi_libs++;
        }
        ffi_entry_mstridx[i] = nstrs + mfound;
    }
    int total_strings = nstrs + n_ffi_libs;

    int rc = 0;
    tv_loaded_program *P = (tv_loaded_program *)TV_CALLOC(1, sizeof(tv_loaded_program));
    if (!P) { rc = 1; goto cleanup; }

    P->version          = TVBC_VERSION;
    P->flags            = 0;
    P->num_strings      = (uint16_t)total_strings;
    P->num_globals      = (uint16_t)prog->nglobals;
    P->num_structs      = (uint16_t)nscanon;
    P->num_classes      = (uint16_t)nccanon;
    P->num_functions    = (uint16_t)nf;
    P->entry_func_index = (uint16_t)entry;
    P->num_method_slots = (uint16_t)prog->num_method_slots;
    P->num_method_names = 0;
    P->ffi_table_count  = (uint16_t)prog->nffi;
    P->owns_fn_memory   = 1;

    /* strings: literals then FFI lib names */
    P->strings = (tv_loaded_string *)TV_CALLOC(total_strings > 0 ? (size_t)total_strings : 1, sizeof(tv_loaded_string));
    if (!P->strings && total_strings > 0) { rc = 1; goto cleanup; }
    for (int s = 0; s < nstrs; s++) {
        int len = strs[s]->namelen < 0 ? 0 : strs[s]->namelen;
        char *buf = (char *)TV_MALLOC((size_t)len + 1);
        if (!buf) { rc = 1; goto cleanup; }
        memcpy(buf, strs[s]->name, (size_t)len); buf[len] = '\0';
        P->strings[s].length = (uint32_t)len; P->strings[s].data = buf;
    }
    for (int s = 0; s < n_ffi_libs; s++) {
        int len = ffi_liblens[s];
        char *buf = (char *)TV_MALLOC((size_t)len + 1);
        if (!buf) { rc = 1; goto cleanup; }
        memcpy(buf, ffi_libs[s], (size_t)len); buf[len] = '\0';
        P->strings[nstrs + s].length = (uint32_t)len; P->strings[nstrs + s].data = buf;
    }

    /* globals */
    P->globals = (tv_loaded_global *)TV_CALLOC(prog->nglobals > 0 ? (size_t)prog->nglobals : 1, sizeof(tv_loaded_global));
    if (!P->globals && prog->nglobals > 0) { rc = 1; goto cleanup; }
    for (int i = 0; i < prog->nglobals; i++) {
        unsigned tag, sub; field_tag_sub(prog->globals[i].type, &tag, &sub);
        P->globals[i].type.tag = (uint8_t)tag; P->globals[i].type.sub = (uint8_t)sub;
    }
    if (tv_derive_globals_ptr_count(P) != 0) { rc = 1; goto cleanup; }

    /* struct shapes (deduped) */
    P->struct_shapes = (tv_loaded_struct_shape *)TV_CALLOC(nscanon > 0 ? (size_t)nscanon : 1, sizeof(tv_loaded_struct_shape));
    if (!P->struct_shapes && nscanon > 0) { rc = 1; goto cleanup; }
    for (int sq = 0; sq < nscanon; sq++) {
        int s = scanon[sq];
        int nfld = (int)struct_allocs[s]->imm; if (nfld < 0) nfld = 0;
        if (nfld > 255) {
            fprintf(stderr, "typec: struct shape %d has %d fields (max 255)\n", sq, nfld);
            rc = 1; goto cleanup;
        }
        tv_loaded_struct_shape *S = &P->struct_shapes[sq];
        S->num_fields = (uint16_t)nfld;
        S->data_size  = (uint16_t)(nfld * 8);
        S->fields = (tv_struct_field_shape *)TV_CALLOC(nfld > 0 ? (size_t)nfld : 1, sizeof(tv_struct_field_shape));
        if (!S->fields && nfld > 0) { rc = 1; goto cleanup; }
        for (int fld = 0; fld < nfld; fld++) {
            unsigned tag, sub; alloc_field(struct_allocs[s], fld, &tag, &sub);
            unsigned flag = struct_allocs[s]->field_null && struct_allocs[s]->field_null[fld] ? 0x01u : 0u;
            S->fields[fld].type.tag = (uint8_t)tag;
            S->fields[fld].type.sub = (uint8_t)sub;
            S->fields[fld].flags    = (uint8_t)flag;
        }
        if (tv_derive_struct_shape(S, (uint16_t)sq) != 0) { rc = 1; goto cleanup; }
    }

    /* class shapes (deduped) */
    P->class_shapes = (tv_loaded_class_shape *)TV_CALLOC(nccanon > 0 ? (size_t)nccanon : 1, sizeof(tv_loaded_class_shape));
    if (!P->class_shapes && nccanon > 0) { rc = 1; goto cleanup; }
    for (int sq = 0; sq < nccanon; sq++) {
        int s = ccanon[sq];
        int nfld = class_nfields[s];
        const char *cname = class_allocs[s]->name; int cnamelen = class_allocs[s]->namelen;
        enum { MAX_CLASS_METHODS = 256 };
        uint16_t mids[MAX_CLASS_METHODS], mfis[MAX_CLASS_METHODS]; int nm = 0;
        const char *mnames_of[MAX_CLASS_METHODS]; int mnamelens_of[MAX_CLASS_METHODS];
        if (cname) for (int fi = 0; fi < nf; fi++) {
            const tc_ir_func *mf = prog->funcs[fi];
            if (mf->namelen > cnamelen + 1 && memcmp(mf->name, cname, (size_t)cnamelen) == 0 && mf->name[cnamelen] == '.') {
                int color = tc_ir_method_slot(prog, mf->name + cnamelen + 1, mf->namelen - cnamelen - 1);
                if (color < 0) continue;
                if (nm == MAX_CLASS_METHODS) {
                    fprintf(stderr, "typec: class '%.*s' has more than %d methods — refusing to emit\n", cnamelen, cname, MAX_CLASS_METHODS);
                    rc = 1; goto cleanup;
                }
                mids[nm] = (uint16_t)color; mfis[nm] = (uint16_t)fi; mnames_of[nm] = mf->name + cnamelen + 1; mnamelens_of[nm] = mf->namelen - cnamelen - 1; nm++;
            }
        }
        int nown = nm;
        if (cname) for (int ai = 0; ai < prog->nmaliases; ai++) {
            int cl = prog->maliases[ai].clslen;
            if (!(cnamelen == cl || (!prog->maliases[ai].exact && cnamelen > cl && cname[cl] == '$')) || memcmp(cname, prog->maliases[ai].cls, (size_t)cl) != 0) continue;
            int impl = -1, held = 0;
            for (int mi = nown; mi < nm && !held; mi++)
                held = mnamelens_of[mi] == prog->maliases[ai].ikeylen && memcmp(mnames_of[mi], prog->maliases[ai].ikey, (size_t)mnamelens_of[mi]) == 0;
            if (held) continue;
            for (int mi = 0; mi < nm && impl < 0; mi++)
                if (mnamelens_of[mi] == prog->maliases[ai].ckeylen && memcmp(mnames_of[mi], prog->maliases[ai].ckey, (size_t)mnamelens_of[mi]) == 0) impl = mi;
            int color = tc_ir_method_slot(prog, prog->maliases[ai].ikey, prog->maliases[ai].ikeylen);
            if (impl < 0 || color < 0) {
                fprintf(stderr, "typec: internal: class '%.*s' has no function for aliased method '%.*s' -> '%.*s'\n",
                        cnamelen, cname, prog->maliases[ai].ikeylen, prog->maliases[ai].ikey, prog->maliases[ai].ckeylen, prog->maliases[ai].ckey);
                rc = 1; goto cleanup;
            }
            if (nm == MAX_CLASS_METHODS) { fprintf(stderr, "typec: class '%.*s' has more than %d methods — refusing to emit\n", cnamelen, cname, MAX_CLASS_METHODS); rc = 1; goto cleanup; }
            mids[nm] = (uint16_t)color; mfis[nm] = mfis[impl]; mnames_of[nm] = prog->maliases[ai].ikey; mnamelens_of[nm] = prog->maliases[ai].ikeylen; nm++;
        }
        tv_loaded_class_shape *C = &P->class_shapes[sq];
        C->uid = (uint32_t)tc_ir_class_uid((tc_ir_program *)prog, cname, cnamelen);
        C->num_fields = (uint8_t)nfld;
        C->num_methods = (uint16_t)nm;
        C->fields = (tv_class_field_shape *)TV_CALLOC(nfld > 0 ? (size_t)nfld : 1, sizeof(tv_class_field_shape));
        if (!C->fields && nfld > 0) { rc = 1; goto cleanup; }
        uint64_t ptrbm[4] = { 0, 0, 0, 0 };
        for (int fld = 0; fld < nfld; fld++) {
            unsigned tag, sub; alloc_field(class_allocs[s], fld, &tag, &sub);
            unsigned flag = class_allocs[s]->field_null && class_allocs[s]->field_null[fld] ? 0x01u : 0u;
            C->fields[fld].local_field_id = (uint8_t)fld;
            C->fields[fld].type.tag = (uint8_t)tag;
            C->fields[fld].type.sub = (uint8_t)sub;
            C->fields[fld].flags    = (uint8_t)flag;
            if (tag == 1 && fld < 256) ptrbm[fld / 64] |= (uint64_t)1 << (fld % 64);
        }
        C->methods = (tv_class_method_entry *)TV_CALLOC(nm > 0 ? (size_t)nm : 1, sizeof(tv_class_method_entry));
        if (!C->methods && nm > 0) { rc = 1; goto cleanup; }
        for (int mi = 0; mi < nm; mi++) { C->methods[mi].method_id = mids[mi]; C->methods[mi].func_index = mfis[mi]; }
        {
            int bmcap = (prog->nmnames + 63) / 64;
            if (bmcap > 0xFFFF) {
                fprintf(stderr, "typec: method-name universe (%d names) exceeds the class-shape bitmap capacity — refusing to emit\n", prog->nmnames);
                rc = 1; goto cleanup;
            }
            uint64_t *mbm = bmcap ? (uint64_t *)calloc((size_t)bmcap, sizeof(uint64_t)) : NULL; int nwords = 0;
            for (int mi = 0; mi < nm; mi++) {
                int mid = tc_ir_method_name_id(prog, mnames_of[mi], mnamelens_of[mi]);
                if (mid < 0 || mid / 64 >= bmcap) {
                    fprintf(stderr, "typec: internal: method '%.*s' of class '%.*s' has no name id\n", mnamelens_of[mi], mnames_of[mi], cnamelen, cname);
                    free(mbm); rc = 1; goto cleanup;
                }
                mbm[mid / 64] |= (uint64_t)1 << (mid % 64); if (mid / 64 + 1 > nwords) nwords = mid / 64 + 1;
            }
            C->method_name_bm_size = (uint16_t)nwords;
            if (nwords > 0) {
                C->method_name_bm = (uint64_t *)TV_CALLOC((size_t)nwords, sizeof(uint64_t));
                if (!C->method_name_bm) { free(mbm); rc = 1; goto cleanup; }
                for (int j = 0; j < nwords; j++) C->method_name_bm[j] = mbm[j];
            }
            free(mbm);
        }
        for (int j = 0; j < 4; j++) C->ptr_bitmap[j] = ptrbm[j];
        if (tv_derive_class_shape(C, (uint16_t)sq, P->num_method_slots) != 0) { rc = 1; goto cleanup; }
    }

    /* functions */
    tc_emit_struct_map = smap; tc_emit_class_map = cmap;
    P->functions = (tv_loaded_function *)TV_CALLOC(nf > 0 ? (size_t)nf : 1, sizeof(tv_loaded_function));
    if (!P->functions && nf > 0) { tc_emit_struct_map = NULL; tc_emit_class_map = NULL; rc = 1; goto cleanup; }
    for (int i = 0; i < nf; i++) {
        const tc_ir_func *f = prog->funcs[i];
        uint8_t phys[1] = { 0 };
        uint8_t *pmap = f->nregs ? (uint8_t *)malloc(f->nregs) : phys;
        int np = tc_regalloc_func(f, pmap);
        if (np < 0) {
            fprintf(stderr, "typec: function '%.*s' exceeds the 256-register budget (%d vregs live)\n", f->namelen, f->name, (int)f->nregs);
            if (pmap != phys) free(pmap);
            tc_emit_struct_map = NULL; tc_emit_class_map = NULL; rc = 1; goto cleanup;
        }
        int maxreg = np > 0 ? np - 1 : 0;
        if (maxreg < f->nparams - 1) maxreg = f->nparams - 1;
        if (maxreg < f->nrettypes - 1) maxreg = f->nrettypes - 1;
        if (maxreg < 0) maxreg = 0;
        if (f->is_coroutine) maxreg += f->nrettypes > 1 ? f->nrettypes : 1;
        if (maxreg > 255) {
            fprintf(stderr, "typec: coroutine '%.*s' exceeds the 256-register budget once its yield window is reserved (maxreg %d)\n", f->namelen, f->name, maxreg);
            if (pmap != phys) free(pmap);
            tc_emit_struct_map = NULL; tc_emit_class_map = NULL; rc = 1; goto cleanup;
        }

        int max_nargs = 0, max_nrets = 0;
        for (int c = 0; c < f->ncode; c++) {
            tc_ir_op o = f->code[c].op;
            if (o == TC_IROP_CALL || o == TC_IROP_CALL_INDIRECT || o == TC_IROP_CALL_METHOD || o == TC_IROP_FFI_CALL) {
                if (f->code[c].nvals > max_nargs) max_nargs = f->code[c].nvals;
                if (f->code[c].ndests > max_nargs) max_nargs = f->code[c].ndests;
            }
            if (o == TC_IROP_ARRAY_SLICE && max_nargs < 2) max_nargs = 2;
            if (o == TC_IROP_RET && f->code[c].nvals > max_nrets) max_nrets = f->code[c].nvals;
        }
        if (max_nrets > max_nargs) max_nargs = max_nrets;

        tc_constpool cp = { 0 };
        uint32_t *words = (uint32_t *)malloc(sizeof(uint32_t) * (size_t)(f->ncode * 4 + 16));
        int *safept  = f->ncode ? (int *)malloc(sizeof(int) * (size_t)f->ncode) : NULL;
        int *safept2 = f->ncode ? (int *)malloc(sizeof(int) * (size_t)f->ncode) : NULL;
        uint8_t *dead = f->nregs ? (uint8_t *)calloc((size_t)f->nregs, 1) : NULL;
        int nw = tc_emit_func(f, pmap, words, f->ncode * 4 + 16, &cp, maxreg, prog, func_struct_base[i], func_class_base[i], func_str_base[i], safept, safept2, dead);
        while (nw < -1) {
            uint32_t *grown = (uint32_t *)realloc(words, sizeof(uint32_t) * (size_t)(-nw - 2));
            if (!grown) { nw = -1; break; }
            words = grown;
            nw = tc_emit_func(f, pmap, words, -nw - 2, &cp, maxreg, prog, func_struct_base[i], func_class_base[i], func_str_base[i], safept, safept2, dead);
        }
        if (nw < 0) {
            fprintf(stderr, "typec: emission failed in '%.*s'\n", f->namelen, f->name);
            free(words); free(safept); free(safept2); free(dead); tc_constpool_free(&cp);
            if (pmap != phys) free(pmap);
            tc_emit_struct_map = NULL; tc_emit_class_map = NULL; rc = 1; goto cleanup;
        }
        if (maxreg + 3 + max_nargs > 512) {
            fprintf(stderr, "typec: function '%.*s' computed an absurd framesize (%d = maxreg %d + window %d) — refusing to emit\n",
                    f->namelen, f->name, maxreg + 3 + max_nargs, maxreg, max_nargs);
            free(words); free(safept); free(safept2); free(dead); tc_constpool_free(&cp);
            if (pmap != phys) free(pmap);
            tc_emit_struct_map = NULL; tc_emit_class_map = NULL; rc = 1; goto cleanup;
        }

        tv_loaded_function *fn = &P->functions[i];
        fn->name_index       = 0xFFFF;
        fn->const_pool_slots = (uint16_t)cp.nk;
        fn->code_size        = (uint32_t)nw;
        fn->num_params       = (uint8_t)f->nparams;
        fn->num_returns      = (uint8_t)f->nrettypes;
        fn->flags            = (uint8_t)((f->is_coroutine ? TV_FUNC_COROUTINE : 0) | (f->is_ask_body ? TV_FUNC_ASK_BODY : 0));
        fn->max_reg          = (uint8_t)maxreg;
        fn->framesize        = (uint32_t)(maxreg + 3 + max_nargs);
        fn->has_bnt          = (uint8_t)f->has_bnt;

        if (tv_derive_function_blob(P, fn) != 0) {
            free(words); free(safept); free(safept2); free(dead); tc_constpool_free(&cp);
            if (pmap != phys) free(pmap);
            tc_emit_struct_map = NULL; tc_emit_class_map = NULL; rc = 1; goto cleanup;
        }
        for (int sidx = 0; sidx < cp.nk; sidx++) fn->memory[sidx] = cp.k[cp.nk - 1 - sidx];
        for (int w = 0; w < nw; w++) fn->base[w] = (uint32_t)words[w];

        int count = safept ? gc_safepoint_count(f, safept, safept2) : 0;
        fn->gc_map_count = (uint16_t)count;
        fn->gc_map_bpe   = 0;
        fn->gc_map_data  = NULL;
        if (count > 0) {
            fn->gc_map_bpe = tv_derive_gc_map_bpe((uint8_t)maxreg);
            size_t sz = (size_t)count * (size_t)(4 + fn->gc_map_bpe);
            fn->gc_map_data = (uint8_t *)TV_MALLOC(sz);
            if (!fn->gc_map_data) {
                free(words); free(safept); free(safept2); free(dead); tc_constpool_free(&cp);
                if (pmap != phys) free(pmap);
                tc_emit_struct_map = NULL; tc_emit_class_map = NULL; rc = 1; goto cleanup;
            }
            build_gc_map_entries(f, pmap, maxreg, safept, safept2, dead, fn->gc_map_data);
        }
        fn->n_shape_descs   = 0;
        fn->shape_desc_data = NULL;

        tc_constpool_free(&cp);
        free(words); free(safept); free(safept2); free(dead);
        if (pmap != phys) free(pmap);
    }
    if (getenv("TYPEC_DEBUG_ISEL")) tc_emit_isel_report(stderr);
    tc_emit_struct_map = NULL; tc_emit_class_map = NULL;

    /* Program-level BNT flag: the VM allocates register null-bits only when this is set.
       The loader derives it; the direct builder must too, or nullable/BNT programs run wrong. */
    P->has_bnt = tv_derive_program_has_bnt(P->functions, (uint16_t)nf);

    /* FFI table — allocate, keep wire fields for serialization, resolve synchronously */
    if (prog->nffi > 0) {
        P->ffi_table      = (tv_ffi_entry *)TV_CALLOC((size_t)prog->nffi, sizeof(tv_ffi_entry));
        P->ffi_lib_str_idx = (uint16_t *)TV_MALLOC((size_t)prog->nffi * sizeof(uint16_t));
        P->ffi_ordinal     = (uint8_t *)TV_MALLOC((size_t)prog->nffi * sizeof(uint8_t));
        P->ffi_method_str_idx = (uint16_t *)TV_MALLOC((size_t)prog->nffi * sizeof(uint16_t));
        if (!P->ffi_table || !P->ffi_lib_str_idx || !P->ffi_ordinal || !P->ffi_method_str_idx) { rc = 1; goto cleanup; }
        for (int i = 0; i < prog->nffi; i++) {
            P->ffi_lib_str_idx[i] = (uint16_t)ffi_entry_stridx[i];
            P->ffi_method_str_idx[i] = (uint16_t)ffi_entry_mstridx[i];
            P->ffi_ordinal[i]     = (uint8_t)prog->ffi[i].ordinal;
            P->ffi_table[i].fn    = NULL;
            P->ffi_table[i].flags = 0;
            P->ffi_table[i].nargs = (uint8_t)prog->ffi[i].nargs;
            P->ffi_table[i].nrets = (uint8_t)prog->ffi[i].nrets;
        }
        tv_resolve_ffi_sync(P, P->ffi_lib_str_idx, P->ffi_ordinal);
    }

    /* shape-sets: none (matches num_shape_sets = 0) */
    P->num_shape_sets = 0;
    P->shape_sets = NULL;

cleanup:
    free(smap); free(scanon); free(cmap); free(ccanon);
    free(func_struct_base); free(struct_allocs); free(func_class_base); free(class_nfields); free(class_allocs); free(func_str_base); free(strs);
    free(ffi_libs); free(ffi_liblens); free(ffi_entry_stridx); free(ffi_entry_mstridx);
    if (rc != 0) { tv_program_free(P); return rc; }
    *out_prog = P;
    return 0;
}
