
#include <string.h>
#include <stdio.h>
#include <stdlib.h>
#include "dynlib.h"
#include "tv_malloc.h"

#include "dynlib.h"
#include "../env/env.h"
#ifdef _WIN32
#include <windows.h>
#else
#include <dlfcn.h>
#include <sys/stat.h>
#endif


static int file_exists(const char* path) {
#ifdef _WIN32
    return GetFileAttributesA(path) != INVALID_FILE_ATTRIBUTES;
#else
    struct stat st;
    return stat(path, &st) == 0;
#endif
}

char* ffi_find_dynlib(const char* dynlib_name) {
    char buffer[1024];
    TypeV_ENV env = get_env();

    for (uint32_t i = 0; i < env.num_lib_paths; i++) {
        snprintf(buffer, 1024, "%s/lib%s%s", env.lib_paths[i], dynlib_name, env.dynlib_ext);
        if (file_exists(buffer)) return strdup(buffer);
        snprintf(buffer, 1024, "%s/%s/lib%s%s", env.lib_paths[i], dynlib_name, dynlib_name, env.dynlib_ext);
        if (file_exists(buffer)) return strdup(buffer);
    }

    if (env.exe_dir) {
        snprintf(buffer, 1024, "%s/%s/lib%s%s", env.exe_dir, dynlib_name, dynlib_name, env.dynlib_ext);
        if (file_exists(buffer)) return strdup(buffer);
    }

    if (env.exe_dir) {
        snprintf(buffer, 1024, "%s/../%s/lib%s%s", env.exe_dir, dynlib_name, dynlib_name, env.dynlib_ext);
        if (file_exists(buffer)) return strdup(buffer);
    }

    snprintf(buffer, 1024, "%s/%s/lib%s%s", env.cwd, dynlib_name, dynlib_name, env.dynlib_ext);
    return strdup(buffer);
}

TV_LibraryHandle ffi_dynlib_load(const char* name) {
    char* path = ffi_find_dynlib(name);
#ifdef _WIN32
    TV_LibraryHandle res =  (TV_LibraryHandle)LoadLibraryA(path);
#else
    TV_LibraryHandle res = (TV_LibraryHandle)dlopen(path, RTLD_LAZY);
#endif
    free(path);
    return res;
}

void ffi_dynlib_unload(TV_LibraryHandle handle) {
    if (handle) {
#ifdef _WIN32
        FreeLibrary((HMODULE)handle);
#else
        dlclose(handle);
#endif
    }
}

void* ffi_dynlib_getsym(TV_LibraryHandle handle, const char* symbol_name) {
#ifdef _WIN32
    return (void*)GetProcAddress((HMODULE)handle, symbol_name);
#else
    return dlsym(handle, symbol_name);
#endif
}


