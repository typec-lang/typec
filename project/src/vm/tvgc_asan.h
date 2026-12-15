#ifndef TVGC_ASAN_H
#define TVGC_ASAN_H

#include <stddef.h>
#include <stdint.h>

#if defined(__has_feature)
#  if __has_feature(address_sanitizer)
#    define TVGC_ASAN 1
#  endif
#elif defined(__SANITIZE_ADDRESS__)
#  define TVGC_ASAN 1
#endif

#ifdef TVGC_ASAN
#  include <sanitizer/asan_interface.h>
#  include <stdatomic.h>
#  include <stdlib.h>
#  include <string.h>
#  define TVGC_POISON(p, n)   ASAN_POISON_MEMORY_REGION((p), (n))
#  define TVGC_UNPOISON(p, n) ASAN_UNPOISON_MEMORY_REGION((p), (n))

static inline void tvgc_asan_fill(void* p, size_t n) {
    static _Atomic int cached = -1;
    int on = atomic_load_explicit(&cached, memory_order_relaxed);
    if (on < 0) {
        const char* e = getenv("TVGC_ASAN_NOFILL");
        on = !(e && e[0] == '1');
        atomic_store_explicit(&cached, on, memory_order_relaxed);
    }
    if (on) memset(p, 0xA5, n);
}
#  define TVGC_ASAN_FILL(p, n) tvgc_asan_fill((p), (n))
#else
#  define TVGC_POISON(p, n)    ((void)0)
#  define TVGC_UNPOISON(p, n)  ((void)0)
#  define TVGC_ASAN_FILL(p, n) ((void)0)
#endif

#endif
