
#ifndef TV_SYSINFO_H
#define TV_SYSINFO_H

/* Machine facts the runtime sizes itself against: how many CPUs to run workers
 * on, and how large a page is.
 *
 * Its own header rather than part of tv_compat.h on purpose. tv_compat.h stands
 * in for compiler features — builtins and attributes — and is included by
 * sixteen translation units; reaching sysconf from there meant every one of
 * them also got all of <unistd.h>'s names, which collided with a static `link`
 * helper in two of the GC tests. A header that needs a system header should be
 * the one that includes it, and should be included only where it is wanted. */

#if defined(_WIN32)

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>

static inline long tv_cpu_count(void) {
    SYSTEM_INFO si;
    GetSystemInfo(&si);
    return (long)si.dwNumberOfProcessors;
}

static inline long tv_page_size(void) {
    SYSTEM_INFO si;
    GetSystemInfo(&si);
    return (long)si.dwPageSize;
}

#else

#include <unistd.h>
#if defined(__linux__)
#include <sys/syscall.h>
#endif

/* Both return 0 rather than -1 when the query fails, so a caller keeps its own
 * default instead of inheriting a negative one from here. */
static inline long tv_cpu_count(void) {
#if defined(__linux__)
    /* The CPUs the calling thread may run on (taskset, cgroups), read once from
     * the main thread. The raw syscall needs no GNU feature macro; it returns the
     * mask's size in bytes. Above 1024 CPUs it fails and the online count is used. */
    unsigned long mask[1024 / (8 * sizeof(unsigned long))] = {0};
    long r = syscall(SYS_sched_getaffinity, 0, sizeof mask, mask);
    if (r > 0) {
        long c = 0;
        size_t words = ((size_t)r + sizeof(unsigned long) - 1) / sizeof(unsigned long);
        if (words > sizeof mask / sizeof mask[0]) words = sizeof mask / sizeof mask[0];
        for (size_t i = 0; i < words; i++)
            c += __builtin_popcountl(mask[i]);
        if (c > 0) return c;
    }
#endif
    long n = sysconf(_SC_NPROCESSORS_ONLN);
    return (n > 0) ? n : 0;
}

static inline long tv_page_size(void) {
    long n = sysconf(_SC_PAGESIZE);
    return (n > 0) ? n : 0;
}

#endif /* _WIN32 */

/* Workers to start when TV_WORKERS is unset: one less than the CPUs, because
 * the main thread is a worker too, so threads equal cores. One thread over the
 * core count costs 12-16% throughput at saturation. */
static inline int tv_default_workers(void) {
    long n = tv_cpu_count();
    if (n < 1) return 4;
    return n > 1 ? (int)(n - 1) : 1;
}

#endif /* TV_SYSINFO_H */
