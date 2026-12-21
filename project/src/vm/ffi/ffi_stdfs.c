
#include "tvapi.h"
#include "tv_fd.h"
#include "../tv_ffi_raw.h"
#include <sys/stat.h>
#include <errno.h>
#include <string.h>
#include <stdlib.h>
#include <stdio.h>
#include "vendor/cwalk/cwalk.h"

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#include <direct.h>
#include <io.h>      /* _unlink */
/* Not MAX_PATH. That is 260, where POSIX gives 4096, so every buffer in this
   file was a sixteenth of the size the same code has on the other two platforms
   and a long path was silently truncated rather than refused. The ANSI Win32
   calls below still cap at 260 unless the executable declares itself long-path
   aware, which is a separate piece of work -- this only stops the buffer from
   being the smaller of the two limits. */
#define PATH_MAX 4096
#else
#include <unistd.h>
#include <dirent.h>
#include <fcntl.h>
#include <limits.h>
#endif

static const char* read_path(tv_core* core, tv_reg* args, int idx) {
    return tvffi_cstr(core, (tv_string*)args[idx].ptr);
}

#ifdef _WIN32
static int64_t win_errno(void) {
    switch (GetLastError()) {
        case ERROR_FILE_NOT_FOUND:
        case ERROR_PATH_NOT_FOUND:    return -ENOENT;
        case ERROR_ACCESS_DENIED:     return -EACCES;
        case ERROR_FILE_EXISTS:
        case ERROR_ALREADY_EXISTS:    return -EEXIST;
        case ERROR_SHARING_VIOLATION: return -EBUSY;
        case ERROR_DIRECTORY:         return -ENOTDIR;
        case ERROR_DISK_FULL:         return -ENOSPC;
        default:                      return -EIO;
    }
}
#endif

static void write_string(tv_core* core, tv_reg* args, int idx, const char* data, size_t len) {
    if (!data || len == 0) {
        tv_string* empty = tvffi_string_new(core, "", 0);
        TV_FFI_SET_PTR(core, args, idx, empty);
        return;
    }
    tv_string* str = tvffi_string_new_lossy(core, data, len);
    TV_FFI_SET_PTR(core, args, idx, str);
}


static void ffi_fs_exists(tv_core* core, tv_reg* args) {
    const char* path = read_path(core, args, 0);
    if (!path) { args[0].i64 = 0; return; }

#ifdef _WIN32
    DWORD attr = GetFileAttributesA(path);
    args[0].i64 = (attr != INVALID_FILE_ATTRIBUTES) ? 1 : 0;
#else
    args[0].i64 = (access(path, F_OK) == 0) ? 1 : 0;
#endif
}

static void ffi_fs_unlink(tv_core* core, tv_reg* args) {
    const char* path = read_path(core, args, 0);
    if (!path) { args[0].i64 = (int64_t)-EINVAL; return; }

#ifdef _WIN32
    /* _unlink, not DeleteFileA: the line below reports through errno, and the
       Win32 call sets GetLastError instead -- a refused delete then returned
       whatever errno happened to hold, including 0 for success. */
    int rc = _unlink(path);
#else
    int rc = unlink(path);
#endif
    args[0].i64 = (int64_t)(int32_t)(rc < 0 ? -errno : 0);
}

static void ffi_fs_mkdir(tv_core* core, tv_reg* args) {
    const char* path = read_path(core, args, 0);
    int32_t mode = args[1].i32;
    if (!path) { args[0].i64 = (int64_t)-EINVAL; return; }

#ifdef _WIN32
    (void)mode;
    int rc = _mkdir(path);
#else
    int rc = mkdir(path, (mode_t)mode);
#endif
    args[0].i64 = (int64_t)(int32_t)(rc < 0 ? -errno : 0);
}

static void ffi_fs_rmdir(tv_core* core, tv_reg* args) {
    const char* path = read_path(core, args, 0);
    if (!path) { args[0].i64 = (int64_t)-EINVAL; return; }

    int rc = rmdir(path);
    args[0].i64 = (int64_t)(int32_t)(rc < 0 ? -errno : 0);
}

