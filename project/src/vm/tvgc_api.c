#include "typev.h"
#include "tv_malloc.h"
#include "tv_process.h"

#include "tvgc.h"
#include "tv_str_ops.h"

#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include "tv_time.h"

void   tvgc_vm_scan_roots(tv_gc* gc, void* ctx);
void   tvgc_vm_traverse(tv_gc* gc, void* obj);
void   tvgc_vm_foreign_mark(tv_gc* gc, void* obj);
void   tvgc_vm_cycle_start(tv_gc* gc, void* ctx);
void   tvgc_vm_mark_done(tv_gc* gc, void* ctx);
void   tvgc_vm_finalize(tv_gc* gc, void* obj);
size_t tvgc_vm_min_cells(int type);

static void api_before_sweep(tv_gc* gc, void* ctx) {
    (void)ctx;
    tv_str_intern_sweep(gc);
}


tv_gc* tv_gc_init(void) {
#ifdef TVGC_STAT
    tvgc_stat_register();
#endif
    if (tvgc_hdr_selftest() != 0) {
        fprintf(stderr, "FATAL: object header layout does not match what the "
                        "assembler assumes (gray bit must be 0x%X of byte 0)\n",
                TVGC_GRAY_BIT);
        abort();
    }

    const char* stress_env = getenv("TV_GC_STRESS");
    int stress_on = 0;
    if (stress_env) {
        if (stress_env[0] == '2') stress_on = 2;
        else if (stress_env[0] == '1') stress_on = 1;
    }

    tv_gc* gc = (tv_gc*)TV_CALLOC(1, sizeof *gc);
    if (!gc) return NULL;

    tvgc_core_init(gc);
    gc->stress       = (uint8_t)stress_on;
    gc->scan_roots   = tvgc_vm_scan_roots;
    gc->traverse     = tvgc_vm_traverse;
    gc->foreign_mark = tvgc_vm_foreign_mark;
    gc->cycle_start  = tvgc_vm_cycle_start;
    gc->mark_done    = tvgc_vm_mark_done;
    gc->finalize     = tvgc_vm_finalize;
    gc->before_sweep = api_before_sweep;
    gc->min_cells    = tvgc_vm_min_cells;
    return gc;
}

/* The builder never collects. Keep the normal tv_gc layout so every existing
 * allocating opcode/FFI helper can use it, but avoid heap birth staggering,
 * stress-environment lookup and redundant initialization on each message. */
tv_gc* tv_gc_init_message(const tv_gc* parent) {
    tv_gc* gc = TV_CALLOC(1, sizeof *gc);
    if (!gc) return NULL;
    gc->state = TVGC_PHASE_PAUSE; gc->is_major = 1;
    gc->gc_threshold = gc->ext_threshold = TVGC_MIN_THRESHOLD_CELLS;
    gc->sync_cycle_arenas = TVGC_SYNC_CYCLE_ARENAS;
    gc->alloc_trip = INT64_MAX / 2;
    gc->scan_roots = parent->scan_roots; gc->traverse = parent->traverse;
    gc->foreign_mark = parent->foreign_mark; gc->cycle_start = parent->cycle_start;
    gc->mark_done = parent->mark_done; gc->cycle_done = parent->cycle_done;
    gc->finalize = parent->finalize; gc->before_sweep = parent->before_sweep;
    gc->min_cells = parent->min_cells; gc->bufring_return = parent->bufring_return;
    return gc;
}

void tv_gc_destroy(tv_gc* gc) {
    if (!gc) return;
    tv_gc_destroy_all_arenas(gc);
    tvgc_core_destroy(gc);
    TV_FREE(gc->strtab);
    TV_FREE(gc);
}

void tv_gc_destroy_all_arenas(tv_gc* gc) {
    if (!gc) return;
    tvgc_verify_run(gc, "pre-teardown");
    tvgc_run_finalizers_all(gc);
    for (uint32_t i = 0; i < gc->arena_count; i++) {
        tvgc_gray_free(gc->arenas[i]);
        tvgc_arena_unmap(gc->arenas[i]);
    }
    TV_FREE(gc->arenas);
    gc->arenas = NULL;
    gc->arena_count = gc->arena_cap = 0;
    gc->cur_trav = gc->cur_notrav = NULL;
    /* Every arena just went back to the cage, so every pending store-buffer
     * entry now points at freed memory. The other release paths clear it too. */
    gc->ssb_top = 0;
    tvgc_gq_clear(&gc->gray_q);
    tvgc_huge_release_all(&gc->huge, gc);
}

