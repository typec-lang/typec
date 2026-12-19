#ifndef TVGC_CORE_H
#define TVGC_CORE_H

#include <stdatomic.h>
#include "tv_malloc.h"

struct tv_core;
struct tv_string;

#include "tvgc_hdr.h"
#include "tvgc_arena.h"
#include "tvgc_cage.h"
#include "tvgc_huge.h"
#include "tvgc_gray.h"

#define TV_ARR_CACHE_CLASSES 16
#define TV_ARR_CACHE_MAX     256

typedef enum tvgc_phase {
    TVGC_PHASE_PAUSE = 0,
    TVGC_PHASE_MARK  = 1,
    TVGC_PHASE_SWEEP = 2
} tvgc_phase;

#define TVGC_SSB_SLOTS 64

typedef struct tv_gc {
    /* Line 0 — what every allocation and every barrier touches: the phase,
     * the store-buffer top, the two current arenas, the pace countdown and
     * the counters. Line 1 — what the slow path and the pacer read. The
     * store buffer itself (4 KB) and everything a cycle uses come after, so
     * an allocation reads two lines of this struct, not seven. */
    uint32_t state;
    uint32_t ssb_top;
    uint32_t alloc_cursor;
#ifdef TVGC_VERIFY
    uint8_t stress;
    uint8_t in_stress;
#else
    uint8_t _reserved[2]; /* keep the same offsets in both profiles */
#endif
    /* A heap with at most this many arenas runs its cycle to completion at
     * the trip instead of incrementally (0 = always incremental). */
    uint8_t sync_cycle_arenas;
    uint16_t _hot_pad;
    tvgc_arena* cur_trav;
    tvgc_arena* cur_notrav;
    int64_t alloc_trip;
    uint64_t cells_allocated;
    uint64_t arena_cells_allocated;
    uint64_t blocks_allocated;

    tvgc_arena** arenas;
    uint32_t arena_count;
    uint32_t arena_cap;
    uint32_t arenas_at_cycle_end;
    uint32_t is_major;
    uint32_t ssb_dropped;
    uint32_t sweep_index;
    struct tv_core* core;
    uint64_t gc_threshold;
    int64_t ext_cells;
    uint64_t cells_live_est;
    uint64_t cycle_alloc_start;




    void*    ssb[TVGC_SSB_SLOTS];

    tvgc_gray_queue gray_q;




    void (*scan_roots)(struct tv_gc* gc, void* ctx);
    void (*traverse)(struct tv_gc* gc, void* obj);

    void (*foreign_mark)(struct tv_gc* gc, void* obj);

    void (*cycle_start)(struct tv_gc* gc, void* ctx);

    void (*mark_done)(struct tv_gc* gc, void* ctx);

    void (*cycle_done)(struct tv_gc* gc, void* ctx);
    void* ctx;

    size_t (*min_cells)(int type);

    void (*before_sweep)(struct tv_gc* gc, void* ctx);

    void (*finalize)(struct tv_gc* gc, void* obj);


    uint64_t cells_freed;
    uint64_t cycle_live_blocks;
    uint64_t cycle_blocks_freed;
    uint64_t cycle_huge_freed;
    uint64_t cycle_huge_live;
    uint64_t cycle_seq;

    uint32_t minors_since_major;
    double   young_death_rate;
    uint8_t  death_rate_seeded;



    int64_t  ext_live_cells;
    /* External pacing: payload cells at the last cycle end and how many more
     * may be added before a cycle (the arena side uses gc_threshold). */
    int64_t  ext_at_cycle_end;
    uint64_t ext_threshold;

    tvgc_huge_table huge;
    void**   huge_gray;
    uint32_t huge_gray_count;
    uint32_t huge_gray_cap;
    uint32_t huge_swept;

    uint32_t gray_overflow;

    void**   immortals;
    uint32_t imm_count, imm_cap;

    void**   finals;
    uint32_t fin_count, fin_cap;

    struct tv_string** strtab;
    uint8_t* strctl;
    uint32_t strtab_size;
    uint32_t strtab_count;
    uint32_t strtab_tombs;
    uint32_t strhash_dense;
    uint32_t probe_coll;


    struct {
        void*    head;
        uint32_t count;
    } arr_data_cache[TV_ARR_CACHE_CLASSES];

    void (*bufring_return)(struct tv_gc* gc, void* arr);
    uint32_t message_arena_cells; /* cold arena-creation limit; zero preserves normal geometry */
} tvgc;
typedef struct tv_gc tv_gc;

static inline tvgc_arena* tvgc_resolve(tvgc* gc, const void* p) {
    if (!tvgc_in_cage(p)) return NULL;
    tvgc_arena* a = (tvgc_arena*)tvgc_arena_of(p);
    if (atomic_load_explicit(&a->magic, memory_order_relaxed)
            != TVGC_ARENA_MAGIC) return NULL;
    if (atomic_load_explicit(&a->owner, memory_order_relaxed)
            != (void*)gc) return NULL;
    return a;
}


void tvgc_ssb_drain(tvgc* gc);

void tvgc_huge_gray_push(tvgc* gc, void* obj);

#if defined(__GNUC__) || defined(__clang__)
#define TV_GC_UNLIKELY(x) __builtin_expect(!!(x), 0)
#else
#define TV_GC_UNLIKELY(x) (x)
#endif
extern void (*tvgc_guard_hook)(tvgc* gc, void* container);   /* set when the guard is on */

