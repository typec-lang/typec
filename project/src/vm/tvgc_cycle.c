#include "tv_compat.h"
#include "tv_time.h"
#include "tvgc_core.h"
#include "tv_malloc.h"

#include "tvgc_huge.h"

#include <stdlib.h>
#include <stdio.h>
#include <string.h>
#include <stdio.h>


void tvgc_huge_gray_push(tvgc* gc, void* obj) {
    if (gc->huge_gray_count >= gc->huge_gray_cap) {
        uint32_t cap = gc->huge_gray_cap ? gc->huge_gray_cap * 2 : 16;
        void** v = (void**)TV_REALLOC(gc->huge_gray, cap * sizeof(void*));
        if (!v) { gc->gray_overflow++; return; }
        gc->huge_gray = v;
        gc->huge_gray_cap = cap;
    }
    gc->huge_gray[gc->huge_gray_count++] = obj;
}

static unsigned long dbg_ref_frontier, dbg_ref_noblock;
static void mark_refused(int no_block_bit, void* obj, size_t cell, size_t bump) {
    unsigned long n = no_block_bit ? ++dbg_ref_noblock : ++dbg_ref_frontier;
    { static _Atomic int cached_trap = -1;
      int trap = atomic_load_explicit(&cached_trap, memory_order_relaxed);
      if (trap < 0) {
          const char* e = getenv("TVGC_REFUSED_TRAP");
          trap = e && e[0]=='1';
          atomic_store_explicit(&cached_trap, trap, memory_order_relaxed);
      }
      int show = trap;
#ifdef TVGC_STAT
      show = 1;
#endif
      if (show && n <= 6)
        fprintf(stderr, "[tvgc] MARK REFUSED (%s): obj=%p cell=%zu frontier=%zu\n",
                no_block_bit ? "no block bit" : "cell >= frontier",
                obj, cell, bump);
      if (trap) abort(); }
}

#ifdef TVGC_STAT
static void tvgc_mark_refused_dump(void) {
    if (dbg_ref_frontier || dbg_ref_noblock)
        fprintf(stderr, "[tvgc] MARK REFUSED totals: above-frontier=%lu "
                        "no-block-bit=%lu -- each one is a dropped root\n",
                dbg_ref_frontier, dbg_ref_noblock);
}
#endif

void tvgc_mark(tvgc* gc, void* obj) {
    if (!obj) return;

    if (tvgc_in_huge(obj)) {
        tvgc_huge_ent* e = tvgc_huge_find(&gc->huge, obj);
        if (!e || e->owner != (void*)gc) {
            if (gc->foreign_mark) gc->foreign_mark(gc, obj);
            return;
        }
        e->born_cycle = TVGC_HUGE_BORN_OLD;
        if (e->mark) return;
        e->mark = 1;
        if (tvgc_type_traversable(e->type)) {
            tvgc_set_gray(obj);
            tvgc_huge_gray_push(gc, obj);
        }
        return;
    }

    tvgc_arena* a = tvgc_resolve(gc, obj);
    if (!a) {
        if (gc->foreign_mark && tvgc_in_cage(obj))
            gc->foreign_mark(gc, obj);
        return;
    }

    size_t cell = tvgc_cell_of(obj);
    if (cell < TVGC_FIRST_CELL || cell >= a->bump_cell) {
        mark_refused(0, obj, cell, a->bump_cell);
        return;
    }

    tvgc_bmword* mrk = tvgc_arena_mark_bm(a);
    if (tvgc_bm_test(mrk, cell)) return;

    if (!tvgc_bm_test(tvgc_arena_block_bm(a), cell)) {
        mark_refused(1, obj, cell, a->bump_cell);
        return;
    }

    tvgc_bm_set(mrk, cell);

    if (!(a->flags & TVGC_AF_TRAVERSABLE)) {
        return;
    }

    tvgc_set_gray(obj);
    if (!tvgc_gray_push(a, (uint16_t)cell)) {
        gc->gray_overflow++;
        return;
    }

    if (!(a->flags & TVGC_AF_IN_GRAY_Q) && !tvgc_gq_push(&gc->gray_q, a))
        gc->gray_overflow++;
}

