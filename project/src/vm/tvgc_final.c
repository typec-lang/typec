#include "tvgc_core.h"
#include "tv_malloc.h"

#include <stdlib.h>
#include <string.h>


#ifdef TVGC_VERIFY
uint32_t tvgc_final_fail_pushes;
#endif

static int list_push(void*** v, uint32_t* count, uint32_t* cap, void* item) {
    if (*count >= *cap) {
        uint32_t n = *cap ? *cap * 2 : 32;
#ifdef TVGC_VERIFY
        if (tvgc_final_fail_pushes) { tvgc_final_fail_pushes--; return 0; }
#endif
        void** grown = (void**)TV_REALLOC(*v, n * sizeof(void*));
        if (!grown) return 0;
        *v = grown;
        *cap = n;
    }
    (*v)[(*count)++] = item;
    return 1;
}

static int list_reserve(void*** v, uint32_t count, uint32_t* cap, uint32_t extra) {
    uint64_t need = (uint64_t)count + extra;
    if (need <= *cap) return 1;
#ifdef TVGC_VERIFY
    if (tvgc_final_fail_pushes) { tvgc_final_fail_pushes--; return 0; }
#endif
    if (need > UINT32_MAX / 2) return 0;
    uint32_t n = *cap ? *cap : 32;
    while (n < need) n *= 2;
    void** grown = (void**)TV_REALLOC(*v, n * sizeof(void*));
    if (!grown) return 0;
    *v = grown;
    *cap = n;
    return 1;
}


int tvgc_is_marked(tvgc* gc, const void* obj) {
    if (tvgc_in_huge(obj)) {
        tvgc_huge_ent* e = tvgc_huge_find(&gc->huge, obj);
        return e && e->mark;
    }
    tvgc_arena* a = tvgc_resolve(gc, obj);
    if (!a) return 0;
    size_t cell = tvgc_cell_of(obj);
    if (cell < TVGC_FIRST_CELL || cell >= a->bump_cell) return 0;
    return tvgc_bm_test(tvgc_arena_block_bm(a), cell) &&
           tvgc_bm_test(tvgc_arena_mark_bm(a), cell);
}

int tvgc_is_dead(tvgc* gc, const void* obj) {
    if (tvgc_in_huge(obj)) {
        tvgc_huge_ent* e = tvgc_huge_find(&gc->huge, obj);
        return e && !e->mark;
    }
    tvgc_arena* a = tvgc_resolve(gc, obj);
    if (!a) return 0;
    size_t cell = tvgc_cell_of(obj);
    if (cell < TVGC_FIRST_CELL || cell >= a->bump_cell) return 0;
    if (!tvgc_bm_test(tvgc_arena_block_bm(a), cell)) return 0;
    return !tvgc_bm_test(tvgc_arena_mark_bm(a), cell);
}


int tvgc_note_immortal(tvgc* gc, void* obj) {
    if (!obj) return 1;
    tv_obj_header* h = (tv_obj_header*)obj;

    if (atomic_exchange_explicit(&h->_gc_immortal, 1, memory_order_relaxed))
        return 1;

    if (!list_push(&gc->immortals, &gc->imm_count, &gc->imm_cap, obj)) {
        atomic_store_explicit(&h->_gc_immortal, 0, memory_order_relaxed);
        return 0;
    }
    return 1;
}

void tvgc_scan_immortals(tvgc* gc) {
    uint32_t out = 0;
    for (uint32_t i = 0; i < gc->imm_count; i++) {
        void* obj = gc->immortals[i];
        tv_obj_header* h = (tv_obj_header*)obj;

        if (!atomic_load_explicit(&h->_gc_immortal, memory_order_relaxed))
            continue;

        gc->immortals[out++] = obj;
        tvgc_mark(gc, obj);
    }
    gc->imm_count = out;
}


int tvgc_register_finalizer(tvgc* gc, void* obj) {
    if (!obj) return 1;
    return list_push(&gc->finals, &gc->fin_count, &gc->fin_cap, obj);
}

int tvgc_final_reserve(tvgc* gc, uint32_t extra_finals, uint32_t extra_immortals) {
    if (!list_reserve(&gc->finals, gc->fin_count, &gc->fin_cap, extra_finals))
        return 0;
    return list_reserve(&gc->immortals, gc->imm_count, &gc->imm_cap,
                        extra_immortals);
}

size_t tvgc_run_finalizers_all(tvgc* gc) {
    size_t ran = 0;
    for (uint32_t i = 0; i < gc->fin_count; i++) {
        void* obj = gc->finals[i];
        int ours = tvgc_in_huge(obj)
                 ? (tvgc_huge_find(&gc->huge, obj) != NULL)
                 : (tvgc_resolve(gc, obj) != NULL);
        if (!ours) continue;
        if (gc->finalize) gc->finalize(gc, obj);
        ran++;
    }
    gc->fin_count = 0;
    return ran;
}

size_t tvgc_run_finalizers(tvgc* gc) {
    size_t ran = 0;
    uint32_t out = 0;

    for (uint32_t i = 0; i < gc->fin_count; i++) {
        void* obj = gc->finals[i];

        if (!tvgc_is_dead(gc, obj)) {
            if (tvgc_is_marked(gc, obj)) gc->finals[out++] = obj;
            continue;
        }

        if (gc->finalize) gc->finalize(gc, obj);
        ran++;
    }
    gc->fin_count = out;
    return ran;
}

void tvgc_final_destroy(tvgc* gc) {
    TV_FREE(gc->immortals);
    TV_FREE(gc->finals);
    gc->immortals = NULL; gc->imm_count = gc->imm_cap = 0;
    gc->finals = NULL;    gc->fin_count = gc->fin_cap = 0;
}
