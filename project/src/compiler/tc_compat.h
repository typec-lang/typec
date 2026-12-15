
#ifndef TC_COMPAT_H
#define TC_COMPAT_H

/* Compiler-feature gaps on the compiler half.
 *
 * Deliberately separate from the VM's tv_compat.h: the two halves do not share
 * a translation unit, their gaps are not the same set, and the VM's header
 * carries builtin shims this side has no use for. Keeping them apart also means
 * neither grows to serve the other.
 *
 * Like tv_compat.h, this includes no system headers beyond what a definition
 * here needs — a compatibility header that widens the name space of everything
 * that includes it causes more trouble than it removes. */

#include <stddef.h>
#include <stdio.h>   /* snprintf, for the directory pattern */

#if defined(_MSC_VER) && !defined(__cplusplus)
/* MSVC declares max_align_t only in C++. The C standard asks for a type whose
   alignment is at least as strict as every scalar type's, which is what this
   union is: long double covers the widest floating point, long long the widest
   integer, and a pointer the widest address. */
typedef union tc_max_align_u {
    long long   ll_;
    long double ld_;
    void*       p_;
} max_align_t;
#endif

/* CPU count for sizing the parallel pool: the CPUs this process may run on
 * (the affinity mask on Linux), else the online count.
 *
 * The VM has its own in tv_sysinfo.h. Duplicated rather than shared on purpose:
 * the one existing compiler-to-VM include (tc_tvbc.c) is there because that file
 * writes VM bytecode, which is a real dependency. Asking the compiler to include
 * a VM header to count processors would make the halves depend on each other for
 * nothing. A few lines is the cheaper price.
 *
 * Returns 0 when the query fails, so the caller keeps its own default. */
#if defined(_WIN32)

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>

static inline long tc_cpu_count(void) {
    SYSTEM_INFO si;
    GetSystemInfo(&si);
    return (long)si.dwNumberOfProcessors;
}

#else

#include <unistd.h>
#if defined(__linux__)
#include <sys/syscall.h>
long syscall(long number, ...);
#endif

static inline long tc_cpu_count(void) {
#if defined(__linux__)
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

#endif

/* The UCRT has the _S_IF* bits but not the POSIX test macros built from them.
 * Same two definitions as tv_fd.h carries for the VM half; duplicated for the
 * same reason the CPU count is. */
#include <sys/stat.h>
#ifndef S_ISREG
#define S_ISREG(m) (((m) & _S_IFMT) == _S_IFREG)
#endif
#ifndef S_ISDIR
#define S_ISDIR(m) (((m) & _S_IFMT) == _S_IFDIR)
#endif

/* Flat directory listing, for the two places the CLI enumerates a directory of
 * .tc files. Yields entry names, not paths, in whatever order the platform
 * gives — both callers sort afterwards, which they did before too and which is
 * what makes their output stable. */
#if defined(_WIN32)

typedef struct {
    HANDLE            h;
    WIN32_FIND_DATAA  fd;
    int               pending;   /* FindFirstFile already produced an entry */
} tc_dir;

static inline int tc_dir_open(tc_dir *d, const char *path) {
    char pattern[4096];
    snprintf(pattern, sizeof pattern, "%s\\*", path);
    d->h = FindFirstFileA(pattern, &d->fd);
    if (d->h == INVALID_HANDLE_VALUE) return -1;
    d->pending = 1;
    return 0;
}

static inline const char *tc_dir_next(tc_dir *d) {
    if (d->pending) { d->pending = 0; return d->fd.cFileName; }
    if (!FindNextFileA(d->h, &d->fd)) return NULL;
    return d->fd.cFileName;
}

static inline void tc_dir_close(tc_dir *d) {
    if (d->h != INVALID_HANDLE_VALUE) FindClose(d->h);
}

#else

#include <dirent.h>

typedef struct { DIR *d; } tc_dir;

static inline int tc_dir_open(tc_dir *x, const char *path) {
    x->d = opendir(path);
    return x->d ? 0 : -1;
}

static inline const char *tc_dir_next(tc_dir *x) {
    struct dirent *e = readdir(x->d);
    return e ? e->d_name : NULL;
}

static inline void tc_dir_close(tc_dir *x) { if (x->d) closedir(x->d); }

#endif

#endif /* TC_COMPAT_H */