size_t tvgc_mark_step(tvgc* gc, size_t budget) {
    size_t work = 0;

    tvgc_ssb_drain(gc);

    while (gc->huge_gray_count > 0 && work < budget) {
        void* obj = gc->huge_gray[--gc->huge_gray_count];
        tvgc_clear_gray(obj);
        if (gc->traverse) gc->traverse(gc, obj);
        work++;
    }

    while (work < budget) {
        tvgc_arena* a = tvgc_gq_pop(&gc->gray_q);
        if (!a) break;

        while (a->gray_count > 0 && work < budget) {
            uint16_t cell = tvgc_gray_pop(a);
            void* obj = tvgc_arena_cell(a, cell);

            tvgc_clear_gray(obj);
            if (gc->traverse) gc->traverse(gc, obj);
            work++;
        }

        if (a->gray_count > 0) {
            if (!tvgc_gq_push(&gc->gray_q, a)) gc->gray_overflow++;
        } else {
            tvgc_gq_remove(&gc->gray_q, a);
        }
    }
    return work;
}

int tvgc_mark_done(tvgc* gc) {
    return tvgc_gq_empty(&gc->gray_q) && gc->ssb_top == 0 && gc->huge_gray_count == 0;
}


size_t tvgc_sweep_step(tvgc* gc, size_t budget) {
    size_t done = 0;

    while (done < budget && gc->sweep_index < gc->arena_count) {
        tvgc_arena* a = gc->arenas[gc->sweep_index++];

#ifdef TVGC_ASAN
        { static _Atomic int cached_dbg = -1;
          int dbg = atomic_load_explicit(&cached_dbg, memory_order_relaxed);
          if (dbg < 0) {
              const char* e = getenv("TVGC_DBG_IMMORTAL");
              dbg = e && e[0]=='1';
              atomic_store_explicit(&cached_dbg, dbg, memory_order_relaxed);
          }
          if (dbg) {
              const tvgc_bmword* blk = tvgc_arena_block_bm(a);
              const tvgc_bmword* mrk = tvgc_arena_mark_bm(a);
              for (size_t c = TVGC_FIRST_CELL; c < a->bump_cell; c++) {
                  if (!tvgc_bm_test(blk, c)) continue;
                  tv_obj_header* h = (tv_obj_header*)tvgc_arena_cell(a, c);
                  if (h->type != TVGC_TYPE_PROC_HANDLE) continue;
                  int wmark = tvgc_bm_test(mrk, c);
                  int flag = atomic_load_explicit(&h->_gc_immortal, memory_order_relaxed);
                  if (!wmark)
                      fprintf(stderr, "[IMMDBG] sweeping PROC_HANDLE %p flag=%d major=%d\n",
                              (void*)h, flag, (int)gc->is_major);
              }
          }
        }
#endif
        size_t freed = tvgc_sweep_words(tvgc_arena_block_bm(a),
                                        tvgc_arena_mark_bm(a),
                                        TVGC_BM_WORDS,
                                        (int)gc->is_major);
        gc->cycle_blocks_freed += freed;

        if (gc->is_major) {
            const tvgc_bmword* bw = tvgc_arena_block_bm(a);
            uint64_t lb = 0;
            for (size_t w = TVGC_FIRST_BM_WORD; w < TVGC_BM_WORDS; w++)
                lb += (uint64_t)__builtin_popcountll((unsigned long long)bw[w]);
            gc->cycle_live_blocks += lb;
        }

        if (freed > 0) tvgc_arena_rebuild_bins(a);

#ifdef TVGC_ASAN
        { static _Atomic int cached_on = -1;
          int on = atomic_load_explicit(&cached_on, memory_order_relaxed);
          if (on < 0) {
              const char* e = getenv("TVGC_ASAN_RESYNC");
              on = e && e[0]=='1';
              atomic_store_explicit(&cached_on, on, memory_order_relaxed);
          }
          if (on) tvgc_asan_resync(a); }
#endif

        done++;
    }

    if (done < budget && gc->sweep_index >= gc->arena_count && !gc->huge_swept) {
        size_t huge_live = 0;
        gc->cycle_huge_freed = tvgc_huge_sweep(&gc->huge, gc, (int)gc->is_major,
                                               gc->cycle_seq, &huge_live);
        gc->cycle_huge_live = huge_live;
        tvgc_huge_purge();
        gc->huge_swept = 1;
        done++;
    }
    return done;
}

