#include <stdio.h>
#include <stdlib.h>
#include "ffi/stdsignal_queue.h"

#ifdef _WIN32
static BOOL WINAPI test_console_install(PHANDLER_ROUTINE fn, BOOL add) {
    (void)fn;
    (void)add;
    return TRUE;
}
#define SetConsoleCtrlHandler test_console_install
#include "ffi/ffi_stdsignal.c"
#undef SetConsoleCtrlHandler
#endif

#define CHECK(expr) do { if (!(expr)) { \
    fprintf(stderr, "signal queue check failed at line %d: %s\n", __LINE__, #expr); \
    exit(1); \
} } while (0)

static tv_mutex_t finish_lock = TV_MUTEX_INIT;
static tv_cond_t finish_cond;
static int finished;

static void *watchdog(void *arg) {
    (void)arg;
    tv_mutex_lock(&finish_lock);
    while (!finished) {
        if (tv_cond_timedwait_ms(&finish_cond, &finish_lock, 15000)) {
            fprintf(stderr, "signal queue watchdog expired\n");
            _Exit(1);
        }
    }
    tv_mutex_unlock(&finish_lock);
    return NULL;
}

static uint64_t payload(unsigned i) {
    return ((uint64_t)~i << 32) | i;
}

static void capacity(unsigned n) {
    signal_queue q;
    signal_queue_init(&q);
    for (unsigned i = 1; i <= n; i++)
        CHECK(signal_queue_push(&q, payload(i), 0) == 0);
    uint64_t entry;
    for (unsigned i = n > 64 ? n - 63 : 1; i <= n; i++) {
        CHECK(signal_queue_take(&q, &entry, 0) == 0);
        CHECK(entry == payload(i));
    }
    CHECK(signal_queue_take(&q, &entry, 0) == -EAGAIN);
    signal_queue_destroy(&q);
    printf("capacity %u passed\n", n);
}

static void *console_push(void *arg) {
    CHECK(signal_queue_push(arg, 42, 1) == -EAGAIN);
    return NULL;
}

static void contention(void) {
    signal_queue q;
    signal_queue_init(&q);
    CHECK(signal_queue_push(&q, 7, 0) == 0);
    tv_mutex_lock(&q.lock);
    tv_thread_t callback;
    CHECK(tv_thread_create(&callback, console_push, &q, 0) == 0);
    tv_thread_join(callback, NULL);
    tv_mutex_unlock(&q.lock);
    CHECK(signal_queue_push(&q, 42, 1) == 0);
    CHECK(signal_queue_push(&q, 0, 0) == 0);
    uint64_t entry;
    CHECK(signal_queue_take(&q, &entry, 0) == 0 && entry == 7);
    CHECK(signal_queue_take(&q, &entry, 0) == 0 && entry == 42);
    CHECK(signal_queue_take(&q, &entry, 0) == 0 && entry == 0);
    CHECK(signal_queue_take(&q, &entry, 0) == -EAGAIN);
    CHECK(signal_queue_push(&q, 21, 0) == 0);
    signal_queue_reset(&q);
    CHECK(signal_queue_take(&q, &entry, 0) == -EAGAIN);
    signal_queue_destroy(&q);
}

typedef struct {
    signal_queue queue;
    tv_mutex_t lock;
    tv_cond_t go;
    unsigned ready;
} fixture;

typedef struct {
    fixture *shared;
    unsigned first;
    uint64_t entries[64];
    unsigned count;
} worker;

static void start_together(fixture *f) {
    tv_mutex_lock(&f->lock);
    if (++f->ready == 4) tv_cond_broadcast(&f->go);
    while (f->ready < 4) tv_cond_wait(&f->go, &f->lock);
    tv_mutex_unlock(&f->lock);
}

static void *produce(void *arg) {
    worker *w = arg;
    start_together(w->shared);
    for (unsigned i = 0; i < 31; i++) {
        CHECK(signal_queue_push(&w->shared->queue, payload(w->first + i), 0) == 0);
    }
    return NULL;
}

static void *consume(void *arg) {
    worker *w = arg;
    start_together(w->shared);
    for (;;) {
        uint64_t entry;
        CHECK(signal_queue_take(&w->shared->queue, &entry, 1) == 0);
        if (!entry) return NULL;
        CHECK(w->count < 62);
        w->entries[w->count++] = entry;
    }
}

