#include "tv_time.h"
#include "tvgc_geom.h"
#include "tvgc_huge.h"
#include <stdatomic.h>
#include "tv_malloc.h"

#include "tv_thread.h"
#include <stdlib.h>
#include <string.h>
#include <stdio.h>
#include <errno.h>

#if defined(_WIN32)
#  include <windows.h>
#else
#  include <sys/mman.h>
#endif

_Atomic(uint8_t*) tvgc_huge_base = NULL;
_Atomic size_t    tvgc_huge_span = 0;

static void*  huge_raw;
static size_t huge_raw_bytes;
static size_t huge_capacity;
static size_t huge_frontier;
static size_t huge_units_total;

#define HUGE_MAX_UNITS ((int)(((size_t)1 << 30) / TVGC_ARENA_SIZE))
#define HUGE_LIST_OVERSIZE (HUGE_MAX_UNITS + 1)
#define HUGE_LIST_COUNT    (HUGE_LIST_OVERSIZE + 1)
#define HUGE_NONE UINT32_MAX

typedef struct huge_unit {
    uint32_t run_start;
    uint32_t run_end;
    uint32_t next;
    uint32_t prev;
    uint32_t wnext;
    uint32_t wprev;
    uint64_t idle_since_us;
    uint8_t  warm;
    uint8_t  released;
} huge_unit;

static huge_unit*     huge_units;
static uint32_t       huge_list_head[HUGE_LIST_COUNT];
static uint64_t       huge_list_bits[(HUGE_LIST_COUNT + 63) / 64];
static uint32_t       huge_warm_head;
static _Atomic size_t huge_warm_runs;
static size_t         huge_release_failed;
static int            huge_init_failed;
static int            huge_full_said;

#define TVGC_HUGE_IDLE_US 10000u

static uint64_t huge_now_us(void) {
    return tv_now_ns() / 1000ull;
}

static tv_mutex_t huge_lock = TV_MUTEX_INIT;

static inline size_t huge_list_of(uint32_t len) {
    return len > (uint32_t)HUGE_MAX_UNITS ? (size_t)HUGE_LIST_OVERSIZE : (size_t)len;
}

static void huge_list_push(uint32_t s, uint32_t len) {
    size_t li = huge_list_of(len);
    huge_unit* u = &huge_units[s];
    u->run_start = len;
    huge_units[s + len - 1].run_end = len;
    u->prev = HUGE_NONE;
    u->next = huge_list_head[li];
    if (u->next != HUGE_NONE) huge_units[u->next].prev = s;
    huge_list_head[li] = s;
    huge_list_bits[li >> 6] |= (uint64_t)1 << (li & 63);
}

static void huge_list_unlink(uint32_t s) {
    huge_unit* u = &huge_units[s];
    uint32_t len = u->run_start;
    size_t li = huge_list_of(len);
    if (u->prev != HUGE_NONE) huge_units[u->prev].next = u->next;
    else huge_list_head[li] = u->next;
    if (u->next != HUGE_NONE) huge_units[u->next].prev = u->prev;
    if (huge_list_head[li] == HUGE_NONE)
        huge_list_bits[li >> 6] &= ~((uint64_t)1 << (li & 63));
    u->run_start = 0;
    huge_units[s + len - 1].run_end = 0;
}

static void huge_warm_push(uint32_t s) {
    huge_unit* u = &huge_units[s];
    u->warm = 1;
    u->wprev = HUGE_NONE;
    u->wnext = huge_warm_head;
    if (u->wnext != HUGE_NONE) huge_units[u->wnext].wprev = s;
    huge_warm_head = s;
    atomic_fetch_add_explicit(&huge_warm_runs, 1, memory_order_relaxed);
}

static void huge_warm_unlink(uint32_t s) {
    huge_unit* u = &huge_units[s];
    if (!u->warm) return;
    if (u->wprev != HUGE_NONE) huge_units[u->wprev].wnext = u->wnext;
    else huge_warm_head = u->wnext;
    if (u->wnext != HUGE_NONE) huge_units[u->wnext].wprev = u->wprev;
    u->warm = 0;
    atomic_fetch_sub_explicit(&huge_warm_runs, 1, memory_order_relaxed);
}