int tvgc_sweep_done(tvgc* gc) {
    return gc->sweep_index >= gc->arena_count && gc->huge_swept;
}

void tvgc_recover_overflow(tvgc* gc) {
    int rounds = 0;

    while ((gc->gray_overflow || gc->ssb_dropped) && rounds++ < 64) {
        gc->gray_overflow = 0;
        gc->ssb_dropped = 0;

        for (uint32_t i = 0; i < gc->arena_count; i++) {
            tvgc_arena* a = gc->arenas[i];
            if (!(a->flags & TVGC_AF_TRAVERSABLE)) continue;
            if (!(a->flags & TVGC_AF_IN_GRAY_Q)) a->gray_count = 0;

            const tvgc_bmword* blk = tvgc_arena_block_bm(a);
            const tvgc_bmword* mrk = tvgc_arena_mark_bm(a);
            size_t end = a->bump_cell;

            for (size_t cell = TVGC_FIRST_CELL; cell < end; ) {
                size_t span = tvgc_block_span(blk, mrk, cell, end);
                if (tvgc_bm_test(blk, cell) && tvgc_bm_test(mrk, cell)) {
                    void* obj = tvgc_arena_cell(a, cell);
                    if (tvgc_is_gray(obj)) {
                        tvgc_clear_gray(obj);
                        if (gc->traverse) gc->traverse(gc, obj);
                    }
                }
                cell += span;
            }
        }

        for (uint32_t i = 0; gc->huge.slots && i <= gc->huge.mask; i++) {
            tvgc_huge_ent* e = &gc->huge.slots[i];
            if (!e->addr || e->addr == TVGC_HUGE_TOMB) continue;
            if (e->owner != (void*)gc || !e->mark) continue;
            if (tvgc_type_traversable(e->type) && tvgc_is_gray(e->addr)) {
                tvgc_clear_gray(e->addr);
                if (gc->traverse) gc->traverse(gc, e->addr);
            }
        }
        while (tvgc_mark_step(gc, 4096) > 0) { }
    }
}

static void tvgc_set_trip(tvgc* gc) {
    int64_t trip;

    if (gc->state == TVGC_PHASE_PAUSE) {
        int64_t since = (int64_t)gc->cells_allocated - (int64_t)gc->cycle_alloc_start;
        trip = (int64_t)gc->gc_threshold - since;
    } else {
        trip = (int64_t)TVGC_PACE_QUANTUM;
    }
    if (trip < 1) trip = 1;
    gc->alloc_trip = trip;
}

void tvgc_pace_for(tvgc* gc, size_t cells) {
    if (__builtin_expect(gc->stress, 0) && !gc->in_stress) {
        gc->in_stress = 1;
        if (gc->stress == 2) {
            if (gc->state == TVGC_PHASE_PAUSE) tvgc_cycle_begin(gc);
            else tvgc_pace(gc);
        } else {
            tvgc_collect_now(gc);
        }
        gc->in_stress = 0;
    }
    gc->alloc_trip -= (int64_t)cells;
    if (gc->alloc_trip <= 0) tvgc_pace(gc);
}

/* Drain-statistics hooks (TV_DRAIN_STATS) live in the VM; the GC is also
 * linked alone into its tests, so they are weak and absent there. */
struct tv_worker;
#if defined(__ELF__)
struct tv_worker* tv_ds_worker(struct tv_core* core) __attribute__((weak));
void tv_ds_note_gc(struct tv_worker* w, uint64_t t0, uint64_t t1) __attribute__((weak));
void tv_ds_note_gc_cycle(struct tv_worker* w) __attribute__((weak));
#define TVGC_DS_WORKER(core) (tv_ds_worker ? tv_ds_worker(core) : NULL)
#else
#define TVGC_DS_WORKER(core) ((struct tv_worker*)0)
static inline void tv_ds_note_gc(struct tv_worker* w, uint64_t t0, uint64_t t1) { (void)w; (void)t0; (void)t1; }
static inline void tv_ds_note_gc_cycle(struct tv_worker* w) { (void)w; }
#endif

