#ifndef TVGC_H
#define TVGC_H

#include <stddef.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#include "tvgc_hdr.h"
#include "tvgc_core.h"
#include "tv_malloc.h"

struct tv_core;
struct tv_process;
struct tv_worker;
typedef struct tv_foreign_ref  tv_foreign_ref;
typedef struct tv_export_table tv_export_table;

typedef struct tv_pending_adopt_data {
    tvgc_package       pkg;
    void*              result_ptr;
    void*              wrapper;
    tv_export_table**  adopted_export_tables;
    uint32_t           adopted_export_tables_count;
    struct tv_foreign_ref* migrated_refs;
    uint32_t           migrated_refs_count;
    struct tv_proc_chan_ref* chan_refs;
    struct tv_pending_adopt_data* next;
} tv_pending_adopt_data;

#define TVGC_STATE_PAUSE  TVGC_PHASE_PAUSE
#define TVGC_STATE_MARK   TVGC_PHASE_MARK
#define TVGC_CELL_SIZE    TVGC_CELL_BYTES

#ifdef TVGC_VERIFY
uint8_t tv_gc_stress_mode(void);
#endif

tv_gc* tv_gc_init(void);
/* Non-collecting builder: same allocator ABI, no normal heap pacing setup. */
tv_gc* tv_gc_init_message(const tv_gc* parent);
void   tv_gc_destroy(tv_gc* gc);
void   tv_gc_reset(tv_gc* gc);
int    tv_gc_untouched(const tv_gc* gc);
void   tv_gc_destroy_all_arenas(tv_gc* gc);

void*  tv_gc_alloc(tv_gc* gc, size_t size, int type);
void*  tv_gc_alloc_nogc(tv_gc* gc, size_t size, int type);
void*  tv_gc_calloc(tv_gc* gc, size_t size, int type);
void*  tv_gc_calloc_nogc(tv_gc* gc, size_t size, int type);
int    tvgc_register_finalizer(tv_gc* gc, void* obj);
size_t tvgc_run_finalizers_all(tv_gc* gc);
int    tvgc_note_immortal(tv_gc* gc, void* obj);

/* Keep partially built objects out of a collection. The caller decides which
 * allocations to charge to the next safepoint. */
typedef struct tv_gc_pacing {
    int64_t trip;
#ifdef TVGC_VERIFY
    uint8_t in_stress;
#endif
} tv_gc_pacing;

static inline tv_gc_pacing tv_gc_suspend_pacing(tv_gc* gc) {
    tv_gc_pacing saved;
    saved.trip = gc->alloc_trip;
    gc->alloc_trip = INT64_MAX / 2;
#ifdef TVGC_VERIFY
    saved.in_stress = gc->in_stress;
    gc->in_stress = 1;
#endif
    return saved;
}

static inline void tv_gc_resume_pacing(tv_gc* gc, tv_gc_pacing saved, int64_t cells) {
#ifdef TVGC_VERIFY
    gc->in_stress = saved.in_stress;
#endif
    gc->alloc_trip = saved.trip - cells;
}

/* Warm the lines the next small allocation on this collector will touch: the
 * current arenas' headers, then (once those are cached) the block-bitmap word
 * and the cell at the bump cursor. Used by the io_uring drain's prefetch. */
void   tvgc_prefetch_arena(tv_gc* gc);
void   tvgc_prefetch_cell(tv_gc* gc);

static inline size_t tv_gc_max_arena_alloc(tv_gc* gc) {
    (void)gc;
    return TVGC_HUGE_THRESHOLD - 1;
}

void   tv_gc_collect(tv_gc* gc, struct tv_core* core);

static inline void tvgc_mark_object(tv_gc* gc, void* obj) { tvgc_mark(gc, obj); }

static inline void tv_gc_write_barrier_ptr(tv_gc* gc, void* container, void* target) {
    (void)target;
    if (container) tvgc_barrier(gc, container);
}
void tv_gc_write_barrier_ptr_fn(tv_gc* gc, void* container, void* target);

void tv_gc_retain_only(tv_gc* gc, void** roots, size_t nroots);
void tv_gc_adopt_from_package(tv_gc* gc, struct tv_pending_adopt_data* pdata);

int  tv_arena_cage_init(size_t arena_size);
void tv_arena_cage_destroy(void);
int  tv_arena_cage_contains(void* ptr);

static inline int tv_arr_cache_class(size_t bytes) {
    if (bytes < 16 || (bytes & (bytes - 1))) return -1;
    int cls = 0;
    size_t b = bytes >> 4;
    while (b > 1) { b >>= 1; cls++; }
    return (cls >= 0 && cls < TV_ARR_CACHE_CLASSES) ? cls : -1;
}

static inline void* tv_arr_data_alloc(tv_gc* gc, size_t bytes) {
    { int64_t c = (int64_t)((bytes + TVGC_CELL_BYTES - 1) >> TVGC_CELL_SHIFT);
      gc->ext_cells  += c;
      gc->alloc_trip -= c; }

    int cls = tv_arr_cache_class(bytes);
    if (cls >= 0 && gc->arr_data_cache[cls].count > 0) {
        void* p = gc->arr_data_cache[cls].head;
        gc->arr_data_cache[cls].head = *(void**)p;
        gc->arr_data_cache[cls].count--;
        return p;
    }
    return TV_MALLOC(bytes);
}

static inline void* tv_arr_data_zalloc(tv_gc* gc, size_t bytes) {
    { int64_t c = (int64_t)((bytes + TVGC_CELL_BYTES - 1) >> TVGC_CELL_SHIFT);
      gc->ext_cells  += c;
      gc->alloc_trip -= c; }

    int cls = tv_arr_cache_class(bytes);
    if (cls >= 0 && gc->arr_data_cache[cls].count > 0) {
        void* p = gc->arr_data_cache[cls].head;
        gc->arr_data_cache[cls].head = *(void**)p;
        gc->arr_data_cache[cls].count--;
        memset(p, 0, bytes);
        return p;
    }
    return TV_CALLOC(1, bytes);
}

static inline void tv_arr_data_uncount(tv_gc* gc, size_t bytes) {
    int64_t c = (int64_t)((bytes + TVGC_CELL_BYTES - 1) >> TVGC_CELL_SHIFT);
    gc->ext_cells -= c;
    if (gc->ext_cells < 0) gc->ext_cells = 0;
}

static inline void tv_arr_data_free(tv_gc* gc, void* p, size_t bytes) {
    if (!p) return;
    tv_arr_data_uncount(gc, bytes);
    int cls = tv_arr_cache_class(bytes);
    if (cls >= 0 && gc->arr_data_cache[cls].count < TV_ARR_CACHE_MAX) {
        *(void**)p = gc->arr_data_cache[cls].head;
        gc->arr_data_cache[cls].head = p;
        gc->arr_data_cache[cls].count++;
        return;
    }
    TV_FREE(p);
}

#endif