static size_t huge_list_find(size_t want) {
    size_t w = want >> 6;
    uint64_t bits = huge_list_bits[w] & (~(uint64_t)0 << (want & 63));
    for (;;) {
        if (bits) return (w << 6) + (size_t)__builtin_ctzll(bits);
        if (++w >= sizeof huge_list_bits / sizeof huge_list_bits[0]) return (size_t)HUGE_NONE;
        bits = huge_list_bits[w];
    }
}

static void huge_release_pages(uint32_t s, uint32_t len) {
#if !defined(_WIN32)
    uint8_t* b = tvgc_huge_base + (size_t)s * TVGC_ARENA_SIZE;
#if defined(__APPLE__) && defined(MADV_FREE_REUSABLE)
    int rc = madvise(b, (size_t)len * TVGC_ARENA_SIZE, MADV_FREE_REUSABLE);
#else
    int rc = madvise(b, (size_t)len * TVGC_ARENA_SIZE, MADV_DONTNEED);
#endif
    if (rc != 0 && huge_release_failed++ == 0)
        fprintf(stderr, "tvgc: madvise on an idle huge extent failed: %s\n", strerror(errno));
#else
    (void)s; (void)len;
#endif
}

static void huge_reuse_pages(uint32_t s, uint32_t len) {
#if defined(__APPLE__) && defined(MADV_FREE_REUSE)
    (void)madvise(tvgc_huge_base + (size_t)s * TVGC_ARENA_SIZE,
                  (size_t)len * TVGC_ARENA_SIZE, MADV_FREE_REUSE);
#else
    (void)s; (void)len;
#endif
}

static void huge_lists_reset(void) {
    for (size_t li = 0; li < HUGE_LIST_COUNT; li++) huge_list_head[li] = HUGE_NONE;
    memset(huge_list_bits, 0, sizeof huge_list_bits);
    huge_warm_head = HUGE_NONE;
    atomic_store_explicit(&huge_warm_runs, 0, memory_order_relaxed);
}

static void huge_shrink_from(uint32_t top) {
    while (top > 0 && huge_units[top - 1].run_end) {
        uint32_t l = huge_units[top - 1].run_end;
        uint32_t s = top - l;
        if (huge_units[s].warm) break;
        huge_list_unlink(s);
        top = s;
    }
    huge_frontier = (size_t)top * TVGC_ARENA_SIZE;
    tvgc_huge_span = huge_frontier;
}

#ifdef TVGC_STAT
static uint64_t huge_stat_takes, huge_stat_reuses, huge_stat_gives;
static uint64_t huge_stat_cold_hits, huge_stat_purges, huge_stat_shrinks;
static size_t   huge_stat_live_units, huge_stat_live_peak_units;
static void huge_stat_dump(void) {
    size_t freelist_units = 0, freelist_extents = 0;
    for (size_t li = 0; li < HUGE_LIST_COUNT; li++)
        for (uint32_t s = huge_list_head[li]; s != HUGE_NONE; s = huge_units[s].next) {
            freelist_extents++; freelist_units += huge_units[s].run_start;
        }
    fprintf(stderr, "TVGC_HUGE takes=%llu reuses=%llu (cold %llu) gives=%llu purges=%llu "
                    "shrinks=%llu frontier=%zuKB live_peak=%zuKB free_now=%zu extents (%zuKB)\n",
            (unsigned long long)huge_stat_takes, (unsigned long long)huge_stat_reuses,
            (unsigned long long)huge_stat_cold_hits, (unsigned long long)huge_stat_gives,
            (unsigned long long)huge_stat_purges, (unsigned long long)huge_stat_shrinks,
            huge_frontier / 1024,
            huge_stat_live_peak_units * TVGC_ARENA_SIZE / 1024,
            freelist_extents, freelist_units * TVGC_ARENA_SIZE / 1024);
}
#endif


