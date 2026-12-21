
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


static void ffi_file_read(tv_core* core, tv_reg* args) {
    int32_t  fd     = args[0].i32;
    tv_array* arr   = (tv_array*)args[1].ptr;
    uint64_t len64  = args[2].u64;
    uint64_t offset = args[3].u64;
    if (len64 > arr->len) len64 = arr->len;
    uint32_t len = (len64 > UINT32_MAX) ? UINT32_MAX : (uint32_t)len64;

    tvffi_io_submit_request(core, TV_IO_OP_READ, fd,
        arr->data, len, offset, TV_IO_RES_I64, TV_FD_FILE);
}


static void ffi_file_write(tv_core* core, tv_reg* args) {
    int32_t  fd     = args[0].i32;
    tv_array* arr   = (tv_array*)args[1].ptr;
    uint64_t len64  = args[2].u64;
    uint64_t offset = args[3].u64;
    if (len64 > arr->len) len64 = arr->len;
    uint32_t len = (len64 > UINT32_MAX) ? UINT32_MAX : (uint32_t)len64;

    tvffi_io_submit_request(core, TV_IO_OP_WRITE, fd,
        arr->data, len, offset, TV_IO_RES_I64, TV_FD_FILE);
}


static void ffi_file_close(tv_core* core, tv_reg* args) {
    int32_t fd = args[0].i32;
    int rc = tv_close((tv_fd_t)fd);
    args[0].i64 = (int64_t)(int32_t)(rc < 0 ? -errno : 0);
}


static void ffi_file_fsync(tv_core* core, tv_reg* args) {
    int32_t fd = args[0].i32;

    tvffi_io_submit_request(core, TV_IO_OP_FSYNC, fd,
        NULL, 0, 0, TV_IO_RES_I32, TV_FD_FILE);
}


static void ffi_file_stat(tv_core* core, tv_reg* args) {
    int32_t fd = args[0].i32;
#if defined(_WIN32)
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
};

static const tvffi_plugin_library_desc k_lib = {
    .abi_version = TVFFI_PLUGIN_ABI_VERSION,
    .library_name = "stdfile",
    .num_methods = 6,
    .reserved = 0,
    .methods = k_methods
};

TVFFI_PLUGIN_HOST_STORAGE

DYNLIB_EXPORT const tvffi_plugin_library_desc* typev_ffi_open(const tvffi_host_api* host) {
    TVFFI_PLUGIN_BIND_HOST(host);

    return &k_lib;
}
