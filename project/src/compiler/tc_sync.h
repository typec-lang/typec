/**
 * tc_sync.h - Thin cross-platform synchronization primitives (mutex).
 *
 * POSIX/pthreads today; the `_WIN32` branch (CRITICAL_SECTION) is ready for the planned
 * Windows port. Keep the surface minimal (init/lock/unlock/destroy) so all platform-specific
 * threading stays isolated to this one header — the rest of the compiler uses only `tc_mutex`.
 */
#ifndef TC_SYNC_H
#define TC_SYNC_H

#include <stddef.h>
#include <stdint.h>

/* Thread-local storage. Used for per-thread recursion scratch that must NOT be shared
 * (see tc_check.c: the cycle-detection stacks are per-walk, and parallel codegen calls
 * the checker from several worker threads at once). */
#if defined(_MSC_VER)
#  define TC_TLS __declspec(thread)
#else
#  define TC_TLS _Thread_local
#endif

#if defined(_WIN32)

#include <windows.h>
typedef CRITICAL_SECTION tc_mutex;
static inline void tc_mutex_init(tc_mutex *m)    { InitializeCriticalSection(m); }
static inline void tc_mutex_lock(tc_mutex *m)    { EnterCriticalSection(m); }
static inline void tc_mutex_unlock(tc_mutex *m)  { LeaveCriticalSection(m); }
static inline void tc_mutex_destroy(tc_mutex *m) { DeleteCriticalSection(m); }

#else

#include <pthread.h>
typedef pthread_mutex_t tc_mutex;
static inline void tc_mutex_init(tc_mutex *m)    { pthread_mutex_init(m, NULL); }
static inline void tc_mutex_lock(tc_mutex *m)    { pthread_mutex_lock(m); }
static inline void tc_mutex_unlock(tc_mutex *m)  { pthread_mutex_unlock(m); }
static inline void tc_mutex_destroy(tc_mutex *m) { pthread_mutex_destroy(m); }

#endif

/* A mutex with a STATIC initialiser, for locks whose first use can come from two threads at
 * once. `if (!inited) tc_mutex_init(&m)` on first hit is itself the race it means to avoid:
 * parse, check and lowering run in parallel, and typec-dev's conformance runner enters the CLI
 * loader from every pool thread -- there is no "first" to hook (TSan: pthread_mutex_lock vs
 * pthread_mutex_init, 2026-08-28). pthreads has a static initialiser; CRITICAL_SECTION does not,
 * so Windows boots it through INIT_ONCE, the same idiom tc_lenient.c already carries. */
#if defined(_WIN32)
typedef struct { INIT_ONCE once; tc_mutex m; } tc_static_mutex;
#  define TC_STATIC_MUTEX_INIT { INIT_ONCE_STATIC_INIT, { 0 } }
static inline BOOL CALLBACK tc_static_mutex_boot_(PINIT_ONCE o, PVOID p, PVOID *c) { (void)o; (void)c; tc_mutex_init(&((tc_static_mutex *)p)->m); return TRUE; }
static inline void tc_static_mutex_lock(tc_static_mutex *s)   { InitOnceExecuteOnce(&s->once, tc_static_mutex_boot_, s, NULL); tc_mutex_lock(&s->m); }
static inline void tc_static_mutex_unlock(tc_static_mutex *s) { tc_mutex_unlock(&s->m); }
#else
typedef struct { tc_mutex m; } tc_static_mutex;
#  define TC_STATIC_MUTEX_INIT { PTHREAD_MUTEX_INITIALIZER }
static inline void tc_static_mutex_lock(tc_static_mutex *s)   { tc_mutex_lock(&s->m); }
static inline void tc_static_mutex_unlock(tc_static_mutex *s) { tc_mutex_unlock(&s->m); }
#endif

/* Worker threads for the parallel pool. The stack size is a parameter rather
 * than a default because it is load-bearing: the workers recurse as deep as the
 * main thread does through the parser and checker, and the three platforms
 * disagree wildly on what a thread gets by default — 512 KB on Darwin, 8 MB on
 * Linux, 1 MB from the PE header on Windows. The caller names the size so the
 * depth limit is the same everywhere. */
typedef void* (*tc_thread_fn)(void*);

#if defined(_WIN32)

#include <process.h>
#include <stdlib.h>

typedef HANDLE tc_thread;

typedef struct { tc_thread_fn fn; void* arg; } tc_thread_start_;

static inline unsigned __stdcall tc_thread_trampoline_(void* p) {
    tc_thread_start_ s = *(tc_thread_start_*)p;
    free(p);
    s.fn(s.arg);
    return 0;
}

/* 0 on success, non-zero on failure, like pthread_create. _beginthreadex takes
 * the stack size directly, so there is no attribute object to build and tear
 * down. */
static inline int tc_thread_create(tc_thread *t, tc_thread_fn fn, void *arg,
                                   size_t stack_bytes) {
    tc_thread_start_* s = (tc_thread_start_*)malloc(sizeof(*s));
    if (!s) return -1;
    s->fn = fn;
    s->arg = arg;
    uintptr_t h = _beginthreadex(NULL, (unsigned)stack_bytes,
                                 tc_thread_trampoline_, s, 0, NULL);
    if (h == 0) { free(s); return -1; }
    *t = (HANDLE)h;
    return 0;
}

static inline void tc_thread_join(tc_thread t) {
    if (!t) return;
    WaitForSingleObject(t, INFINITE);
    CloseHandle(t);
}

#else

#include <pthread.h>

typedef pthread_t tc_thread;

static inline int tc_thread_create(tc_thread *t, tc_thread_fn fn, void *arg,
                                   size_t stack_bytes) {
    pthread_attr_t attr;
    pthread_attr_init(&attr);
    pthread_attr_setstacksize(&attr, stack_bytes);
    int rc = pthread_create(t, &attr, fn, arg);
    pthread_attr_destroy(&attr);
    return rc;
}

static inline void tc_thread_join(tc_thread t) { pthread_join(t, NULL); }

#endif

#endif /* TC_SYNC_H */
