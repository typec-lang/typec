#ifndef TV_ATOMIC128_H
#define TV_ATOMIC128_H

#include <stdint.h>
#include <stdbool.h>
#include "tv_compat.h"

/* A 16-byte value and its atomic storage.
 *
 * The POSIX arm is `unsigned __int128` under C11 atomics, which is what every
 * green platform compiles today. The Windows arm is a low/high pair driven by
 * _InterlockedCompareExchange128, because MSVC has no 128-bit integer type.
 *
 * The load is the one operation with no MSVC intrinsic. It uses an aligned SSE
 * load rather than a compare-exchange against itself: a CAS-read is a
 * read-modify-write that writes, and process slabs here are recycled, so a
 * racing stale read would turn into a write into a reused slab. Windows on
 * ARM64 has no such instruction and must take the CAS-read fallback.
 */

#if defined(_MSC_VER) && !defined(__clang__)

#include <intrin.h>
#if defined(_M_X64)
#include <emmintrin.h>
#endif

typedef __declspec(align(16)) struct tv_u128 { uint64_t lo, hi; } tv_u128;
typedef volatile tv_u128 tv_atomic128_t;

static inline uint64_t tv_u128_lo(tv_u128 v) { return v.lo; }
static inline uint64_t tv_u128_hi(tv_u128 v) { return v.hi; }

static inline tv_u128 tv_u128_make(uint64_t lo, uint64_t hi) {
    tv_u128 v; v.lo = lo; v.hi = hi; return v;
}

static inline bool tv_u128_eq(tv_u128 a, tv_u128 b) {
    return a.lo == b.lo && a.hi == b.hi;
}

static inline bool tv_a128_cas(tv_atomic128_t* p, tv_u128* expected,
                               tv_u128 desired) {
    /* ComparandResult is overwritten with the destination's value, which is
       exactly C11's "expected is updated on failure". */
    return _InterlockedCompareExchange128((__int64 volatile*)p,
                                          (__int64)desired.hi,
                                          (__int64)desired.lo,
                                          (__int64*)expected) != 0;
}

static inline bool tv_a128_cas_weak(tv_atomic128_t* p, tv_u128* expected,
                                    tv_u128 desired) {
    return tv_a128_cas(p, expected, desired);
}

#if defined(_M_X64)
static inline tv_u128 tv_a128_load_relaxed(tv_atomic128_t* p) {
    __m128i r = _mm_load_si128((const __m128i*)p);
    tv_u128 v;
    _mm_store_si128((__m128i*)&v, r);
    return v;
}
#else
static inline tv_u128 tv_a128_load_relaxed(tv_atomic128_t* p) {
    tv_u128 v = { 0, 0 };
    (void)_InterlockedCompareExchange128((__int64 volatile*)p, 0, 0,
                                         (__int64*)&v);
    return v;
}
#endif

static inline tv_u128 tv_a128_load(tv_atomic128_t* p) {
    tv_u128 v = tv_a128_load_relaxed(p);
    _ReadWriteBarrier();
    return v;
}

static inline void tv_a128_store(tv_atomic128_t* p, tv_u128 val) {
    tv_u128 expected = tv_a128_load_relaxed(p);
    while (!tv_a128_cas(p, &expected, val)) { }
}

#elif defined(__x86_64__) && (defined(__GNUC__) || defined(__clang__)) \
      && defined(__AVX__) && !defined(__SANITIZE_THREAD__) \
      && !TV_HAS_FEATURE(thread_sanitizer)

/* x86-64 with AVX, GCC or Clang: the operations inline. GCC routes every
 * 16-byte C11 atomic through libatomic as an out-of-line call — on the HTTP
 * bench that call was 5.6% of the server's time, the largest user-space
 * symbol. The compare-exchange is `lock cmpxchg16b`; the load and store are
 * aligned 16-byte vector moves, which are single-copy atomic on AVX parts and
 * are what libatomic itself selects on this hardware. Under ThreadSanitizer
 * the C11 arm below stays, so the checker keeps seeing the accesses. */

#include <immintrin.h>
#include <string.h>