int tvgc_huge_init(size_t arenas) {
    if (tvgc_huge_base) return 0;
    if (huge_init_failed) return 1;
    if (arenas == 0) arenas = TVGC_HUGE_ARENAS;

    size_t want = arenas * TVGC_ARENA_SIZE;
    size_t raw  = want + TVGC_ARENA_SIZE;

#if defined(_WIN32)
    /* Reserve only. POSIX takes MAP_NORESERVE and commits a page on first touch;
     * Windows charges the whole commit against RAM plus pagefile at the call, and
     * this reservation is 64 GB — with the cage's 16 GB beside it that fails on an
     * ordinary machine, which is how `tvgc_huge_init` came to return 1 and every
     * huge allocation to return NULL. The frontier commits as it advances. */
    void* p = VirtualAlloc(NULL, raw, MEM_RESERVE, PAGE_READWRITE);
    if (!p) {
        huge_init_failed = 1;
        fprintf(stderr, "tvgc: cannot reserve the %zu MiB huge span: VirtualAlloc error %lu\n",
                raw >> 20, (unsigned long)GetLastError());
        return 1;
    }
#else
    int flags = MAP_PRIVATE | MAP_ANONYMOUS;
#  ifdef MAP_NORESERVE
    flags |= MAP_NORESERVE;
#  endif
    void* p = mmap(NULL, raw, PROT_READ | PROT_WRITE, flags, -1, 0);
    if (p == MAP_FAILED) {
        huge_init_failed = 1;
        fprintf(stderr, "tvgc: cannot reserve the %zu MiB huge span: mmap: %s "
                "(address space only; check ulimit -v and RLIMIT_DATA)\n",
                raw >> 20, strerror(errno));
        return 1;
    }
#endif

    huge_units = (huge_unit*)TV_CALLOC(arenas, sizeof *huge_units);
    huge_units_total = arenas;
    huge_raw = p;
    huge_raw_bytes = raw;
    tvgc_huge_base = (uint8_t*)(((uintptr_t)p + TVGC_ARENA_SIZE - 1) & TVGC_ARENA_MASK_C);
    huge_capacity = want;
    huge_frontier = 0;
    tvgc_huge_span = 0;
    huge_release_failed = 0;
    huge_full_said = 0;
    huge_lists_reset();
    return 0;
}

void tvgc_huge_destroy(void) {
    huge_init_failed = 0;
    if (!huge_raw) return;
#if defined(_WIN32)
    VirtualFree(huge_raw, 0, MEM_RELEASE);
#else
    munmap(huge_raw, huge_raw_bytes);
#endif
    huge_raw = NULL; huge_raw_bytes = 0;
    tvgc_huge_base = NULL; tvgc_huge_span = 0;
    huge_capacity = huge_frontier = 0;
    TV_FREE(huge_units);
    huge_units = NULL; huge_units_total = 0;
    huge_lists_reset();
}

static void* huge_take(size_t units) {
    if (units == 0 || units > HUGE_MAX_UNITS) return NULL;

    tv_mutex_lock(&huge_lock);
#ifdef TVGC_STAT
    { static int reg = 0; if (!reg) { reg = 1; atexit(huge_stat_dump); } }
    huge_stat_takes++;
#endif
    size_t li = huge_list_find(units);
    if (li != (size_t)HUGE_NONE) {
        uint32_t s = huge_list_head[li];
        huge_unit* u = &huge_units[s];
        uint32_t len = u->run_start;
        uint8_t released = u->released;
        uint8_t warm = u->warm;
        uint64_t idle = u->idle_since_us;
        huge_list_unlink(s);
        huge_warm_unlink(s);
        if (len > (uint32_t)units) {
            uint32_t r = s + (uint32_t)units;
            huge_units[r].released = released;
            huge_units[r].idle_since_us = idle;
            huge_list_push(r, len - (uint32_t)units);
            if (warm) huge_warm_push(r);
        }
#ifdef TVGC_STAT
        huge_stat_reuses++;
        if (released) huge_stat_cold_hits++;
        huge_stat_live_units += units;
        if (huge_stat_live_units > huge_stat_live_peak_units)
            huge_stat_live_peak_units = huge_stat_live_units;
#endif
        tv_mutex_unlock(&huge_lock);
        if (released) huge_reuse_pages(s, (uint32_t)units);
        return tvgc_huge_base + (size_t)s * TVGC_ARENA_SIZE;
    }

    uint32_t top = (uint32_t)(huge_frontier / TVGC_ARENA_SIZE);
    uint32_t grow = (uint32_t)units;
    uint8_t  top_released = 0;
    if (top > 0 && huge_units[top - 1].run_end) {
        uint32_t l = huge_units[top - 1].run_end;
        if ((size_t)(top - l + units) * TVGC_ARENA_SIZE <= huge_capacity) {
            top -= l;
            grow = (uint32_t)units - l;
            top_released = huge_units[top].released;
            huge_list_unlink(top);
            huge_warm_unlink(top);
        }
    }

    size_t bytes = (size_t)grow * TVGC_ARENA_SIZE;
    if (huge_frontier + bytes > huge_capacity) {
        if (!huge_full_said) {
            huge_full_said = 1;
            fprintf(stderr, "tvgc: the %zu MiB huge span is full: %zu units asked, "
                    "%zu left past the frontier\n", huge_capacity >> 20, units,
                    (huge_capacity - huge_frontier) / TVGC_ARENA_SIZE);
        }
        tv_mutex_unlock(&huge_lock);
        return NULL;
    }

    void* b = tvgc_huge_base + (size_t)top * TVGC_ARENA_SIZE;
#if defined(_WIN32)
    /* The span is reserved, not committed. Committing an already-committed
       range succeeds and does nothing, so a partial overlap is harmless. */
    if (!VirtualAlloc(b, units * TVGC_ARENA_SIZE, MEM_COMMIT, PAGE_READWRITE)) {
        tv_mutex_unlock(&huge_lock);
        return NULL;
    }
#endif
    huge_frontier += bytes;
    tvgc_huge_span = huge_frontier;
#ifdef TVGC_STAT
    huge_stat_live_units += units;
    if (huge_stat_live_units > huge_stat_live_peak_units)
        huge_stat_live_peak_units = huge_stat_live_units;
#endif
    tv_mutex_unlock(&huge_lock);
    if (top_released) huge_reuse_pages(top, (uint32_t)units - grow);
    return b;
}

