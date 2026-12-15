
#include "tv_kill.h"
#include "tv_malloc.h"
#include "tv_process.h"
#include "tv_channel.h"
#include "tv_scheduler.h"
#include "tv_runtime.h"
#include "tv_debug.h"
#include "tv_await_trace.h"
#include <stdlib.h>
#include <stdio.h>
#include <stdatomic.h>

#include <assert.h>


static void force_wake_if_blocked(tv_process* target, tv_runtime* rt) {
    tv_packed_state_t old = tv_ps_load(&target->packed_state);
    TV_DBG("[DBG][link] force_wake pid=%u state=%u\n", target->pid, ps_state(old));

    {
        if (tv_ps_recover_if_killed(&target->packed_state, TV_PROC_WAITING_CHAN, false, NULL)) {
            tv_channel* ch = atomic_load_explicit(&target->blocked_channel,
                                                  memory_order_relaxed);
            TV_STAT_INC(rt, force_wakes);
            TV_DBG("[DBG][link] force_wake pid=%u WAITING_CHAN->READY, submitting\n", target->pid);
            if (ch) {
                chan_lock(ch);
                if (atomic_load_explicit(&target->blocked_channel,
                                         memory_order_relaxed) == ch) {
                    uint32_t g_pid = target->pid;
                    tv_wait_queue* q = atomic_load_explicit(
                        &target->blocked_queue, memory_order_relaxed);
                    wq_remove_node(q, &target->inline_wait_node, rt);
                    atomic_store_explicit(&target->blocked_channel,
                                          (tv_channel*)NULL,
                                          memory_order_relaxed);
                    atomic_store_explicit(&target->blocked_queue,
                                          (tv_wait_queue*)NULL,
                                          memory_order_relaxed);
                    tv_pid_ref_dec(rt, g_pid);
                }
                chan_unlock(ch);
            }
            tv_scheduler_submit(&rt->scheduler, target);
            return;
        }
    }
    old = tv_ps_load(&target->packed_state);
    if (ps_kill_flags(old) & TV_KILL_FATAL) {
        {
            tv_pid_entry* pe = &rt->pid_table.entries[target->pid];
            atomic_fetch_add_explicit(&pe->io_gen, 1, memory_order_release);
        }
        {
            bool woke_fd = tv_ps_claim(&target->packed_state, TV_PROC_WAITING_FD,
                                       TV_PROC_READY, false, &old);
            if (woke_fd) {
                TV_STAT_INC(rt, force_wakes);
                TV_DBG("[DBG][link] force_wake pid=%u WAITING_FD->READY, submitting\n", target->pid);
                tv_scheduler_submit(&rt->scheduler, target);
            } else {
                TV_DBG("[DBG][link] force_wake pid=%u no CAS match, state=%u (will check at safepoint)\n",
                        target->pid, ps_state(old));
            }
        }
    }
    {
        bool woke_join = tv_ps_recover_if_killed(&target->packed_state, TV_PROC_WAITING_JOIN,
                                                 true, &old);
        if (woke_join) {
            TV_STAT_INC(rt, force_wakes);
            TV_DBG("[DBG][link] force_wake pid=%u WAITING_JOIN->READY, submitting\n", target->pid);
            TV_TRACE_FW("FW_JOIN", target->pid,
                        ps_kill_flags(old), (uint32_t)ps_state(old), 0);
            tv_scheduler_submit(&rt->scheduler, target);
            return;
        }
    }
}


void tv_proc_kill(tv_process* target, uint8_t exit_status, tv_runtime* rt) {
    atomic_store_explicit(&target->exit_status, exit_status,
                          memory_order_relaxed);
    tv_ps_or_kill_flags(&target->packed_state, TV_KILL_FATAL);
    force_wake_if_blocked(target, rt);
}