typedef unsigned __int128 tv_u128;
typedef struct tv_atomic128 { _Alignas(16) volatile tv_u128 v; } tv_atomic128_t;

static inline uint64_t tv_u128_lo(tv_u128 v) { return (uint64_t)v; }
static inline uint64_t tv_u128_hi(tv_u128 v) { return (uint64_t)(v >> 64); }

static inline tv_u128 tv_u128_make(uint64_t lo, uint64_t hi) {
    return (tv_u128)lo | ((tv_u128)hi << 64);
}

static inline bool tv_u128_eq(tv_u128 a, tv_u128 b) { return a == b; }

static inline bool tv_a128_cas(tv_atomic128_t* p, tv_u128* expected,
                               tv_u128 desired) {
    uint64_t elo = (uint64_t)*expected, ehi = (uint64_t)(*expected >> 64);
    uint64_t dlo = (uint64_t)desired,   dhi = (uint64_t)(desired >> 64);
    bool ok;
    __asm__ __volatile__("lock cmpxchg16b %1"
                         : "=@ccz"(ok), "+m"(p->v), "+a"(elo), "+d"(ehi)
                         : "b"(dlo), "c"(dhi)
                         : "memory");
    if (!ok) *expected = (tv_u128)elo | ((tv_u128)ehi << 64);
    return ok;
}

static inline bool tv_a128_cas_weak(tv_atomic128_t* p, tv_u128* expected,
                                    tv_u128 desired) {
    return tv_a128_cas(p, expected, desired);
}

static inline tv_u128 tv_a128_load_relaxed(tv_atomic128_t* p) {
    __m128i r;
    __asm__ __volatile__("vmovdqa %1, %0" : "=x"(r) : "m"(p->v) : "memory");
    tv_u128 v;
    memcpy(&v, &r, sizeof v);
    return v;
}

static inline tv_u128 tv_a128_load(tv_atomic128_t* p) {
    /* On x86 a seq_cst load is the plain load plus a compiler barrier. */
    return tv_a128_load_relaxed(p);
}

static inline void tv_a128_store(tv_atomic128_t* p, tv_u128 val) {
    __m128i r;
    memcpy(&r, &val, sizeof r);
    __asm__ __volatile__("vmovdqa %1, %0" : "=m"(p->v) : "x"(r) : "memory");
    __asm__ __volatile__("mfence" ::: "memory");
}

#else

#include <stdatomic.h>

typedef unsigned __int128 tv_u128;
typedef _Atomic tv_u128   tv_atomic128_t;

static inline uint64_t tv_u128_lo(tv_u128 v) { return (uint64_t)v; }
static inline uint64_t tv_u128_hi(tv_u128 v) { return (uint64_t)(v >> 64); }

static inline tv_u128 tv_u128_make(uint64_t lo, uint64_t hi) {
    return (tv_u128)lo | ((tv_u128)hi << 64);
}

static inline bool tv_u128_eq(tv_u128 a, tv_u128 b) { return a == b; }

static inline bool tv_a128_cas(tv_atomic128_t* p, tv_u128* expected,
                               tv_u128 desired) {
    return atomic_compare_exchange_strong_explicit(
        p, expected, desired, memory_order_seq_cst, memory_order_relaxed);
}

static inline bool tv_a128_cas_weak(tv_atomic128_t* p, tv_u128* expected,
                                    tv_u128 desired) {
    return atomic_compare_exchange_weak_explicit(
        p, expected, desired, memory_order_seq_cst, memory_order_relaxed);
}

static inline tv_u128 tv_a128_load(tv_atomic128_t* p) {
    return atomic_load_explicit(p, memory_order_seq_cst);
}

static inline tv_u128 tv_a128_load_relaxed(tv_atomic128_t* p) {
    return atomic_load_explicit(p, memory_order_relaxed);
}

static inline void tv_a128_store(tv_atomic128_t* p, tv_u128 val) {
    atomic_store_explicit(p, val, memory_order_seq_cst);
}

#endif

_Static_assert(sizeof(tv_u128) == 16, "tv_u128 must be 16 bytes");
_Static_assert(_Alignof(tv_u128) >= 16,
               "cmpxchg16b and casp fault on an under-aligned operand");

#endif