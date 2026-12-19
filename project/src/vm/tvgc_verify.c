#include "tvgc_core.h"
#ifdef TVGC_VERIFY
#include "env/process_env.h"
#include "tv_thread.h"
#endif

#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

typedef struct {
    char*       buf;
    size_t      cap;
    size_t      used;
    int         count;
    const char* site;
} report;

static void say(report* r, const char* fmt, ...) {
    va_list ap;
    if (r->count++ >= 32) return;
    if (!r->buf || r->used + 160 >= r->cap) return;

    int n = snprintf(r->buf + r->used, r->cap - r->used, "%s: ",
                     r->site ? r->site : "?");
    if (n > 0 && (size_t)n < r->cap - r->used) r->used += (size_t)n;

    va_start(ap, fmt);
    n = vsnprintf(r->buf + r->used, r->cap - r->used, fmt, ap);
    va_end(ap);
    if (n > 0) {
        r->used += (size_t)n;
        if (r->used + 1 < r->cap) { r->buf[r->used++] = '\n'; r->buf[r->used] = 0; }
    }
}


static void verify_arena(tvgc* gc, tvgc_arena* a, uint32_t idx, report* r) {
    uint32_t magic = atomic_load_explicit(&a->magic, memory_order_relaxed);
    if (magic != TVGC_ARENA_MAGIC) {
        say(r, "arena %u: magic is %08x, not %08x", idx, magic,
            TVGC_ARENA_MAGIC);
        return;
    }
    void* owner = atomic_load_explicit(&a->owner, memory_order_relaxed);
    if (owner != (void*)gc)
        say(r, "arena %u: owned by %p, listed under collector %p",
            idx, owner, (void*)gc);

    if (a->bump_cell < TVGC_FIRST_CELL || a->bump_cell > TVGC_ARENA_CELLS)
        say(r, "arena %u: frontier %u outside [%zu, %zu]", idx, a->bump_cell,
            (size_t)TVGC_FIRST_CELL, (size_t)TVGC_ARENA_CELLS);
    if (a->bump_cell > a->bump_end)
        say(r, "arena %u: frontier %u exceeds capacity %u", idx, a->bump_cell, a->bump_end);
    if (a->flags & TVGC_AF_MESSAGE_CAP) {
        if (a->bump_end <= TVGC_FIRST_CELL || a->bump_end > TVGC_ARENA_CELLS)
            say(r, "arena %u: invalid message capacity %u", idx, a->bump_end);
    } else if (a->bump_end != TVGC_ARENA_CELLS)
        say(r, "arena %u: bump_end %u, expected %zu", idx, a->bump_end,
            (size_t)TVGC_ARENA_CELLS);

    const tvgc_bmword* blk = tvgc_arena_block_bm(a);
    const tvgc_bmword* mrk = tvgc_arena_mark_bm(a);
    size_t end = a->bump_cell;

    size_t cell = TVGC_FIRST_CELL, covered = 0, free_cells = 0, live_blocks = 0;
    while (cell < end) {
        int live = tvgc_is_live_start(blk, cell);
        int freeb = tvgc_is_free_start(blk, mrk, cell);
        if (!live && !freeb) {
            say(r, "arena %u: cell %zu is an extent with no block before it", idx, cell);
            return;
        }
        size_t span = tvgc_block_span(blk, mrk, cell, end);

        for (size_t i = 1; i < span; i++) {
            if (tvgc_bm_test(blk, cell + i) || tvgc_bm_test(mrk, cell + i)) {
                say(r, "arena %u: cell %zu is interior to the block at %zu but reads (%d,%d)",
                    idx, cell + i, cell,
                    tvgc_bm_test(blk, cell + i), tvgc_bm_test(mrk, cell + i));
                return;
            }
        }

        if (live) {
            live_blocks++;
            const tv_obj_header* h = (const tv_obj_header*)tvgc_arena_cell(a, cell);
            int trav_type  = tvgc_type_traversable(h->type);
            int trav_arena = !!(a->flags & TVGC_AF_TRAVERSABLE);
            if (trav_type != trav_arena)
                say(r, "arena %u: block at %zu has type %u (traversable=%d) in a "
                       "traversable=%d arena", idx, cell, h->type, trav_type, trav_arena);

            if (gc->min_cells) {
                size_t need = gc->min_cells(h->type);
                if (need && span < need)
                    say(r, "arena %u: block at %zu spans %zu cells but type %u "
                           "needs %zu -- either the map shrank a live block or "
                           "the object was allocated too small for its type; "
                           "typed access past the span lands in the next block",
                        idx, cell, span, h->type, need);
            }
        } else {
            free_cells += span;
        }
        covered += span;
        cell += span;
    }
    if (covered != end - TVGC_FIRST_CELL)
        say(r, "arena %u: blocks cover %zu cells of %zu", idx, covered,
            end - TVGC_FIRST_CELL);

    for (size_t c = end; c < TVGC_ARENA_CELLS; c++) {
        if (tvgc_bm_test(blk, c) || tvgc_bm_test(mrk, c)) {
            say(r, "arena %u: cell %zu is above the frontier but carries a bit", idx, c);
            break;
        }
    }

    size_t binned = 0;
    for (unsigned cls = 0; cls < TVGC_NUM_SIZE_CLASSES; cls++) {
        uint16_t cur = a->bins[cls];
        int guard = 0;
        int mask_says = (a->bin_mask >> cls) & 1;
        if ((cur != TVGC_SC_NIL) != mask_says) {
            say(r, "arena %u: bin %u is %s but the mask says %s", idx, cls,
                cur != TVGC_SC_NIL ? "occupied" : "empty",
                mask_says ? "occupied" : "empty");
        }
        while (cur != TVGC_SC_NIL) {
            if (++guard > (int)TVGC_ARENA_CELLS) { say(r, "arena %u: bin %u loops", idx, cls); break; }
            const tvgc_free_node* n = (const tvgc_free_node*)tvgc_arena_cell(a, cur);
            if (cur >= end || !tvgc_is_free_start(blk, mrk, cur)) {
                say(r, "arena %u: bin %u holds cell %u, which is not a free block", idx, cls, cur);
                break;
            }
            size_t span = tvgc_block_span(blk, mrk, cur, end);
            if (span != n->size_cells) {
                say(r, "arena %u: bin %u cell %u records %u cells but spans %zu",
                    idx, cls, cur, n->size_cells, span);
                break;
            }
            if (tvgc_size_class(span) != cls) {
                say(r, "arena %u: a %zu-cell block sits in bin %u, belongs in %u",
                    idx, span, cls, tvgc_size_class(span));
                break;
            }
            binned += span;
            cur = n->next;
        }
    }
    if (binned != a->free_cells)
        say(r, "arena %u: free_cells says %u, the bins hold %zu", idx, a->free_cells, binned);
    if (binned > free_cells)
        say(r, "arena %u: bins hold %zu cells but the bitmap has %zu free",
            idx, binned, free_cells);

    for (uint32_t i = 0; i < a->gray_count; i++) {
        uint16_t c = a->gray_stack[i];
        if (c < TVGC_FIRST_CELL || c >= end) {
            say(r, "arena %u: gray entry %u is cell %u, outside [%zu, %zu)",
                idx, i, c, (size_t)TVGC_FIRST_CELL, end);
            continue;
        }
        if (!tvgc_is_live_start(blk, c))
            say(r, "arena %u: gray entry %u is cell %u, which is not a live block",
                idx, i, c);
    }
    if (a->gray_count > 0 && !(a->flags & TVGC_AF_IN_GRAY_Q))
        say(r, "arena %u: %u gray entries but the arena is not queued -- they "
               "will never be traversed", idx, a->gray_count);

    (void)live_blocks;
}

