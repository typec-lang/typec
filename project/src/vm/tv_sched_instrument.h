
#ifndef TV_SCHED_INSTRUMENT_H
#define TV_SCHED_INSTRUMENT_H

#include "tv_time.h"
#include <stdint.h>
#include <stdlib.h>
#include <stdio.h>
#include <time.h>

#ifdef TV_SCHED_INSTRUMENT


/* tv_now_ns comes from tv_time.h now. Its macOS arm is this same call, so the
   reading here is unchanged. */


#define TV_SI_EV_STEAL_CHECK    1
#define TV_SI_EV_DISPATCH       2
#define TV_SI_EV_RUN_OUTCOME    3
#define TV_SI_EV_STEAL_OUTCOME  5
#define TV_SI_EV_PROC_EXIT      6

#define TV_SI_OUTCOME_BLOCKED   0
#define TV_SI_OUTCOME_PREEMPT   1
#define TV_SI_OUTCOME_COMPLETED 2
#define TV_SI_OUTCOME_ERROR     3

#define TV_SI_STEAL_YES         1
#define TV_SI_STEAL_BOUNCED     2
#define TV_SI_STEAL_FAILED      4


typedef struct tv_sched_event {
    uint64_t ts;
    uint64_t data_u64_0;
    uint64_t data_u64_1;
    uint32_t ev_type;
    uint32_t worker_id;
    uint32_t pid;
    uint32_t data_u32_0;
    uint32_t data_u32_1;
    uint8_t  data_u8_0;
    uint8_t  data_u8_1;
    uint8_t  _pad[2];
} tv_sched_event;

_Static_assert(sizeof(tv_sched_event) == 48,
               "tv_sched_event must be exactly 48 bytes");


#define TV_SI_RING_PER_WORKER (1 << 17)

typedef struct tv_si_worker_ring {
    tv_sched_event* events;
    uint64_t write_head;
    uint64_t overflow_count;
} tv_si_worker_ring;

typedef struct tv_sched_inst {
    tv_si_worker_ring *rings;
    uint32_t          num_rings;
    uint64_t          start_ts;
    FILE*             output_file;
} tv_sched_inst;


static inline void tv_si_ring_init(tv_si_worker_ring* ring) {
    ring->events = (tv_sched_event*)calloc(TV_SI_RING_PER_WORKER,
                                            sizeof(tv_sched_event));
    ring->write_head = 0;
    ring->overflow_count = 0;
}

static inline void tv_si_ring_destroy(tv_si_worker_ring* ring) {
    free(ring->events);
    ring->events = NULL;
}

static inline void tv_si_ring_push(tv_si_worker_ring* ring,
                                    const tv_sched_event* ev) {
    if (!ring->events) return;
    uint64_t idx = ring->write_head % TV_SI_RING_PER_WORKER;
    ring->events[idx] = *ev;
    ring->write_head++;
    if (ring->write_head > TV_SI_RING_PER_WORKER)
        ring->overflow_count =
            ring->write_head - TV_SI_RING_PER_WORKER;
}


void tv_si_init(tv_sched_inst* inst, uint32_t num_workers);

void tv_si_destroy(tv_sched_inst* inst);

void tv_si_flush(tv_sched_inst* inst);


#define TV_SI(x) x

#else

#define TV_SI(x)

#endif

#endif
