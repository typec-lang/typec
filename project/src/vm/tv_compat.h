
#ifndef TV_COMPAT_H
#define TV_COMPAT_H

/* Compiler extensions the VM uses, with an arm for compilers that lack them.
 * The GCC/Clang arm is deliberately empty: the tree keeps calling the builtins
 * directly, so the object code on macOS and Linux is unchanged. */

/* __has_feature is Clang-only. The guarded form
 *     #if defined(__has_feature)
 *     #  if __has_feature(x)
 * is portable, and every site already written that way is left alone.
 *
 * The inline form
 *     #if defined(__has_feature) && __has_feature(x)
 * is not: the call is expanded even when the guard is false, so a compiler
 * without it sees `0 (0)` and stops. Those sites use TV_HAS_FEATURE instead.
 *
 * __has_feature itself is deliberately NOT defined here. tvgc_asan.h and
 * tv_export.c test it with #elif against __SANITIZE_ADDRESS__, so defining it
 * would make them take the first branch and silently stop detecting ASan on
 * GCC. */
#if defined(__has_feature)
#  define TV_HAS_FEATURE(x) __has_feature(x)
#else
#  define TV_HAS_FEATURE(x) 0
#endif

#if defined(_MSC_VER) && !defined(__clang__)

#include <intrin.h>
#include <stdint.h>

/* Two options place code in __attribute__((constructor)) / ((destructor))
 * functions. Those run; the attribute below does not survive. Refuse rather
 * than build something that silently skips its init. */
#if defined(TV_INTERN_STATS) || defined(TV_AWAIT_TRACE)
#error "TV_INTERN_STATS and TV_AWAIT_TRACE rely on __attribute__((constructor))/((destructor)), which MSVC does not have. Port those two hooks before enabling either on Windows."
#endif

/* cold / noinline / visibility are hints; dropping them costs codegen quality,
 * not correctness. The constructor and destructor uses are refused above. */
#define __attribute__(x)

#define __builtin_expect(expr, expected) (expr)
#define __builtin_unreachable()          __assume(0)
#define __builtin_prefetch(addr, ...) \
    _mm_prefetch((const char*)(addr), _MM_HINT_T0)

static inline int __builtin_ctz(unsigned x) {
    unsigned long i;
    return _BitScanForward(&i, (unsigned long)x) ? (int)i : 32;
}

static inline int __builtin_ctzll(unsigned long long x) {
    unsigned long i;
    return _BitScanForward64(&i, x) ? (int)i : 64;
}

static inline int __builtin_clzll(unsigned long long x) {
    unsigned long i;
    return _BitScanReverse64(&i, x) ? (int)(63 - i) : 64;
}

#if defined(_M_X64) || defined(_M_IX86)
static inline int __builtin_popcount(unsigned x) {
    return (int)__popcnt(x);
}
static inline int __builtin_popcountll(unsigned long long x) {
    return (int)__popcnt64(x);
}
#else
/* No POPCNT instruction guaranteed off x86: count in software. */
static inline int __builtin_popcount(unsigned x) {
    x = x - ((x >> 1) & 0x55555555u);
    x = (x & 0x33333333u) + ((x >> 2) & 0x33333333u);
    x = (x + (x >> 4)) & 0x0F0F0F0Fu;
    return (int)((x * 0x01010101u) >> 24);
}
static inline int __builtin_popcountll(unsigned long long x) {
    return __builtin_popcount((unsigned)x) + __builtin_popcount((unsigned)(x >> 32));
}
#endif

#endif /* _MSC_VER && !__clang__ */

/* High 64 bits of a 64x64 product — the multiply-shift the work-stealing victim
 * pick uses to map a random word into a range without a division. The tree
 * spelled it `(__uint128_t)a * b >> 64`, which MSVC has no type for; __umulh is
 * the same instruction. */
#if defined(_MSC_VER) && !defined(__clang__)
#include <stdint.h>
static inline uint64_t tv_mulhi64(uint64_t a, uint64_t b) {
    return __umulh(a, b);
}
#else
#include <stdint.h>
static inline uint64_t tv_mulhi64(uint64_t a, uint64_t b) {
    return (uint64_t)(((__uint128_t)a * (__uint128_t)b) >> 64);
}
#endif

#endif /* TV_COMPAT_H */