static void huge_give(void* b, size_t units) {
    if (!b || units == 0) return;
    tv_mutex_lock(&huge_lock);
#ifdef TVGC_STAT
    huge_stat_gives++; huge_stat_live_units -= units;
#endif
    uint32_t s = (uint32_t)(((uint8_t*)b - tvgc_huge_base) / TVGC_ARENA_SIZE);
    uint32_t len = (uint32_t)units;
    uint8_t released = 0;

    if (s > 0 && huge_units[s - 1].run_end) {
        uint32_t l = huge_units[s - 1].run_end;
        uint32_t ls = s - l;
        released |= huge_units[ls].released;
        huge_list_unlink(ls);
        huge_warm_unlink(ls);
        s = ls;
        len += l;
    }
    uint32_t e = s + len;
    if (e < huge_units_total && (size_t)e * TVGC_ARENA_SIZE < huge_frontier
            && huge_units[e].run_start) {
        uint32_t r = huge_units[e].run_start;
        released |= huge_units[e].released;
        huge_list_unlink(e);
        huge_warm_unlink(e);
        len += r;
    }

    huge_units[s].released = released;
    huge_units[s].idle_since_us = huge_now_us();
    huge_list_push(s, len);
    huge_warm_push(s);
    tv_mutex_unlock(&huge_lock);
}

void tvgc_huge_purge(void) {
    if (atomic_load_explicit(&huge_warm_runs, memory_order_relaxed) == 0) return;
    tv_mutex_lock(&huge_lock);
    uint64_t now = huge_now_us();
    uint32_t s = huge_warm_head;
    while (s != HUGE_NONE) {
        uint32_t nxt = huge_units[s].wnext;
        huge_unit* u = &huge_units[s];
        if (now - u->idle_since_us >= TVGC_HUGE_IDLE_US) {
            uint32_t len = u->run_start;
            huge_release_pages(s, len);
            huge_warm_unlink(s);
            u->released = 1;
#ifdef TVGC_STAT
            huge_stat_purges++;
#endif
            if ((size_t)(s + len) * TVGC_ARENA_SIZE == huge_frontier) {
                huge_list_unlink(s);
                huge_shrink_from(s);
#ifdef TVGC_STAT
                huge_stat_shrinks++;
#endif
            }
        }
        s = nxt;
    }
    tv_mutex_unlock(&huge_lock);
}

static uint32_t huge_hash(const void* p) {
    uintptr_t v = (uintptr_t)p >> TVGC_ARENA_SHIFT;
    v *= 0x9E3779B97F4A7C15ull;
    return (uint32_t)(v >> 32);
}

