
#include "tvapi.h"
#include <sys/stat.h>
#include <fcntl.h>
#include "tv_file.h"
#include <errno.h>
#include <string.h>


static int tv_file_flags_to_native(int32_t tv_flags) {
    int native = 0;
    int access = tv_flags & 0x0003;
    if (access == TV_FILE_WRONLY) native |= O_WRONLY;
    else if (access == TV_FILE_RDWR) native |= O_RDWR;

    if (tv_flags & TV_FILE_CREATE)   native |= O_CREAT;
    if (tv_flags & TV_FILE_TRUNCATE) native |= O_TRUNC;
    if (tv_flags & TV_FILE_APPEND)   native |= O_APPEND;
    if (tv_flags & TV_FILE_EXCL)     native |= O_EXCL;
#if defined(_WIN32)
    native |= _O_NOINHERIT;
#else
    native |= O_CLOEXEC;
#endif
    return native;
}

static void ffi_file_open(tv_core* core, tv_reg* args) {
    tv_string* path_str = (tv_string*)args[0].ptr;
    int32_t tv_flags    = args[1].i32;
    int32_t mode        = args[2].i32;

    const char* path = tvffi_cstr(core, path_str);
    if (!path) {
        args[0].i64 = (int64_t)-EINVAL;
        return;
    }
    int native_flags = tv_file_flags_to_native(tv_flags);

#if TV_IO_COMPLETION_BASED
    tvffi_io_submit_request(core, TV_IO_OP_OPEN, -1,
        (void*)path, (uint32_t)native_flags, (uint64_t)mode,
        TV_IO_RES_I32, TV_FD_FILE);
#else
    int fd = (int)tv_open(path, native_flags, (mode_t)mode);
    args[0].i64 = (int64_t)(int32_t)(fd < 0 ? -errno : fd);
#endif
}


static int file_fd(int64_t fd) {
    return fd >= 0 && fd <= INT32_MAX ? (int)fd : -1;
}

static void file_transfer(tv_core* core, tv_reg* args, tv_io_op op,
                          uint64_t start, uint64_t len, uint64_t offset) {
    int fd = file_fd(args[0].i64);
    tv_array* arr = (tv_array*)args[1].ptr;
    if (fd < 0) { args[0].i64 = -EBADF; return; }
    if (start > arr->len || offset > INT64_MAX) { args[0].i64 = -EINVAL; return; }
    if (len > arr->len - start) len = arr->len - start;
    if (len > INT32_MAX) len = INT32_MAX;
    tvffi_io_submit_request(core, op, fd, start ? arr->data + start : arr->data,
                            (uint32_t)len, offset, TV_IO_RES_I64, TV_FD_FILE);
}

static void ffi_file_read(tv_core* core, tv_reg* args) {
    file_transfer(core, args, TV_IO_OP_READ, 0, args[2].u64, args[3].u64);
}

static void ffi_file_write(tv_core* core, tv_reg* args) {
    file_transfer(core, args, TV_IO_OP_WRITE, 0, args[2].u64, args[3].u64);
}

static void ffi_file_read_next(tv_core* core, tv_reg* args) {
    file_transfer(core, args, TV_IO_OP_READ_NEXT, args[2].u64, args[3].u64, 0);
}

static void ffi_file_write_next(tv_core* core, tv_reg* args) {
    file_transfer(core, args, TV_IO_OP_WRITE_NEXT, args[2].u64, args[3].u64, args[4].u64 != 0);
}

static void ffi_file_seek(tv_core* core, tv_reg* args) {
    int fd = file_fd(args[0].i64);
    uint64_t origin = args[2].u64;
    if (fd < 0) { args[0].i64 = -EBADF; return; }
    if (origin > 2) { args[0].i64 = -EINVAL; return; }
    int whence = origin == 0 ? SEEK_SET : origin == 1 ? SEEK_CUR : SEEK_END;
    int64_t pos = tv_seek(fd, args[1].i64, whence);
    args[0].i64 = pos < 0 ? -errno : pos;
}

static void ffi_file_close(tv_core* core, tv_reg* args) {
    int fd = file_fd(args[0].i64);
    int rc = tv_close((tv_fd_t)fd);
    args[0].i64 = (int64_t)(int32_t)(rc < 0 ? -errno : 0);
}


static void ffi_file_fsync(tv_core* core, tv_reg* args) {
    int fd = file_fd(args[0].i64);

    tvffi_io_submit_request(core, TV_IO_OP_FSYNC, fd,
        NULL, 0, 0, TV_IO_RES_I32, TV_FD_FILE);
}


static void ffi_file_stat(tv_core* core, tv_reg* args) {
    int fd = file_fd(args[0].i64);
#if defined(_WIN32)
    if (tv_osfhandle_(fd) == INVALID_HANDLE_VALUE) {
        args[0].u64 = 0;
        args[1].i64 = -EBADF;
        return;
    }
    struct _stat64 st;
    int rc = _fstat64(fd, &st);
#else
    struct stat st;
    int rc = fstat(fd, &st);
#endif
    if (rc < 0) {
        args[0].u64 = 0;
        args[1].i64 = (int64_t)-errno;
    } else {
        args[0].u64 = (uint64_t)st.st_size;
        args[1].i64 = 0;
    }
}



static const tvffi_plugin_method_desc k_methods[] = {
    { 0, 0, { "file_open",  0, 3, 1 }, ffi_file_open },
    { 1, 0, { "file_read",  0, 4, 1 }, ffi_file_read },
    { 2, 0, { "file_write", 0, 4, 1 }, ffi_file_write },
    { 3, 0, { "file_close", 0, 1, 1 }, ffi_file_close },
    { 4, 0, { "file_fsync", 0, 1, 1 }, ffi_file_fsync },
    { 5, 0, { "file_stat",  0, 1, 2 }, ffi_file_stat },
    { 6, 0, { "file_read_next",  0, 4, 1 }, ffi_file_read_next },
    { 7, 0, { "file_write_next", 0, 5, 1 }, ffi_file_write_next },
    { 8, 0, { "file_seek",       0, 3, 1 }, ffi_file_seek },
};

static const tvffi_plugin_library_desc k_lib = {
    .abi_version = TVFFI_PLUGIN_ABI_VERSION,
    .library_name = "stdfile",
    .num_methods = sizeof(k_methods) / sizeof(k_methods[0]),
    .reserved = 0,
    .methods = k_methods
};

TVFFI_PLUGIN_HOST_STORAGE

DYNLIB_EXPORT const tvffi_plugin_library_desc* typev_ffi_open(const tvffi_host_api* host) {
    TVFFI_PLUGIN_BIND_HOST(host);

    return &k_lib;
}
