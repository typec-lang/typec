#ifndef TV_WIN_PATH_H
#define TV_WIN_PATH_H

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#include <errno.h>

#define TV_FILE_WPATH_MAX 4096

static inline int tv_file_wpath(const char* path, wchar_t out[TV_FILE_WPATH_MAX]) {
    if (MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, path, -1, out, TV_FILE_WPATH_MAX))
        return 0;
    errno = GetLastError() == ERROR_INSUFFICIENT_BUFFER ? ENAMETOOLONG : EILSEQ;
    return -1;
}

#endif
