#ifndef TV_STDSIGNAL_QUEUE_H
#define TV_STDSIGNAL_QUEUE_H

#include <errno.h>
#include "tv_thread.h"

#define SIG_RING_CAP 64

typedef struct {
    tv_mutex_t lock;
    tv_cond_t ready;
    unsigned first, count;
    uint64_t ring[SIG_RING_CAP];
} signal_queue;

static inline void signal_queue_init(signal_queue *q) {
    tv_mutex_init(&q->lock);
    tv_cond_init(&q->ready);
    q->first = q->count = 0;
}

static inline void signal_queue_destroy(signal_queue *q) {
    tv_cond_destroy(&q->ready);
    tv_mutex_destroy(&q->lock);
}

static inline void signal_queue_reset(signal_queue *q) {
    tv_mutex_lock(&q->lock);
    q->first = q->count = 0;
    tv_mutex_unlock(&q->lock);
}

static inline int signal_queue_push(signal_queue *q, uint64_t entry, int console) {
    if (console) {
#ifdef _WIN32
        if (!TryAcquireSRWLockExclusive(&q->lock)) return -EAGAIN;
#else
        if (pthread_mutex_trylock(&q->lock) != 0) return -EAGAIN;
#endif
    } else {
        tv_mutex_lock(&q->lock);
    }
    q->ring[(q->first + q->count) % SIG_RING_CAP] = entry;
    if (q->count == SIG_RING_CAP)
        q->first = (q->first + 1) % SIG_RING_CAP;
    else
        q->count++;
    tv_cond_signal(&q->ready);
    tv_mutex_unlock(&q->lock);
    return 0;
}

static inline int signal_queue_take(signal_queue *q, uint64_t *entry, int wait) {
    tv_mutex_lock(&q->lock);
    while (wait && !q->count) tv_cond_wait(&q->ready, &q->lock);
    if (!q->count) {
        tv_mutex_unlock(&q->lock);
        return -EAGAIN;
    }
    *entry = q->ring[q->first];
    q->first = (q->first + 1) % SIG_RING_CAP;
    q->count--;
    tv_mutex_unlock(&q->lock);
    return 0;
}

#endif
