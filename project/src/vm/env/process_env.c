#include "process_env.h"
#include "../tv_malloc.h"
#include "../tv_thread.h"
#include <errno.h>
#include <stdint.h>
#include <string.h>

#if defined(__APPLE__)
#include <crt_externs.h>
#elif !defined(_WIN32)
extern char** environ;
#endif

static tv_mutex_t env_mutex = TV_MUTEX_INIT;

char* tv_env_get(const char* name) {
    if (!name) return NULL;
    tv_mutex_lock(&env_mutex);
    const char* value = getenv(name);
    char* copy = NULL;
    if (value) {
        size_t size = strlen(value) + 1;
        copy = TV_MALLOC(size);
        memcpy(copy, value, size);
    }
    tv_mutex_unlock(&env_mutex);
    return copy;
}

int tv_env_first(const char* name) {
    if (!name) return -1;
    tv_mutex_lock(&env_mutex);
    const char* value = getenv(name);
    int first = value ? (unsigned char)value[0] : -1;
    tv_mutex_unlock(&env_mutex);
    return first;
}

int tv_env_has(const char* name) {
    return tv_env_first(name) >= 0;
}

int tv_env_int(const char* name, int fallback) {
    if (!name) return fallback;
    tv_mutex_lock(&env_mutex);
    const char* value = getenv(name);
    int number = value ? (int)strtol(value, NULL, 10) : fallback;
    tv_mutex_unlock(&env_mutex);
    return number;
}

static int update(const char* name, const char* value) {
    if (!name || !*name || strchr(name, '=')) return -EINVAL;
    tv_mutex_lock(&env_mutex);
#ifdef _WIN32
    int status = -_putenv_s(name, value ? value : "");
#else
    int rc = value ? setenv(name, value, 1) : unsetenv(name);
    int status = rc == 0 ? 0 : -errno;
#endif
    tv_mutex_unlock(&env_mutex);
    return status;
}

int tv_env_set(const char* name, const char* value) {
    return value ? update(name, value) : -EINVAL;
}

int tv_env_unset(const char* name) {
    return update(name, NULL);
}

char** tv_env_snapshot(size_t* count) {
    tv_mutex_lock(&env_mutex);
#if defined(_WIN32)
    char** entries = _environ;
#elif defined(__APPLE__)
    char** entries = *_NSGetEnviron();
#else
    char** entries = environ;
#endif
    size_t n = 0, bytes = sizeof(char*);
    while (entries && entries[n]) {
        size_t len = strlen(entries[n]) + 1;
        if (len > SIZE_MAX - sizeof(char*) || bytes > SIZE_MAX - sizeof(char*) - len)
            tv_oom();
        bytes += sizeof(char*) + len;
        n++;
    }
    char** copy = TV_MALLOC(bytes);
    char* data = (char*)(copy + n + 1);
    for (size_t i = 0; i < n; i++) {
        size_t len = strlen(entries[i]) + 1;
        copy[i] = data;
        memcpy(data, entries[i], len);
        data += len;
    }
    copy[n] = NULL;
    tv_mutex_unlock(&env_mutex);
    if (count) *count = n;
    return copy;
}

void tv_env_free(void* copy) {
    TV_FREE(copy);
}
