
#ifndef TV_FILE_H
#define TV_FILE_H

/* Positional file I/O: read and write at an explicit offset without moving the
 * file pointer. The interpreter takes this path inline when a worker has no
 * other runnable work, so it must not disturb shared file state.
 *
 * POSIX has pread/pwrite for exactly this. Windows has no positional call on a
 * CRT descriptor, but ReadFile/WriteFile take the offset in an OVERLAPPED and
 * do not move the handle's pointer either, which is the same guarantee. */

#include "tv_fd.h"
#include <stdint.h>
#include <stddef.h>

#if defined(_WIN32)

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#include <io.h>
#include <fcntl.h>
#include <share.h>
#include <sys/stat.h>
#include <errno.h>
#include <string.h>
#include <stdlib.h>   /* _set_thread_local_invalid_parameter_handler */

/* The POSIX contract, not a Windows one: -1 on failure with errno set, so the
 * callers that turn a failure into -errno need no platform arm. The Windows
 * error space is larger than errno's, so the code is approximate where the
 * mapping is not exact — EIO is the honest default rather than a guess. */
static inline int tv_win_errno_(DWORD e) {
    switch (e) {
        case ERROR_FILE_NOT_FOUND:
        case ERROR_PATH_NOT_FOUND:    return ENOENT;
        case ERROR_ACCESS_DENIED:     return EACCES;
        case ERROR_INVALID_HANDLE:    return EBADF;
        case ERROR_NOT_ENOUGH_MEMORY:
        case ERROR_OUTOFMEMORY:       return ENOMEM;
        case ERROR_DISK_FULL:         return ENOSPC;
        case ERROR_FILE_EXISTS:
        case ERROR_ALREADY_EXISTS:    return EEXIST;
        case ERROR_INVALID_PARAMETER: return EINVAL;
        case ERROR_BROKEN_PIPE:       return EPIPE;
        case ERROR_HANDLE_DISK_FULL:  return ENOSPC;
        default:                      return EIO;
    }
}


/* `_get_osfhandle` and `_close` do not return an error for a descriptor that was
 * never open: they call the CRT's invalid-parameter handler, whose default kills
 * the process with 0xC0000409. POSIX just returns EBADF, and the VM relies on
 * that — an FFI method can hand the interpreter a stale or negative descriptor
 * and expects `-EBADF` back, which is what `tv_ffi_direct_test`'s test 14 asserts
 * and what fast-failed instead.
 *
 * The handler is swapped for this thread only, around the one call, so nothing
 * else in the process loses the diagnostic. `_get_osfhandle` also answers -2 for
 * a descriptor in range but not open, which is not INVALID_HANDLE_VALUE. */
static inline void tv_swallow_invalid_param_(const wchar_t* e, const wchar_t* f,
                                             const wchar_t* g, unsigned h,
                                             uintptr_t r) {
    (void)e; (void)f; (void)g; (void)h; (void)r;
}

static inline HANDLE tv_osfhandle_(tv_fd_t fd) {
    if (fd < 0) return INVALID_HANDLE_VALUE;
    _invalid_parameter_handler prev =
        _set_thread_local_invalid_parameter_handler(tv_swallow_invalid_param_);
    intptr_t h = _get_osfhandle((int)fd);
    _set_thread_local_invalid_parameter_handler(prev);
    if (h == -1 || h == -2) return INVALID_HANDLE_VALUE;
    return (HANDLE)h;
}

static inline ssize_t tv_pread(tv_fd_t fd, void* buf, size_t len, uint64_t off) {
    HANDLE h = tv_osfhandle_(fd);
    if (h == INVALID_HANDLE_VALUE) { errno = EBADF; return -1; }
    OVERLAPPED ov;
    memset(&ov, 0, sizeof ov);
    ov.Offset     = (DWORD)(off & 0xFFFFFFFFu);
    ov.OffsetHigh = (DWORD)(off >> 32);
    DWORD got = 0;
    if (!ReadFile(h, buf, (DWORD)len, &got, &ov)) {
        /* Reading at or past end of file is not an error, it is zero bytes. */
        if (GetLastError() == ERROR_HANDLE_EOF) return 0;
        errno = tv_win_errno_(GetLastError());
        return -1;
    }
    return (ssize_t)got;
}

