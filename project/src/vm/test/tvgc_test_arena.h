
#ifndef TVGC_TEST_ARENA_H
#define TVGC_TEST_ARENA_H

/* Arena-aligned scratch memory for the GC tests.
 *
 * These tests link no VM library, so they get neither mimalloc nor tv_malloc.h,
 * and they were calling posix_memalign directly and releasing with plain free.
 * Windows has no posix_memalign, and no aligned allocator whose result plain
 * free accepts: _aligned_malloc memory must go back through _aligned_free.
 *
 * So allocation and release are a pair here rather than an alloc plus free.
 * That is the rule the VM already follows through TV_ALIGNED_ALLOC/TV_FREE
 * under mimalloc; these tests are the one place it was not expressible. */

#include <stdlib.h>

#if defined(_WIN32)
#include <malloc.h>

static inline void* tvgc_test_arena_alloc(size_t align, size_t n) {
    return _aligned_malloc(n, align);
}
static inline void tvgc_test_arena_free(void* p) {
    _aligned_free(p);
}

#else

static inline void* tvgc_test_arena_alloc(size_t align, size_t n) {
    void* p = NULL;
    if (align < sizeof(void*)) align = sizeof(void*);
    if (posix_memalign(&p, align, n) != 0) return NULL;
    return p;
}
static inline void tvgc_test_arena_free(void* p) {
    free(p);
}

#endif

#endif /* TVGC_TEST_ARENA_H */
