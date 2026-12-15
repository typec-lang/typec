
#ifndef TV_THREAD_H
#define TV_THREAD_H

/* Threading primitives, one API with a POSIX arm and a Windows arm.
 *
 * The POSIX arm is the call the VM made before this header existed, so object
 * code on macOS and Linux is unchanged. The VM includes this and stops naming
 * pthreads.
 *
 * The Windows arm uses SRWLOCK rather than CRITICAL_SECTION: no lock here is
 * recursive, none takes attributes and none is tried without blocking, so the
 * lighter primitive is legal, and unlike CRITICAL_SECTION it has a static
 * initialiser — which two locks (tvgc_cage.c, tvgc_huge.c) need. The compiler
 * half keeps its own tc_sync.h; the two do not share a translation unit. */

#include <stdint.h>

#if defined(_WIN32)

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#include <process.h>
#include <stdlib.h>

/* ---- mutex ---- */
typedef SRWLOCK tv_mutex_t;
#define TV_MUTEX_INIT SRWLOCK_INIT
static inline void tv_mutex_init(tv_mutex_t* m)    { InitializeSRWLock(m); }
static inline void tv_mutex_lock(tv_mutex_t* m)    { AcquireSRWLockExclusive(m); }
static inline void tv_mutex_unlock(tv_mutex_t* m)  { ReleaseSRWLockExclusive(m); }
/* An SRWLOCK owns no resources; there is nothing to give back. */
static inline void tv_mutex_destroy(tv_mutex_t* m) { (void)m; }

/* ---- condition variable ---- */
typedef CONDITION_VARIABLE tv_cond_t;
static inline void tv_cond_init(tv_cond_t* c)      { InitializeConditionVariable(c); }
static inline void tv_cond_destroy(tv_cond_t* c)   { (void)c; }
static inline void tv_cond_signal(tv_cond_t* c)    { WakeConditionVariable(c); }
static inline void tv_cond_broadcast(tv_cond_t* c) { WakeAllConditionVariable(c); }
static inline void tv_cond_wait(tv_cond_t* c, tv_mutex_t* m) {
    SleepConditionVariableSRW(c, m, INFINITE, 0);
}
/* 0 = signalled, 1 = timed out, -1 = error. */
static inline int tv_cond_timedwait_ms(tv_cond_t* c, tv_mutex_t* m, uint64_t ms) {
    DWORD d = (ms >= INFINITE) ? (INFINITE - 1u) : (DWORD)ms;
    if (SleepConditionVariableSRW(c, m, d, 0)) return 0;
    return (GetLastError() == ERROR_TIMEOUT) ? 1 : -1;
}

/* ---- one-time initialisation ---- */
typedef INIT_ONCE tv_once_t;
#define TV_ONCE_INIT INIT_ONCE_STATIC_INIT
static inline BOOL CALLBACK tv_once_thunk_(PINIT_ONCE o, PVOID p, PVOID* ctx) {
    (void)o; (void)ctx;
    ((void (*)(void))p)();
    return TRUE;
}
static inline void tv_once(tv_once_t* o, void (*fn)(void)) {
    InitOnceExecuteOnce(o, tv_once_thunk_, (PVOID)fn, NULL);
}

/* ---- threads ---- */
/* A record rather than a bare HANDLE, because a thread's return value has
 * nowhere else to live: GetExitCodeThread gives a 32-bit DWORD where the entry
 * returns a void*. tv_thread_t stays pointer-sized, so tv_worker's layout is
 * the same as it is with pthread_t. */
typedef struct tv_thread_rec_ {
    HANDLE h;
    void*  result;
} tv_thread_rec_;
typedef tv_thread_rec_* tv_thread_t;
typedef void* (*tv_thread_fn)(void*);

/* Windows thread entries are unsigned __stdcall and pthreads' are void*(void*).
 * The trampoline keeps every call site on the POSIX shape. Plain malloc/free,
 * not TV_MALLOC: this header is included where tv_malloc.h is not, and the
 * pairing rule only asks that a block go back the way it came. */
typedef struct {
    tv_thread_fn    fn;
    void*           arg;
    tv_thread_rec_* rec;   /* NULL when detached: nobody will read a result */
} tv_thread_start_;