static inline ssize_t tv_pwrite(tv_fd_t fd, const void* buf, size_t len, uint64_t off) {
    HANDLE h = tv_osfhandle_(fd);
    if (h == INVALID_HANDLE_VALUE) { errno = EBADF; return -1; }
    OVERLAPPED ov;
    memset(&ov, 0, sizeof ov);
    ov.Offset     = (DWORD)(off & 0xFFFFFFFFu);
    ov.OffsetHigh = (DWORD)(off >> 32);
    DWORD put = 0;
    if (!WriteFile(h, buf, (DWORD)len, &put, &ov)) {
        errno = tv_win_errno_(GetLastError());
        return -1;
    }
    return (ssize_t)put;
}

static inline int tv_fsync(tv_fd_t fd) {
    HANDLE h = tv_osfhandle_(fd);
    if (h == INVALID_HANDLE_VALUE) { errno = EBADF; return -1; }
    if (!FlushFileBuffers(h)) { errno = tv_win_errno_(GetLastError()); return -1; }
    return 0;
}

static inline int tv_close(tv_fd_t fd) {
    if (fd < 0) { errno = EBADF; return -1; }
    _invalid_parameter_handler prev =
        _set_thread_local_invalid_parameter_handler(tv_swallow_invalid_param_);
    int rc = _close((int)fd);
    _set_thread_local_invalid_parameter_handler(prev);
    return rc;
}

/* NOTE: the open flags arriving here are the guest's, which are POSIX-shaped.
 * MSVC's _O_* happen to agree on the low bits that matter (RDONLY/WRONLY/RDWR,
 * CREAT, TRUNC, APPEND) but not on the rest, and there is no O_NONBLOCK at all.
 * _O_BINARY is forced because the guest asked for bytes, not text, and without
 * it the CRT rewrites newlines. Mapping the full flag set is the open
 * TV_IO_OP_OPEN question, not something this shim settles. */
static inline tv_fd_t tv_open(const char* path, int flags, int mode) {
    int fd = -1;
    /* _sopen_s rather than _open: it is the non-deprecated spelling, and it
       makes the sharing mode explicit. _SH_DENYNO is what POSIX open gives —
       other processes may open the same file concurrently. Anything stricter
       would make a guest program that opens one file twice fail on Windows
       alone. */
    /* Windows keeps one permission bit, not nine: a file is writable or it is
       read-only. Take that from the owner-write bit of the POSIX mode the
       caller passed rather than assuming, and ignore the rest, which has no
       meaning here. */
    int pmode = _S_IREAD | ((mode & 0200) ? _S_IWRITE : 0);
    if (_sopen_s(&fd, path, flags | _O_BINARY, _SH_DENYNO, pmode) != 0)
        return (tv_fd_t)-1;
    return (tv_fd_t)fd;
}

#else

#include <unistd.h>
#include <fcntl.h>

static inline ssize_t tv_pread(tv_fd_t fd, void* buf, size_t len, uint64_t off) {
    return pread((int)fd, buf, len, (off_t)off);
}

static inline ssize_t tv_pwrite(tv_fd_t fd, const void* buf, size_t len, uint64_t off) {
    return pwrite((int)fd, buf, len, (off_t)off);
}

static inline int tv_fsync(tv_fd_t fd) {
    return fsync((int)fd);
}

static inline tv_fd_t tv_open(const char* path, int flags, int mode) {
    return (tv_fd_t)open(path, flags, (mode_t)mode);
}

static inline int tv_close(tv_fd_t fd) {
    return close((int)fd);
}

#endif /* _WIN32 */

#endif /* TV_FILE_H */
