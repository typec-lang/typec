#include "tvgc_core.h"
#include "tv_malloc.h"

#include <stddef.h>
#include <stdlib.h>
#include <string.h>

void (*tvgc_guard_hook)(tvgc* gc, void* container);

int tvgc_hdr_selftest(void) {
    volatile tv_obj_header h;
    memset((void*)&h, 0, sizeof h);
    h._gc_fast = 1;
    uint8_t byte0 = *(volatile uint8_t*)&h;
    if (byte0 != TVGC_GRAY_BIT) return 1;

    memset((void*)&h, 0, sizeof h);
    h.type = 0xF;
    byte0 = *(volatile uint8_t*)&h;
    if (byte0 != 0x0Fu) return 2;
    return 0;
}

void tvgc_core_init(tvgc* gc) {
    memset(gc, 0, sizeof *gc);
    gc->state = TVGC_PHASE_PAUSE;
    gc->is_major = 1;
    static _Atomic uint32_t heaps_born;
    uint32_t k = atomic_fetch_add_explicit(&heaps_born, 1, memory_order_relaxed);
    uint64_t stagger = ((uint64_t)k * 0x9E3779B9ull >> 8) % (TVGC_MIN_THRESHOLD_CELLS / 2);
    gc->gc_threshold = TVGC_MIN_THRESHOLD_CELLS - stagger;
    gc->ext_threshold = TVGC_MIN_THRESHOLD_CELLS;
    gc->alloc_trip = (int64_t)gc->gc_threshold;
    gc->sync_cycle_arenas = TVGC_SYNC_CYCLE_ARENAS;
    tvgc_gq_init(&gc->gray_q);
}

void tvgc_arr_cache_drain(tvgc* gc) {
    for (int cls = 0; cls < TV_ARR_CACHE_CLASSES; cls++) {
        void* p = gc->arr_data_cache[cls].head;
        while (p) {
            void* next = *(void**)p;
            TV_FREE(p);
            p = next;
        }
        gc->arr_data_cache[cls].head = NULL;
        gc->arr_data_cache[cls].count = 0;
    }
}

void tvgc_core_destroy(tvgc* gc) {
    tvgc_gq_destroy(&gc->gray_q);
    tvgc_final_destroy(gc);
    tvgc_huge_release_all(&gc->huge, gc);
    tvgc_huge_table_free(&gc->huge);
    TV_FREE(gc->huge_gray);
    gc->huge_gray = NULL;
    gc->huge_gray_cap = gc->huge_gray_count = 0;
    gc->ssb_top = 0;
    tvgc_arr_cache_drain(gc);
}

static void ssb_record(tvgc* gc, void* obj) {
    if (tvgc_in_huge(obj)) {
        tvgc_huge_ent* e = tvgc_huge_find(&gc->huge, obj);
        if (!e || e->owner != (void*)gc) return;
        if (!e->mark) return;
        if (tvgc_type_traversable(e->type))
            tvgc_huge_gray_push(gc, obj);
        return;
    }
    tvgc_arena* a = tvgc_resolve(gc, obj);
    if (!a) return;
    if (!(a->flags & TVGC_AF_TRAVERSABLE)) return;

    size_t cell = tvgc_cell_of(obj);
    if (cell < TVGC_FIRST_CELL || cell >= a->bump_cell) return;

    const tvgc_bmword* blk = tvgc_arena_block_bm(a);
    if (!tvgc_bm_test(blk, cell)) return;

    const tvgc_bmword* mrk = tvgc_arena_mark_bm(a);
    if (!tvgc_bm_test(mrk, cell)) return;

    if (!tvgc_gray_push(a, (uint16_t)cell)) {
        gc->ssb_dropped++;
        return;
    }
    if (!tvgc_gq_push(&gc->gray_q, a))
        gc->ssb_dropped++;
}

void tvgc_ssb_drain(tvgc* gc) {
    uint32_t n = gc->ssb_top;
    gc->ssb_top = 0;
    for (uint32_t i = 0; i < n; i++) ssb_record(gc, gc->ssb[i]);
}
