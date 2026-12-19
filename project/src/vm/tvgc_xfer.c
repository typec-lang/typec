#include <stdio.h>
#include <stdlib.h>
#include "tvgc_core.h"
#include "tv_malloc.h"

#include <stdlib.h>
#include <string.h>

typedef struct {
    void* const* roots;
    size_t       nroots;
} retain_ctx;

static void retain_scan(tvgc* gc, void* ctx) {
    retain_ctx* rc = (retain_ctx*)ctx;
    for (size_t i = 0; i < rc->nroots; i++) tvgc_mark(gc, rc->roots[i]);
}

void tvgc_retain_only(tvgc* gc, void* const* roots, size_t nroots) {
    void (*saved_scan)(tvgc*, void*) = gc->scan_roots;
    void* saved_ctx = gc->ctx;
    uint32_t saved_major = gc->is_major;
    void (*saved_cs)(tvgc*, void*) = gc->cycle_start;
    void (*saved_md)(tvgc*, void*) = gc->mark_done;
    void (*saved_cd)(tvgc*, void*) = gc->cycle_done;
    gc->cycle_start = NULL;
    gc->mark_done   = NULL;
    gc->cycle_done  = NULL;

    retain_ctx rc = { roots, nroots };
    gc->scan_roots = retain_scan;
    gc->ctx = &rc;
    gc->is_major = 1;

    tvgc_mark_wipe(gc);

    tvgc_collect_now(gc);

    gc->scan_roots = saved_scan;
    gc->ctx = saved_ctx;
    gc->is_major = saved_major;
    gc->cycle_start = saved_cs;
    gc->mark_done   = saved_md;
    gc->cycle_done  = saved_cd;

#ifdef TVGC_VERIFY
    tvgc_verify_run(gc, "post-retain-only");
#endif
}


static void split_list(tvgc* gc, void*** src, uint32_t* src_n,
                       void*** dst, uint32_t* dst_n, uint32_t* dst_cap) {
    uint32_t keep = 0;
    for (uint32_t i = 0; i < *src_n; i++) {
        void* obj = (*src)[i];

        int ours = tvgc_in_huge(obj)
                 ? (tvgc_huge_find(&gc->huge, obj) != NULL)
                 : (tvgc_resolve(gc, obj) != NULL);

        if (!ours) { (*src)[keep++] = obj; continue; }

        if (*dst_n >= *dst_cap) {
            uint32_t cap = *dst_cap ? *dst_cap * 2 : 16;
            int refused = 0;
#ifdef TVGC_VERIFY
            if (tvgc_final_fail_pushes) { tvgc_final_fail_pushes--; refused = 1; }
#endif
            void** grown = refused ? NULL
                : (void**)TV_REALLOC(*dst, cap * sizeof(void*));
            if (!grown) { (*src)[keep++] = obj; continue; }
            *dst = grown;
            *dst_cap = cap;
        }
        (*dst)[(*dst_n)++] = obj;
    }
    *src_n = keep;
}

static void reserve_split(uint32_t n, void*** dst, uint32_t* cap) {
    if (!n) return;
    int refused = 0;
#ifdef TVGC_VERIFY
    if (tvgc_final_fail_pushes) { tvgc_final_fail_pushes--; refused = 1; }
#endif
    void** r = refused ? NULL : (void**)TV_MALLOC(n * sizeof(void*));
    if (r) { *dst = r; *cap = n; }
    else fprintf(stderr, "tvgc: detach reserve failed; entries may strand\n");
}

