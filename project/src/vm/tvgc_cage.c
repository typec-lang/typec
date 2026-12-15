#include "tvgc_cage.h"
#include "tvgc_arena.h"

#include "tv_thread.h"
#include "tv_sysinfo.h"
#include <stdatomic.h>
#include <stdlib.h>
#include <string.h>
#include <stdio.h>
#include <errno.h>

#if defined(_WIN32)
#  include <windows.h>
#else
#  include <sys/mman.h>
#  include <unistd.h>
#endif

_Atomic(uint8_t*) tvgc_cage_base = NULL;
_Atomic size_t    tvgc_cage_span = 0;

static void*   cage_raw;
static size_t  cage_raw_bytes;
static size_t  cage_capacity;
static size_t  cage_frontier;

#define CAGE_LINK_OFS 8
_Static_assert(CAGE_LINK_OFS == offsetof(tvgc_arena, owner),
               "the freelist link is the owner slot -- the pun the atomics cover");
#define CAGE_LINK_SLOT(a) ((_Atomic(void*)*)((uint8_t*)(a) + CAGE_LINK_OFS))
#define CAGE_LINK_LOAD(a) \
    atomic_load_explicit(CAGE_LINK_SLOT(a), memory_order_relaxed)
#define CAGE_LINK_STORE(a, v) \
    atomic_store_explicit(CAGE_LINK_SLOT(a), (v), memory_order_relaxed)
static void*   cage_freelist;
static size_t  cage_free_count;
static size_t  cage_page;

static tv_mutex_t cage_lock = TV_MUTEX_INIT;


static size_t  stat_placed, stat_recycled, stat_in_use;
static size_t  stat_advised, stat_advise_failed;
static int     cage_init_failed;
static int     cage_full_said;

int tvgc_cage_init(size_t arenas) {
    if (tvgc_cage_base) return 0;
    if (cage_init_failed) return 1;
    if (arenas == 0) arenas = TVGC_CAGE_ARENAS;

    size_t want = arenas * TVGC_ARENA_SIZE;
    size_t raw  = want + TVGC_ARENA_SIZE;

#if defined(_WIN32)
    /* Reserve only, for the same reason as the huge span: Windows charges the
       whole commit up front, and 16 GB of cage plus 64 GB of huge exceeds what
       an ordinary machine can back. Each arena commits as it is handed out. */
    void* p = VirtualAlloc(NULL, raw, MEM_RESERVE, PAGE_READWRITE);
    if (!p) {
        cage_init_failed = 1;
        fprintf(stderr, "tvgc: cannot reserve the %zu MiB arena cage: VirtualAlloc error %lu\n",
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
        cage_init_failed = 1;
        fprintf(stderr, "tvgc: cannot reserve the %zu MiB arena cage: mmap: %s "
                "(address space only; check ulimit -v and RLIMIT_DATA)\n",
                raw >> 20, strerror(errno));
        return 1;
    }
#endif

    cage_raw = p;
    cage_raw_bytes = raw;

    uintptr_t aligned = ((uintptr_t)p + TVGC_ARENA_SIZE - 1) & TVGC_ARENA_MASK_C;
    tvgc_cage_base = (uint8_t*)aligned;
    cage_capacity = want;
    cage_frontier = 0;
    tvgc_cage_span = 0;
    cage_freelist = NULL;
    cage_free_count = 0;
    cage_page = (size_t)tv_page_size();
    if (cage_page == 0) cage_page = 4096;
    if (cage_page >= TVGC_ARENA_SIZE) cage_page = 0;
    stat_placed = stat_recycled = stat_in_use = 0;
    stat_advised = stat_advise_failed = 0;
    cage_full_said = 0;
    return 0;
}

void tvgc_cage_destroy(void) {
    cage_init_failed = 0;
    if (!cage_raw) return;
#if defined(_WIN32)
    VirtualFree(cage_raw, 0, MEM_RELEASE);
#else
    munmap(cage_raw, cage_raw_bytes);
#endif
    cage_raw = NULL;
    cage_raw_bytes = 0;
    tvgc_cage_base = NULL;
    tvgc_cage_span = 0;
    cage_capacity = cage_frontier = 0;
    cage_freelist = NULL;
    cage_free_count = 0;
}

void* tvgc_cage_take(void) {
    tv_mutex_lock(&cage_lock);
    if (!tvgc_cage_base && tvgc_cage_init(0) != 0) {
        tv_mutex_unlock(&cage_lock);
        return NULL;
    }

    if (cage_freelist) {
        void* a = cage_freelist;
        cage_freelist = CAGE_LINK_LOAD(a);
        cage_free_count--;
        stat_recycled++;
        stat_in_use++;
        tv_mutex_unlock(&cage_lock);
        return a;
    }

    if (cage_frontier + TVGC_ARENA_SIZE > cage_capacity) {
        if (!cage_full_said) {
            cage_full_said = 1;
            fprintf(stderr, "tvgc: the %zu MiB arena cage is full (%zu arenas handed out)\n",
                    cage_capacity >> 20, cage_capacity / TVGC_ARENA_SIZE);
        }
        tv_mutex_unlock(&cage_lock);
        return NULL;
    }

    void* a = tvgc_cage_base + cage_frontier;
#if defined(_WIN32)
    if (!VirtualAlloc(a, TVGC_ARENA_SIZE, MEM_COMMIT, PAGE_READWRITE)) {
        tv_mutex_unlock(&cage_lock);
        return NULL;
    }
#endif
    cage_frontier += TVGC_ARENA_SIZE;

    tvgc_cage_span = cage_frontier;

    stat_placed++;
    stat_in_use++;
    tv_mutex_unlock(&cage_lock);
    return a;
}

void tvgc_cage_give(void* arena) {
    if (!arena) return;
    tv_mutex_lock(&cage_lock);
    atomic_store_explicit(&((tvgc_arena*)arena)->magic, 0,
                          memory_order_relaxed);

#if !defined(_WIN32) && defined(MADV_FREE)
    if (cage_page && cage_free_count >= TVGC_CAGE_POOL_MAX) {
        if (madvise((uint8_t*)arena + cage_page, TVGC_ARENA_SIZE - cage_page,
                    MADV_FREE) == 0) {
            stat_advised++;
        } else if (stat_advise_failed++ == 0) {
            fprintf(stderr, "tvgc: madvise(MADV_FREE) on a pooled arena failed: %s\n",
                    strerror(errno));
        }
    }
#endif

    CAGE_LINK_STORE(arena, cage_freelist);
    cage_freelist = arena;
    cage_free_count++;
    if (stat_in_use) stat_in_use--;
    tv_mutex_unlock(&cage_lock);
}

void tvgc_cage_stats(size_t* placed, size_t* recycled, size_t* in_use) {
    if (placed)   *placed = stat_placed;
    if (recycled) *recycled = stat_recycled;
    if (in_use)   *in_use = stat_in_use;
}

void tvgc_cage_advise_stats(size_t* advised, size_t* failed) {
    if (advised) *advised = stat_advised;
    if (failed)  *failed = stat_advise_failed;
}