static void huge_grow(tvgc_huge_table* t) {
    uint32_t old_cap = t->slots ? t->mask + 1 : 0;
    uint32_t cap = old_cap ? old_cap * 2 : 16;
    tvgc_huge_ent* slots = (tvgc_huge_ent*)TV_CALLOC(cap, sizeof *slots);

    tvgc_huge_ent* old = t->slots;
    t->slots = slots;
    t->mask = cap - 1;
    t->count = 0;
    t->tombs = 0;

    for (uint32_t i = 0; i < old_cap; i++) {
        if (!old[i].addr || old[i].addr == TVGC_HUGE_TOMB) continue;
        uint32_t j = huge_hash(old[i].addr) & t->mask;
        while (slots[j].addr) j = (j + 1) & t->mask;
        slots[j] = old[i];
        t->count++;
    }
    TV_FREE(old);
}

tvgc_huge_ent* tvgc_huge_find(tvgc_huge_table* t, const void* p) {
    if (!t->slots || !tvgc_in_huge(p)) return NULL;

    uint32_t j = huge_hash(p) & t->mask;
    for (uint32_t probes = 0; probes <= t->mask; probes++) {
        void* a = t->slots[j].addr;
        if (!a) return NULL;
        if (a == p) return &t->slots[j];
        j = (j + 1) & t->mask;
    }
    return NULL;
}

void* tvgc_huge_alloc(tvgc_huge_table* t, void* owner, size_t bytes, int type) {
    if (bytes > (size_t)HUGE_MAX_UNITS * TVGC_ARENA_SIZE) {
        static int said = 0;
        if (!said) {
            said = 1;
            fprintf(stderr, "tvgc: huge allocation of %zu bytes exceeds the "
                    "%zu MB single-object cap (HUGE_MAX_UNITS)\n",
                    bytes, ((size_t)HUGE_MAX_UNITS * TVGC_ARENA_SIZE) >> 20);
        }
        return NULL;
    }
    size_t units = (bytes + TVGC_ARENA_SIZE - 1) / TVGC_ARENA_SIZE;
    if (units == 0) units = 1;

    if (!tvgc_huge_base) {
        tv_mutex_lock(&huge_lock);
        int init_rc = tvgc_huge_init(0);
        tv_mutex_unlock(&huge_lock);
        if (init_rc != 0) return NULL;
    }

    if (!t->slots || (t->count + t->tombs) * 2 >= (t->mask + 1))
        huge_grow(t);

    void* b = huge_take(units);
    if (!b) return NULL;

    uint32_t j = huge_hash(b) & t->mask;
    while (t->slots[j].addr && t->slots[j].addr != TVGC_HUGE_TOMB) {
        if (t->slots[j].addr == b) break;
        j = (j + 1) & t->mask;
    }
    if (t->slots[j].addr == TVGC_HUGE_TOMB) t->tombs--;
    if (!t->slots[j].addr || t->slots[j].addr == TVGC_HUGE_TOMB) t->count++;

    t->slots[j].addr  = b;
    t->slots[j].cells = (uint32_t)(units * TVGC_ARENA_SIZE / TVGC_CELL_BYTES);
    t->slots[j].used_cells = (uint32_t)((bytes + TVGC_CELL_BYTES - 1) / TVGC_CELL_BYTES);
    t->slots[j].mark  = 0;
    t->slots[j].type  = (uint8_t)(type & 0xF);
    t->slots[j].owner = owner;
    t->slots[j].born_cycle = TVGC_HUGE_BORN_OLD;
    return b;
}

static void huge_erase(tvgc_huge_table* t, tvgc_huge_ent* e) {
    size_t units = (size_t)e->cells * TVGC_CELL_BYTES / TVGC_ARENA_SIZE;
    huge_give(e->addr, units);
    memset(e, 0, sizeof *e);
    e->addr = TVGC_HUGE_TOMB;
    t->count--;
    t->tombs++;
}

size_t tvgc_huge_sweep(tvgc_huge_table* t, void* owner, int major, uint64_t cycle_seq,
                       size_t* live_used_out) {
    if (live_used_out) *live_used_out = 0;
    if (!t->slots) return 0;
    size_t freed = 0;

    for (uint32_t i = 0; i <= t->mask; i++) {
        tvgc_huge_ent* e = &t->slots[i];
        if (!e->addr || e->addr == TVGC_HUGE_TOMB) continue;
        if (e->owner != owner) continue;

        if (!e->mark) {
            freed += e->used_cells;
            huge_erase(t, e);
            continue;
        }
        if (live_used_out && e->born_cycle != cycle_seq)
            *live_used_out += e->used_cells;
        if (major || e->born_cycle == cycle_seq) e->mark = 0;
    }
    return freed;
}