static void race(void) {
    fixture f = {0};
    signal_queue_init(&f.queue);
    tv_mutex_init(&f.lock);
    tv_cond_init(&f.go);
    worker w[4] = {0};
    tv_thread_t thread[4];
    for (int i = 0; i < 4; i++) {
        w[i].shared = &f;
        w[i].first = 1 + 31 * i;
        CHECK(tv_thread_create(&thread[i], i < 2 ? produce : consume, &w[i], 0) == 0);
    }
    for (int i = 0; i < 2; i++) tv_thread_join(thread[i], NULL);
    CHECK(signal_queue_push(&f.queue, 0, 0) == 0);
    CHECK(signal_queue_push(&f.queue, 0, 0) == 0);
    unsigned seen[63] = {0};
    for (int i = 2; i < 4; i++) {
        tv_thread_join(thread[i], NULL);
        unsigned last[2] = {0};
        for (unsigned j = 0; j < w[i].count; j++) {
            uint64_t entry = w[i].entries[j];
            unsigned id = (unsigned)entry;
            CHECK(id && id <= 62 && entry == payload(id));
            CHECK(++seen[id] == 1);
            CHECK(last[id > 31] < id);
            last[id > 31] = id;
        }
    }
    for (unsigned i = 1; i <= 62; i++) CHECK(seen[i] == 1);
    uint64_t entry;
    CHECK(signal_queue_take(&f.queue, &entry, 0) == -EAGAIN);
    tv_cond_destroy(&f.go);
    tv_mutex_destroy(&f.lock);
    signal_queue_destroy(&f.queue);
}

#ifdef _WIN32
static void *contended_callback(void *arg) {
    (void)arg;
    CHECK(ctrl_handler(CTRL_C_EVENT) == TRUE);
    return NULL;
}

static void windows_binding(void) {
    CHECK(do_notify(TV_SIG_USR1) == 0 && do_notify(TV_SIG_USR2) == 0);
    for (unsigned i = 0; i < 65; i++)
        CHECK(do_raise(i % 2 ? TV_SIG_USR1 : TV_SIG_USR2) == 0);
    for (unsigned i = 1; i < 65; i++)
        CHECK(do_try_poll() == (i % 2 ? TV_SIG_USR1 : TV_SIG_USR2));
    CHECK(do_try_poll() == 0);
    CHECK(do_wake(&s_raw) == 0 && do_poll(&s_raw) == 0);
    CHECK(do_wake(&s_raw) == 0 && do_raise(TV_SIG_USR1) == 0);
    CHECK(do_try_poll() == TV_SIG_USR1 && do_try_poll() == 0);
    CHECK(do_reset(TV_SIG_USR1) == 0 && do_reset(TV_SIG_USR2) == 0);

    CHECK(ctrl_handler(CTRL_C_EVENT) == FALSE);
    CHECK(do_ignore(TV_SIG_INT) == 0);
    CHECK(ctrl_handler(CTRL_C_EVENT) == TRUE && do_try_poll() == 0);
    CHECK(do_notify(TV_SIG_INT) == 0);
    tv_mutex_lock(&s_raw.lock);
    tv_thread_t callback;
    CHECK(tv_thread_create(&callback, contended_callback, NULL, 0) == 0);
    tv_thread_join(callback, NULL);
    tv_mutex_unlock(&s_raw.lock);
    CHECK(do_try_poll() == 0);
    CHECK(ctrl_handler(CTRL_C_EVENT) == TRUE && do_try_poll() == TV_SIG_INT);
    CHECK(do_reset(TV_SIG_INT) == 0 && ctrl_handler(CTRL_C_EVENT) == FALSE);
}
#endif

int main(void) {
    tv_thread_t timer;
    tv_cond_init(&finish_cond);
    CHECK(tv_thread_create(&timer, watchdog, NULL, 0) == 0);
    capacity(63);
    capacity(64);
    capacity(65);
    capacity(4099);
    contention();
#ifdef _WIN32
    windows_binding();
#endif
    for (int i = 0; i < 100; i++) race();
    tv_mutex_lock(&finish_lock);
    finished = 1;
    tv_cond_signal(&finish_cond);
    tv_mutex_unlock(&finish_lock);
    tv_thread_join(timer, NULL);
    tv_cond_destroy(&finish_cond);
    puts("signal queue checks passed");
    return 0;
}
