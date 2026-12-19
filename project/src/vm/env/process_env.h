#ifndef TV_PROCESS_ENV_H
#define TV_PROCESS_ENV_H

#include <stddef.h>

/* These calls lock the process environment. Cache VM settings at startup or
 * first use. Never read them on each actor spawn or message delivery.
 * get and snapshot return owned copies. Release each with tv_env_free. */
char* tv_env_get(const char* name);
/* The first byte as an unsigned value, or -1 for an absent variable. */
int tv_env_first(const char* name);
int tv_env_int(const char* name, int fallback);
int tv_env_has(const char* name);
int tv_env_set(const char* name, const char* value);
int tv_env_unset(const char* name);
char** tv_env_snapshot(size_t* count);
void tv_env_free(void* copy);

#endif