void tv_gc_reset(tv_gc* gc) {
    if (!gc) return;

    tv_gc_destroy_all_arenas(gc);
    tvgc_final_destroy(gc);

    void (*scan)(tv_gc*, void*)   = gc->scan_roots;
    void (*trav)(tv_gc*, void*)   = gc->traverse;
    void (*fmark)(tv_gc*, void*)  = gc->foreign_mark;
    void (*cstart)(tv_gc*, void*) = gc->cycle_start;
    void (*mdone)(tv_gc*, void*)  = gc->mark_done;
    void (*cdone)(tv_gc*, void*)  = gc->cycle_done;
    void (*fin)(tv_gc*, void*)    = gc->finalize;
    void (*bsw)(tv_gc*, void*)    = gc->before_sweep;
    size_t (*minc)(int)           = gc->min_cells;
    struct tv_string** strtab     = gc->strtab;
    uint8_t* strctl               = gc->strctl;
    uint32_t strtab_size          = gc->strtab_size;

    tvgc_gq_destroy(&gc->gray_q);
    tvgc_huge_table_free(&gc->huge);
    TV_FREE(gc->huge_gray);
    tvgc_arr_cache_drain(gc);

    memset(gc, 0, sizeof *gc);
    tvgc_core_init(gc);

    gc->scan_roots = scan; gc->traverse = trav; gc->finalize = fin;
    gc->before_sweep = bsw; gc->min_cells = minc; gc->foreign_mark = fmark;
    gc->cycle_start = cstart; gc->mark_done = mdone; gc->cycle_done = cdone;
    gc->strtab = strtab;
    gc->strctl = strctl;
    gc->strtab_size = strtab_size;
    if (strtab && strtab_size)
        memset(strctl, TV_ISTR_EMPTY, strtab_size);
}

void* tv_gc_alloc(tv_gc* gc, size_t size, int type) {
    return tvgc_alloc(gc, size, type);
}

void* tv_gc_alloc_nogc(tv_gc* gc, size_t size, int type) {
    int64_t saved = gc->alloc_trip;
    uint8_t saved_stress = gc->in_stress;
    gc->alloc_trip = INT64_MAX / 2;
    gc->in_stress = 1;
    void* p = tvgc_alloc(gc, size, type);
    gc->in_stress = saved_stress;
    gc->alloc_trip = saved;
    return p;
}

static void gc_zero_payload(void* p, size_t size) {
    if (p && size > sizeof(tv_obj_header))
        memset((uint8_t*)p + sizeof(tv_obj_header), 0,
               size - sizeof(tv_obj_header));
}

void* tv_gc_calloc(tv_gc* gc, size_t size, int type) {
    void* p = tvgc_alloc(gc, size, type);
    gc_zero_payload(p, size);
    return p;
}

void* tv_gc_calloc_nogc(tv_gc* gc, size_t size, int type) {
    void* p = tv_gc_alloc_nogc(gc, size, type);
    gc_zero_payload(p, size);
    return p;
}


struct tv_worker; void tv_ds_note_gc(struct tv_worker* w, uint64_t t0, uint64_t t1);
static void tv_gc_collect_body(tv_gc* gc, struct tv_core* core);
void tv_gc_collect(tv_gc* gc, struct tv_core* core) {
    struct tv_worker* w = core ? (struct tv_worker*)core->current_worker : NULL;
    if (!w) { tv_gc_collect_body(gc, core); return; }
    uint64_t t0 = tv_now_ns();
    tv_gc_collect_body(gc, core);
    tv_ds_note_gc(w, t0, tv_now_ns());
}
static void tv_gc_collect_body(tv_gc* gc, struct tv_core* core) {
    if (core) gc->core = core;
    gc->ctx = gc->core;
    tvgc_collect_now(gc);
}

void tv_gc_write_barrier_ptr_fn(tv_gc* gc, void* container, void* target) {
    (void)target;
    if (container) tvgc_barrier(gc, container);
}

void tv_gc_retain_only(tv_gc* gc, void** roots, size_t nroots) {
    gc->ctx = gc->core;
    tvgc_retain_only(gc, (void* const*)roots, nroots);
}

static int pg_adopt_trace_on(void) {
    static _Atomic int cached = -1;
    int on = atomic_load_explicit(&cached, memory_order_relaxed);
    if (on < 0) {
        on = getenv("TV_PG_TRACE") ? 1 : 0;
        atomic_store_explicit(&cached, on, memory_order_relaxed);
    }
    return on;
}

void tv_gc_adopt_from_package(tv_gc* gc, struct tv_pending_adopt_data* pdata) {
    if (!gc || !pdata) return;

    uint32_t adopted_pins = pdata->pkg.imm_count;
    uint32_t arenas = pdata->pkg.arena_count;
    int trace = pg_adopt_trace_on();
    uint64_t t0 = trace ? tv_now_ns() : 0;
    int ok = tvgc_adopt(gc, &pdata->pkg);
    if (trace)
        fprintf(stderr, "[pg] adopt pid=%u arenas=%u adopt_ns=%llu ok=%d\n",
                gc->core && gc->core->owner_process ? ((tv_process*)gc->core->owner_process)->pid : 0,
                arenas, (unsigned long long)(tv_now_ns() - t0), ok);
    if (!ok) {
        fprintf(stderr, "tv_gc: adoption failed (out of memory); %u arenas leaked "
                        "rather than freed while still referenced\n", arenas);
    } else if (adopted_pins > 0 && gc->core && gc->core->owner_process) {
        ((tv_process*)gc->core->owner_process)->features
            |= TV_FEAT_PUBLISHED_GLOBAL;
    }
    TV_FREE(pdata);
}


int  tv_arena_cage_init(size_t arena_size) {
    (void)arena_size;
    int rc = tvgc_cage_init(0);
    if (tvgc_huge_init(0) != 0) rc = 1;
    return rc;
}
void tv_arena_cage_destroy(void) { tvgc_cage_destroy(); tvgc_huge_destroy(); }
int  tv_arena_cage_contains(void* p) { return tvgc_in_cage(p) || tvgc_in_huge(p); }