void tvgc_detach(tvgc* gc, tvgc_package* pkg) {
#ifdef TVGC_VERIFY
    tvgc_verify_run(gc, "pre-detach");
#endif

    memset(pkg, 0, sizeof *pkg);

    reserve_split(gc->fin_count, &pkg->finals, &pkg->fin_cap);
    reserve_split(gc->imm_count, &pkg->immortals, &pkg->imm_cap);

    split_list(gc, &gc->finals, &gc->fin_count,
               &pkg->finals, &pkg->fin_count, &pkg->fin_cap);
    split_list(gc, &gc->immortals, &gc->imm_count,
               &pkg->immortals, &pkg->imm_count, &pkg->imm_cap);

    pkg->arenas      = gc->arenas;
    pkg->arena_count = gc->arena_count;
    gc->arenas = NULL;
    gc->arena_count = gc->arena_cap = 0;

    if (!tvgc_huge_extract(&gc->huge, gc, &pkg->huge, &pkg->huge_count))
        fprintf(stderr, "tvgc: detach could not extract the huge entries; "
                        "they stay behind\n");

    /* Huge tracing work must not follow objects into a different collector.
     * Keep entries only for objects left behind by a refused extraction. */
    uint32_t keep_gray = 0;
    for (uint32_t i = 0; i < gc->huge_gray_count; i++) {
        void* obj = gc->huge_gray[i];
        tvgc_huge_ent* e = tvgc_huge_find(&gc->huge, obj);
        if (e && e->owner == (void*)gc)
            gc->huge_gray[keep_gray++] = obj;
    }
    gc->huge_gray_count = keep_gray;

    tvgc_gq_clear(&gc->gray_q);
    for (uint32_t i = 0; i < pkg->arena_count; i++) {
        tvgc_arena* a = pkg->arenas[i];
        tvgc_gray_free(a);
        a->flags &= (uint16_t)~TVGC_AF_IN_GRAY_Q;
        atomic_store_explicit(&a->owner, NULL, memory_order_relaxed);
    }

    gc->cur_trav = gc->cur_notrav = NULL;
    gc->state = TVGC_PHASE_PAUSE;
    gc->sweep_index = 0;
    gc->huge_swept = 0;
    gc->ssb_top = 0;
    gc->cells_live_est = 0;
    gc->cycle_alloc_start = gc->cells_allocated;
    gc->ext_at_cycle_end = gc->ext_cells;
    gc->alloc_trip = (int64_t)gc->gc_threshold;
}


static int adopt_package(tvgc* gc, tvgc_package* pkg, int unmarked) {
    if (!tvgc_final_reserve(gc, pkg->fin_count, pkg->imm_count)) return 0;

    uint64_t need_arenas = (uint64_t)gc->arena_count + pkg->arena_count;
    if (need_arenas > UINT32_MAX / 2) return 0;
    if (need_arenas > gc->arena_cap) {
        uint32_t cap = gc->arena_cap ? gc->arena_cap : 8;
        while (cap < need_arenas) cap *= 2;
        int refused = 0;
#ifdef TVGC_VERIFY
        if (tvgc_final_fail_pushes) { tvgc_final_fail_pushes--; refused = 1; }
#endif
        tvgc_arena** v = refused ? NULL
            : (tvgc_arena**)TV_REALLOC(gc->arenas, cap * sizeof(*v));
        if (!v) return 0;
        gc->arenas = v;
        gc->arena_cap = cap;
    }
    if (pkg->huge_count && !tvgc_huge_reserve(&gc->huge, pkg->huge_count))
        return 0;

    for (uint32_t i = 0; i < pkg->arena_count; i++) {
        tvgc_arena* a = pkg->arenas[i];

        if (!tvgc_adopt_arena(gc, a)) return 0;

        tvgc_bmword* blk = tvgc_arena_block_bm(a);
        tvgc_bmword* mrk = tvgc_arena_mark_bm(a);
        for (size_t w = 0; w < TVGC_BM_WORDS; w++)
            mrk[w] = unmarked ? mrk[w] & ~blk[w] : mrk[w] | blk[w];

        a->gray_count = 0;
        a->flags &= (uint16_t)~TVGC_AF_IN_GRAY_Q;
        /* The package is retained black, but its donor tracing queues are
         * gone. A stale gray bit would suppress the receiver's first store
         * barrier and let a newly attached child die. Reset live containers
         * to black/clean; preserve the rest of each header and the free map.
         * This is transfer work only, not an allocation/barrier fast path. */
        if (a->flags & TVGC_AF_TRAVERSABLE) {
            size_t end = (a->bump_cell + TVGC_BM_WORD_BITS - 1) / TVGC_BM_WORD_BITS;
            for (size_t w = TVGC_FIRST_BM_WORD; w < end; w++) {
                tvgc_bmword bits = blk[w];
                while (bits) {
                    size_t cell = w * TVGC_BM_WORD_BITS +
                        (unsigned)__builtin_ctzll((unsigned long long)bits);
                    tvgc_clear_gray(tvgc_arena_cell(a, cell));
                    bits &= bits - 1;
                }
            }
        }
    }

    for (uint32_t i = 0; i < pkg->huge_count; i++) {
        tvgc_huge_ent e = pkg->huge[i];
        e.mark = 1;
        if (!tvgc_huge_insert(&gc->huge, gc, &e)) return 0;
        if (tvgc_type_traversable(e.type)) tvgc_clear_gray(e.addr);
    }

    if (pkg->arena_count) gc->alloc_trip = 0;

    if (pkg->fin_count) {
        memcpy(gc->finals + gc->fin_count, pkg->finals,
               pkg->fin_count * sizeof(void*));
        gc->fin_count += pkg->fin_count;
    }
    if (pkg->imm_count) {
        memcpy(gc->immortals + gc->imm_count, pkg->immortals,
               pkg->imm_count * sizeof(void*));
        gc->imm_count += pkg->imm_count;
    }

    TV_FREE(pkg->arenas);
    TV_FREE(pkg->huge);
    TV_FREE(pkg->finals);
    TV_FREE(pkg->immortals);
    memset(pkg, 0, sizeof *pkg);

#ifdef TVGC_VERIFY
    tvgc_verify_run(gc, "post-adopt");
#endif
    return 1;
}

