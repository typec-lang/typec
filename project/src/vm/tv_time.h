
#ifndef TV_TIME_H
#define TV_TIME_H

/* Timestamps, in nanoseconds, as plain integers.
 *
 * Every caller in this tree wanted one of two things: a monotonic reading to
 * subtract from another, or the wall clock. Both were spelled
 * clock_gettime(...) plus the tv_sec/tv_nsec recombination at the call site,
 * which MSVC has no clock_gettime for at all. Returning the integer directly
 * removes the recombination as well as the portability problem.
 *
 * tv_now_ns is monotonic: it never goes backwards and is unaffected by the
 * clock being set, which is what an elapsed measurement needs. tv_walltime_ns
 * is the real calendar clock and is the one that can jump. */

#include <stdint.h>

#if defined(_WIN32)

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>

static inline uint64_t tv_now_ns(void) {
    /* QueryPerformanceCounter is the monotonic source on Windows;
       GetTickCount64 is monotonic too but only millisecond-resolution. */
    LARGE_INTEGER freq;
    QueryPerformanceFrequency(&freq);

    LARGE_INTEGER now;
    QueryPerformanceCounter(&now);

    /* Split rather than (now * 1e9) / freq: the counter reaches ~10^15 on a
       10 MHz timer, and multiplying that by 10^9 overflows 64 bits within
       seconds of boot. Whole seconds first, then the remainder. */
    uint64_t q = (uint64_t)now.QuadPart / (uint64_t)freq.QuadPart;
    uint64_t r = (uint64_t)now.QuadPart % (uint64_t)freq.QuadPart;
    return q * 1000000000ull + (r * 1000000000ull) / (uint64_t)freq.QuadPart;
}

static inline uint64_t tv_walltime_ns(void) {
    /* FILETIME counts 100ns ticks from 1601-01-01; the offset converts to the
       Unix epoch that every caller here expects. */
    FILETIME ft;
    GetSystemTimeAsFileTime(&ft);
    uint64_t t = ((uint64_t)ft.dwHighDateTime << 32) | ft.dwLowDateTime;
    const uint64_t EPOCH_DIFF_100NS = 116444736000000000ull;
    return (t - EPOCH_DIFF_100NS) * 100ull;
}

#else

#include <time.h>

static inline uint64_t tv_now_ns(void) {
#if defined(__APPLE__)
    /* The call tv_sched_instrument.h already made, so its reading is unchanged.
       Callers that were on CLOCK_MONOTONIC do change clock here. */
    return clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
#else
    struct timespec ts;
#  if defined(CLOCK_MONOTONIC_RAW)
    /* Unslewed by NTP where it exists, which is what a benchmark wants. */
    clock_gettime(CLOCK_MONOTONIC_RAW, &ts);
#  else
    clock_gettime(CLOCK_MONOTONIC, &ts);
#  endif
    return (uint64_t)ts.tv_sec * 1000000000ull + (uint64_t)ts.tv_nsec;
#endif
}

static inline uint64_t tv_walltime_ns(void) {
    struct timespec ts;
    clock_gettime(CLOCK_REALTIME, &ts);
    return (uint64_t)ts.tv_sec * 1000000000ull + (uint64_t)ts.tv_nsec;
}

#endif /* _WIN32 */

#endif /* TV_TIME_H */