static inline unsigned __stdcall tv_thread_trampoline_(void* p) {
    tv_thread_start_ s = *(tv_thread_start_*)p;
    free(p);
    void* r = s.fn(s.arg);
    if (s.rec) s.rec->result = r;
    return 0;
}

/* 0 on success, non-zero on failure, like pthread_create. */
static inline int tv_thread_create(tv_thread_t* t, tv_thread_fn fn, void* arg,
                                   int detached) {
    int want_handle = (t != NULL) && !detached;
    tv_thread_rec_* rec = NULL;
    if (want_handle) {
        rec = (tv_thread_rec_*)malloc(sizeof(*rec));
        if (!rec) return -1;
        rec->h = NULL;
        rec->result = NULL;
    }
    tv_thread_start_* s = (tv_thread_start_*)malloc(sizeof(*s));
    if (!s) { free(rec); return -1; }
    s->fn = fn;
    s->arg = arg;
    s->rec = rec;

    uintptr_t h = _beginthreadex(NULL, 0, tv_thread_trampoline_, s, 0, NULL);
    if (h == 0) { free(s); free(rec); return -1; }

    if (want_handle) { rec->h = (HANDLE)h; *t = rec; }
    else             { CloseHandle((HANDLE)h); if (t) *t = NULL; }
    return 0;
}

/* retval may be NULL. Mirrors pthread_join, including that joining once is the
 * contract — the record is released here. */
static inline void tv_thread_join(tv_thread_t t, void** retval) {
    if (!t) { if (retval) *retval = NULL; return; }
    WaitForSingleObject(t->h, INFINITE);
    if (retval) *retval = t->result;
    CloseHandle(t->h);
    free(t);
}
static inline void tv_thread_yield(void) { SwitchToThread(); }

/* Sub-second sleep of the calling thread. Windows counts in milliseconds and
 * has nothing finer here, so a sub-millisecond request rounds up to 1 rather
 * than down to 0 — a spin where the caller asked to yield would be worse than
 * sleeping slightly too long. */
static inline void tv_sleep_us(unsigned long us) {
    DWORD ms = (DWORD)(us / 1000u);
    if (ms == 0 && us != 0) ms = 1;
    Sleep(ms);
}

/* ---- channel fast lock ---- */
/* The channel lock is taken on every send and receive. os_unfair_lock is the
 * macOS fast path; SRWLOCK is the Windows one. */
typedef SRWLOCK tv_fastlock_t;
static inline void tv_fastlock_init(tv_fastlock_t* l)   { InitializeSRWLock(l); }
static inline void tv_fastlock_lock(tv_fastlock_t* l)   { AcquireSRWLockExclusive(l); }
static inline void tv_fastlock_unlock(tv_fastlock_t* l) { ReleaseSRWLockExclusive(l); }
static inline int  tv_fastlock_trylock(tv_fastlock_t* l) { return TryAcquireSRWLockExclusive(l) != 0; }
static inline void tv_fastlock_destroy(tv_fastlock_t* l) { (void)l; }

#else /* POSIX */

#include <pthread.h>
#include <sched.h>
#include <time.h>
#include <errno.h>

#ifdef __APPLE__
#include <os/lock.h>
#endif

/* ---- mutex ---- */
typedef pthread_mutex_t tv_mutex_t;
#define TV_MUTEX_INIT PTHREAD_MUTEX_INITIALIZER
static inline void tv_mutex_init(tv_mutex_t* m)    { pthread_mutex_init(m, NULL); }
static inline void tv_mutex_lock(tv_mutex_t* m)    { pthread_mutex_lock(m); }
static inline void tv_mutex_unlock(tv_mutex_t* m)  { pthread_mutex_unlock(m); }
static inline void tv_mutex_destroy(tv_mutex_t* m) { pthread_mutex_destroy(m); }

/* ---- condition variable ---- */
typedef pthread_cond_t tv_cond_t;
static inline void tv_cond_init(tv_cond_t* c)      { pthread_cond_init(c, NULL); }
static inline void tv_cond_destroy(tv_cond_t* c)   { pthread_cond_destroy(c); }
static inline void tv_cond_signal(tv_cond_t* c)    { pthread_cond_signal(c); }
static inline void tv_cond_broadcast(tv_cond_t* c) { pthread_cond_broadcast(c); }
static inline void tv_cond_wait(tv_cond_t* c, tv_mutex_t* m) {
    pthread_cond_wait(c, m);
}
/* 0 = signalled, 1 = timed out, -1 = error. The relative millisecond argument
 * becomes the absolute CLOCK_REALTIME deadline pthreads wants. */