void tvgc_pace(tvgc* gc) {
    struct tv_worker* dsw = TVGC_DS_WORKER(gc->core);
    uint64_t ds_t0 = dsw ? tv_now_ns() : 0;
    int was_pause = gc->state == TVGC_PHASE_PAUSE;
    int synced = 0;
    switch (gc->state) {
        case TVGC_PHASE_PAUSE: {
            /* Two budgets since the last cycle, each sized by what its side
             * held live: arena cells against gc_threshold, external payload
             * cells against ext_threshold. A heap's own buffers no longer
             * buy it arena headroom. */
            uint64_t arena_since = gc->cells_allocated - gc->cycle_alloc_start;
            int64_t  ext_since   = gc->ext_cells - gc->ext_at_cycle_end;

            if (gc->arena_count > gc->arenas_at_cycle_end + TVGC_ADOPT_ARENA_SLACK) {
                tvgc_cycle_begin(gc);
                break;
            }

            if (arena_since >= gc->gc_threshold || ext_since >= (int64_t)gc->ext_threshold) {
                tvgc_cycle_begin(gc);
                /* A small heap finishes its cycle here and now. The work is
                 * bounded by its few arenas, and an incremental cycle would
                 * keep every object allocated while it runs (born black)
                 * until the next major cycle: on a server, one arena of
                 * garbage per connection per cycle. */
                if (gc->arena_count <= gc->sync_cycle_arenas) {
                    while (tvgc_mark_step(gc, 4096) > 0) { }
                    tvgc_cycle_to_sweep(gc);
                    while (tvgc_sweep_step(gc, 64) > 0) { }
                    tvgc_cycle_end(gc);
                    synced = 1;
                }
            }
            break;
        }
        case TVGC_PHASE_MARK: {
            tvgc_mark_step(gc, (size_t)TVGC_PACE_QUANTUM * TVGC_STEP_MUL);
            if (tvgc_mark_done(gc)) tvgc_cycle_to_sweep(gc);
            break;
        }
        case TVGC_PHASE_SWEEP: {
            size_t slice = 1 + gc->arena_count / 8;
            tvgc_sweep_step(gc, slice);
            if (tvgc_sweep_done(gc)) tvgc_cycle_end(gc);
            break;
        }
    }
    tvgc_set_trip(gc);
    if (dsw) {
        if (synced || (was_pause && gc->state != TVGC_PHASE_PAUSE)) tv_ds_note_gc_cycle(dsw);
        if (synced || !was_pause) tv_ds_note_gc(dsw, ds_t0, tv_now_ns());
    }
}


static void tvgc_choose_mode(tvgc* gc) {
    uint64_t allocated = gc->cells_allocated - gc->cycle_alloc_start;
    gc->cycle_alloc_start = gc->cells_allocated;

    uint64_t mean_cells = gc->blocks_allocated
                        ? gc->arena_cells_allocated / gc->blocks_allocated : 1;
    if (mean_cells == 0) mean_cells = 1;
    uint64_t freed = gc->cycle_blocks_freed * mean_cells + gc->cycle_huge_freed;

    if (allocated > 0) {
        double rate = (double)freed / (double)allocated;
        if (rate > 1.0) rate = 1.0;
        if (!gc->death_rate_seeded) {
            gc->young_death_rate = rate;
            gc->death_rate_seeded = 1;
        } else {
            gc->young_death_rate = 0.75 * gc->young_death_rate + 0.25 * rate;
        }
        gc->cells_freed += freed;
    }


    if (gc->minors_since_major >= TVGC_MINORS_PER_MAJOR ||
        gc->young_death_rate < TVGC_MIN_DEATH_RATE) {
        gc->is_major = 1;
        gc->minors_since_major = 0;
    } else {
        gc->is_major = 0;
        gc->minors_since_major++;
    }
}

void tvgc_cycle_begin(tvgc* gc) {
    gc->state = TVGC_PHASE_MARK;
    gc->cycle_seq++;
    gc->cycle_blocks_freed = 0;
    gc->cycle_huge_freed = 0;
    gc->cycle_huge_live = 0;
    gc->cycle_live_blocks = 0;
    gc->huge_swept = 0;
    gc->sweep_index = 0;


    if (gc->cycle_start) gc->cycle_start(gc, gc->ctx);

    tvgc_ssb_drain(gc);
    if (gc->scan_roots) gc->scan_roots(gc, gc->ctx);
    tvgc_scan_immortals(gc);
}