#ifdef TVGC_VERIFY
static int verify_enabled;

static void read_verify_flag(void) {
    verify_enabled = tv_env_first("TVGC_VERIFY_RUN") == '1';
}

int tvgc_verify_enabled(void) {
    static tv_once_t once = TV_ONCE_INIT;
    tv_once(&once, read_verify_flag);
    return verify_enabled;
}

void tvgc_verify_run(tvgc* gc, const char* site) {
    if (!tvgc_verify_enabled()) return;

    char why[4096];
    int n = tvgc_verify(gc, site, why, sizeof why);
    if (n) {
        fprintf(stderr, "TVGC_VERIFY: %d violation(s)\n%s", n, why);
        fflush(stderr);
    }
}
#endif

int tvgc_verify(tvgc* gc, const char* site, char* out, size_t outsz) {
    report r = { out, outsz, 0, 0, site };
    if (out && outsz) out[0] = 0;

    for (uint32_t i = 0; i < gc->ssb_top; i++) {
        void* p = gc->ssb[i];
        if (!p) { say(&r, "SSB slot %u is NULL", i); continue; }
        tvgc_arena* sa = tvgc_resolve(gc, p);
        if (!sa) {
            if (!tvgc_huge_find(&gc->huge, p))
                say(&r, "SSB slot %u (%p) resolves to no owned arena or "
                        "huge block", i, p);
            continue;
        }
        size_t c = tvgc_cell_of(p);
        if (!tvgc_is_live_start(tvgc_arena_block_bm(sa), c))
            say(&r, "SSB slot %u (%p) is not a live block start "
                    "(cell %zu)", i, p, c);
    }

    for (uint32_t i = 0; i < gc->arena_count; i++)
        verify_arena(gc, gc->arenas[i], i, &r);

    uint32_t flagged = 0;
    for (uint32_t i = 0; i < gc->arena_count; i++)
        if (gc->arenas[i]->flags & TVGC_AF_IN_GRAY_Q) flagged++;
    if (flagged != gc->gray_q.size)
        say(&r, "%u arenas flagged queued, the queue holds %u",
            flagged, gc->gray_q.size);

    char why[192];
    if (tvgc_gq_check(&gc->gray_q, why, sizeof why) != 0)
        say(&r, "gray queue: %s", why);

    if (gc->huge.slots) {
        for (uint32_t i = 0; i <= gc->huge.mask; i++) {
            tvgc_huge_ent* e = &gc->huge.slots[i];
            if (!e->addr || e->addr == (void*)(uintptr_t)1) continue;
            if (e->owner != (void*)gc) continue;
            if (!tvgc_in_huge(e->addr))
                say(&r, "huge block %p is outside the huge reservation", e->addr);
            if ((uintptr_t)e->addr & (TVGC_ARENA_SIZE - 1))
                say(&r, "huge block %p is not arena-aligned", e->addr);
            if (tvgc_huge_find(&gc->huge, e->addr) != e)
                say(&r, "huge block %p is in the table but cannot be found "
                        "-- it can never be marked", e->addr);
            if (tvgc_in_cage(e->addr))
                say(&r, "huge block %p is inside the ARENA cage", e->addr);
        }
    }

    if (gc->gray_overflow)
        say(&r, "%u gray overflows unrecovered -- objects are marked with "
                "untraversed children", gc->gray_overflow);

    return r.count;
}