static inline int tv_cond_timedwait_ms(tv_cond_t* c, tv_mutex_t* m, uint64_t ms) {
    struct timespec deadline;
    clock_gettime(CLOCK_REALTIME, &deadline);
    deadline.tv_sec  += (time_t)(ms / 1000u);
    deadline.tv_nsec += (long)((ms % 1000u) * 1000000L);
    if (deadline.tv_nsec >= 1000000000L) {
        deadline.tv_sec  += 1;
        deadline.tv_nsec -= 1000000000L;
    }
    int rc = pthread_cond_timedwait(c, m, &deadline);
    if (rc == 0) return 0;
    return (rc == ETIMEDOUT) ? 1 : -1;
}

/* ---- one-time initialisation ---- */
typedef pthread_once_t tv_once_t;
#define TV_ONCE_INIT PTHREAD_ONCE_INIT
static inline void tv_once(tv_once_t* o, void (*fn)(void)) {
    pthread_once(o, fn);
}

/* ---- threads ---- */
typedef pthread_t tv_thread_t;
typedef void* (*tv_thread_fn)(void*);

static inline int tv_thread_create(tv_thread_t* t, tv_thread_fn fn, void* arg,
                                   int detached) {
    pthread_t local;
    pthread_t* target = t ? t : &local;
    if (!detached) return pthread_create(target, NULL, fn, arg);

    pthread_attr_t attr;
    pthread_attr_init(&attr);
    pthread_attr_setdetachstate(&attr, PTHREAD_CREATE_DETACHED);
    int rc = pthread_create(target, &attr, fn, arg);
    pthread_attr_destroy(&attr);
    return rc;
}
static inline void tv_thread_join(tv_thread_t t, void** retval) {
    pthread_join(t, retval);
}
static inline void tv_thread_yield(void) { sched_yield(); }

/* Sub-second sleep of the calling thread. nanosleep rather than usleep: it is
 * declared in <time.h>, which this header already needs, where usleep would
 * drag <unistd.h> and all of POSIX name space into every translation unit that
 * wants a thread. usleep is obsolescent in POSIX.1-2008 besides. */
static inline void tv_sleep_us(unsigned long us) {
    struct timespec ts;
    ts.tv_sec  = (time_t)(us / 1000000ul);
    ts.tv_nsec = (long)((us % 1000000ul) * 1000L);
    nanosleep(&ts, NULL);
}

/* ---- channel fast lock ---- */
#ifdef __APPLE__
typedef os_unfair_lock tv_fastlock_t;
static inline void tv_fastlock_init(tv_fastlock_t* l) {
    *l = (os_unfair_lock)OS_UNFAIR_LOCK_INIT;
}
static inline void tv_fastlock_lock(tv_fastlock_t* l)    { os_unfair_lock_lock(l); }
static inline void tv_fastlock_unlock(tv_fastlock_t* l)  { os_unfair_lock_unlock(l); }
static inline int  tv_fastlock_trylock(tv_fastlock_t* l) { return os_unfair_lock_trylock(l); }
static inline void tv_fastlock_destroy(tv_fastlock_t* l) { (void)l; }
#else
typedef pthread_mutex_t tv_fastlock_t;
static inline void tv_fastlock_init(tv_fastlock_t* l)    { pthread_mutex_init(l, NULL); }
static inline void tv_fastlock_lock(tv_fastlock_t* l)    { pthread_mutex_lock(l); }
static inline void tv_fastlock_unlock(tv_fastlock_t* l)  { pthread_mutex_unlock(l); }
static inline int  tv_fastlock_trylock(tv_fastlock_t* l) { return pthread_mutex_trylock(l) == 0; }
static inline void tv_fastlock_destroy(tv_fastlock_t* l) { pthread_mutex_destroy(l); }
#endif

#endif /* _WIN32 */

#endif /* TV_THREAD_H */
