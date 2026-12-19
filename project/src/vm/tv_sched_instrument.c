
#ifdef TV_SCHED_INSTRUMENT

#include "env/process_env.h"
#include "tv_sched_instrument.h"
#include "tv_malloc.h"
#include <stdlib.h>
#include <string.h>
#include <inttypes.h>

void tv_si_init(tv_sched_inst* inst, uint32_t num_workers) {
    memset(inst, 0, sizeof(*inst));
    inst->num_rings = num_workers + 1;
    inst->start_ts = tv_now_ns();
    inst->output_file = NULL;

    char* path = tv_env_get("TV_SCHED_INSTRUMENT_FILE");
    if (path && path[0]) {
        inst->output_file = fopen(path, "w");
        if (!inst->output_file) {
            fprintf(stderr, "[SI] WARNING: could not open %s, using stderr\n", path);
        }
    }

    tv_env_free(path);
    inst->rings = (tv_si_worker_ring*)calloc(inst->num_rings,
                                              sizeof(tv_si_worker_ring));
    if (!inst->rings) {
        fprintf(stderr, "[SI] WARNING: could not allocate %u rings, instrumentation off\n",
                inst->num_rings);
        if (inst->output_file) { fclose(inst->output_file); inst->output_file = NULL; }
        inst->num_rings = 0;
        return;
    }

    for (uint32_t i = 0; i < inst->num_rings; i++) {
        tv_si_ring_init(&inst->rings[i]);
    }
}

void tv_si_destroy(tv_sched_inst* inst) {
    for (uint32_t i = 0; i < inst->num_rings; i++) {
        tv_si_ring_destroy(&inst->rings[i]);
    }
    free(inst->rings);
    inst->rings = NULL;
    inst->num_rings = 0;
    if (inst->output_file && inst->output_file != stderr) {
        fclose(inst->output_file);
    }
    inst->output_file = NULL;
}

static int ev_cmp(const void* a, const void* b) {
    const tv_sched_event* ea = (const tv_sched_event*)a;
    const tv_sched_event* eb = (const tv_sched_event*)b;
    if (ea->ts < eb->ts) return -1;
    if (ea->ts > eb->ts) return  1;
    return 0;
}

static const char* steal_result_name(uint8_t r) {
    switch (r) {
    case TV_SI_STEAL_YES:       return "steal";
    case TV_SI_STEAL_BOUNCED:   return "bounced";
    case TV_SI_STEAL_FAILED:    return "cas_fail";
    default:                    return "unknown";
    }
}

static const char* outcome_name(uint8_t o) {
    switch (o) {
    case TV_SI_OUTCOME_BLOCKED:   return "blocked";
    case TV_SI_OUTCOME_PREEMPT:   return "preempt";
    case TV_SI_OUTCOME_COMPLETED: return "completed";
    case TV_SI_OUTCOME_ERROR:     return "error";
    default:                      return "unknown";
    }
}