void tvgc_cycle_to_sweep(tvgc* gc) {
    if (gc->scan_roots) gc->scan_roots(gc, gc->ctx);
    tvgc_scan_immortals(gc);
    tvgc_ssb_drain(gc);
    while (tvgc_mark_step(gc, 4096) > 0) { }

    tvgc_recover_overflow(gc);

    if (gc->mark_done) gc->mark_done(gc, gc->ctx);

    if (gc->before_sweep) gc->before_sweep(gc, gc->ctx);
    tvgc_run_finalizers(gc);

    gc->state = TVGC_PHASE_SWEEP;
    gc->sweep_index = 0;
}

#ifdef TVGC_STAT
static unsigned long dbg_cyc, dbg_minor, dbg_scav_calls, dbg_scav_cells;
static unsigned long dbg_markonly_calls, dbg_markonly_arenas;
static void dbg_dump(void) {
    tvgc_mark_refused_dump();
    fprintf(stderr, "TVGC_STAT cycles=%lu minor=%lu scavenge_calls=%lu scavenge_cells=%lu "
                    "markonly_calls=%lu markonly_arenas=%lu\n",
            dbg_cyc, dbg_minor, dbg_scav_calls, dbg_scav_cells,
            dbg_markonly_calls, dbg_markonly_arenas);
}
void tvgc_stat_register(void) {
    static int done = 0;
    if (!done) { done = 1; atexit(dbg_dump); }
}
void tvgc_dbg_scav(unsigned long cells) { dbg_scav_calls++; dbg_scav_cells += cells; }
#else
void tvgc_dbg_scav(unsigned long cells) { (void)cells; }
#endif

/* Empty arenas go back to the cage pool at once; the pool hands them out
 * again without a syscall, so keeping spares per heap only multiplies the
 * floor by the number of heaps. */
#ifndef TVGC_KEEP_SPARE_ARENAS
#define TVGC_KEEP_SPARE_ARENAS 0u
#endif

void tvgc_return_empty_arenas(tvgc* gc) {
    unsigned spare = 0;
    for (uint32_t i = 0; i < gc->arena_count; ) {
        tvgc_arena* a = gc->arenas[i];
        if (a->bump_cell != (uint32_t)TVGC_FIRST_CELL ||
            a == gc->cur_trav || a == gc->cur_notrav) { i++; continue; }
        if (spare < TVGC_KEEP_SPARE_ARENAS) { spare++; i++; continue; }
        tvgc_release_arena(gc, a);
        tvgc_arena_unmap(a);
    }
    gc->alloc_cursor = 0;
}

void tvgc_cycle_end(tvgc* gc) {
#ifdef TVGC_STAT
    dbg_cyc++; if (!gc->is_major) dbg_minor++;
#endif
    tvgc_verify_run(gc, "cycle-end");
    const int was_major = gc->is_major;

    if (was_major) gc->ext_live_cells = gc->ext_cells;

    if (was_major) {
        uint64_t mean = gc->blocks_allocated
                      ? gc->arena_cells_allocated / gc->blocks_allocated : 1;
        if (mean == 0) mean = 1;
        gc->cells_live_est = gc->cycle_live_blocks * mean
                           + gc->cycle_huge_live;
    }

    tvgc_return_empty_arenas(gc);
    tvgc_choose_mode(gc);

    /* Each side may add as much as it holds live before the next cycle, and
     * never less than the floor. */
    uint64_t next = gc->cells_live_est * (TVGC_HEAP_GROWTH - 1);
    if (next < TVGC_MIN_THRESHOLD_CELLS) next = TVGC_MIN_THRESHOLD_CELLS;
    gc->gc_threshold = next;
    uint64_t next_ext = (uint64_t)(gc->ext_live_cells > 0 ? gc->ext_live_cells : 0)
                      * (TVGC_HEAP_GROWTH - 1);
    if (next_ext < TVGC_MIN_THRESHOLD_CELLS) next_ext = TVGC_MIN_THRESHOLD_CELLS;
    gc->ext_threshold = next_ext;
    gc->ext_at_cycle_end = gc->ext_cells;

    { static _Atomic int cached_pt = -1;            /* every racing thread computes the same value */
      int pt = atomic_load_explicit(&cached_pt, memory_order_relaxed);
      if (pt < 0) { const char* e = getenv("TVGC_PACE_TRACE"); pt = e && e[0]=='1';
                    atomic_store_explicit(&cached_pt, pt, memory_order_relaxed); }
      if (pt) fprintf(stderr,
          "[PACE] gc=%p arenas=%u cells_total=%llu seq=%llu was_major=%d next_major=%d live_blocks=%llu "
          "mean=%llu est=%llu ext_live=%lld thresh=%llu ext_thresh=%llu huge_live_swept=%llu huge_table=%zu\n",
          (void*)gc, (unsigned)gc->arena_count, (unsigned long long)gc->cells_allocated,
          (unsigned long long)gc->cycle_seq, was_major, (int)gc->is_major,
          (unsigned long long)gc->cycle_live_blocks,
          (unsigned long long)(gc->blocks_allocated ? gc->arena_cells_allocated / gc->blocks_allocated : 0),
          (unsigned long long)gc->cells_live_est, (long long)gc->ext_live_cells,
          (unsigned long long)gc->gc_threshold, (unsigned long long)gc->ext_threshold,
          (unsigned long long)gc->cycle_huge_live, tvgc_huge_live_cells(&gc->huge, gc)); }

    gc->arenas_at_cycle_end = gc->arena_count;
    gc->state = TVGC_PHASE_PAUSE;

    if (gc->cycle_done) gc->cycle_done(gc, gc->ctx);

    tvgc_set_trip(gc);
}