static void ffi_fs_rename(tv_core* core, tv_reg* args) {
    const char* src = read_path(core, args, 0);
    const char* dest = read_path(core, args, 1);
    if (!src || !dest) { args[0].i64 = (int64_t)-EINVAL; return; }

    int rc = rename(src, dest);
    args[0].i64 = (int64_t)(int32_t)(rc < 0 ? -errno : 0);
}

static void ffi_fs_stat_path(tv_core* core, tv_reg* args) {
    const char* path = read_path(core, args, 0);
    if (!path) {
        args[0].i64 = -1;
        args[1].i64 = 0;
        args[2].i64 = 0;
        return;
    }

    struct stat st;
    if (stat(path, &st) == 0) {
        args[0].i64 = (int64_t)st.st_size;
        args[1].i64 = (int64_t)(int32_t)st.st_mode;
        args[2].i64 = (int64_t)st.st_mtime;
    } else {
        args[0].i64 = (int64_t)-errno;
        args[1].i64 = 0;
        args[2].i64 = 0;
    }
}

static tv_array* alloc_ptr_array(tv_core* core, int count) {
    size_t data_sz = (size_t)count * sizeof(uintptr_t);
    size_t total = sizeof(tv_array) + data_sz;
    tv_array* arr = (tv_array*)tvffi_host->gc_calloc(core, total, TV_OBJ_ARRAY_PTR);
    if (!arr) return NULL;
    arr->len = (uint64_t)count;
    arr->cap = (uint64_t)count;
    arr->isptr = 1;
    arr->esize = sizeof(uintptr_t);
    arr->data = (count > 0) ? (uint8_t*)(arr + 1) : NULL;
    return arr;
}

static void write_empty_array_error(tv_core* core, tv_reg* args, int neg_errno) {
    tv_array* empty = alloc_ptr_array(core, 0);
    TV_FFI_SET_PTR(core, args, 0, empty);
    args[1].i64 = (int64_t)neg_errno;
}

static void ffi_fs_listdir(tv_core* core, tv_reg* args) {
    const char* path = read_path(core, args, 0);
    if (!path) {
        write_empty_array_error(core, args, -EINVAL);
        return;
    }

#ifdef _WIN32
    char search[PATH_MAX];
    snprintf(search, PATH_MAX, "%s\\*", path);
    WIN32_FIND_DATA fd;
    HANDLE h = FindFirstFileA(search, &fd);
    if (h == INVALID_HANDLE_VALUE) {
        write_empty_array_error(core, args, (int)win_errno());
        return;
    }

    int count = 0;
    do {
        if (strcmp(fd.cFileName, ".") != 0 && strcmp(fd.cFileName, "..") != 0)
            count++;
    } while (FindNextFileA(h, &fd));
    FindClose(h);

    tv_array* arr = alloc_ptr_array(core, count);
    if (!arr) {
        write_empty_array_error(core, args, -ENOMEM);
        return;
    }

    int idx = 0;
    h = FindFirstFileA(search, &fd);
    if (h != INVALID_HANDLE_VALUE) {
        do {
            if (idx >= count) break;
            if (strcmp(fd.cFileName, ".") != 0 && strcmp(fd.cFileName, "..") != 0) {
                tv_string* s = tvffi_string_new_lossy(core, fd.cFileName, strlen(fd.cFileName));
                if (!s) {
                    FindClose(h);
                    tvffi_host->fail(core, TV_ERR_FFI_ERROR, "fs_listdir: out of memory for a name");
                    return;
                }
                ((uintptr_t*)arr->data)[idx++] = (uintptr_t)s;
            }
        } while (FindNextFileA(h, &fd));
        FindClose(h);
    }

    arr->len = (uint64_t)idx;
    TV_FFI_SET_PTR(core, args, 0, arr);
    args[1].i64 = (int64_t)idx;
#else
    DIR* dir = opendir(path);
    if (!dir) {
        write_empty_array_error(core, args, -errno);
        return;
    }

    int count = 0;
    struct dirent* entry;
    while ((entry = readdir(dir)) != NULL) {
        if (strcmp(entry->d_name, ".") != 0 && strcmp(entry->d_name, "..") != 0)
            count++;
    }
    rewinddir(dir);

    tv_array* arr = alloc_ptr_array(core, count);
    if (!arr) {
        closedir(dir);
        write_empty_array_error(core, args, -ENOMEM);
        return;
    }

    int idx = 0;
    while (idx < count && (entry = readdir(dir)) != NULL) {
        if (strcmp(entry->d_name, ".") != 0 && strcmp(entry->d_name, "..") != 0) {
            tv_string* s = tvffi_string_new_lossy(core, entry->d_name, strlen(entry->d_name));
            if (!s) {
                closedir(dir);
                tvffi_host->fail(core, TV_ERR_FFI_ERROR, "fs_listdir: out of memory for a name");
                return;
            }
            ((uintptr_t*)arr->data)[idx++] = (uintptr_t)s;
        }
    }
    closedir(dir);

    arr->len = (uint64_t)idx;
    TV_FFI_SET_PTR(core, args, 0, arr);
    args[1].i64 = (int64_t)idx;
#endif
}

