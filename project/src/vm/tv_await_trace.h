#ifndef TV_AWAIT_TRACE_H
#define TV_AWAIT_TRACE_H


#include <stdint.h>

#ifdef TV_AWAIT_TRACE

extern int tv_await_trace_enabled;

void tv_trace_ring_record(uint64_t wrapper, uint64_t result,
                          uint8_t state, uint8_t immortal, uint32_t w_pid);
void tv_await_ring_record(uint64_t wrapper, uint8_t path, uint32_t parent_pid);
void tv_deliver_wake_ring_record(uint64_t wrapper, uint32_t child_pid,
                                  uint32_t parent_pid, uint32_t status_reg,
                                  uint32_t exit_status);
void tv_force_wake_ring_record(const char* site, uint32_t target_pid,
                                uint32_t kill_flags, uint32_t old_state,
                                uint32_t target_awaiter_status_reg);

#define TV_TRACE_GETRET(w, r, s, im, p)         tv_trace_ring_record((uint64_t)(uintptr_t)(w), (r), (s), (im), (p))
#define TV_TRACE_AWAIT(w, path, parent_pid)     tv_await_ring_record((uint64_t)(uintptr_t)(w), (path), (parent_pid))
#define TV_TRACE_DW(w, c, p, sr, es)            tv_deliver_wake_ring_record((uint64_t)(uintptr_t)(w), (c), (p), (sr), (es))
#define TV_TRACE_FW(site, t, kf, os, sr)        tv_force_wake_ring_record((site), (t), (kf), (os), (sr))

#else

#define TV_TRACE_GETRET(w, r, s, im, p)     ((void)0)
#define TV_TRACE_AWAIT(w, path, parent_pid) ((void)0)
#define TV_TRACE_DW(w, c, p, sr, es)        ((void)0)
#define TV_TRACE_FW(site, t, kf, os, sr)    ((void)0)

#endif

#endif