void tvgc_huge_free_block(const tvgc_huge_ent* e) {
    if (!e || !e->addr || e->addr == TVGC_HUGE_TOMB) return;
    huge_give(e->addr, (size_t)e->cells * TVGC_CELL_BYTES / TVGC_ARENA_SIZE);
}

int tvgc_huge_extract(tvgc_huge_table* t, void* owner,
                      tvgc_huge_ent** out, uint32_t* out_count) {
    *out = NULL;
    *out_count = 0;
    if (!t->slots) return 1;

    uint32_t n = 0;
    for (uint32_t i = 0; i <= t->mask; i++)
        if (t->slots[i].addr && t->slots[i].addr != TVGC_HUGE_TOMB &&
            t->slots[i].owner == owner) n++;
    if (n == 0) return 1;

    tvgc_huge_ent* v = (tvgc_huge_ent*)TV_MALLOC(n * sizeof *v);
    if (!v) return 0;

    uint32_t k = 0;
    for (uint32_t i = 0; i <= t->mask; i++) {
        tvgc_huge_ent* e = &t->slots[i];
        if (!e->addr || e->addr == TVGC_HUGE_TOMB || e->owner != owner) continue;
        v[k++] = *e;
        memset(e, 0, sizeof *e);
        e->addr = TVGC_HUGE_TOMB;
        t->count--;
        t->tombs++;
    }
    *out = v;
    *out_count = k;
    return 1;
}

#ifdef TVGC_VERIFY
extern uint32_t tvgc_final_fail_pushes;
#endif

int tvgc_huge_reserve(tvgc_huge_table* t, uint32_t extra) {
    uint64_t need = (uint64_t)t->count + t->tombs + extra;
    if (need > UINT32_MAX / 2) return 0;
    while (!t->slots || need * 2 >= (t->mask + 1)) {
#ifdef TVGC_VERIFY
        if (tvgc_final_fail_pushes) { tvgc_final_fail_pushes--; return 0; }
#endif
        huge_grow(t);
    }
    return 1;
}

int tvgc_huge_insert(tvgc_huge_table* t, void* owner, const tvgc_huge_ent* src) {
    if (!t->slots || (t->count + t->tombs) * 2 >= (t->mask + 1))
        huge_grow(t);

    uint32_t j = huge_hash(src->addr) & t->mask;
    while (t->slots[j].addr && t->slots[j].addr != TVGC_HUGE_TOMB) {
        if (t->slots[j].addr == src->addr) break;
        j = (j + 1) & t->mask;
    }
    if (t->slots[j].addr == TVGC_HUGE_TOMB) t->tombs--;
    if (!t->slots[j].addr || t->slots[j].addr == TVGC_HUGE_TOMB) t->count++;

    t->slots[j] = *src;
    t->slots[j].owner = owner;
    t->slots[j].born_cycle = TVGC_HUGE_BORN_OLD;
    return 1;
}

void tvgc_huge_release_all(tvgc_huge_table* t, void* owner) {
    if (!t->slots) return;
    for (uint32_t i = 0; i <= t->mask; i++) {
        tvgc_huge_ent* e = &t->slots[i];
        if (!e->addr || e->addr == TVGC_HUGE_TOMB) continue;
        if (e->owner != owner) continue;
        huge_erase(t, e);
    }
}

size_t tvgc_huge_live_cells(tvgc_huge_table* t, void* owner) {
    if (!t->slots) return 0;
    size_t cells = 0;
    for (uint32_t i = 0; i <= t->mask; i++) {
        tvgc_huge_ent* e = &t->slots[i];
        if (!e->addr || e->addr == TVGC_HUGE_TOMB) continue;
        if (e->owner == owner) cells += e->used_cells;
    }
    return cells;
}

void tvgc_huge_table_free(tvgc_huge_table* t) {
    TV_FREE(t->slots);
    memset(t, 0, sizeof *t);
}
