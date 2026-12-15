
#include <stdlib.h>
#ifdef _WIN32
#include <direct.h>
#include <windows.h>
#define getcwd _getcwd
#elif defined(__APPLE__) && defined(__MACH__)
#include <unistd.h>
#include <mach-o/dyld.h>
#include <libgen.h>
#else
#include <unistd.h>
#include <libgen.h>
#endif


#include <string.h>
#include "env.h"
#include "tv_malloc.h"

#include <stdlib.h>
#include <stdio.h>
#include <limits.h>


static TypeV_ENV env= {
        .cwd = NULL,
        .exe_dir = NULL,
        .os = OS_NAME,
        .arch = CPU_ARCH,
        .dynlib_ext =
#ifdef _WIN32
        ".dll"
#elif defined(__APPLE__) && defined(__MACH__)
        ".dylib"
#else
        ".so"
#endif
};

static char* get_executable_dir(void) {
#if defined(_WIN32)
    char path[MAX_PATH];
    DWORD len = GetModuleFileNameA(NULL, path, MAX_PATH);
    if (len == 0 || len >= MAX_PATH) return NULL;
    char* sep = strrchr(path, '\\');
    if (sep) *sep = '\0';
    return strdup(path);
#elif defined(__APPLE__) && defined(__MACH__)
    uint32_t bufsize = 0;
    _NSGetExecutablePath(NULL, &bufsize);
    char* path = TV_MALLOC(bufsize);
    if (!path) return NULL;
    if (_NSGetExecutablePath(path, &bufsize) != 0) { TV_FREE(path); return NULL; }
    char resolved[PATH_MAX];
    if (!realpath(path, resolved)) { TV_FREE(path); return NULL; }
    TV_FREE(path);
    return strdup(dirname(resolved));
#else
    char path[PATH_MAX];
    ssize_t len = readlink("/proc/self/exe", path, sizeof(path) - 1);
    if (len < 0) return NULL;
    path[len] = '\0';
    return strdup(dirname(path));
#endif
}

static void typev_env_shutdown(void) {
    free((void*)env.cwd);
    free((void*)env.exe_dir);
    for (uint32_t i = 0; i < env.num_lib_paths; i++) free((void*)env.lib_paths[i]);
    TV_FREE((void*)env.lib_paths);
    env.cwd = NULL; env.exe_dir = NULL;
    env.lib_paths = NULL; env.num_lib_paths = 0; env.cap_lib_paths = 0;
}

void typev_env_init(void){
    char *cwd;

    char buffer[4096];

    if (env.cwd) return;
    atexit(typev_env_shutdown);
    cwd = getcwd(buffer, 4096);
    if (cwd == NULL) {
        perror("getcwd() error");
        exit(-1);
    } else {
        env.cwd = strdup(cwd);
    }

    env.exe_dir = get_executable_dir();

    env.lib_paths = NULL;
    env.num_lib_paths = 0;
    env.cap_lib_paths = 0;
}

void typev_env_add_lib_path(const char* path) {
    if (env.num_lib_paths >= env.cap_lib_paths) {
        uint32_t new_cap = env.cap_lib_paths ? env.cap_lib_paths * 2 : 4;
        env.lib_paths = TV_REALLOC((void*)env.lib_paths, new_cap * sizeof(char*));
        env.cap_lib_paths = new_cap;
    }
    env.lib_paths[env.num_lib_paths++] = strdup(path);
}


TypeV_ENV get_env(){
    return env;
}



