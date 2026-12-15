/**
 * tc_color.c - Greedy slot coloring. See tc_color.h.
 *
 * Same algorithm as the reference compiler's field-coloring.ts / method-coloring.ts (which are
 * two copies of one routine there; here they are one). Differences are robustness, not
 * behaviour: we never throw, we report the ABI overflow to the caller instead of aborting, we
 * tolerate duplicate ids within a shape, and we distinguish "name exists but no shape carries
 * it" (slot -1) from slot 0 — the reference silently assigns such a name a real slot.
 */

#include "tc_color.h"

#include <stdint.h>
#include <stdlib.h>
#include <string.h>

/* Adjacency as a bitset matrix: names are dense small ints, and shapes are small, so the
 * O(n^2/8) bytes beat a hash set per node and keep iteration order deterministic for free. */
#define BIT_WORDS(n) (((size_t)(n) + 63u) / 64u)

/* index of the lowest set bit; x must be non-zero. Written out rather than using
 * a builtin, to match the popcount below and keep this file free of intrinsics. */
static int ctz64(uint64_t x) {
    int n = 0;
    if (!(x & 0xFFFFFFFFull)) { n += 32; x >>= 32; }
    if (!(x & 0xFFFFull))     { n += 16; x >>= 16; }
    if (!(x & 0xFFull))       { n += 8;  x >>= 8;  }
    if (!(x & 0xFull))        { n += 4;  x >>= 4;  }
    if (!(x & 0x3ull))        { n += 2;  x >>= 2;  }
    if (!(x & 0x1ull))        { n += 1; }
    return n;
}
static void bit_set(uint64_t *bm, int stride_words, int r, int c) {
    bm[(size_t)r * (size_t)stride_words + (size_t)c / 64u] |= (uint64_t)1u << ((unsigned)c % 64u);
}

/* degree-descending, id-ascending — the tie-break is what makes the output reproducible
 * across the parallel lowering the battery diffs at 1 vs 16 threads */
typedef struct { int id, deg; } node;
static int node_cmp(const void *pa, const void *pb) {
    const node *a = (const node *)pa, *b = (const node *)pb;
    if (a->deg != b->deg) return b->deg - a->deg;
    return a->id - b->id;
}

int tc_color_assign(tc_arena *a, const tc_color_shape *shapes, int nshapes,
                    int nnames, int max_slots, tc_coloring *out) {
    out->slot = NULL; out->nnames = nnames; out->nslots = 0;
    if (nnames <= 0) return 0;

    int *slot = (int *)tc_arena_alloc(a, sizeof(int) * (size_t)nnames);
    for (int i = 0; i < nnames; i++) slot[i] = -1;
    out->slot = slot;

    /* which names any shape actually carries — the rest stay -1 */
    unsigned char *present = (unsigned char *)calloc((size_t)nnames, 1);
    if (!present) return -1;

    size_t stride = BIT_WORDS(nnames);
    uint64_t *adj = (uint64_t *)calloc((size_t)nnames * stride, sizeof(uint64_t));
    if (!adj) { free(present); return -1; }

    for (int s = 0; s < nshapes; s++) {
        const tc_color_shape *sh = &shapes[s];
        for (int i = 0; i < sh->nids; i++) {
            int u = sh->ids[i];
            if (u < 0 || u >= nnames) continue;          /* defensive: ignore, never index OOB */
            present[u] = 1;
            for (int j = i + 1; j < sh->nids; j++) {
                int v = sh->ids[j];
                if (v < 0 || v >= nnames || v == u) continue;   /* a repeated name is not adjacent to itself */
                bit_set(adj, (int)stride, u, v);
                bit_set(adj, (int)stride, v, u);
            }
        }
    }

    int nn = 0;
    node *order = (node *)calloc((size_t)nnames, sizeof(node));
    if (!order) { free(present); free(adj); return -1; }
    for (int i = 0; i < nnames; i++) {
        if (!present[i]) continue;
        int deg = 0;
        for (size_t w = 0; w < stride; w++) {
            uint64_t bits = adj[(size_t)i * stride + w];
            while (bits) { bits &= bits - 1; deg++; }        /* popcount without a builtin */
        }
        order[nn].id = i; order[nn].deg = deg; nn++;
    }
    qsort(order, (size_t)nn, sizeof(node), node_cmp);

    int maxslot = -1, rc = 0;
    unsigned char *used = (unsigned char *)calloc((size_t)nnames + 1, 1);   /* colors used by neighbours */
    if (!used) { free(present); free(adj); free(order); return -1; }
    for (int k = 0; k < nn; k++) {
        int u = order[k].id;
        int hi = -1;
        /* Walk the row a WORD at a time and skip empty words, the way the degree
         * loop above already does. Bit-at-a-time cost O(nnames) per node however
         * few neighbours it had, which made the colouring O(n^2) on edge count
         * it never looked at. Bits still come out in ascending order, so every
         * node sees the same neighbours in the same order and picks the same
         * colour — the output is byte-identical, only the scan is cheaper. */
        const uint64_t *row = adj + (size_t)u * stride;
        for (size_t w = 0; w < stride; w++) {
            uint64_t bits = row[w];
            while (bits) {
                int v = (int)(w * 64u) + ctz64(bits);
                bits &= bits - 1;
                int c = slot[v];
                if (c >= 0) { used[c] = 1; if (c > hi) hi = c; }
            }
        }
        int c = 0;
        while (c <= hi && used[c]) c++;
        for (int v = 0; v <= hi; v++) used[v] = 0;           /* clear only what we set */
        slot[u] = c;
        if (c > maxslot) maxslot = c;
    }
    free(used);

    out->nslots = maxslot + 1;
    if (out->nslots > max_slots) rc = -1;

    free(present); free(adj); free(order);
    return rc;
}
