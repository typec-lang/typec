
#ifndef TV_FILE_H
#define TV_FILE_H

#include "tv_fd.h"
#include <stdint.h>
#include <stddef.h>
#include <errno.h>
#include <stdio.h>

#if defined(_WIN32)

#include "tv_win_path.h"
#include <io.h>
#include <fcntl.h>
#include <share.h>
#include <sys/stat.h>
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

static inline ssize_t tv_read(tv_fd_t fd, void* buf, size_t len) {
    HANDLE h = tv_osfhandle_(fd);
    if (h == INVALID_HANDLE_VALUE) { errno = EBADF; return -1; }
    if (!len) return 0;
    DWORD got;
    if (!ReadFile(h, buf, (DWORD)len, &got, NULL)) {
        DWORD e = GetLastError();
        if (e == ERROR_HANDLE_EOF || e == ERROR_BROKEN_PIPE) return 0;
        errno = e == ERROR_ACCESS_DENIED ? EBADF : tv_win_errno_(e);
        return -1;
    }
    return (ssize_t)got;
}

static inline ssize_t tv_write(tv_fd_t fd, const void* buf, size_t len, int append) {
    HANDLE h = tv_osfhandle_(fd);
    if (h == INVALID_HANDLE_VALUE) { errno = EBADF; return -1; }
    if (!len) return 0;
    OVERLAPPED end = {0};
    end.Offset = end.OffsetHigh = MAXDWORD;
    DWORD put;
    if (!WriteFile(h, buf, (DWORD)len, &put, append ? &end : NULL)) {
        DWORD e = GetLastError();
        errno = e == ERROR_NO_DATA ? EPIPE : e == ERROR_ACCESS_DENIED ? EBADF : tv_win_errno_(e);
        return -1;
    }
    return (ssize_t)put;
}

static inline int64_t tv_seek(tv_fd_t fd, int64_t offset, int whence) {
    HANDLE h = tv_osfhandle_(fd);
    if (h == INVALID_HANDLE_VALUE) { errno = EBADF; return -1; }
    if (GetFileType(h) != FILE_TYPE_DISK) { errno = ESPIPE; return -1; }
    if (whence == SEEK_SET && offset < 0) { errno = EINVAL; return -1; }
    LARGE_INTEGER move, position;
    move.QuadPart = offset;
    DWORD origin = whence == SEEK_SET ? FILE_BEGIN : whence == SEEK_CUR ? FILE_CURRENT : FILE_END;
    if (!SetFilePointerEx(h, move, &position, origin)) {
        DWORD e = GetLastError();
        errno = e == ERROR_NEGATIVE_SEEK ? EINVAL : tv_win_errno_(e);
        return -1;
    }
    return position.QuadPart;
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
        DWORD e = GetLastError();
        if (e == ERROR_HANDLE_EOF) return 0;
        errno = e == ERROR_ACCESS_DENIED ? EBADF : tv_win_errno_(e);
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
        DWORD e = GetLastError();
        errno = e == ERROR_ACCESS_DENIED ? EBADF : tv_win_errno_(e);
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

static inline tv_fd_t tv_open(const char* path, int flags, int mode) {
    wchar_t name[TV_FILE_WPATH_MAX];
    if (tv_file_wpath(path, name) < 0) return (tv_fd_t)-1;
    int fd = -1;
    int pmode = _S_IREAD | ((mode & 0200) ? _S_IWRITE : 0);
    int rc = _wsopen_s(&fd, name, flags | _O_BINARY, _SH_DENYNO, pmode);
    if (rc != 0) {
        errno = rc;
        return (tv_fd_t)-1;
    }
    return (tv_fd_t)fd;
}

#else

#include <unistd.h>
#include <fcntl.h>

static inline ssize_t tv_read(tv_fd_t fd, void* buf, size_t len) {
    ssize_t n;
    do { n = read((int)fd, buf, len); } while (n < 0 && errno == EINTR);
    return n;
}

static inline ssize_t tv_write(tv_fd_t fd, const void* buf, size_t len, int append) {
    (void)append;
    ssize_t n;
    do { n = write((int)fd, buf, len); } while (n < 0 && errno == EINTR);
    return n;
}

static inline int64_t tv_seek(tv_fd_t fd, int64_t offset, int whence) {
    return (int64_t)lseek((int)fd, (off_t)offset, whence);
}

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
