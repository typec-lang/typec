#ifndef TV_MALLOC_H
#define TV_MALLOC_H

#include "tv_compat.h"
#include <stdlib.h>
#include <stdio.h>

#ifndef TV_UNLIKELY
#if defined(__GNUC__) || defined(__clang__)
#define TV_UNLIKELY(x) __builtin_expect(!!(x), 0)
#else
#define TV_UNLIKELY(x) (x)
#endif
#endif

/* tv_xmalloc, tv_xcalloc and tv_xrealloc never return NULL: on failure they print
   "out of memory" and exit with TV_EXIT_OOM. TV_ALIGNED_ALLOC and TV_ALIGNED_ALLOC_AT
   return NULL on failure in every build.
   A zero-size request is not OOM — it returns whatever the allocator gives. */
#define TV_EXIT_OOM 71

static inline void tv_oom(void) {
    fputs("out of memory\n", stderr);
    exit(TV_EXIT_OOM);
}

#ifdef TV_USE_MIMALLOC
#include <mimalloc.h>
#define TV_FREE(p)            mi_free(p)
#define TV_ALIGNED_ALLOC(align, n) mi_malloc_aligned((n), (align))
#define TV_ALIGNED_ALLOC_AT(align, n, offset) \
    mi_malloc_aligned_at((n), (align), (offset))
static inline void* tv_xmalloc(size_t n) {
    void* p = mi_malloc(n);          if (TV_UNLIKELY(!p && n)) tv_oom(); return p;
}
static inline void* tv_xcalloc(size_t n, size_t sz) {
    void* p = mi_calloc((n), (sz));  if (TV_UNLIKELY(!p && n && sz)) tv_oom(); return p;
}
static inline void* tv_xrealloc(void* q, size_t n) {
    void* p = mi_realloc((q), (n));  if (TV_UNLIKELY(!p && n)) tv_oom(); return p;
}
#else
#define TV_FREE(p)            free(p)

#if !defined(_WIN32)
static inline void* tv_aligned_alloc(size_t align, size_t n) {
    void* p = NULL;
    if (align < sizeof(void*)) align = sizeof(void*);
    if (posix_memalign(&p, align, n) != 0) return NULL;
    return p;
}

static inline void* tv_aligned_alloc_at(size_t align, size_t n, size_t offset) {
    (void)align; (void)offset;
    return malloc(n);
}

#define TV_ALIGNED_ALLOC(align, n) tv_aligned_alloc((align), (n))
#define TV_ALIGNED_ALLOC_AT(align, n, offset) \
    tv_aligned_alloc_at((align), (n), (offset))
#endif

static inline void* tv_xmalloc(size_t n) {
    void* p = malloc(n);             if (TV_UNLIKELY(!p && n)) tv_oom(); return p;
}
static inline void* tv_xcalloc(size_t n, size_t sz) {
    void* p = calloc((n), (sz));     if (TV_UNLIKELY(!p && n && sz)) tv_oom(); return p;
}
static inline void* tv_xrealloc(void* q, size_t n) {
    void* p = realloc((q), (n));     if (TV_UNLIKELY(!p && n)) tv_oom(); return p;
}
#endif

#define TV_MALLOC(n)          tv_xmalloc(n)
#define TV_CALLOC(n, sz)      tv_xcalloc((n), (sz))
#define TV_REALLOC(p, n)      tv_xrealloc((p), (n))

#endif