static void ffi_fs_symlink(tv_core* core, tv_reg* args) {
    const char* target = read_path(core, args, 0);
    const char* linkpath = read_path(core, args, 1);
    if (!target || !linkpath) {
        args[0].i64 = (int64_t)-EINVAL;
        return;
    }

#ifdef _WIN32
    args[0].i64 = (int64_t)-ENOTSUP;
#else
    int rc = symlink(target, linkpath);
    args[0].i64 = (int64_t)(int32_t)(rc < 0 ? -errno : 0);
#endif
}

static void ffi_fs_readlink(tv_core* core, tv_reg* args) {
    const char* path = read_path(core, args, 0);
    if (!path) { write_string(core, args, 0, "", 0); return; }

#ifdef _WIN32
    write_string(core, args, 0, "", 0);
#else
    char buf[PATH_MAX];
    ssize_t len = readlink(path, buf, sizeof(buf) - 1);
    if (len >= 0) {
        buf[len] = '\0';
        write_string(core, args, 0, buf, (size_t)len);
    } else {
        write_string(core, args, 0, "", 0);
    }
#endif
}

static void ffi_fs_realpath(tv_core* core, tv_reg* args) {
    const char* path = read_path(core, args, 0);
    if (!path) { write_string(core, args, 0, "", 0); return; }

#ifdef _WIN32
    char resolved[PATH_MAX];
    if (GetFullPathNameA(path, PATH_MAX, resolved, NULL)) {
        write_string(core, args, 0, resolved, strlen(resolved));
    } else {
        write_string(core, args, 0, "", 0);
    }
#else
    char resolved[PATH_MAX];
    if (realpath(path, resolved)) {
        write_string(core, args, 0, resolved, strlen(resolved));
    } else {
        write_string(core, args, 0, "", 0);
    }
#endif
}

static void ffi_fs_chmod(tv_core* core, tv_reg* args) {
    const char* path = read_path(core, args, 0);
    int32_t mode = args[1].i32;
    if (!path) { args[0].i64 = (int64_t)-EINVAL; return; }

#ifdef _WIN32
    (void)mode;
    args[0].i64 = (int64_t)-ENOTSUP;
#else
    int rc = chmod(path, (mode_t)mode);
    args[0].i64 = (int64_t)(int32_t)(rc < 0 ? -errno : 0);
#endif
}