static inline void tvgc_barrier_slow(tvgc* gc, void* container) {
    uint8_t v = tvgc_hdr_load(container);
    if (v & TVGC_REALGRAY_BIT) return;

    tvgc_hdr_store(container, (uint8_t)(((v & TVGC_SHARED_BIT) ? 0u : TVGC_GRAY_BIT)
                                        | ((v | TVGC_REALGRAY_BIT) & ~TVGC_GRAY_BIT)));
    gc->ssb[gc->ssb_top++] = container;

    if (gc->ssb_top == TVGC_SSB_SLOTS) tvgc_ssb_drain(gc);
}

static inline void tvgc_barrier(tvgc* gc, void* container) {
    tv_obj_header* h = (tv_obj_header*)container;
    if (h->_gc_fast) return;
    if (TV_GC_UNLIKELY(h->_shared) && tvgc_guard_hook) tvgc_guard_hook(gc, container);
    if (h->_gc_gray) return;

    uint8_t v = *(const uint8_t*)container;
    tvgc_hdr_store(container, (uint8_t)(((v & TVGC_SHARED_BIT) ? 0u : TVGC_GRAY_BIT)
                                        | ((v | TVGC_REALGRAY_BIT) & ~TVGC_GRAY_BIT)));
    gc->ssb[gc->ssb_top++] = container;

    if (gc->ssb_top == TVGC_SSB_SLOTS) tvgc_ssb_drain(gc);
}

#define TVGC_MINORS_PER_MAJOR 5u
#define TVGC_MIN_DEATH_RATE   0.25

#define TVGC_PACE_QUANTUM 256u
#define TVGC_STEP_MUL     2u
#define TVGC_HEAP_GROWTH  2u

#define TVGC_ADOPT_ARENA_SLACK 32u

#ifndef TVGC_SYNC_CYCLE_ARENAS
#define TVGC_SYNC_CYCLE_ARENAS ((1u << 20) / (unsigned)TVGC_ARENA_SIZE)
#endif
#ifndef TVGC_MIN_THRESHOLD_CELLS
#define TVGC_MIN_THRESHOLD_CELLS (TVGC_DATA_CELLS * 3u / 4u)
#endif

void   tvgc_mark(tvgc* gc, void* obj);
size_t tvgc_mark_step(tvgc* gc, size_t budget);
int    tvgc_mark_done(tvgc* gc);

size_t tvgc_sweep_step(tvgc* gc, size_t budget);
void   tvgc_return_empty_arenas(tvgc* gc);
int    tvgc_sweep_done(tvgc* gc);

void tvgc_pace(tvgc* gc);
void tvgc_pace_for(tvgc* gc, size_t cells);

void tvgc_recover_overflow(tvgc* gc);

void tvgc_mark_wipe(tvgc* gc);
void tvgc_mark_only(tvgc* gc, void (*scan)(tvgc* gc, void* ctx), void* ctx);
#ifdef TVGC_STAT
void tvgc_stat_register(void);
#endif

void tvgc_cycle_begin(tvgc* gc);
void tvgc_cycle_to_sweep(tvgc* gc);
void tvgc_cycle_end(tvgc* gc);
void tvgc_collect_now(tvgc* gc);

void* tvgc_alloc(tvgc* gc, size_t bytes, int type);
void  tvgc_arena_unmap(tvgc_arena* a);

int  tvgc_adopt_arena(tvgc* gc, tvgc_arena* a);
void tvgc_release_arena(tvgc* gc, tvgc_arena* a);

typedef struct tvgc_package {
    tvgc_arena** arenas;
    uint32_t     arena_count;

    tvgc_huge_ent* huge;
    uint32_t       huge_count;

    void**   finals;    uint32_t fin_count, fin_cap;
    void**   immortals; uint32_t imm_count, imm_cap;
} tvgc_package;

void tvgc_retain_only(tvgc* gc, void* const* roots, size_t nroots);
void tvgc_detach(tvgc* gc, tvgc_package* pkg);
int  tvgc_adopt(tvgc* gc, tvgc_package* pkg);
/* Closed-message import. Active cycles/huge packages use normal
 * adoption. Never collect here: channel delivery may hold a channel lock. */
int  tvgc_adopt_unmarked(tvgc* gc, tvgc_package* pkg);
void tvgc_package_discard(tvgc_package* pkg,
                          void (*finalize)(tvgc* gc, void* obj), tvgc* gc);

int tvgc_package_merge(tvgc_package* dest, tvgc_package* src);

int  tvgc_is_marked(tvgc* gc, const void* obj);
int  tvgc_is_dead(tvgc* gc, const void* obj);

int    tvgc_note_immortal(tvgc* gc, void* obj);
int    tvgc_final_reserve(tvgc* gc, uint32_t extra_finals,
                          uint32_t extra_immortals);

#ifdef TVGC_VERIFY
extern uint32_t tvgc_final_fail_pushes;
#endif
void   tvgc_scan_immortals(tvgc* gc);
int    tvgc_register_finalizer(tvgc* gc, void* obj);
size_t tvgc_run_finalizers(tvgc* gc);
size_t tvgc_run_finalizers_all(tvgc* gc);
void   tvgc_arr_cache_drain(tvgc* gc);
void   tvgc_final_destroy(tvgc* gc);

int tvgc_verify(tvgc* gc, const char* site, char* out, size_t outsz);
#ifdef TVGC_VERIFY
int  tvgc_verify_enabled(void);
void tvgc_verify_run(tvgc* gc, const char* site);
#endif

void tvgc_core_init(tvgc* gc);
void tvgc_core_destroy(tvgc* gc);

#endif