int tvgc_adopt(tvgc* gc, tvgc_package* pkg) {
    return adopt_package(gc, pkg, 0);
}

int tvgc_adopt_unmarked(tvgc* gc, tvgc_package* pkg) {
    /* The next cycle traces incoming roots normally. Never turn objects white
     * during an active cycle: roots may already have been scanned. Keep huge
     * packages on the established path until their pacing is measured too.
     * Only allocated block bits change; free-run map bits must survive. */
    int eligible = gc->state == TVGC_PHASE_PAUSE && !pkg->huge_count;
    return adopt_package(gc, pkg, eligible);
}

static int merge_grow(void** arr, uint32_t have, uint32_t extra, size_t esz) {
    if (!extra) return 1;
    uint64_t need = (uint64_t)have + extra;
    if (need > UINT32_MAX / 2) return 0;
    int refused = 0;
#ifdef TVGC_VERIFY
    if (tvgc_final_fail_pushes) { tvgc_final_fail_pushes--; refused = 1; }
#endif
    void* grown = refused ? NULL : TV_REALLOC(*arr, (size_t)need * esz);
    if (!grown) return 0;
    *arr = grown;
    return 1;
}

int tvgc_package_merge(tvgc_package* dest, tvgc_package* src) {
    if (!merge_grow((void**)&dest->arenas, dest->arena_count,
                    src->arena_count, sizeof(*dest->arenas)))
        return 0;
    if (!merge_grow((void**)&dest->huge, dest->huge_count,
                    src->huge_count, sizeof(*dest->huge)))
        return 0;
    uint64_t fin_need = (uint64_t)dest->fin_count + src->fin_count;
    uint64_t imm_need = (uint64_t)dest->imm_count + src->imm_count;
    if (fin_need > dest->fin_cap) {
        if (!merge_grow((void**)&dest->finals, dest->fin_count,
                        src->fin_count, sizeof(*dest->finals)))
            return 0;
        dest->fin_cap = (uint32_t)fin_need;
    }
    if (imm_need > dest->imm_cap) {
        if (!merge_grow((void**)&dest->immortals, dest->imm_count,
                        src->imm_count, sizeof(*dest->immortals)))
            return 0;
        dest->imm_cap = (uint32_t)imm_need;
    }

    if (src->arena_count) {
        memcpy(dest->arenas + dest->arena_count, src->arenas,
               src->arena_count * sizeof(*dest->arenas));
        dest->arena_count += src->arena_count;
    }
    if (src->huge_count) {
        memcpy(dest->huge + dest->huge_count, src->huge,
               src->huge_count * sizeof(*dest->huge));
        dest->huge_count += src->huge_count;
    }
    if (src->fin_count) {
        memcpy(dest->finals + dest->fin_count, src->finals,
               src->fin_count * sizeof(void*));
        dest->fin_count += src->fin_count;
    }
    if (src->imm_count) {
        memcpy(dest->immortals + dest->imm_count, src->immortals,
               src->imm_count * sizeof(void*));
        dest->imm_count += src->imm_count;
    }

    TV_FREE(src->arenas);
    TV_FREE(src->huge);
    TV_FREE(src->finals);
    TV_FREE(src->immortals);
    memset(src, 0, sizeof *src);
    return 1;
}

void tvgc_package_discard(tvgc_package* pkg, void (*finalize)(tvgc*, void*),
                          tvgc* gc) {
    if (finalize)
        for (uint32_t i = 0; i < pkg->fin_count; i++) finalize(gc, pkg->finals[i]);

    for (uint32_t i = 0; i < pkg->huge_count; i++)
        tvgc_huge_free_block(&pkg->huge[i]);

    for (uint32_t i = 0; i < pkg->arena_count; i++) {
        tvgc_gray_free(pkg->arenas[i]);
        tvgc_arena_unmap(pkg->arenas[i]);
    }
    TV_FREE(pkg->arenas);
    TV_FREE(pkg->huge);
    TV_FREE(pkg->finals);
    TV_FREE(pkg->immortals);
    memset(pkg, 0, sizeof *pkg);
}