static void write_event_json(FILE* out, const tv_sched_event* ev,
                              uint64_t start_ts) {
    uint64_t rel_ts = ev->ts - start_ts;

    switch (ev->ev_type) {
    case TV_SI_EV_STEAL_CHECK:
        fprintf(out,
            "{\"ev\":\"steal_check\",\"ts\":%" PRIu64 ",\"worker\":%u,"
            "\"pid\":%u,\"main_depth\":%u,\"dwell_ns\":%" PRIu64 ","
            "\"prior_chan_ops\":%u,\"schedule_count\":%u,"
            "\"result\":\"%s\"}\n",
            rel_ts, ev->worker_id, ev->pid, ev->data_u32_0,
            ev->data_u64_0, ev->data_u32_1, ev->data_u8_1,
            steal_result_name(ev->data_u8_0));
        break;

    case TV_SI_EV_DISPATCH:
        fprintf(out,
            "{\"ev\":\"dispatch\",\"ts\":%" PRIu64 ",\"worker\":%u,"
            "\"pid\":%u,\"schedule_count\":%u,\"prev_worker\":%u,"
            "\"has_chan_arg\":%u,\"from_main_steal\":%u}\n",
            rel_ts, ev->worker_id, ev->pid, ev->data_u32_0,
            ev->data_u32_1, ev->data_u8_0, ev->data_u8_1);
        break;

    case TV_SI_EV_RUN_OUTCOME:
        fprintf(out,
            "{\"ev\":\"run_outcome\",\"ts\":%" PRIu64 ",\"worker\":%u,"
            "\"pid\":%u,\"run_segment_ns\":%" PRIu64 ","
            "\"total_chan_ops\":%" PRIu64 ",\"outcome\":\"%s\"}\n",
            rel_ts, ev->worker_id, ev->pid, ev->data_u64_0,
            ev->data_u64_1, outcome_name(ev->data_u8_0));
        break;

    case TV_SI_EV_STEAL_OUTCOME:
        fprintf(out,
            "{\"ev\":\"steal_outcome\",\"ts\":%" PRIu64 ",\"worker\":%u,"
            "\"pid\":%u,\"ns_until_first_block\":%" PRIu64 ","
            "\"total_chan_ops\":%" PRIu64 ",\"stolen_from_worker\":%u,"
            "\"outcome\":\"%s\"}\n",
            rel_ts, ev->worker_id, ev->pid, ev->data_u64_0,
            ev->data_u64_1, ev->data_u32_0,
            outcome_name(ev->data_u8_0));
        break;

    case TV_SI_EV_PROC_EXIT:
        fprintf(out,
            "{\"ev\":\"proc_exit\",\"ts\":%" PRIu64 ",\"worker\":%u,"
            "\"pid\":%u,\"total_run_ns\":%" PRIu64 ","
            "\"total_schedule_count\":%u,\"was_stolen\":%u}\n",
            rel_ts, ev->worker_id, ev->pid, ev->data_u64_0,
            ev->data_u32_0, ev->data_u8_0);
        break;
    }
}

void tv_si_flush(tv_sched_inst* inst) {
    FILE* out = inst->output_file ? inst->output_file : stderr;

    uint64_t total = 0;
    for (uint32_t r = 0; r < inst->num_rings; r++) {
        tv_si_worker_ring* ring = &inst->rings[r];
        uint64_t count = ring->write_head;
        if (count > TV_SI_RING_PER_WORKER)
            count = TV_SI_RING_PER_WORKER;
        total += count;
    }

    if (total == 0) {
        fprintf(out, "{\"ev\":\"summary\",\"total_events\":0}\n");
        return;
    }

    tv_sched_event* merged = (tv_sched_event*)TV_MALLOC(total * sizeof(tv_sched_event));
    if (!merged) {
        fprintf(stderr, "[SI] ERROR: could not allocate merge buffer (%"
                PRIu64 " events)\n", total);
        return;
    }

    uint64_t pos = 0;
    for (uint32_t r = 0; r < inst->num_rings; r++) {
        tv_si_worker_ring* ring = &inst->rings[r];
        if (!ring->events) continue;

        uint64_t count = ring->write_head;
        uint64_t start = 0;
        if (count > TV_SI_RING_PER_WORKER) {
            start = count - TV_SI_RING_PER_WORKER;
            count = TV_SI_RING_PER_WORKER;
        }
        for (uint64_t i = 0; i < count; i++) {
            uint64_t idx = (start + i) % TV_SI_RING_PER_WORKER;
            merged[pos++] = ring->events[idx];
        }
    }

    qsort(merged, pos, sizeof(tv_sched_event), ev_cmp);

    for (uint64_t i = 0; i < pos; i++) {
        write_event_json(out, &merged[i], inst->start_ts);
    }

    for (uint32_t r = 0; r < inst->num_rings; r++) {
        if (inst->rings[r].overflow_count > 0) {
            fprintf(out,
                "{\"ev\":\"warning\",\"ring\":%u,\"overflow_count\":%" PRIu64 "}\n",
                r, inst->rings[r].overflow_count);
        }
    }

    fprintf(out, "{\"ev\":\"flush_summary\",\"total_events\":%" PRIu64
            ",\"duration_ns\":%" PRIu64 "}\n",
            pos, tv_now_ns() - inst->start_ts);

    TV_FREE(merged);
    fflush(out);
}

#endif
