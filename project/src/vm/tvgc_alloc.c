#include "tvgc_core.h"

#include "tvgc_huge.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static void* arena_map(void) { return tvgc_cage_take(); }

void tvgc_arena_unmap(tvgc_arena* a) { tvgc_cage_give(a); }

static tvgc_arena* arena_new(tvgc* gc, int traversable, size_t need) {
    void* mem = arena_map();
    if (!mem) return NULL;
    tvgc_arena* a = (tvgc_arena*)mem;
    tvgc_arena_init(a, gc, traversable);
    if (gc->message_arena_cells) {
        size_t end = TVGC_FIRST_CELL + (need > gc->message_arena_cells ? need : gc->message_arena_cells);
        if (end < TVGC_ARENA_CELLS) { a->bump_end = (uint32_t)end; a->flags |= TVGC_AF_MESSAGE_CAP; }
    }
    if (!tvgc_adopt_arena(gc, a)) { tvgc_cage_give(mem); return NULL; }
    return a;
}

static void* arena_try(tvgc_arena* a, size_t cells, int may_scavenge) {
    void* p = tvgc_bump_alloc(a, cells);
    if (p) return p;

    if (a->flags & TVGC_AF_FULL) return NULL;

    a->flags |= (uint16_t)TVGC_AF_FIT_MODE;
    return tvgc_fit_alloc_ex(a, cells, may_scavenge);
}

void tvgc_prefetch_arena(tvgc* gc) {
    if (gc->cur_notrav) __builtin_prefetch(gc->cur_notrav, 1);
    if (gc->cur_trav)   __builtin_prefetch(gc->cur_trav, 1);
}

void tvgc_prefetch_cell(tvgc* gc) {
    tvgc_arena* a = gc->cur_notrav;
    if (!a) return;
    size_t cell = a->bump_cell;
    if (cell >= a->bump_end) return;
    __builtin_prefetch(tvgc_arena_block_bm(a) + (cell >> 6), 1);
    __builtin_prefetch(tvgc_arena_cell(a, cell), 1);
}

static void colour_new(tvgc* gc, tvgc_arena* a, void* p, int trav) {
    tv_obj_header* h = (tv_obj_header*)p;

    int born_black = (gc->state == TVGC_PHASE_SWEEP) ||
                     (gc->state == TVGC_PHASE_MARK && !trav);

    h->type = 0;
    h->_gc_gray = (trav && !born_black) ? 1 : 0;
    h->_gc_fast = h->_gc_gray;
    h->_shared = 0;
    h->_reserved = 0;
    atomic_store_explicit(&h->_gc_immortal, 0, memory_order_relaxed);
    h->_vm = 0;

    if (born_black)
        tvgc_bm_set(tvgc_arena_mark_bm(a), tvgc_cell_of(p));
}

void* tvgc_alloc(tvgc* gc, size_t bytes, int type) {
    if (bytes < sizeof(tv_obj_header)) bytes = sizeof(tv_obj_header);

    size_t cells = tvgc_cells_for(bytes);
    if (cells == 0) return NULL;

#ifdef TVGC_VERIFY
    if (gc->min_cells) {
        size_t need = gc->min_cells(type & 0xF);
        if (cells < need) {
            fprintf(stderr, "FATAL: a %zu-byte allocation cannot hold type %d "
                            "(%zu cells, its struct needs %zu)\n",
                    bytes, type & 0xF, cells, need);
            abort();
        }
    }
#endif

    int trav = tvgc_type_traversable(type);

    if (bytes >= TVGC_HUGE_THRESHOLD) {
        tvgc_pace_for(gc, cells);
        void* hp = tvgc_huge_alloc(&gc->huge, gc, bytes, type);
        if (!hp) return NULL;
        TVGC_ASAN_FILL(hp, bytes);

        tv_obj_header* h = (tv_obj_header*)hp;
        h->type = (uint8_t)(type & 0xF);
        h->_gc_gray = (trav && gc->state != TVGC_PHASE_SWEEP) ? 1 : 0;
        h->_gc_fast = h->_gc_gray;
        h->_shared = 0;
        h->_reserved = 0;
        atomic_store_explicit(&h->_gc_immortal, 0, memory_order_relaxed);
        h->_vm = 0;

        tvgc_huge_ent* e = tvgc_huge_find(&gc->huge, hp);
        if (e && ((gc->state == TVGC_PHASE_SWEEP) ||
                  (gc->state == TVGC_PHASE_MARK && !trav)))
            e->mark = 1;
        if (e)
            e->born_cycle = gc->cycle_seq +
                ((gc->state == TVGC_PHASE_SWEEP && gc->huge_swept) ? 1 : 0);

        gc->cells_allocated += cells;
        return hp;
    }

    tvgc_pace_for(gc, cells);

    tvgc_arena** cur = trav ? &gc->cur_trav : &gc->cur_notrav;

    void* p = NULL;
    tvgc_arena* a = *cur;
    if (a) p = arena_try(a, cells, 1);

    if (!p) {
        for (uint32_t tries = 0; tries < gc->arena_count; tries++) {
            if (gc->alloc_cursor >= gc->arena_count) gc->alloc_cursor = 0;
            tvgc_arena* c = gc->arenas[gc->alloc_cursor++];
            if (c == a) continue;
            if (!!(c->flags & TVGC_AF_TRAVERSABLE) != !!trav) continue;
            if (c->flags & TVGC_AF_FULL) continue;
            p = arena_try(c, cells, 1);
            if (p) { a = c; break; }
        }
    }

    if (!p) {
        a = arena_new(gc, trav, cells);
        if (!a) return NULL;
        p = arena_try(a, cells, 1);
        if (!p) return NULL;
    }

    *cur = a;

    colour_new(gc, a, p, trav);
    ((tv_obj_header*)p)->type = (uint8_t)(type & 0xF);

    gc->cells_allocated += cells;
    gc->arena_cells_allocated += cells;
    gc->blocks_allocated++;
    return p;
}