void tvgc_collect_now(tvgc* gc) {
    tvgc_cycle_begin(gc);
    while (tvgc_mark_step(gc, 4096) > 0) { }
    tvgc_cycle_to_sweep(gc);
    while (tvgc_sweep_step(gc, 64) > 0) { }
    tvgc_cycle_end(gc);
}

void tvgc_mark_wipe(tvgc* gc) {
    for (uint32_t i = 0; i < gc->arena_count; i++) {
        tvgc_arena* a = gc->arenas[i];
        tvgc_bmword* mrk = tvgc_arena_mark_bm(a);
        const tvgc_bmword* blk = tvgc_arena_block_bm(a);
        for (size_t w = 0; w < TVGC_BM_WORDS; w++) mrk[w] &= ~blk[w];
        a->gray_count = 0;
        a->flags &= (uint16_t)~TVGC_AF_IN_GRAY_Q;
    }
    if (gc->huge.slots) {
        for (uint32_t i = 0; i <= gc->huge.mask; i++) {
            tvgc_huge_ent* e = &gc->huge.slots[i];
            if (e->addr && e->addr != TVGC_HUGE_TOMB && e->owner == (void*)gc)
                e->mark = 0;
        }
    }
    tvgc_gq_clear(&gc->gray_q);
    gc->ssb_top = 0;
    gc->huge_gray_count = 0;
}

void tvgc_mark_only(tvgc* gc, void (*scan)(tvgc*, void*), void* ctx) {
#ifdef TVGC_STAT
    dbg_markonly_calls++; dbg_markonly_arenas += gc->arena_count;
#endif
    tvgc_mark_wipe(gc);

    if (scan) scan(gc, ctx);
    while (tvgc_mark_step(gc, 4096) > 0) { }
    tvgc_recover_overflow(gc);
}


int tvgc_adopt_arena(tvgc* gc, tvgc_arena* a) {
    if (gc->arena_count >= gc->arena_cap) {
        uint32_t cap = gc->arena_cap ? gc->arena_cap * 2 : 8;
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
    atomic_store_explicit(&a->owner, gc, memory_order_relaxed);
    gc->arenas[gc->arena_count++] = a;
    return 1;
}

void tvgc_release_arena(tvgc* gc, tvgc_arena* a) {
    tvgc_gq_remove(&gc->gray_q, a);
    tvgc_gray_free(a);

    for (uint32_t i = 0; i < gc->arena_count; i++) {
        if (gc->arenas[i] != a) continue;
        gc->arenas[i] = gc->arenas[--gc->arena_count];
        break;
    }
    if (gc->cur_trav   == a) gc->cur_trav   = NULL;
    if (gc->cur_notrav == a) gc->cur_notrav = NULL;
    if (gc->sweep_index > gc->arena_count) gc->sweep_index = gc->arena_count;
    atomic_store_explicit(&a->owner, NULL, memory_order_relaxed);
}