static void ffi_fs_getcwd(tv_core* core, tv_reg* args) {
    char buf[PATH_MAX];
#ifdef _WIN32
    if (_getcwd(buf, PATH_MAX)) {
#else
    if (getcwd(buf, PATH_MAX)) {
#endif
        write_string(core, args, 0, buf, strlen(buf));
    } else {
        write_string(core, args, 0, "", 0);
    }
}

static void ffi_fs_chdir(tv_core* core, tv_reg* args) {
    const char* path = read_path(core, args, 0);
    if (!path) { args[0].i64 = (int64_t)-EINVAL; return; }

#ifdef _WIN32
    int rc = _chdir(path);
#else
    int rc = chdir(path);
#endif
    args[0].i64 = (int64_t)(int32_t)(rc < 0 ? -errno : 0);
}

static void ffi_fs_copy(tv_core* core, tv_reg* args) {
    const char* src = read_path(core, args, 0);
    const char* dest = read_path(core, args, 1);
    if (!src || !dest) {
        args[0].i64 = (int64_t)-EINVAL;
        return;
    }

#ifdef _WIN32
    char full_src[PATH_MAX], full_dest[PATH_MAX];
    if (GetFullPathNameA(src, PATH_MAX, full_src, NULL) && GetFullPathNameA(dest, PATH_MAX, full_dest, NULL) &&
        _stricmp(full_src, full_dest) == 0) {
        args[0].i64 = (int64_t)-EINVAL;
        return;
    }
    args[0].i64 = CopyFileA(src, dest, FALSE) ? 0 : win_errno();
#else
    int src_fd = open(src, O_RDONLY);
    if (src_fd < 0) {
        args[0].i64 = (int64_t)-errno;
        return;
    }

    struct stat st;
    if (fstat(src_fd, &st) < 0) {
        int e = errno;
        close(src_fd);
        args[0].i64 = (int64_t)-e;
        return;
    }
    if (S_ISDIR(st.st_mode)) {
        close(src_fd);
        args[0].i64 = (int64_t)-EISDIR;
        return;
    }
    struct stat dst_st;
    if (stat(dest, &dst_st) == 0 && dst_st.st_dev == st.st_dev && dst_st.st_ino == st.st_ino) {
        close(src_fd);
        args[0].i64 = (int64_t)-EINVAL;
        return;
    }

    int dst_fd = open(dest, O_WRONLY | O_CREAT | O_TRUNC, st.st_mode);
    if (dst_fd < 0) {
        int e = errno;
        close(src_fd);
        args[0].i64 = (int64_t)-e;
        return;
    }

    char buf[8192];
    ssize_t n;
    int err = 0;
    while ((n = read(src_fd, buf, sizeof(buf))) > 0) {
        ssize_t written = 0;
        while (written < n) {
            ssize_t w = write(dst_fd, buf + written, n - written);
            if (w < 0) { err = errno; break; }
            written += w;
        }
        if (err) break;
    }
    if (n < 0 && !err) err = errno;

    close(src_fd);
    close(dst_fd);
    args[0].i64 = (int64_t)(err ? -err : 0);
#endif
}

static void ffi_fs_get_separator(tv_core* core, tv_reg* args) {
#ifdef _WIN32
    args[0].i64 = '\\';
#else
    args[0].i64 = '/';
#endif
}

static void ffi_fs_is_dir(tv_core* core, tv_reg* args) {
    const char* path = read_path(core, args, 0);
    if (!path) { args[0].i64 = 0; return; }

    struct stat st;
    if (stat(path, &st) == 0 && S_ISDIR(st.st_mode)) {
        args[0].i64 = 1;
    } else {
        args[0].i64 = 0;
    }
}

static void ffi_fs_is_file(tv_core* core, tv_reg* args) {
    const char* path = read_path(core, args, 0);
    if (!path) { args[0].i64 = 0; return; }

    struct stat st;
    if (stat(path, &st) == 0 && S_ISREG(st.st_mode)) {
        args[0].i64 = 1;
    } else {
        args[0].i64 = 0;
    }
}


static void ffi_fs_path_join(tv_core* core, tv_reg* args) {
    const char* a = read_path(core, args, 0);
    const char* b = read_path(core, args, 1);
    if (!a) a = "";
    if (!b) b = "";

    char buf[PATH_MAX];
    size_t len = cwk_path_join(a, b, buf, sizeof(buf));
    if (len >= sizeof(buf)) len = sizeof(buf) - 1;
    write_string(core, args, 0, buf, len);
}

static void ffi_fs_path_normalize(tv_core* core, tv_reg* args) {
    const char* path = read_path(core, args, 0);
    if (!path) { write_string(core, args, 0, "", 0); return; }

    char buf[PATH_MAX];
    size_t len = cwk_path_normalize(path, buf, sizeof(buf));
    if (len >= sizeof(buf)) len = sizeof(buf) - 1;
    write_string(core, args, 0, buf, len);
}

static void ffi_fs_path_dirname(tv_core* core, tv_reg* args) {
    const char* path = read_path(core, args, 0);
    if (!path) { write_string(core, args, 0, "", 0); return; }

    size_t len;
    cwk_path_get_dirname(path, &len);
    if (len > 1 && cwk_path_is_separator(&path[len - 1])) {
        --len;
    }
    write_string(core, args, 0, path, len);
}

static void ffi_fs_path_basename(tv_core* core, tv_reg* args) {
    const char* path = read_path(core, args, 0);
    if (!path) { write_string(core, args, 0, "", 0); return; }

    const char* basename;
    size_t len;
    cwk_path_get_basename(path, &basename, &len);
    if (!basename) {
        write_string(core, args, 0, "", 0);
    } else {
        write_string(core, args, 0, basename, len);
    }
}

static void ffi_fs_path_extension(tv_core* core, tv_reg* args) {
    const char* path = read_path(core, args, 0);
    if (!path) { write_string(core, args, 0, "", 0); return; }

    const char* ext;
    size_t len;
    if (cwk_path_get_extension(path, &ext, &len)) {
        write_string(core, args, 0, ext, len);
    } else {
        write_string(core, args, 0, "", 0);
    }
}





static const tvffi_plugin_method_desc k_methods[] = {
    {  0, 0, { "fs_exists",         0, 1, 1 }, ffi_fs_exists },
    {  1, 0, { "fs_unlink",         0, 1, 1 }, ffi_fs_unlink },
    {  2, 0, { "fs_mkdir",          0, 2, 1 }, ffi_fs_mkdir },
    {  3, 0, { "fs_rmdir",          0, 1, 1 }, ffi_fs_rmdir },
    {  4, 0, { "fs_rename",         0, 2, 1 }, ffi_fs_rename },
    {  5, 0, { "fs_stat_path",      0, 1, 3 }, ffi_fs_stat_path },
    {  6, 0, { "fs_listdir",        0, 1, 2 }, ffi_fs_listdir },
    {  7, 0, { "fs_symlink",        0, 2, 1 }, ffi_fs_symlink },
    {  8, 0, { "fs_readlink",       0, 1, 1 }, ffi_fs_readlink },
    {  9, 0, { "fs_realpath",       0, 1, 1 }, ffi_fs_realpath },
    { 10, 0, { "fs_chmod",          0, 2, 1 }, ffi_fs_chmod },
    { 11, 0, { "fs_getcwd",         0, 0, 1 }, ffi_fs_getcwd },
    { 12, 0, { "fs_chdir",          0, 1, 1 }, ffi_fs_chdir },
    { 13, 0, { "fs_copy",           0, 2, 1 }, ffi_fs_copy },
    { 14, 0, { "fs_get_separator",  0, 0, 1 }, ffi_fs_get_separator },
    { 15, 0, { "fs_is_dir",         0, 1, 1 }, ffi_fs_is_dir },
    { 16, 0, { "fs_is_file",        0, 1, 1 }, ffi_fs_is_file },
    { 17, 0, { "fs_path_join",      0, 2, 1 }, ffi_fs_path_join },
    { 18, 0, { "fs_path_normalize", 0, 1, 1 }, ffi_fs_path_normalize },
    { 19, 0, { "fs_path_dirname",   0, 1, 1 }, ffi_fs_path_dirname },
    { 20, 0, { "fs_path_basename",  0, 1, 1 }, ffi_fs_path_basename },
    { 21, 0, { "fs_path_extension", 0, 1, 1 }, ffi_fs_path_extension },
};

static const tvffi_plugin_library_desc k_lib = {
    .abi_version = TVFFI_PLUGIN_ABI_VERSION,
    .library_name = "stdfs",
    .num_methods = 22,
    .reserved = 0,
    .methods = k_methods
};

TVFFI_PLUGIN_HOST_STORAGE

DYNLIB_EXPORT const tvffi_plugin_library_desc* typev_ffi_open(const tvffi_host_api* host) {
    TVFFI_PLUGIN_BIND_HOST(host);

    return &k_lib;
}
