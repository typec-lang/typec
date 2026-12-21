

#include "env/process_env.h"
#include "tv_channel.h"
#include "tv_malloc.h"
#include "tv_process.h"
#include "tv_adopt.h"
#include "tv_scheduler.h"
#include "tv_runtime.h"
#include "tv_debug.h"
#include "tv_spec_assert.h"
#include "tvobj.h"
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>


_Thread_local tv_wait_node*    tv_tl_node_freelist = NULL;
_Thread_local uint32_t         tv_tl_node_count    = 0;
_Thread_local tv_select_token* tv_tl_token_cache   = NULL;

#define TV_TL_CHAN_CACHE_MAX 8
static _Thread_local tv_channel* tv_tl_chan_freelist = NULL;
static _Thread_local uint32_t    tv_tl_chan_count    = 0;

static inline tv_channel* chan_cache_get_next(tv_channel* ch) {
    return (tv_channel*)(uintptr_t)atomic_load_explicit(
        &ch->receivers.head, memory_order_relaxed);
}
static inline void chan_cache_set_next(tv_channel* ch, tv_channel* next) {
    atomic_store_explicit(&ch->receivers.head,
        (tv_wait_node*)(uintptr_t)next, memory_order_relaxed);
}

#ifdef TV_DEBUG_COUNTERS
static _Atomic uint64_t dbg_claim_lost = 0;
static _Atomic uint64_t dbg_claim_success = 0;
static _Atomic uint64_t dbg_claim_stale_running = 0;
static _Atomic uint64_t dbg_claim_stale_token = 0;
static _Atomic uint64_t dbg_claim_self_recover = 0;
static _Atomic uint64_t dbg_toctou_restart = 0;
static _Atomic uint64_t dbg_select_fast_ready = 0;
static _Atomic uint64_t dbg_select_slow_enter = 0;
static _Atomic uint64_t dbg_select_slow_ready = 0;
static _Atomic uint64_t dbg_select_slow_blocked = 0;
static _Atomic uint64_t dbg_send_ok = 0;
static _Atomic uint64_t dbg_send_casfail_ok = 0;
static _Atomic uint64_t dbg_send_blocked = 0;
static _Atomic uint64_t dbg_recv_blocked = 0;
static _Atomic uint64_t dbg_gpin_park = 0;

typedef struct {
    _Atomic uintptr_t ch_ptr;
    _Atomic uint64_t send_ok;
    _Atomic uint64_t send_blocked;
} dbg_chan_slot;

#define DBG_CHAN_SLOTS 8
static dbg_chan_slot dbg_chan_slots[DBG_CHAN_SLOTS];

static inline dbg_chan_slot* dbg_chan_slot_get(tv_channel* ch) {
    uintptr_t ptr = (uintptr_t)ch;
    for (uint32_t i = 0; i < DBG_CHAN_SLOTS; i++) {
        uintptr_t cur = atomic_load_explicit(&dbg_chan_slots[i].ch_ptr,
                                             memory_order_relaxed);
        if (cur == ptr)
            return &dbg_chan_slots[i];
        if (cur == 0) {
            uintptr_t exp = 0;
            if (atomic_compare_exchange_strong_explicit(
                    &dbg_chan_slots[i].ch_ptr, &exp, ptr,
                    memory_order_relaxed, memory_order_relaxed))
                return &dbg_chan_slots[i];
            if (exp == ptr)
                return &dbg_chan_slots[i];
        }
    }
    return NULL;
}
#endif

static void tv_message_cache_drain(void);
static void tv_message_pool_release(struct tv_message_pool* pool);

void tv_tl_select_cache_drain(void) {
    tv_message_cache_drain();
    while (tv_tl_node_freelist) {
        tv_wait_node* next = tv_tl_node_freelist->next;
        TV_FREE(tv_tl_node_freelist);
        tv_tl_node_freelist = next;
    }
    tv_tl_node_count = 0;
    if (tv_tl_token_cache) {
        TV_FREE(tv_tl_token_cache);
        tv_tl_token_cache = NULL;
    }
    while (tv_tl_chan_freelist) {
        tv_channel* ch = tv_tl_chan_freelist;
        tv_tl_chan_freelist = chan_cache_get_next(ch);
        tv_fastlock_destroy(&ch->lock);
        TV_FREE(ch);
    }
    tv_tl_chan_count = 0;
}



void tv_wait_node_consume(tv_wait_node* node) {
    tv_runtime* rt = (tv_runtime*)node->process->core.runtime;
    uint32_t pid_local = node->process->pid;
    tv_wait_node_free(node);
    tv_pid_ref_dec(rt, pid_local);
}

static inline void slot_capture_export(tv_channel_slot* slot,
                                       tv_process* sender) {
    slot->export_generation = 0;
    slot->export_control = NULL;
    if (slot->export_handle && slot->export_handle != TV_EXPORT_HANDLE_CHAN)
        slot->export_control = tv_export_capture_owner_lease(
            &sender->export_table, slot->export_handle,
            &slot->export_generation);
}

static inline void node_capture_export(tv_wait_node* node,
                                       tv_process* sender) {
    node->export_generation = 0;
    node->export_control = NULL;
    if (node->export_handle && node->export_handle != TV_EXPORT_HANDLE_CHAN)
        node->export_control = tv_export_capture_owner_lease(
            &sender->export_table, node->export_handle,
            &node->export_generation);
}

static inline void release_export_lease(tv_export_table* fallback,
                                        tv_export_control* control,
                                        uint32_t handle,
                                        uint32_t generation) {
    if (control) {
        tv_export_release_control(control, handle, generation);
        tv_export_control_release(control);
    } else {
        tv_export_clear(fallback, handle);
    }
}

void wq_push(tv_wait_queue* q, tv_wait_node* node) {
    node->next = NULL;
    node->prev = q->tail;
    if (q->tail) {
        q->tail->next = node;
    } else {
        atomic_store_explicit(&q->head, node, memory_order_release);
        q->tail = node;
        TV_DBG_HOT("[DBG][chan] wq_push q=%p node=%p proc_pid=%u select=%d head=%p tail=%p\n",
                (void*)q, (void*)node, node->process ? node->process->pid : 0,
                node->select_token != NULL,
                (void*)atomic_load_explicit(&q->head, memory_order_relaxed),
                (void*)q->tail);
        return;
    }
    q->tail = node;
    TV_DBG_HOT("[DBG][chan] wq_push q=%p node=%p proc_pid=%u select=%d head=%p tail=%p\n",
            (void*)q, (void*)node, node->process ? node->process->pid : 0,
            node->select_token != NULL,
            (void*)atomic_load_explicit(&q->head, memory_order_relaxed),
            (void*)q->tail);
}

tv_wait_node* wq_pop(tv_wait_queue* q) {
    TV_DBG_HOT("[DBG][chan] wq_pop q=%p head=%p\n", (void*)q,
            (void*)atomic_load_explicit(&q->head, memory_order_relaxed));
    for (;;) {
        tv_wait_node* node = atomic_load_explicit(&q->head, memory_order_relaxed);
        if (!node) break;
        tv_wait_node* next = node->next;
        atomic_store_explicit(&q->head, next, memory_order_release);
        if (next) next->prev = NULL;
        if (!next) q->tail = NULL;

        if (!node->select_token && node->process) {   /* a `when` body queued without waiting has no
                                                       * process (tv_mailbox.c, tv_mb_post_overflow) */
            uint8_t st = ps_state(tv_ps_load(&node->process->packed_state));
            if (st != TV_PROC_WAITING_CHAN) {
                TV_DBG("[DBG][chan] wq_pop skip force-woken pid=%u state=%u\n",
                        node->process->pid, st);
                if (node->is_inline
                    && atomic_load_explicit(&node->process->blocked_channel,
                                            memory_order_relaxed)) {
                    atomic_store_explicit(&node->process->blocked_channel,
                                          (tv_channel*)NULL,
                                          memory_order_relaxed);
                    atomic_store_explicit(&node->process->blocked_queue,
                                          (tv_wait_queue*)NULL,
                                          memory_order_relaxed);
                }
                if (node->export_handle == TV_EXPORT_HANDLE_CHAN) {
                    tv_channel* inner = (tv_channel*)node->value.ptr;
                    tv_channel_release(inner,
                        (tv_runtime*)node->process->core.runtime);
                } else if (node->export_handle) {
                    tv_pid_ref_dec((tv_runtime*)node->process->core.runtime,
                                   node->sender_pid);
                    release_export_lease(&node->process->export_table,
                                         node->export_control,
                                         node->export_handle,
                                         node->export_generation);
                } else if (node->sender_pid == TV_CHAN_ARENA || node->sender_pid == TV_CHAN_VALUE) {
                    tv_message_drop((void*)node->value.ptr);
                } else if (node->sender_pid == TV_CHAN_IMAGE) {
                    tv_closure_image_free((void*)node->value.ptr);
                }
                tv_wait_node_consume(node);
                continue;
            }
        }

        if (node->select_token) {
            tv_select_token* tok = node->select_token;

            uint32_t proc_gen = ps_select_gen(tv_ps_load(&node->process->packed_state));
            if (node->select_gen != proc_gen) {
                TV_DBG("[DBG][chan] wq_pop stale-gen pid=%u node_gen=%u proc_gen=%u\n",
                        node->process->pid, node->select_gen, proc_gen);
                tv_select_token_release(tok);
                tv_wait_node_consume(node);
                continue;
            }

            uint64_t cur_epoch = atomic_load_explicit(&tok->epoch,
                                                       memory_order_relaxed);
            if (node->token_epoch != cur_epoch) {
                TV_DBG("[DBG][chan] wq_pop stale-epoch pid=%u node_epoch=%llu cur_epoch=%llu\n",
                        node->process->pid, (unsigned long long)node->token_epoch,
                        (unsigned long long)cur_epoch);
                tv_select_token_release(tok);
                tv_wait_node_consume(node);
                continue;
            }

            int32_t w = atomic_load(&tok->winner);
            if (w >= 0) {
                TV_DBG("[DBG][chan] wq_pop already-won pid=%u winner=%d case=%u\n",
                        node->process->pid, w, node->case_index);
                tv_select_token_release(tok);
                tv_wait_node_consume(node);
                continue;
            }
        }

        if (node->is_inline
            && atomic_load_explicit(&node->process->blocked_channel,
                                    memory_order_relaxed)) {
            atomic_store_explicit(&node->process->blocked_channel,
                                  (tv_channel*)NULL, memory_order_relaxed);
            atomic_store_explicit(&node->process->blocked_queue,
                                  (tv_wait_queue*)NULL, memory_order_relaxed);
        }
        TV_DBG_HOT("[DBG][chan] wq_pop returning node=%p pid=%u select=%d\n",
                (void*)node, node->process->pid, node->select_token != NULL);
        return node;
    }
    TV_DBG_HOT("[DBG][chan] wq_pop returning NULL (empty)\n");
    return NULL;
}

static void wait_node_release(tv_wait_node* node) {
    if (node->export_handle && node->export_handle != TV_EXPORT_HANDLE_CHAN) {
        tv_export_control_release(node->export_control);
        node->export_control = NULL;
        tv_pid_ref_dec((tv_runtime*)node->process->core.runtime,
                       node->sender_pid);
    }
    tv_wait_node_consume(node);
}

void wq_remove_node(tv_wait_queue* q, tv_wait_node* node,
                     struct tv_runtime* rt) {
    if (node->prev)
        node->prev->next = node->next;
    else
        atomic_store_explicit(&q->head, node->next, memory_order_release);
    if (node->next)
        node->next->prev = node->prev;
    else
        q->tail = node->prev;

    if (node->export_handle == TV_EXPORT_HANDLE_CHAN) {
        tv_channel_release((tv_channel*)node->value.ptr, rt);
    } else if (node->export_handle) {
        tv_pid_ref_dec(rt, node->sender_pid);
        release_export_lease(&node->process->export_table, node->export_control,
                             node->export_handle, node->export_generation);
        node->export_control = NULL;
    } else if ((node->sender_pid == TV_CHAN_ARENA || node->sender_pid == TV_CHAN_VALUE)) {
        tv_message_drop((void*)node->value.ptr); node->sender_pid = 0;
    } else if (node->sender_pid == TV_CHAN_IMAGE) {   /* an unsent closure image: nobody will build it */
        tv_closure_image_free((void*)node->value.ptr);
        node->sender_pid = 0;
    }

    node->prev = NULL;
    node->next = NULL;
}

static void wq_remove_select_attempt(tv_wait_queue* q,
                                     struct tv_process* proc,
                                     tv_select_token* token,
                                     struct tv_runtime* rt) {
    tv_wait_node* prev = NULL;
    tv_wait_node* cur = q->head;

    while (cur) {
        if (cur->process != proc || cur->select_token != token) {
            prev = cur;
            cur = cur->next;
            continue;
        }

        tv_wait_node* next = cur->next;
        if (prev)
            prev->next = next;
        else
            atomic_store_explicit(&q->head, next, memory_order_release);
        if (next)
            next->prev = prev;
        if (cur == q->tail)
            q->tail = prev;

        tv_select_token_release(cur->select_token);
        tv_wait_node_consume(cur);
        cur = next;
    }
}

void tv_select_sweep_attempt(tv_select_ctx* ctx, struct tv_process* proc,
                             tv_select_token* token, struct tv_runtime* rt) {
    for (uint32_t i = 0; i < ctx->num_cases; i++) {
        tv_channel* ch = ctx->cases[i].channel;
        chan_lock(ch);
        wq_remove_select_attempt(&ch->senders, proc, token, rt);
        wq_remove_select_attempt(&ch->receivers, proc, token, rt);
        chan_unlock(ch);
    }
}


int chan_try_claim_select(tv_wait_node* node, tv_channel* ch,
                          struct tv_process** woken_out) {
    tv_select_token* tok = node->select_token;
    struct tv_process* proc = node->process;
    *woken_out = NULL;

    TV_DBG("[DBG][select] claim_select ENTER pid=%u ch=%p case=%u tok=%p\n",
            proc->pid, (void*)ch, node->case_index, (void*)tok);

    int32_t expected = -1;
    if (!atomic_compare_exchange_strong(&tok->winner, &expected,
                                         (int32_t)node->case_index)) {
#ifdef TV_DEBUG_COUNTERS
        atomic_fetch_add_explicit(&dbg_claim_lost, 1, memory_order_relaxed);
#endif
        TV_DBG("[DBG][select] claim_select LOST winner_cas pid=%u expected=%d actual=%d case=%u\n",
                proc->pid, -1, expected, node->case_index);
        tv_select_token_release(tok);
        tv_wait_node_consume(node);
        return 1;
    }
    TV_SPEC_LINPT(SPEC_SEND_HANDOFF_SEL);
    TV_SPEC_POST(SPEC_SEND_HANDOFF_SEL,
        atomic_load_explicit(&tok->winner, memory_order_relaxed) == (int32_t)node->case_index);
    TV_CHAOS_YIELD();
    TV_DBG("[DBG][select] claim_select WON winner_cas pid=%u case=%u\n",
            proc->pid, node->case_index);

    uint32_t cached_gen = node->select_gen;
    uint8_t st = 0;
    tv_ps_select_claim claim = tv_ps_claim_select(&proc->packed_state, cached_gen,
                                                  (uintptr_t)tok, &st);
    switch (claim) {
    case TV_PS_SELECT_STALE_GEN:
        TV_DBG("[DBG][select] claim_select STALE_GEN pid=%u cached=%u\n",
                proc->pid, cached_gen);
        tv_select_token_release(tok);
        tv_wait_node_consume(node);
        return 1;
    case TV_PS_SELECT_NOT_WAITING_SELF:
#ifdef TV_DEBUG_COUNTERS
        atomic_fetch_add_explicit(&dbg_claim_self_recover, 1,
                                  memory_order_relaxed);
#endif
        TV_DBG("[DBG][select] claim_select STATE_CAS_FAIL_SELF_RECOVER pid=%u actual_state=%u case=%u — keeping winner, no submit\n",
                proc->pid, st, node->case_index);
        *woken_out = NULL;
        tv_select_token_release(tok);
        tv_wait_node_consume(node);
        return 0;
    case TV_PS_SELECT_NOT_WAITING:
        if (st == TV_PROC_RUNNING || st == TV_PROC_READY) {
#ifdef TV_DEBUG_COUNTERS
            atomic_fetch_add_explicit(&dbg_claim_stale_running, 1,
                                      memory_order_relaxed);
#endif
            TV_DBG("[DBG][select] claim_select STATE_CAS_FAIL_STALE_RUNNING pid=%u actual_state=%u case=%u tok=%p\n",
                    proc->pid, st, node->case_index, (void*)tok);
        } else {
            TV_DBG("[DBG][select] claim_select STATE_CAS_FAIL pid=%u actual_state=%u case=%u (stale)\n",
                    proc->pid, st, node->case_index);
        }
        tv_select_token_release(tok);
        tv_wait_node_consume(node);
        return 1;
    case TV_PS_SELECT_STALE_TOKEN:
#ifdef TV_DEBUG_COUNTERS
        atomic_fetch_add_explicit(&dbg_claim_stale_token, 1,
                                  memory_order_relaxed);
#endif
        TV_DBG("[DBG][select] claim_select STALE_TOKEN pid=%u tok=%p\n",
                proc->pid, (void*)tok);
        tv_select_token_release(tok);
        tv_wait_node_consume(node);
        return 1;
    case TV_PS_SELECT_WON:
        break;
    }

    TV_DBG("[DBG][select] claim_select STATE_CAS_OK pid=%u WAITING_CHAN->READY case=%u\n",
            proc->pid, node->case_index);


#ifdef TV_DEBUG_COUNTERS
    atomic_fetch_add_explicit(&dbg_claim_success, 1, memory_order_relaxed);
#endif
    TV_DBG("[DBG][select] claim_select SUCCESS pid=%u case=%u\n", proc->pid, node->case_index);
    *woken_out = proc;
    tv_select_token_release(tok);
    tv_wait_node_consume(node);
    return 0;
}


tv_channel* tv_channel_create(size_t capacity) {
    tv_channel* ch = NULL;

    if (tv_tl_chan_freelist) {
        ch = tv_tl_chan_freelist;
        tv_tl_chan_freelist = chan_cache_get_next(ch);
        tv_tl_chan_count--;
        memset(ch, 0, sizeof(tv_channel));
    } else {
        ch = TV_CALLOC(1, sizeof(tv_channel));
        if (!ch) {
            fprintf(stderr, "FATAL: tv_channel_create: calloc failed\n");
            abort();
        }
    }
    atomic_store_explicit(&ch->send_worker, TV_CHAN_WORKER_NONE, memory_order_relaxed);
    atomic_store_explicit(&ch->recv_worker, TV_CHAN_WORKER_NONE, memory_order_relaxed);

    atomic_store(&ch->refcount, 1);

    if (capacity > 0) {
        size_t pow2 = 2;
        while (pow2 < capacity) pow2 <<= 1;
        ch->capacity = capacity;
        ch->mask = pow2 - 1;
        ch->buffer = TV_CALLOC(pow2, sizeof(tv_channel_slot));
        if (!ch->buffer) {
            fprintf(stderr, "FATAL: tv_channel_create: buffer calloc failed\n");
            abort();
        }
    } else {
        ch->capacity = 0;
        ch->mask = 0;
    }
    ch->send_limit = ch->capacity;   /* reserved starts at 0 */
    tv_fastlock_init(&ch->lock);
    return ch;
}

void tv_chan_slots_drop(struct tv_runtime* rt, tv_channel_slot* slots, size_t n) {
    for (size_t i = 0; i < n; i++) {
        tv_channel_slot* slot = &slots[i];
        if (slot->export_handle == TV_EXPORT_HANDLE_CHAN) {
            if (rt) tv_channel_release((tv_channel*)slot->value.ptr, rt);
        } else if (slot->export_handle) {
            if (!rt) continue;
            tv_process* sender = tv_pid_lookup_exact_live(&rt->pid_table, slot->sender_pid);
            if (slot->export_control) {
                tv_export_release_control(slot->export_control,
                                          slot->export_handle,
                                          slot->export_generation);
                tv_export_control_release(slot->export_control);
            } else if (sender) {
                tv_export_clear(&sender->export_table, slot->export_handle);
            }
            tv_pid_ref_dec(rt, slot->sender_pid);
        } else if ((slot->sender_pid == TV_CHAN_ARENA || slot->sender_pid == TV_CHAN_VALUE)) {
            tv_message_drop((void*)slot->value.ptr);
        } else if (slot->sender_pid == TV_CHAN_IMAGE) {          /* never received */
            tv_closure_image_free((void*)slot->value.ptr);
        }
    }
}

void tv_channel_release(tv_channel* ch, struct tv_runtime* rt) {
    if (atomic_fetch_sub(&ch->refcount, 1) == 1) {
        if (rt) TV_STAT_INC((tv_runtime*)rt, channels_destroyed);
        {
            size_t h = atomic_load_explicit(&ch->head, memory_order_relaxed);
            size_t t = atomic_load_explicit(&ch->tail, memory_order_relaxed);
            if (ch->buffer && t > h && rt) {
                while (h < t) {
                    tv_chan_slots_drop(rt, &ch->buffer[h & ch->mask], 1);
                    h++;
                }
            }
        }
        if (ch->mb) {
            while (ch->senders.head) {                 /* bodies queued without waiting, never moved in */
                tv_wait_node* node = wq_pop(&ch->senders);
                if (!node) break;
                if (!node->process) tv_mb_drop_overflow_node(ch, rt, node);
            }
            tv_mailbox_destroy(ch->mb, rt);
            ch->mb = NULL;
        }
        TV_FREE(ch->buffer);
        tv_message_pool_release(atomic_load_explicit(&ch->message_pool, memory_order_relaxed));
        if (tv_tl_chan_count < TV_TL_CHAN_CACHE_MAX) {
            chan_cache_set_next(ch, tv_tl_chan_freelist);
            tv_tl_chan_freelist = ch;
            tv_tl_chan_count++;
        } else {
            tv_fastlock_destroy(&ch->lock);
            TV_FREE(ch);
        }
    }
}


#if defined(__GNUC__) || defined(__clang__)
__attribute__((always_inline))
#endif
static inline int send_regular_locked(tv_channel* ch, struct tv_process* sender,
                                      tv_reg value, uint32_t export_handle,
                                      uint8_t status_reg, uint32_t nb);

int tv_channel_send(tv_channel* ch, struct tv_process* sender,
                    tv_reg value, uint32_t export_handle, uint8_t status_reg) {
#ifndef TV_DEBUG_TRACE
    /* Plain values carry no ownership or null tags. A waiting receiver
     * has priority and send_limit already excludes reserved slots. Keep
     * the lock across the fallback so close and select cannot interleave. */
    if (ch && !ch->mb && !export_handle) {
        tv_check_pending_adoption(&sender->core);
        chan_lock(ch);
        atomic_store_explicit(&ch->send_worker, sender->current_worker_id, memory_order_relaxed);
        size_t h = atomic_load_explicit(&ch->head, memory_order_relaxed);
        size_t t = atomic_load_explicit(&ch->tail, memory_order_relaxed);
        if (!ch->closed && !ch->receivers.head && (t - h) < ch->send_limit) {
            ch->buffer[t & ch->mask] = (tv_channel_slot){ .value = value };
            atomic_store_explicit(&ch->tail, t + 1, memory_order_relaxed);
            chan_unlock(ch);
#ifdef TV_DEBUG_COUNTERS
            atomic_fetch_add_explicit(&dbg_send_ok, 1, memory_order_relaxed);
#endif
            return TV_CHAN_OK;
        }
        return send_regular_locked(ch, sender, value, 0, status_reg, 0);
    }
#endif
    return tv_channel_send_nb(ch, sender, value, export_handle, status_reg, 0);
}

int tv_channel_send_nb(tv_channel* ch, struct tv_process* sender,
                       tv_reg value, uint32_t export_handle, uint8_t status_reg,
                       uint32_t nb) {
    if (!ch) {
        fprintf(stderr, "FATAL: %s: NULL channel handle (typec invariant violated)\n", __func__);
        abort();
    }
    TV_DBG_HOT("[DBG][chan] send ENTER pid=%u ch=%p val=%llu export=%u\n",
            sender->pid, (void*)ch, (unsigned long long)value.u64, export_handle);
    tv_check_pending_adoption(&sender->core);

    if (ch->mb) {
        /* the ring takes it without the lock; full, a bounded wait for an owner running
         * elsewhere, then the channel's own park below */
        struct tv_process* w = NULL;
        int r = tv_mb_post(ch, sender, value, export_handle, nb, 0, 0, NULL);
        if (r == TV_CHAN_FULL && sender->in_body) {
            /* a `when` body never waits: the body is queued with the parked senders instead */
            r = tv_mb_post_overflow(ch, sender, value, export_handle, nb);
            if (r == TV_CHAN_CLOSED) {
                if (export_handle && export_handle != TV_EXPORT_HANDLE_CHAN) tv_export_clear(&sender->export_table, export_handle);
                else if (!export_handle && nb == TV_CHAN_IMAGE) tv_closure_image_free((void*)value.ptr);
                else if (!export_handle && (nb == TV_CHAN_ARENA || nb == TV_CHAN_VALUE)) tv_message_drop((void*)value.ptr);
            }
            return r;
        }
        uint16_t rw = atomic_load_explicit(&ch->recv_worker, memory_order_relaxed);
        if (r == TV_CHAN_FULL && rw != sender->current_worker_id && rw != TV_CHAN_WORKER_NONE) {
            /* a few tries, further and further apart: the slot a full ring's tail points at is
             * the one the owner is taking, and readers of it slow the owner down */
            for (int i = 0; i < TV_CHAN_BACKOFF && r == TV_CHAN_FULL; i++) {
                for (int k = 0; k < (1 << i); k++) tv_cpu_pause();
                r = tv_mb_post(ch, sender, value, export_handle, nb, 0, 0, NULL);
            }
        }
        if (r == TV_CHAN_CLOSED) {
            if (export_handle && export_handle != TV_EXPORT_HANDLE_CHAN) tv_export_clear(&sender->export_table, export_handle);
            else if (!export_handle && nb == TV_CHAN_IMAGE) tv_closure_image_free((void*)value.ptr);
            else if (!export_handle && (nb == TV_CHAN_ARENA || nb == TV_CHAN_VALUE)) tv_message_drop((void*)value.ptr);
            return TV_CHAN_CLOSED;
        }
        if (r != TV_CHAN_FULL) return r;
        chan_lock(ch);
        if (ch->closed) {
            chan_unlock(ch);
            if (export_handle && export_handle != TV_EXPORT_HANDLE_CHAN) tv_export_clear(&sender->export_table, export_handle);
            else if (!export_handle && nb == TV_CHAN_IMAGE) tv_closure_image_free((void*)value.ptr);
            else if (!export_handle && (nb == TV_CHAN_ARENA || nb == TV_CHAN_VALUE)) tv_message_drop((void*)value.ptr);
            return TV_CHAN_CLOSED;
        }
        r = tv_mb_post(ch, sender, value, export_handle, nb, 1, 0, &w);
        if (r != TV_CHAN_FULL) {
            chan_unlock(ch);
            if (w) {
                if (sender->core.current_worker) {
                    if (tv_scheduler_handoff_local(sender->core.current_worker, w))
                        tv_scheduler_notify_work(sender->core.current_worker->scheduler);
                } else {
                    tv_scheduler_submit(w->core.scheduler, w);
                }
            }
            return r;
        }
        /* park as a sender (the channel's own node), then one more look at the ring with the
         * node visible: the fence pairs with the owner's seq_cst take, so either the owner
         * sees the node or the sender sees the room (tv_mailbox.c) */
        if (ps_kill_flags(tv_ps_load(&sender->packed_state)) & TV_KILL_FATAL) {
            chan_unlock(ch);
            return TV_CHAN_KILLED;
        }
        tv_runtime* rt = (tv_runtime*)sender->core.runtime;
        value = tv_chan_image_kept(value, export_handle, nb);     /* the node outlives the scratch */
        tv_wait_node* node = &sender->inline_wait_node;
        node->process = sender;
        node->value = value;
        node->export_handle = export_handle;
        node_capture_export(node, sender);
        node->status_reg = status_reg;
        node->sender_pid = (export_handle && export_handle != TV_EXPORT_HANDLE_CHAN) ? sender->pid : nb;
        if (export_handle && export_handle != TV_EXPORT_HANDLE_CHAN) tv_pid_ref_inc(&rt->pid_table, sender->pid);
        node->select_token = NULL;
        node->is_inline = 1;
        node->next = NULL;
        atomic_store_explicit(&sender->blocked_channel, ch, memory_order_relaxed);
        atomic_store_explicit(&sender->blocked_queue, &ch->senders, memory_order_relaxed);
        tv_pid_ref_inc(&rt->pid_table, sender->pid);
        if (!tv_ps_park(&sender->packed_state, TV_PROC_WAITING_CHAN)) {
            wait_node_release(node);
            atomic_store_explicit(&sender->blocked_channel, (tv_channel*)NULL, memory_order_relaxed);
            atomic_store_explicit(&sender->blocked_queue, (tv_wait_queue*)NULL, memory_order_relaxed);
            chan_unlock(ch);
            return TV_CHAN_KILLED;
        }
        wq_push(&ch->senders, node);
        atomic_thread_fence(memory_order_seq_cst);
        r = tv_mb_post(ch, sender, value, export_handle, nb, 1, 1, &w);   /* the node's pin goes with the slot */
        if (r != TV_CHAN_FULL) {
            /* room appeared meanwhile and the message is in: the node goes, and the park is
             * taken back unless a killer already owns the wake (then it runs the process) */
            node->sender_pid = 0;                             /* the ring owns the image now */
            node->export_handle = 0;
            wq_remove_node(&ch->senders, node, rt);
            atomic_store_explicit(&sender->blocked_channel, (tv_channel*)NULL, memory_order_relaxed);
            atomic_store_explicit(&sender->blocked_queue, (tv_wait_queue*)NULL, memory_order_relaxed);
            tv_pid_ref_dec(rt, sender->pid);
            int own = tv_ps_wake(&sender->packed_state, TV_PROC_WAITING_CHAN);
            if (own) tv_ps_dispatch(&sender->packed_state);
            chan_unlock(ch);
            if (w) {
                if (sender->core.current_worker) {
                    if (tv_scheduler_handoff_local(sender->core.current_worker, w))
                        tv_scheduler_notify_work(sender->core.current_worker->scheduler);
                } else {
                    tv_scheduler_submit(w->core.scheduler, w);
                }
            }
            if (!own) return TV_CHAN_BLOCKED;
            return r;
        }
        chan_unlock(ch);
        return TV_CHAN_BLOCKED;
    }

    chan_lock(ch);
    atomic_store_explicit(&ch->send_worker, sender->current_worker_id, memory_order_relaxed);
    return send_regular_locked(ch, sender, value, export_handle, status_reg, nb);
}

static inline int send_regular_locked(tv_channel* ch, struct tv_process* sender,
                                      tv_reg value, uint32_t export_handle,
                                      uint8_t status_reg, uint32_t nb) {
    {
    size_t h = atomic_load_explicit(&ch->head, memory_order_relaxed);
    size_t t = atomic_load_explicit(&ch->tail, memory_order_relaxed);
    TV_DBG_HOT("[DBG][chan] send LOCKED pid=%u ch=%p closed=%d count=%zu cap=%zu senders.head=%p receivers.head=%p\n",
            sender->pid, (void*)ch, (int)ch->closed, (t - h), ch->capacity,
            (void*)ch->senders.head, (void*)ch->receivers.head);
    (void)h; (void)t;
    }

    if (ch->closed) {
        chan_unlock(ch);
        if (export_handle && export_handle != TV_EXPORT_HANDLE_CHAN) {
            tv_export_clear(&sender->export_table, export_handle);
        } else if (!export_handle && (nb == TV_CHAN_ARENA || nb == TV_CHAN_VALUE)) {
            tv_message_drop((void*)value.ptr);
        } else if (!export_handle && nb == TV_CHAN_IMAGE) {
            tv_closure_image_free((void*)value.ptr);
        }
        TV_DBG("[DBG][chan] send CLOSED pid=%u ch=%p\n", sender->pid, (void*)ch);
        return TV_CHAN_CLOSED;
    }

    while (ch->receivers.head) {
        tv_wait_node* node = wq_pop(&ch->receivers);
        if (!node) break;

        if (node->select_token) {
            tv_select_token* tok = node->select_token;
            uint8_t saved_dest_reg = node->dest_reg;
            struct tv_process* woken = NULL;
            if (chan_try_claim_select(node, ch, &woken)) {
                continue;
            }
            tok->pending_value = tv_chan_image_kept(value, export_handle, nb);
            tok->pending_export_handle = export_handle;
            tok->pending_export_control = tv_export_capture_owner_lease(
                &sender->export_table, export_handle,
                &tok->pending_export_generation);
            tok->pending_dest_reg = saved_dest_reg;
            tok->pending_sender_pid = (export_handle && export_handle != TV_EXPORT_HANDLE_CHAN)
                                      ? sender->pid : nb;
            if (export_handle && export_handle != TV_EXPORT_HANDLE_CHAN)
                tv_pid_ref_inc(
                    &((tv_runtime*)sender->core.runtime)->pid_table,
                    sender->pid);
            atomic_store_explicit(&tok->has_pending, 1,
                                   memory_order_release);

            chan_unlock(ch);
            if (woken) {
                if (sender->core.current_worker) {
                    if (tv_scheduler_handoff_local(sender->core.current_worker, woken))
                        tv_scheduler_notify_work(sender->core.current_worker->scheduler);
                } else {
                    tv_scheduler_submit(woken->core.scheduler, woken);
                }
            }
#ifdef TV_DEBUG_COUNTERS
            atomic_fetch_add_explicit(&dbg_send_ok, 1, memory_order_relaxed);
#endif
            return TV_CHAN_OK;
        }

        struct tv_process* receiver = node->process;
        TV_SPEC_PRE(SPEC_SEND_HANDOFF, !ch->closed);
        TV_CHAOS_YIELD();
        {
            bool handoff_ok = tv_ps_wake(&receiver->packed_state, TV_PROC_WAITING_CHAN);
            if (!handoff_ok) {
                TV_DBG("[DBG][chan] send handoff CAS_FAIL receiver_pid=%u\n",
                        receiver->pid);
                tv_wait_node_consume(node);
#ifdef TV_DEBUG_COUNTERS
                atomic_fetch_add_explicit(&dbg_send_casfail_ok, 1,
                                          memory_order_relaxed);
#endif
                continue;
            }
        }
        TV_SPEC_POST(SPEC_SEND_HANDOFF,
            ps_state(tv_ps_load(&receiver->packed_state)) == TV_PROC_READY);
        TV_DBG("[DBG][chan] send HANDOFF receiver_pid=%u sender_pid=%u ch=%p\n",
                receiver->pid, sender->pid, (void*)ch);
        uint8_t dreg = node->dest_reg;
        receiver->core.base[dreg] = value;
        tv_chan_nb_deliver(&receiver->core, dreg, export_handle, nb);

        if (export_handle == TV_EXPORT_HANDLE_CHAN) {
            tv_proc_chan_add(receiver, (tv_channel*)(uintptr_t)value.ptr);
        } else if (export_handle) {
            uint32_t gen = 0;
            tv_export_control* control = tv_export_capture_owner_lease(
                &sender->export_table, export_handle, &gen);
            tv_foreign_ref_add_lease(receiver, (void*)value.ptr,
                                     sender->pid, export_handle,
                                     gen, control);
        } else {
        }
        receiver->core.base[node->status_reg].u64 = TV_CHAN_OK;

        tv_wait_node_consume(node);
        chan_unlock(ch);

        if (sender->core.current_worker) {
            if (tv_scheduler_handoff_local(sender->core.current_worker, receiver))
                tv_scheduler_notify_work(sender->core.current_worker->scheduler);
        } else {
            tv_scheduler_submit(receiver->core.scheduler, receiver);
        }
#ifdef TV_DEBUG_COUNTERS
        atomic_fetch_add_explicit(&dbg_send_ok, 1, memory_order_relaxed);
#endif
        return TV_CHAN_OK;
    }

    {
    size_t t = atomic_load_explicit(&ch->tail, memory_order_relaxed);
    size_t h = atomic_load_explicit(&ch->head, memory_order_relaxed);
    if ((t - h) < ch->send_limit) {
        TV_DBG_HOT("[DBG][chan] send BUFFERED pid=%u ch=%p count=%zu\n",
                sender->pid, (void*)ch, (t - h));
        tv_channel_slot* slot = &ch->buffer[t & ch->mask];
        slot->value = tv_chan_image_kept(value, export_handle, nb);
        slot->export_handle = export_handle;
        slot_capture_export(slot, sender);
        slot->sender_pid = (export_handle && export_handle != TV_EXPORT_HANDLE_CHAN)
                           ? sender->pid : nb;
        if (export_handle && export_handle != TV_EXPORT_HANDLE_CHAN)
            tv_pid_ref_inc(&((tv_runtime*)sender->core.runtime)->pid_table,
                           sender->pid);
        atomic_store_explicit(&ch->tail, t + 1, memory_order_relaxed);

        chan_unlock(ch);
#ifdef TV_DEBUG_COUNTERS
        atomic_fetch_add_explicit(&dbg_send_ok, 1, memory_order_relaxed);
#endif
        return TV_CHAN_OK;
    }
    }

    {
        tv_packed_state_t ps_pre = tv_ps_load(&sender->packed_state);
        if (ps_kill_flags(ps_pre) & TV_KILL_FATAL) {
            chan_unlock(ch);
            TV_DBG("[DBG][chan] send KILLED_PRE_BLOCK pid=%u ch=%p\n", sender->pid, (void*)ch);
            return TV_CHAN_KILLED;
        }
    }
    if (sender->in_body) {                            /* a `when` body never waits */
        chan_unlock(ch);
        tv_set_body_wait_error(sender, "a channel send");
        return TV_CHAN_KILLED;
    }

    TV_DBG("[DBG][chan] send BLOCKING pid=%u ch=%p -> WAITING_CHAN\n",
            sender->pid, (void*)ch);
    tv_wait_node* node = &sender->inline_wait_node;
    node->process = sender;
    node->value = tv_chan_image_kept(value, export_handle, nb);
    node->export_handle = export_handle;
    node_capture_export(node, sender);
    node->status_reg = status_reg;
    node->sender_pid = (export_handle && export_handle != TV_EXPORT_HANDLE_CHAN)
                       ? sender->pid : nb;
    if (export_handle && export_handle != TV_EXPORT_HANDLE_CHAN)
        tv_pid_ref_inc(&((tv_runtime*)sender->core.runtime)->pid_table,
                       sender->pid);
    node->select_token = NULL;
    node->is_inline = 1;
    node->next = NULL;
    atomic_store_explicit(&sender->blocked_channel, ch,
                          memory_order_relaxed);
    atomic_store_explicit(&sender->blocked_queue, &ch->senders,
                          memory_order_relaxed);
    tv_pid_ref_inc(&((tv_runtime*)sender->core.runtime)->pid_table,
                   sender->pid);
#ifdef TV_DEBUG_COUNTERS
    atomic_fetch_add_explicit(&dbg_gpin_park, 1, memory_order_relaxed);
#endif
    if (!tv_ps_park(&sender->packed_state, TV_PROC_WAITING_CHAN)) {
        TV_DBG("[DBG][chan] send PARK_REFUSED_KILL pid=%u ch=%p\n", sender->pid, (void*)ch);
        wait_node_release(node);
        atomic_store_explicit(&sender->blocked_channel,
                              (tv_channel*)NULL,
                              memory_order_relaxed);
        atomic_store_explicit(&sender->blocked_queue,
                              (tv_wait_queue*)NULL,
                              memory_order_relaxed);
        chan_unlock(ch);
        return TV_CHAN_KILLED;
    }
    wq_push(&ch->senders, node);

    chan_unlock(ch);
    TV_DBG("[DBG][chan] send BLOCKED pid=%u ch=%p\n", sender->pid, (void*)ch);
#ifdef TV_DEBUG_COUNTERS
    atomic_fetch_add_explicit(&dbg_send_blocked, 1, memory_order_relaxed);
#endif
    return TV_CHAN_BLOCKED;
}


int tv_channel_send_locked(tv_channel* ch, struct tv_process* sender,
                           tv_reg value, uint32_t export_handle,
                           struct tv_process** woken_out) {
    return tv_channel_send_locked_nb(ch, sender, value, export_handle, woken_out, 0);
}

int tv_channel_send_locked_nb(tv_channel* ch, struct tv_process* sender,
                              tv_reg value, uint32_t export_handle,
                              struct tv_process** woken_out, uint32_t nb) {
    *woken_out = NULL;
    if (ch->mb) return tv_mb_post(ch, sender, value, export_handle, nb, 1, 0, woken_out);
    TV_SPEC_PRE(SPEC_SEND_HANDOFF, !ch->closed);

    TV_DBG_HOT("[DBG][chan] send_locked ENTER ch=%p sender_pid=%u count=%zu cap=%zu\n",
            (void*)ch, sender->pid,
            (atomic_load_explicit(&ch->tail, memory_order_relaxed) -
             atomic_load_explicit(&ch->head, memory_order_relaxed)),
            ch->capacity);
    while (ch->receivers.head) {
        tv_wait_node* node = wq_pop(&ch->receivers);
        if (!node) break;

        if (node->select_token) {
            tv_select_token* tok = node->select_token;
            uint8_t saved_dest_reg = node->dest_reg;
            struct tv_process* woken = NULL;
            TV_DBG("[DBG][chan] send_locked SELECT_RECV ch=%p recv_pid=%u\n",
                    (void*)ch, node->process->pid);
            if (chan_try_claim_select(node, ch, &woken)) {
                continue;
            }
            tok->pending_value = tv_chan_image_kept(value, export_handle, nb);
            tok->pending_export_handle = export_handle;
            tok->pending_export_control = tv_export_capture_owner_lease(
                &sender->export_table, export_handle,
                &tok->pending_export_generation);
            tok->pending_dest_reg = saved_dest_reg;
            tok->pending_sender_pid = (export_handle && export_handle != TV_EXPORT_HANDLE_CHAN)
                                      ? sender->pid : nb;
            if (export_handle && export_handle != TV_EXPORT_HANDLE_CHAN)
                tv_pid_ref_inc(
                    &((tv_runtime*)sender->core.runtime)->pid_table,
                    sender->pid);
            atomic_store_explicit(&tok->has_pending, 1,
                                   memory_order_release);
            *woken_out = woken;
            return TV_CHAN_OK;
        }

        struct tv_process* receiver = node->process;
        {
            bool handoff_ok = tv_ps_wake(&receiver->packed_state, TV_PROC_WAITING_CHAN);
            if (!handoff_ok) {
                tv_wait_node_consume(node);
                continue;
            }
        }
        uint8_t dreg = node->dest_reg;
        receiver->core.base[dreg] = value;
        tv_chan_nb_deliver(&receiver->core, dreg, export_handle, nb);

        if (export_handle == TV_EXPORT_HANDLE_CHAN) {
            tv_proc_chan_add(receiver, (tv_channel*)(uintptr_t)value.ptr);
        } else if (export_handle) {
            uint32_t gen = 0;
            tv_export_control* control = tv_export_capture_owner_lease(
                &sender->export_table, export_handle, &gen);
            tv_foreign_ref_add_lease(receiver, (void*)value.ptr,
                                     sender->pid, export_handle,
                                     gen, control);
        } else {
        }
        receiver->core.base[node->status_reg].u64 = TV_CHAN_OK;

        *woken_out = receiver;
        tv_wait_node_consume(node);
        return TV_CHAN_OK;
    }

    {
    size_t t = atomic_load_explicit(&ch->tail, memory_order_relaxed);
    size_t h = atomic_load_explicit(&ch->head, memory_order_relaxed);
    if ((t - h) < ch->send_limit) {
        tv_channel_slot* slot = &ch->buffer[t & ch->mask];
        slot->value = tv_chan_image_kept(value, export_handle, nb);
        slot->export_handle = export_handle;
        slot_capture_export(slot, sender);
        slot->sender_pid = (export_handle && export_handle != TV_EXPORT_HANDLE_CHAN)
                           ? sender->pid : nb;
        if (export_handle && export_handle != TV_EXPORT_HANDLE_CHAN)
            tv_pid_ref_inc(&((tv_runtime*)sender->core.runtime)->pid_table,
                           sender->pid);
        atomic_store_explicit(&ch->tail, t + 1, memory_order_relaxed);
        return TV_CHAN_OK;
    }
    }

    TV_DBG("[DBG][chan] send_locked FULL ch=%p\n", (void*)ch);
    return TV_CHAN_FULL;
}


/* Keep the common primitive path small; ownership and legacy leases are
 * out-of-line without changing slot layout or the ordinary allocation path. */
#if defined(__GNUC__) || defined(__clang__)
__attribute__((noinline))
#endif
void tv_chan_deliver_owned(tv_core* core, uint8_t reg, uint32_t sender_pid) {
    if (sender_pid == TV_CHAN_ARENA || sender_pid == TV_CHAN_VALUE) { tv_message_deliver(core, reg); return; }
    if (sender_pid == TV_CHAN_IMAGE) {
        tv_closure_image_materialize(core, reg, (void*)core->base[reg].ptr, 1);
        return;
    }
    tv_regfile* rf = core->active_regfile;
    if (!rf || !rf->null_bits) return;
    uint32_t abs = (uint32_t)(core->base - rf->regs) + reg;
    if (sender_pid == TV_CHAN_NB_NULL) TV_NB_SET(rf, abs);
    else TV_NB_CLR(rf, abs);
}

#if defined(__GNUC__) || defined(__clang__)
__attribute__((noinline, cold))
#endif
static void tv_chan_deliver_legacy(struct tv_process* receiver, const tv_channel_slot* slot) {
    if (slot->export_handle == TV_EXPORT_HANDLE_CHAN) {
        tv_proc_chan_add(receiver, (tv_channel*)(uintptr_t)slot->value.ptr);
    } else if (slot->export_handle) {
        tv_foreign_ref_add_lease(receiver, (void*)slot->value.ptr,
                                 slot->sender_pid, slot->export_handle,
                                 slot->export_generation,
                                 slot->export_control);
        tv_pid_ref_dec((tv_runtime*)receiver->core.runtime, slot->sender_pid);
    }
}

void tv_chan_deliver_slot(struct tv_process* receiver, uint8_t dest_reg, const tv_channel_slot* slot) {
    receiver->core.base[dest_reg] = slot->value;
    if (slot->export_handle) tv_chan_deliver_legacy(receiver, slot);
    else if (slot->sender_pid) tv_chan_deliver_owned(&receiver->core, dest_reg, slot->sender_pid);
}

/* A buffered receive may need to refill the vacated slot. Without a
 * buffered value, stale senders alone leave the lock held (EMPTY). */
#if defined(__GNUC__) || defined(__clang__)
__attribute__((noinline))
#endif
static int recv_from_waiters(tv_channel* ch, struct tv_process* receiver,
                             uint8_t dest_reg, bool buffered) {
    if (buffered) {
        while (ch->senders.head) {
            tv_wait_node* node = wq_pop(&ch->senders);
            if (!node) break;

            if (node->select_token) {
                tv_reg saved_value = node->value;
                uint32_t saved_export_handle = node->export_handle;
                uint32_t saved_export_generation = node->export_generation;
                tv_export_control* saved_export_control = node->export_control;
                uint32_t saved_sender_pid = node->sender_pid;
                struct tv_process* woken = NULL;
                if (chan_try_claim_select(node, ch, &woken)) {
                    continue;
                }
                {
                size_t bt = atomic_load_explicit(&ch->tail, memory_order_relaxed);
                tv_channel_slot* bslot = &ch->buffer[bt & ch->mask];
                bslot->value = saved_value;
                bslot->export_handle = saved_export_handle;
                bslot->export_generation = saved_export_generation;
                bslot->export_control = saved_export_control;
                bslot->sender_pid = saved_sender_pid;
                atomic_store_explicit(&ch->tail, bt + 1, memory_order_relaxed);
                }

                chan_unlock(ch);
                if (woken) {
                    if (receiver->core.current_worker) {
                        if (tv_scheduler_handoff_local(receiver->core.current_worker, woken))
                            tv_scheduler_notify_work(receiver->core.current_worker->scheduler);
                    } else {
                        tv_scheduler_submit(woken->core.scheduler, woken);
                    }
                }
                return TV_CHAN_OK;
            }
            {
            size_t bt = atomic_load_explicit(&ch->tail, memory_order_relaxed);
            tv_channel_slot* bslot = &ch->buffer[bt & ch->mask];
            bslot->value = node->value;
            bslot->export_handle = node->export_handle;
            bslot->export_generation = node->export_generation;
            bslot->export_control = node->export_control;
            bslot->sender_pid = node->sender_pid;
            atomic_store_explicit(&ch->tail, bt + 1, memory_order_relaxed);
            }

            struct tv_process* woken = node->process;
            {
                bool wake_ok = tv_ps_wake(&woken->packed_state, TV_PROC_WAITING_CHAN);
                if (!wake_ok) {
                    tv_wait_node_consume(node);
                    chan_unlock(ch);
                    return TV_CHAN_OK;
                }
            }
            woken->core.base[node->status_reg].u64 = TV_CHAN_OK;

            tv_wait_node_consume(node);
            chan_unlock(ch);

            if (receiver->core.current_worker) {
                if (tv_scheduler_handoff_local(receiver->core.current_worker, woken))
                    tv_scheduler_notify_work(receiver->core.current_worker->scheduler);
            } else {
                tv_scheduler_submit(receiver->core.scheduler, woken);
            }
            return TV_CHAN_OK;
        }

        chan_unlock(ch);
        return TV_CHAN_OK;
    }

    while (ch->senders.head) {
        tv_wait_node* node = wq_pop(&ch->senders);
        if (!node) break;

        if (node->select_token) {
            tv_reg saved_value = node->value;
            uint32_t saved_export_handle = node->export_handle;
            uint32_t saved_export_generation = node->export_generation;
            tv_export_control* saved_export_control = node->export_control;
            uint32_t saved_sender_pid = node->sender_pid;
            struct tv_process* woken = NULL;
            if (chan_try_claim_select(node, ch, &woken)) {
                continue;
            }
            receiver->core.base[dest_reg] = saved_value;
            tv_chan_nb_deliver(&receiver->core, dest_reg, saved_export_handle, saved_sender_pid);
            if (saved_export_handle == TV_EXPORT_HANDLE_CHAN) {
                tv_proc_chan_add(receiver, (tv_channel*)(uintptr_t)saved_value.ptr);
            } else if (saved_export_handle) {
                tv_foreign_ref_add_lease(receiver, (void*)saved_value.ptr,
                                         saved_sender_pid,
                                         saved_export_handle,
                                         saved_export_generation,
                                         saved_export_control);
                tv_pid_ref_dec((tv_runtime*)receiver->core.runtime,
                               saved_sender_pid);
            }
            chan_unlock(ch);
            if (woken) {
                if (receiver->core.current_worker) {
                    if (tv_scheduler_handoff_local(receiver->core.current_worker, woken))
                        tv_scheduler_notify_work(receiver->core.current_worker->scheduler);
                } else {
                    tv_scheduler_submit(woken->core.scheduler, woken);
                }
            }
            return TV_CHAN_OK;
        }

        receiver->core.base[dest_reg] = node->value;
        tv_chan_nb_deliver(&receiver->core, dest_reg, node->export_handle, node->sender_pid);

        if (node->export_handle == TV_EXPORT_HANDLE_CHAN) {
            tv_proc_chan_add(receiver, (tv_channel*)(uintptr_t)node->value.ptr);
        } else if (node->export_handle) {
            tv_foreign_ref_add_lease(receiver, (void*)node->value.ptr,
                                     node->sender_pid,
                                     node->export_handle,
                                     node->export_generation,
                                     node->export_control);
            tv_pid_ref_dec((tv_runtime*)receiver->core.runtime,
                           node->sender_pid);
        } else {
        }

        struct tv_process* woken = node->process;
        {
            bool wake_ok = tv_ps_wake(&woken->packed_state, TV_PROC_WAITING_CHAN);
            if (!wake_ok) {
                TV_DBG("[DBG][chan] recv unbuf handoff CAS_FAIL sender_pid=%u\n",
                        woken->pid);
                tv_wait_node_consume(node);
                chan_unlock(ch);
                return TV_CHAN_OK;
            }
        }
        TV_DBG("[DBG][chan] recv UNBUF_HANDOFF sender_pid=%u receiver_pid=%u ch=%p\n",
                woken->pid, receiver->pid, (void*)ch);
        woken->core.base[node->status_reg].u64 = TV_CHAN_OK;

        tv_wait_node_consume(node);
        chan_unlock(ch);

        if (receiver->core.current_worker) {
            if (tv_scheduler_handoff_local(receiver->core.current_worker, woken))
                tv_scheduler_notify_work(receiver->core.current_worker->scheduler);
        } else {
            tv_scheduler_submit(receiver->core.scheduler, woken);
        }
        return TV_CHAN_OK;
    }

    return TV_CHAN_EMPTY;
}

int tv_channel_recv(tv_channel* ch, struct tv_process* receiver,
                    uint8_t dest_reg, uint8_t status_reg) {
    if (!ch) {
        fprintf(stderr, "FATAL: %s: NULL channel handle (typec invariant violated)\n", __func__);
        abort();
    }
    TV_DBG_HOT("[DBG][chan] recv ENTER pid=%u ch=%p dest_reg=%u\n",
            receiver->pid, (void*)ch, dest_reg);
    tv_check_pending_adoption(&receiver->core);

    if (ch->mb) return tv_mb_take(ch, receiver, dest_reg, status_reg);

    chan_lock(ch);
    atomic_store_explicit(&ch->recv_worker, receiver->current_worker_id, memory_order_relaxed);
    {
    size_t h = atomic_load_explicit(&ch->head, memory_order_relaxed);
    size_t t = atomic_load_explicit(&ch->tail, memory_order_relaxed);
    TV_DBG_HOT("[DBG][chan] recv LOCKED pid=%u ch=%p closed=%d count=%zu cap=%zu senders.head=%p receivers.head=%p\n",
            receiver->pid, (void*)ch, (int)ch->closed, (t - h), ch->capacity,
            (void*)ch->senders.head, (void*)ch->receivers.head);

    if (t > h) {
        TV_DBG_HOT("[DBG][chan] recv FROM_BUFFER pid=%u ch=%p count=%zu\n",
                receiver->pid, (void*)ch, (t - h));
        tv_chan_deliver_slot(receiver, dest_reg, &ch->buffer[h & ch->mask]);

        atomic_store_explicit(&ch->head, h + 1, memory_order_relaxed);

        if (ch->senders.head)
            return recv_from_waiters(ch, receiver, dest_reg, true);
        chan_unlock(ch);
        return TV_CHAN_OK;
    }
    }

    if (ch->senders.head && recv_from_waiters(ch, receiver, dest_reg, false) == TV_CHAN_OK)
        return TV_CHAN_OK;

    if (ch->closed) {
        chan_unlock(ch);
        TV_DBG("[DBG][chan] recv CLOSED pid=%u ch=%p\n", receiver->pid, (void*)ch);
        return TV_CHAN_CLOSED;
    }

    {
        tv_packed_state_t ps_pre = tv_ps_load(&receiver->packed_state);
        if (ps_kill_flags(ps_pre) & TV_KILL_FATAL) {
            chan_unlock(ch);
            TV_DBG("[DBG][chan] recv KILLED_PRE_BLOCK pid=%u ch=%p\n", receiver->pid, (void*)ch);
            return TV_CHAN_KILLED;
        }
    }
    if (receiver->in_body) {                          /* a `when` body never waits */
        chan_unlock(ch);
        tv_set_body_wait_error(receiver, "a receive");
        return TV_CHAN_KILLED;
    }

    TV_DBG("[DBG][chan] recv BLOCKING pid=%u ch=%p -> WAITING_CHAN\n",
            receiver->pid, (void*)ch);
    tv_wait_node* node = &receiver->inline_wait_node;
    node->process = receiver;
    node->dest_reg = dest_reg;
    node->status_reg = status_reg;
    node->select_token = NULL;
    node->is_inline = 1;
    node->next = NULL;
    node->value.u64 = 0;
    node->export_handle = 0;
    node->sender_pid = 0;
    atomic_store_explicit(&receiver->blocked_channel, ch,
                          memory_order_relaxed);
    atomic_store_explicit(&receiver->blocked_queue, &ch->receivers,
                          memory_order_relaxed);
    tv_pid_ref_inc(&((tv_runtime*)receiver->core.runtime)->pid_table,
                   receiver->pid);
#ifdef TV_DEBUG_COUNTERS
    atomic_fetch_add_explicit(&dbg_gpin_park, 1, memory_order_relaxed);
#endif
    if (!tv_ps_park(&receiver->packed_state, TV_PROC_WAITING_CHAN)) {
        TV_DBG("[DBG][chan] recv PARK_REFUSED_KILL pid=%u ch=%p\n",
               receiver->pid, (void*)ch);
        wait_node_release(node);
        atomic_store_explicit(&receiver->blocked_channel,
                              (tv_channel*)NULL,
                              memory_order_relaxed);
        atomic_store_explicit(&receiver->blocked_queue,
                              (tv_wait_queue*)NULL,
                              memory_order_relaxed);
        chan_unlock(ch);
        return TV_CHAN_KILLED;
    }
    wq_push(&ch->receivers, node);
    TV_CHAOS_YIELD();

    chan_unlock(ch);
    TV_DBG("[DBG][chan] recv BLOCKED pid=%u ch=%p\n", receiver->pid, (void*)ch);
#ifdef TV_DEBUG_COUNTERS
    atomic_fetch_add_explicit(&dbg_recv_blocked, 1, memory_order_relaxed);
#endif
    return TV_CHAN_BLOCKED;
}


int tv_channel_recv_locked(tv_channel* ch, struct tv_process* receiver,
                           uint8_t dest_reg, struct tv_process** woken_out) {
    *woken_out = NULL;
    {
    size_t h = atomic_load_explicit(&ch->head, memory_order_relaxed);
    size_t t = atomic_load_explicit(&ch->tail, memory_order_relaxed);
    TV_DBG_HOT("[DBG][chan] recv_locked ENTER ch=%p recv_pid=%u count=%zu cap=%zu senders=%p\n",
            (void*)ch, receiver->pid, (t - h), ch->capacity, (void*)ch->senders.head);


    if (ch->capacity > 0 && t > h) {
        tv_channel_slot* slot = &ch->buffer[h & ch->mask];
        receiver->core.base[dest_reg] = slot->value;
        tv_chan_nb_deliver(&receiver->core, dest_reg, slot->export_handle, slot->sender_pid);

        if (slot->export_handle == TV_EXPORT_HANDLE_CHAN) {
            tv_proc_chan_add(receiver, (tv_channel*)(uintptr_t)slot->value.ptr);
        } else if (slot->export_handle) {
            tv_foreign_ref_add_lease(receiver, (void*)slot->value.ptr,
                                     slot->sender_pid,
                                     slot->export_handle,
                                     slot->export_generation,
                                     slot->export_control);
            tv_pid_ref_dec((tv_runtime*)receiver->core.runtime,
                           slot->sender_pid);
        } else {
        }

        atomic_store_explicit(&ch->head, h + 1, memory_order_relaxed);

        while (ch->senders.head) {
            tv_wait_node* node = wq_pop(&ch->senders);
            if (!node) break;

            if (node->select_token) {
                tv_reg saved_value = node->value;
                uint32_t saved_export_handle = node->export_handle;
                uint32_t saved_export_generation = node->export_generation;
                tv_export_control* saved_export_control = node->export_control;
                uint32_t saved_sender_pid = node->sender_pid;
                struct tv_process* woken = NULL;
                if (chan_try_claim_select(node, ch, &woken)) {
                    continue;
                }
                {
                size_t bt = atomic_load_explicit(&ch->tail, memory_order_relaxed);
                tv_channel_slot* bslot = &ch->buffer[bt & ch->mask];
                bslot->value = saved_value;
                bslot->export_handle = saved_export_handle;
                bslot->export_generation = saved_export_generation;
                bslot->export_control = saved_export_control;
                bslot->sender_pid = saved_sender_pid;
                atomic_store_explicit(&ch->tail, bt + 1, memory_order_relaxed);
                }
                *woken_out = woken;
            } else {
                size_t bt = atomic_load_explicit(&ch->tail, memory_order_relaxed);
                tv_channel_slot* bslot = &ch->buffer[bt & ch->mask];
                bslot->value = node->value;
                bslot->export_handle = node->export_handle;
                bslot->export_generation = node->export_generation;
                bslot->export_control = node->export_control;
                bslot->sender_pid = node->sender_pid;
                atomic_store_explicit(&ch->tail, bt + 1, memory_order_relaxed);

                struct tv_process* wp = node->process;
                bool wp_ok = tv_ps_wake(&wp->packed_state, TV_PROC_WAITING_CHAN);
                if (wp_ok) {
                    wp->core.base[node->status_reg].u64 = TV_CHAN_OK;
                    *woken_out = wp;
                }
                tv_wait_node_consume(node);
            }
            break;
        }

        return TV_CHAN_OK;
    }
    }

    while (ch->senders.head) {
        tv_wait_node* node = wq_pop(&ch->senders);
        if (!node) break;

        if (node->select_token) {
            tv_reg saved_value = node->value;
            uint32_t saved_export_handle = node->export_handle;
            uint32_t saved_export_generation = node->export_generation;
            tv_export_control* saved_export_control = node->export_control;
            uint32_t saved_sender_pid = node->sender_pid;
            struct tv_process* woken = NULL;
            if (chan_try_claim_select(node, ch, &woken)) {
                continue;
            }
            receiver->core.base[dest_reg] = saved_value;
            tv_chan_nb_deliver(&receiver->core, dest_reg, saved_export_handle, saved_sender_pid);
            if (saved_export_handle == TV_EXPORT_HANDLE_CHAN) {
                tv_proc_chan_add(receiver, (tv_channel*)(uintptr_t)saved_value.ptr);
            } else if (saved_export_handle) {
                tv_foreign_ref_add_lease(receiver, (void*)saved_value.ptr,
                                         saved_sender_pid,
                                         saved_export_handle,
                                         saved_export_generation,
                                         saved_export_control);
                tv_pid_ref_dec((tv_runtime*)receiver->core.runtime,
                               saved_sender_pid);
            } else {
            }
            *woken_out = woken;
            return TV_CHAN_OK;
        }

        receiver->core.base[dest_reg] = node->value;
        tv_chan_nb_deliver(&receiver->core, dest_reg, node->export_handle, node->sender_pid);
        if (node->export_handle == TV_EXPORT_HANDLE_CHAN) {
            tv_proc_chan_add(receiver, (tv_channel*)(uintptr_t)node->value.ptr);
        } else if (node->export_handle) {
            tv_foreign_ref_add_lease(receiver, (void*)node->value.ptr,
                                     node->sender_pid,
                                     node->export_handle,
                                     node->export_generation,
                                     node->export_control);
            tv_pid_ref_dec((tv_runtime*)receiver->core.runtime,
                           node->sender_pid);
        } else {
        }

        {
            struct tv_process* wp = node->process;
            bool wp_ok = tv_ps_wake(&wp->packed_state, TV_PROC_WAITING_CHAN);
            if (!wp_ok) {
                tv_wait_node_consume(node);
                return TV_CHAN_OK;
            }
            wp->core.base[node->status_reg].u64 = TV_CHAN_OK;
            *woken_out = wp;
        }
        tv_wait_node_consume(node);
        return TV_CHAN_OK;
    }

    TV_DBG("[DBG][chan] recv_locked EMPTY ch=%p\n", (void*)ch);
    return TV_CHAN_EMPTY;
}


int tv_chan_notify_reserve(tv_channel* ch) {
    if (!ch) return 3;
    chan_lock(ch);
    if (ch->closed)        { chan_unlock(ch); return 3; }
    if (ch->capacity == 0) { chan_unlock(ch); return 4; }
    size_t t = atomic_load_explicit(&ch->tail, memory_order_relaxed);
    size_t h = atomic_load_explicit(&ch->head, memory_order_relaxed);
    if ((t - h) + ch->reserved >= ch->capacity) {
        chan_unlock(ch);
        return 1;
    }
    ch->reserved++;
    ch->send_limit--;
    chan_unlock(ch);
    return 0;
}

void tv_chan_notify_unreserve(tv_channel* ch) {
    chan_lock(ch);
    if (ch->reserved) { ch->reserved--; ch->send_limit++; }
    chan_unlock(ch);
}

int tv_chan_send_reserved(tv_channel* ch, struct tv_process* dying,
                          tv_reg value) {
    struct tv_process* woken = NULL;
    chan_lock(ch);
    if (ch->closed) {
        if (ch->reserved) { ch->reserved--; ch->send_limit++; }
        chan_unlock(ch);
        return 1;
    }
    if (ch->reserved) { ch->reserved--; ch->send_limit++; }
    int rc = tv_channel_send_locked(ch, dying, value, 0, &woken);
    chan_unlock(ch);
    if (rc != TV_CHAN_OK) {
        fprintf(stderr, "FATAL: tv_chan_send_reserved: reservation did not hold\n");
        abort();
    }
    if (woken)
        tv_scheduler_submit(woken->core.scheduler, woken);
    return 0;
}

static void chan_close(tv_channel* ch, struct tv_runtime* rt, int if_open) {
    if (!ch) {
        fprintf(stderr, "FATAL: tv_channel_close: NULL channel handle (typec invariant violated)\n");
        abort();
    }
    TV_DBG("[DBG][chan] close ENTER ch=%p\n", (void*)ch);
    chan_lock(ch);
    if (if_open && ch->closed) {
        chan_unlock(ch);
        return;
    }
    /* A caller may close again after awaiting a closer (spec 3.1.24).
     * Only close_if_open must skip the body on a closed channel. */
    TV_SPEC_PRE(SPEC_CLOSE, !if_open || !ch->closed);
    TV_SPEC_LINPT(SPEC_CLOSE);
    ch->closed = 1;

    struct tv_process* woken_buf[32];
    uint32_t woken_count = 0;
    uint32_t woken_cap = 32;
    struct tv_process** woken = woken_buf;
    tv_wait_queue kept;
    atomic_init(&kept.head, (tv_wait_node*)NULL);
    kept.tail = NULL;

    while (ch->senders.head) {
        tv_wait_node* node = wq_pop(&ch->senders);
        if (!node) break;

        if (node->select_token) {
            uint32_t saved_sender_pid = node->sender_pid;
            uint32_t saved_export_handle = node->export_handle;
            tv_reg saved_value = node->value;
            tv_export_control* saved_export_control = node->export_control;
            struct tv_process* w = NULL;
            if (chan_try_claim_select(node, ch, &w)) {
                continue;
            }
            /* close won this case; the selector will treat it as winner and
               cleanup skips winners, so close owns the release. A channel-send
               reached the closed flag, not a receiver — release its ref. */
            if (saved_export_handle == TV_EXPORT_HANDLE_CHAN)
                tv_channel_release((tv_channel*)saved_value.ptr, rt);
            else if (saved_export_handle) {
                tv_export_control_release(saved_export_control);
                tv_pid_ref_dec(rt, saved_sender_pid);
            } else if (saved_sender_pid == TV_CHAN_VALUE) {
                tv_message_drop((void*)saved_value.ptr);
            }
            if (w) {
                if (woken_count == woken_cap) {
                    woken_cap *= 2;
                    struct tv_process** heap = TV_MALLOC(woken_cap * sizeof(struct tv_process*));
                    memcpy(heap, woken, woken_count * sizeof(struct tv_process*));
                    if (woken != woken_buf) TV_FREE(woken);
                    woken = heap;
                }
                woken[woken_count++] = w;
            }
        } else if (!node->process) {                  /* a `when` body queued without waiting: its send returned, it runs */
            wq_push(&kept, node);
        } else {
            bool cas_s_ok = tv_ps_wake(&node->process->packed_state, TV_PROC_WAITING_CHAN);
            if (node->export_handle == TV_EXPORT_HANDLE_CHAN) {
                tv_channel* inner = (tv_channel*)node->value.ptr;
                tv_channel_release(inner, rt);
            } else if (node->export_handle) {
                tv_pid_ref_dec(rt, node->sender_pid);
                release_export_lease(&node->process->export_table,
                                     node->export_control, node->export_handle,
                                     node->export_generation);
            } else if ((node->sender_pid == TV_CHAN_ARENA || node->sender_pid == TV_CHAN_VALUE)) {
                tv_message_drop((void*)node->value.ptr);
                node->sender_pid = 0;
            } else if (node->sender_pid == TV_CHAN_IMAGE) {   /* the closed channel never delivers it */
                tv_closure_image_free((void*)node->value.ptr);
                node->sender_pid = 0;
            }
            if (cas_s_ok) {
                node->process->core.base[node->status_reg].u64 = TV_CHAN_CLOSED;
                if (woken_count == woken_cap) {
                    woken_cap *= 2;
                    struct tv_process** heap = TV_MALLOC(woken_cap * sizeof(struct tv_process*));
                    memcpy(heap, woken, woken_count * sizeof(struct tv_process*));
                    if (woken != woken_buf) TV_FREE(woken);
                    woken = heap;
                }
                woken[woken_count++] = node->process;
            }
            tv_wait_node_consume(node);
        }
    }
    while (kept.tail) {
        tv_wait_node* node = wq_pop(&kept);
        if (!node) break;
        wq_push(&ch->senders, node);
    }

    if (ch->mb) {
        struct tv_process* w = tv_mb_close_wake(ch);
        if (w) {
            if (woken_count == woken_cap) {
                woken_cap *= 2;
                struct tv_process** heap = TV_MALLOC(woken_cap * sizeof(struct tv_process*));
                memcpy(heap, woken, woken_count * sizeof(struct tv_process*));
                if (woken != woken_buf) TV_FREE(woken);
                woken = heap;
            }
            woken[woken_count++] = w;
        }
    }
    while (ch->receivers.head) {
        tv_wait_node* node = wq_pop(&ch->receivers);
        if (!node) break;

        if (node->select_token) {
            tv_select_token* tok = node->select_token;
            uint8_t saved_dest_reg = node->dest_reg;
            struct tv_process* w = NULL;
            if (chan_try_claim_select(node, ch, &w)) {
                continue;
            }
            tok->pending_value.u64 = 0;
            tok->pending_export_handle = 0;
            tok->pending_dest_reg = saved_dest_reg;
            tok->pending_sender_pid = 0;
            atomic_store_explicit(&tok->has_pending, 1,
                                   memory_order_release);
            if (w) {
                if (woken_count == woken_cap) {
                    woken_cap *= 2;
                    struct tv_process** heap = TV_MALLOC(woken_cap * sizeof(struct tv_process*));
                    memcpy(heap, woken, woken_count * sizeof(struct tv_process*));
                    if (woken != woken_buf) TV_FREE(woken);
                    woken = heap;
                }
                woken[woken_count++] = w;
            }
        } else {
            bool cas_r_ok = tv_ps_wake(&node->process->packed_state, TV_PROC_WAITING_CHAN);
            if (cas_r_ok) {
                node->process->core.base[node->status_reg].u64 = TV_CHAN_CLOSED;
                if (woken_count == woken_cap) {
                    woken_cap *= 2;
                    struct tv_process** heap = TV_MALLOC(woken_cap * sizeof(struct tv_process*));
                    memcpy(heap, woken, woken_count * sizeof(struct tv_process*));
                    if (woken != woken_buf) TV_FREE(woken);
                    woken = heap;
                }
                woken[woken_count++] = node->process;
            }
            tv_wait_node_consume(node);
        }
    }


    chan_unlock(ch);

    TV_DBG("[DBG][chan] close ch=%p woken_count=%u\n", (void*)ch, woken_count);
    for (uint32_t i = 0; i < woken_count; i++) {
        TV_DBG("[DBG][chan] close submit woken pid=%u\n", woken[i]->pid);
        tv_scheduler_submit(woken[i]->core.scheduler, woken[i]);
    }
    if (woken != woken_buf) TV_FREE(woken);
}

void tv_channel_close(tv_channel* ch, struct tv_runtime* rt) {
    chan_close(ch, rt, 0);
}

void tv_channel_close_if_open(tv_channel* ch, struct tv_runtime* rt) {
    chan_close(ch, rt, 1);
}


void tv_select_deliver_pending(tv_select_token* token, struct tv_process* proc) {
    TV_DBG_HOT("[DBG][select] deliver_pending ENTER pid=%u tok=%p has_pending=%d\n",
            proc->pid, (void*)token,
            (int)atomic_load_explicit(&token->has_pending, memory_order_relaxed));
    int spin_count = 0;
    while (!atomic_load_explicit(&token->has_pending, memory_order_acquire)) {
        tv_cpu_pause();
        spin_count++;
        if (spin_count % 100000 == 0) {
            TV_DBG("[DBG][select] deliver_pending SPINNING pid=%u tok=%p spins=%d\n",
                    proc->pid, (void*)token, spin_count);
        }
        if (spin_count > 10000000) {
#ifdef TV_DEBUG_COUNTERS
            fprintf(stderr, "FATAL: deliver_pending spin exceeded 10M iterations pid=%u\n", proc->pid);
            abort();
#else
            tv_thread_yield();
            spin_count = 1;
#endif
        }
    }
    TV_DBG_HOT("[DBG][select] deliver_pending DONE pid=%u tok=%p spins=%d\n",
            proc->pid, (void*)token, spin_count);

    uint8_t dreg = token->pending_dest_reg;
    proc->core.base[dreg] = token->pending_value;
    tv_chan_nb_deliver(&proc->core, dreg, token->pending_export_handle, token->pending_sender_pid);

    if (token->pending_export_handle == TV_EXPORT_HANDLE_CHAN) {
        tv_proc_chan_add(proc, (tv_channel*)(uintptr_t)token->pending_value.ptr);
    } else if (token->pending_export_handle) {
        tv_foreign_ref_add_lease(proc, (void*)token->pending_value.ptr,
                                 token->pending_sender_pid,
                                 token->pending_export_handle,
                                 token->pending_export_generation,
                                 token->pending_export_control);
        tv_pid_ref_dec(
            (tv_runtime*)proc->core.runtime,
            token->pending_sender_pid);
    } else {
    }

    atomic_store_explicit(&token->has_pending, 0, memory_order_release);
}

void tv_select_cleanup_roots(tv_select_ctx* ctx, struct tv_process* proc,
                             int32_t winner) {
    (void)proc;
    for (uint32_t i = 0; i < ctx->num_cases; i++) {
        tv_select_case* c = &ctx->cases[i];
        if ((int32_t)i == winner) continue;
        if (c->is_send == SELECT_OP_SEND_CH) {
            tv_channel* sent_chan = (tv_channel*)(uintptr_t)c->value.ptr;
            atomic_fetch_sub(&sent_chan->refcount, 1);
        } else if (c->is_send == SELECT_OP_SEND && c->nb == TV_CHAN_VALUE) {
            tv_message_drop((void*)c->value.ptr);   /* a copied message nobody took: the case owns the packet */
            c->nb = 0; c->value.ptr = 0;
        }
    }
}

/* A select its process never finished: a packet could not be made, or the process died parked
 * and never resumed. Its nodes are swept, the packets of its send cases dropped (a winner's was
 * handed off), the token released and the cases freed. */
void tv_select_abandon(tv_select_ctx* ctx, struct tv_process* proc) {
    if (!ctx->armed) return;
    ctx->armed = 0;
    if (ctx->token) {
        tv_select_sweep_attempt(ctx, proc, ctx->token, (tv_runtime*)proc->core.runtime);
        tv_select_cleanup_roots(ctx, proc, atomic_load(&ctx->token->winner));
        tv_select_token_release(ctx->token);
        ctx->token = NULL;
    } else tv_select_cleanup_roots(ctx, proc, -1);
    if (!ctx->cases_inline && ctx->cases) TV_FREE(ctx->cases);
    ctx->cases = NULL; ctx->num_cases = 0;
}

int tv_select_wait(tv_select_ctx* ctx, struct tv_process* proc,
                   int has_default) {
    TV_DBG_HOT("[DBG][select] wait ENTER pid=%u num_cases=%u has_default=%d\n",
            proc->pid, ctx->num_cases, has_default);
    if (ctx->num_cases == 0) {
        proc->core.base[ctx->token->result_reg].i64 = -1;
        tv_select_token_release(ctx->token);
        return TV_SELECT_ALL_CLOSED;
    }

    uint32_t num = ctx->num_cases;
    for (uint32_t i = 0; i < num; i++) {
        /* a parked select receiver is handed a mailbox's message from its ring: one consumer only */
        tv_channel* mch = ctx->cases[i].channel;
        if (mch->mb && !SELECT_IS_SEND_DIR(ctx->cases[i].is_send) && !tv_mb_consumer_ok(mch, proc)) {
            tv_set_not_owner_error(proc, "a select");
            atomic_store_explicit(&ctx->token->winner, -1, memory_order_relaxed);   /* no case won: nothing to deliver */
            return TV_SELECT_KILLED;
        }
    }
    uint32_t idx = proc->pid % num;
    uint32_t closed_count = 0;

    for (uint32_t i = 0; i < num; i++) {
        tv_select_case* c = &ctx->cases[idx];

        chan_lock(c->channel);

        size_t ch_t = atomic_load_explicit(&c->channel->tail, memory_order_relaxed);
        size_t ch_h = atomic_load_explicit(&c->channel->head, memory_order_relaxed);
        size_t ch_count = ch_t - ch_h;

        if (c->channel->mb) ch_count = tv_mb_has_message(c->channel);   /* a mailbox's messages are in its ring */
        if (c->channel->closed) {
            int recv_drainable = !SELECT_IS_SEND_DIR(c->is_send) &&
                                  (ch_count > 0 ||
                                   c->channel->senders.head != NULL);
            if (!recv_drainable) {
                closed_count++;
                chan_unlock(c->channel);
                if (++idx >= num) idx = 0;
                continue;
            }
        }

        int ready = SELECT_IS_SEND_DIR(c->is_send)
            ? (c->channel->receivers.head != NULL ||
               (c->channel->mb ? tv_mb_has_room(c->channel) : ch_count < c->channel->send_limit))
            : (c->channel->senders.head != NULL ||
               ch_count > 0);

        TV_DBG_HOT("[DBG][select-detail] fast-path pid=%u case=%u ch=%p is_send=%d count=%zu cap=%zu closed=%d recv_head=%p send_head=%p ready=%d\n",
                proc->pid, idx, (void*)c->channel, c->is_send,
                ch_count, c->channel->capacity,
                c->channel->closed,
                (void*)c->channel->receivers.head,
                (void*)c->channel->senders.head,
                ready);

        if (ready) {
            int result;
            struct tv_process* woken = NULL;
            if (SELECT_IS_SEND_DIR(c->is_send)) {
                result = tv_channel_send_locked_nb(c->channel, proc,
                                                    c->value, c->export_handle,
                                                    &woken, c->nb);      /* a packet stays with its case: the select may still park it */
            } else if (c->channel->mb) {                 /* the ring's oldest message, as a receive takes it */
                result = tv_mb_take_locked(c->channel, proc, c->dest_reg) ? TV_CHAN_OK : TV_CHAN_EMPTY;
            } else {
                result = tv_channel_recv_locked(c->channel, proc,
                                                 c->dest_reg, &woken);
            }
            chan_unlock(c->channel);
            if (result == TV_CHAN_OK && c->channel->mb && !SELECT_IS_SEND_DIR(c->is_send))
                tv_mb_after_take(c->channel, proc);      /* parked senders come in behind it */

            if (woken) {
                if (proc->core.current_worker) {
                    if (tv_scheduler_handoff_local(proc->core.current_worker, woken))
                        tv_scheduler_notify_work(proc->core.current_worker->scheduler);
                } else {
                    tv_scheduler_submit(woken->core.scheduler, woken);
                }
            }

            if (result == TV_CHAN_OK) {
                TV_DBG_HOT("[DBG][select] wait FAST_PATH_READY pid=%u case=%u\n",
                        proc->pid, idx);
#ifdef TV_DEBUG_COUNTERS
                atomic_fetch_add_explicit(&dbg_select_fast_ready, 1,
                                          memory_order_relaxed);
#endif
                proc->core.base[ctx->token->result_reg].i64 = (int64_t)idx;
                tv_select_cleanup_roots(ctx, proc, (int32_t)idx);
                tv_select_token_release(ctx->token);
                return TV_SELECT_READY;
            }
            if (++idx >= num) idx = 0;
            continue;
        }
        chan_unlock(c->channel);
        if (++idx >= num) idx = 0;
    }

    if (closed_count == num) {
        TV_DBG("[DBG][select] wait ALL_CLOSED pid=%u\n", proc->pid);
        tv_select_cleanup_roots(ctx, proc, -1);
        proc->core.base[ctx->token->result_reg].i64 = -1;
        tv_select_token_release(ctx->token);
        return TV_SELECT_ALL_CLOSED;
    }

    if (has_default) {
        TV_DBG("[DBG][select] wait DEFAULT pid=%u\n", proc->pid);
        tv_select_cleanup_roots(ctx, proc, -1);
        proc->core.base[ctx->token->result_reg].i64 = -1;
        tv_select_token_release(ctx->token);
        return TV_SELECT_DEFAULT;
    }

    TV_DBG("[DBG][select-detail] fast-path MISS pid=%u — falling to slow path (checked %u cases, %u closed)\n",
            proc->pid, num, closed_count);
    return tv_select_wait_slow(ctx, proc);
}

int tv_select_wait_slow(tv_select_ctx* ctx, struct tv_process* proc) {
    TV_DBG("[DBG][select] slow ENTER pid=%u num_cases=%u\n",
            proc->pid, ctx->num_cases);
#ifdef TV_DEBUG_COUNTERS
    atomic_fetch_add_explicit(&dbg_select_slow_enter, 1, memory_order_relaxed);
#endif
    tv_check_pending_adoption(&proc->core);

    uint32_t restart_count = 0;
restart_select:
    TV_SPEC_PRE(SPEC_SEL_BLOCK, ctx->num_cases > 0);
    if (restart_count++ > 1024) {
#ifdef TV_DEBUG_COUNTERS
        fprintf(stderr, "FATAL: select slow-path restart limit exceeded pid=%u\n",
                proc->pid);
        abort();
#else
        tv_thread_yield();
        restart_count = 1;
#endif
    }

    tv_select_token* token = ctx->token;
    uint32_t saved_select_gen;
    saved_select_gen = tv_ps_arm_select(&proc->packed_state, (uintptr_t)token);
    TV_DBG("[DBG][select] slow pid=%u select_gen=%u\n", proc->pid, saved_select_gen);

    atomic_store_explicit(&token->winner, -1, memory_order_relaxed);
    atomic_store_explicit(&token->refcount, ctx->num_cases + 1,
                          memory_order_relaxed);
    atomic_store_explicit(&token->has_pending, 0, memory_order_relaxed);
    static _Atomic uint64_t next_epoch = 0;
    atomic_store_explicit(&token->epoch,
                          atomic_fetch_add(&next_epoch, 1),
                          memory_order_relaxed);

    atomic_thread_fence(memory_order_release);


    uint32_t registered = 0;

    for (uint32_t i = 0; i < ctx->num_cases; i++) {
        tv_select_case* c = &ctx->cases[i];
        tv_wait_node* node = tv_wait_node_alloc();
        node->is_inline = 0;
        node->process = proc;
        node->select_token = token;
        node->token_epoch = atomic_load_explicit(&token->epoch,
                                                  memory_order_relaxed);
        node->select_gen = saved_select_gen;
        node->case_index = i;

        chan_lock(c->channel);

        if (c->channel->closed &&                       /* a closed mailbox still holding messages is not done */
            !(c->channel->mb && !SELECT_IS_SEND_DIR(c->is_send) && tv_mb_has_message(c->channel))) {
            chan_unlock(c->channel);
            tv_wait_node_free(node);
            atomic_fetch_sub(&token->refcount, 1);
            continue;
        }

        if (atomic_load(&token->winner) >= 0) {
            chan_unlock(c->channel);
            tv_wait_node_free(node);
            int32_t remaining = ctx->num_cases - i;
            atomic_fetch_sub(&token->refcount, remaining);
            break;
        }

        {
            size_t ch_t = atomic_load_explicit(&c->channel->tail, memory_order_relaxed);
            size_t ch_h = atomic_load_explicit(&c->channel->head, memory_order_relaxed);
            size_t ch_count = ch_t - ch_h;
            if (c->channel->mb) ch_count = tv_mb_has_message(c->channel);
            int ready = SELECT_IS_SEND_DIR(c->is_send)
                ? (c->channel->receivers.head != NULL ||
                   (c->channel->mb ? tv_mb_has_room(c->channel) : ch_count < c->channel->send_limit))
                : (c->channel->senders.head != NULL ||
                   ch_count > 0);

            TV_DBG("[DBG][select-detail] slow-recheck pid=%u case=%u ch=%p is_send=%d count=%zu cap=%zu closed=%d recv_head=%p send_head=%p ready=%d\n",
                    proc->pid, i, (void*)c->channel, c->is_send,
                    ch_count, c->channel->capacity,
                    c->channel->closed,
                    (void*)c->channel->receivers.head,
                    (void*)c->channel->senders.head,
                    ready);

            if (ready) {
                int32_t expected = -1;
                if (!atomic_compare_exchange_strong(&token->winner,
                        &expected, (int32_t)i)) {
                    tv_wait_node_free(node);
                    chan_unlock(c->channel);
                    int32_t remaining = ctx->num_cases - i;
                    atomic_fetch_sub(&token->refcount, remaining);
                    break;
                }
                struct tv_process* woken = NULL;
                int result;
                if (SELECT_IS_SEND_DIR(c->is_send)) {
                    result = tv_channel_send_locked_nb(c->channel, proc,
                                                        c->value, c->export_handle,
                                                        &woken, c->nb);
                } else if (c->channel->mb) {
                    result = tv_mb_take_locked(c->channel, proc, c->dest_reg) ? TV_CHAN_OK : TV_CHAN_EMPTY;
                } else {
                    result = tv_channel_recv_locked(c->channel, proc,
                                                     c->dest_reg, &woken);
                }
                chan_unlock(c->channel);
                if (result == TV_CHAN_OK && c->channel->mb && !SELECT_IS_SEND_DIR(c->is_send))
                    tv_mb_after_take(c->channel, proc);

                if (woken) {
                    if (proc->core.current_worker) {
                        if (tv_scheduler_handoff_local(proc->core.current_worker, woken))
                            tv_scheduler_notify_work(proc->core.current_worker->scheduler);
                    } else {
                        tv_scheduler_submit(woken->core.scheduler, woken);
                    }
                }

                if (result == TV_CHAN_OK) {
                    tv_wait_node_free(node);
                    proc->core.base[token->result_reg].i64 = (int64_t)i;
                    int32_t remaining = ctx->num_cases - i;
                    atomic_fetch_sub(&token->refcount, remaining);
                    tv_select_sweep_attempt(ctx, proc, token, (tv_runtime*)proc->core.runtime);
                    tv_select_cleanup_roots(ctx, proc, (int32_t)i);
                    tv_select_token_release(token);
#ifdef TV_DEBUG_COUNTERS
                    atomic_fetch_add_explicit(&dbg_select_slow_ready, 1,
                                              memory_order_relaxed);
#endif
                    return TV_SELECT_READY;
                }
                {
                    int32_t exp_winner = (int32_t)i;
                    if (!atomic_compare_exchange_strong(&token->winner,
                                                        &exp_winner, -1)) {
                        tv_wait_node_free(node);
                        int32_t remaining = ctx->num_cases - i;
                        atomic_fetch_sub(&token->refcount, remaining);
                        break;
                    }
                    TV_SPEC_LINPT(SPEC_SEL_TOCTOU_ROLLBACK);
                }

                tv_wait_node_free(node);
                {
                    int32_t remaining = ctx->num_cases - i;
                    uint8_t result_reg = token->result_reg;
                    tv_runtime* rt = (tv_runtime*)proc->core.runtime;
                    atomic_fetch_sub(&token->refcount, remaining);

                    tv_ps_set_token(&proc->packed_state, 0);

                    tv_select_sweep_attempt(ctx, proc, token, rt);

                    tv_select_token_release(token);
                    tv_select_token* new_token = tv_select_token_alloc();
                    new_token->result_reg = result_reg;
                    ctx->token = new_token;
                }
                TV_DBG("[DBG][select] slow TOCTOU_RESTART pid=%u attempt=%u case=%u\n",
                        proc->pid, restart_count, i);
#ifdef TV_DEBUG_COUNTERS
                atomic_fetch_add_explicit(&dbg_toctou_restart, 1,
                                          memory_order_relaxed);
#endif
                goto restart_select;
            }
        }

        tv_pid_ref_inc(&((tv_runtime*)proc->core.runtime)->pid_table,
                       proc->pid);
#ifdef TV_DEBUG_COUNTERS
        atomic_fetch_add_explicit(&dbg_gpin_park, 1, memory_order_relaxed);
#endif
        if (SELECT_IS_SEND_DIR(c->is_send)) {
            node->value = c->value;
            node->export_handle = c->export_handle;
            node->export_generation = 0;
            node->export_control = NULL;
            node->sender_pid = c->nb;
            node->status_reg = token->result_reg;
            TV_DBG("[DBG][select] slow REG_SEND pid=%u case=%u ch=%p\n",
                    proc->pid, i, (void*)c->channel);
            wq_push(&c->channel->senders, node);
        } else {
            node->dest_reg = c->dest_reg;
            node->status_reg = token->result_reg;
            node->value.u64 = 0;
            node->export_handle = 0;
            node->sender_pid = 0;
            node->export_generation = 0;
            node->export_control = NULL;
            TV_DBG("[DBG][select] slow REG_RECV pid=%u case=%u ch=%p\n",
                    proc->pid, i, (void*)c->channel);
            wq_push(&c->channel->receivers, node);
        }

        registered++;
        chan_unlock(c->channel);
    }

    TV_DBG("[DBG][select] slow pid=%u registered=%u winner=%d\n",
            proc->pid, registered, (int)atomic_load(&token->winner));
    TV_CHAOS_YIELD();

    /* A mailbox post takes no lock: one that landed between a ring's ready test and this
     * process's node may have missed the node. With every node visible, look at each ring once
     * more (the fence pairs with the producer's after its publish) and claim the select for the
     * first that holds a message; its oldest message becomes the token's pending value. */
    for (uint32_t i = 0; i < ctx->num_cases && registered > 0; i++) {
        tv_select_case* c = &ctx->cases[i];
        if (!c->channel->mb || SELECT_IS_SEND_DIR(c->is_send)) continue;
        if (atomic_load(&token->winner) >= 0) break;
        chan_lock(c->channel);
        atomic_thread_fence(memory_order_seq_cst);
        int took = 0;
        if (tv_mb_has_message(c->channel)) {
            int32_t expected = -1;
            if (atomic_compare_exchange_strong(&token->winner, &expected, (int32_t)i))
                took = tv_mb_take_pending_locked(c->channel, token, c->dest_reg);
        }
        chan_unlock(c->channel);
        if (took) tv_mb_after_take(c->channel, proc);
    }

    if (registered == 0 && atomic_load(&token->winner) < 0) {
        TV_DBG("[DBG][select] slow ALL_CLOSED_REG pid=%u\n", proc->pid);
        proc->core.base[token->result_reg].i64 = -1;
        tv_select_cleanup_roots(ctx, proc, -1);
        tv_select_token_release(token);
        return TV_SELECT_ALL_CLOSED;
    }

    {
        int32_t winner = atomic_load_explicit(&token->winner, memory_order_seq_cst);
        if (winner >= 0) {
            TV_SPEC_POST(SPEC_SEL_BLOCK,
                winner >= 0 && (uint32_t)winner < ctx->num_cases);
            TV_DBG("[DBG][select] slow POST_REG_WINNER pid=%u winner=%d\n",
                    proc->pid, winner);
            tv_select_sweep_attempt(ctx, proc, token, (tv_runtime*)proc->core.runtime);
            if (!SELECT_IS_SEND_DIR(ctx->cases[winner].is_send))
                tv_select_deliver_pending(token, proc);
            proc->core.base[token->result_reg].i64 = (int64_t)winner;
            tv_select_cleanup_roots(ctx, proc, winner);
            tv_select_token_release(token);
#ifdef TV_DEBUG_COUNTERS
            atomic_fetch_add_explicit(&dbg_select_slow_ready, 1,
                                      memory_order_relaxed);
#endif
            return TV_SELECT_READY;
        }
    }

    TV_DBG("[DBG][select-detail] slow PRE_BLOCK pid=%u tok=%p — dumping all channel states:\n",
            proc->pid, (void*)token);
    for (uint32_t di = 0; di < ctx->num_cases; di++) {
        tv_select_case* dc = &ctx->cases[di];
        TV_DBG("[DBG][select-detail]   pre-block pid=%u case=%u ch=%p is_send=%d count=%zu cap=%zu closed=%d recv_head=%p send_head=%p\n",
                proc->pid, di, (void*)dc->channel, dc->is_send,
                (atomic_load_explicit(&dc->channel->tail, memory_order_relaxed) -
                 atomic_load_explicit(&dc->channel->head, memory_order_relaxed)),
                dc->channel->capacity,
                dc->channel->closed,
                (void*)dc->channel->receivers.head,
                (void*)dc->channel->senders.head);
    }
    if (proc->in_body) {                              /* a `when` body never waits */
        tv_set_body_wait_error(proc, "a select");
        return TV_SELECT_KILLED;
    }
    /* Publishing WAITING_CHAN lets a peer resume and finish the select
     * before this worker checks for an early winner. The context and its
     * nodes can all be gone by then. Pin both objects we still inspect. */
    tv_runtime* rt = (tv_runtime*)proc->core.runtime;
    uint32_t pid = proc->pid;
    tv_pid_ref_inc(&rt->pid_table, pid);
    atomic_fetch_add_explicit(&token->refcount, 1, memory_order_relaxed);
    if (!tv_ps_park_on(&proc->packed_state, TV_PROC_WAITING_CHAN, (uintptr_t)token, true)) {
        tv_select_token_release(token);
        tv_pid_ref_dec(rt, pid);
        TV_DBG("[DBG][select] slow PARK_REFUSED_KILL pid=%u\n", proc->pid);
        return TV_SELECT_KILLED;
    }
    TV_SPEC_POST(SPEC_SEL_BLOCK,
        atomic_load_explicit(&token->refcount, memory_order_relaxed) >= 1);
    TV_CHAOS_YIELD();

    int32_t winner = atomic_load_explicit(&token->winner, memory_order_seq_cst);
    bool recovered = winner >= 0 &&
        tv_ps_recover_select(&proc->packed_state, saved_select_gen, (uintptr_t)token);
    tv_select_token_release(token);
    tv_pid_ref_dec(rt, pid);

    /* Only successful recovery gives us back the context and its token reference. */
    if (recovered) {
        TV_SPEC_PRE(SPEC_SEL_SELF_RECOVER, winner >= 0 && (uint32_t)winner < ctx->num_cases);
        TV_SPEC_LINPT(SPEC_SEL_SELF_RECOVER);
        tv_select_sweep_attempt(ctx, proc, token, rt);
        if (!SELECT_IS_SEND_DIR(ctx->cases[winner].is_send))
            tv_select_deliver_pending(token, proc);
        proc->core.base[token->result_reg].i64 = (int64_t)winner;
        tv_select_cleanup_roots(ctx, proc, winner);
        tv_select_token_release(token);
#ifdef TV_DEBUG_COUNTERS
        atomic_fetch_add_explicit(&dbg_select_slow_ready, 1, memory_order_relaxed);
#endif
        return TV_SELECT_READY;
    }

#ifdef TV_DEBUG_COUNTERS
    atomic_fetch_add_explicit(&dbg_select_slow_blocked, 1, memory_order_relaxed);
#endif
    return TV_SELECT_BLOCKED;
}

#ifdef TV_DEBUG_COUNTERS
extern _Atomic uint64_t tv_dbg_pid_dec_calls;
extern _Atomic uint64_t tv_dbg_pid_dec_zero_edge;
void tv_channel_debug_dump_counters(void) {
    fprintf(stderr,
            "TVDBG gpin_park=%llu pid_dec_calls=%llu pid_dec_zero_edge=%llu\n",
            (unsigned long long)atomic_load_explicit(&dbg_gpin_park, memory_order_relaxed),
            (unsigned long long)atomic_load_explicit(&tv_dbg_pid_dec_calls, memory_order_relaxed),
            (unsigned long long)atomic_load_explicit(&tv_dbg_pid_dec_zero_edge, memory_order_relaxed));
    fprintf(stderr,
            "TVDBG claim_lost=%llu claim_success=%llu claim_self_recover=%llu "
            "claim_stale_running=%llu claim_stale_token=%llu toctou_restart=%llu "
            "sel_fast_ready=%llu sel_slow_enter=%llu sel_slow_ready=%llu "
            "sel_slow_blocked=%llu send_ok=%llu send_casfail_ok=%llu "
            "send_blocked=%llu recv_blocked=%llu\n",
            (unsigned long long)atomic_load_explicit(&dbg_claim_lost, memory_order_relaxed),
            (unsigned long long)atomic_load_explicit(&dbg_claim_success, memory_order_relaxed),
            (unsigned long long)atomic_load_explicit(&dbg_claim_self_recover, memory_order_relaxed),
            (unsigned long long)atomic_load_explicit(&dbg_claim_stale_running, memory_order_relaxed),
            (unsigned long long)atomic_load_explicit(&dbg_claim_stale_token, memory_order_relaxed),
            (unsigned long long)atomic_load_explicit(&dbg_toctou_restart, memory_order_relaxed),
            (unsigned long long)atomic_load_explicit(&dbg_select_fast_ready, memory_order_relaxed),
            (unsigned long long)atomic_load_explicit(&dbg_select_slow_enter, memory_order_relaxed),
            (unsigned long long)atomic_load_explicit(&dbg_select_slow_ready, memory_order_relaxed),
            (unsigned long long)atomic_load_explicit(&dbg_select_slow_blocked, memory_order_relaxed),
            (unsigned long long)atomic_load_explicit(&dbg_send_ok, memory_order_relaxed),
            (unsigned long long)atomic_load_explicit(&dbg_send_casfail_ok, memory_order_relaxed),
            (unsigned long long)atomic_load_explicit(&dbg_send_blocked, memory_order_relaxed),
            (unsigned long long)atomic_load_explicit(&dbg_recv_blocked, memory_order_relaxed));
    fflush(stderr);
}
#else
void tv_channel_debug_dump_counters(void) {  }
#endif


/* Experimental message construction. Ordinary allocation uses exactly the same GC argument.
 * The temporary context cannot collect: no references escape, and all allocations move.
 * Entry and exit are the only allocation-routing changes. */
typedef struct tv_message {
    tv_gc* gc;
    tv_reg root;
    uint8_t nullable, is_null, compact, root_is_ptr;
    struct tv_message* next;
    struct tv_message_pool* pool;
    uint16_t shape_id;
    uint16_t nfields;
    uint64_t blen;          /* a transferred byte buffer (nullable == 3): its length */
} tv_message;

/* A record packet: `nfields` of these follow the envelope in shape order, then the bytes of
 * every string field, in the same order. */
typedef struct tv_value_field {
    uint64_t v;
    uint32_t slen;
    uint8_t  str, null;
} tv_value_field;
static inline tv_value_field* tv_value_fields(tv_message* m) { return (tv_value_field*)(m + 1); }

/* Each checked-out context pins this pool, not its channel: unread queued
 * messages must never create a channel/envelope reference cycle. Slots have
 * one owner via exchange; no intrusive lock-free stack or ABA hazard. */
#define TV_MESSAGE_CHANNEL_SLOTS 64
struct tv_message_pool {
    _Atomic uint32_t refs;
    _Atomic uint32_t take;
    _Atomic uint32_t put;
    uint32_t mask;
    _Atomic(tv_message*) slots[TV_MESSAGE_CHANNEL_SLOTS];
};
static void tv_message_destroy(tv_message* m) {
    tv_gc_destroy(m->gc); TV_FREE(m);
}
static void tv_message_pool_release(struct tv_message_pool* pool) {
    if (!pool || atomic_fetch_sub_explicit(&pool->refs, 1, memory_order_acq_rel) != 1) return;
    for (unsigned i = 0; i <= pool->mask; i++) {
        tv_message* m = atomic_load_explicit(&pool->slots[i], memory_order_relaxed);
        if (m) tv_message_destroy(m);
    }
    TV_FREE(pool);
}
static struct tv_message_pool* tv_message_pool_get(tv_channel* channel) {
    static _Thread_local int enabled = -1;
    if (enabled < 0) {
        enabled = tv_env_first("TV_MESSAGE_CHANNEL_POOL") != '0';
    }
    if (!enabled || !channel) return NULL;
    struct tv_message_pool* pool = atomic_load_explicit(&channel->message_pool, memory_order_acquire);
    if (!pool) {
        struct tv_message_pool* fresh = TV_CALLOC(1, sizeof(*fresh));
        if (!fresh) return NULL;
        atomic_init(&fresh->refs, 1); /* channel ownership */
        unsigned cap = 2;
        while (cap < channel->capacity && cap < TV_MESSAGE_CHANNEL_SLOTS) cap *= 2;
        fresh->mask = cap - 1;
        if (!atomic_compare_exchange_strong_explicit(&channel->message_pool, &pool, fresh,
                                                      memory_order_release, memory_order_acquire))
            TV_FREE(fresh);
        else pool = fresh;
    }
    atomic_fetch_add_explicit(&pool->refs, 1, memory_order_relaxed);
    return pool;
}

/* Reuse only simple, bounded noncollecting heaps. More complex cleanup uses
 * normal destruction; no large intern table or finalizer storage is retained
 * by the pool. Ordinary GC allocation never tests this. */
static int tv_message_reset_for_pool(tv_gc* gc) {
    int simple = gc->state == TVGC_PHASE_PAUSE && gc->arena_count <= 2 &&
        gc->cells_allocated <= 4096 / TVGC_CELL_BYTES && !gc->fin_count &&
        !gc->imm_count && !gc->huge.count && !gc->ext_cells && !gc->strtab &&
        !gc->ssb_top && !gc->gray_q.size;
    for (unsigned i = 0; simple && i < TV_ARR_CACHE_CLASSES; i++)
        if (gc->arr_data_cache[i].count) simple = 0;
    for (unsigned i = 0; simple && i < gc->arena_count; i++)
        if (gc->arenas[i]->flags & (TVGC_AF_FIT_MODE | TVGC_AF_FULL | TVGC_AF_IN_GRAY_Q)) simple = 0;
    gc->core = NULL; gc->ctx = NULL;
    if (!simple) return 0;
    for (unsigned i = 0; i < gc->arena_count; i++) {
        tvgc_arena* a = gc->arenas[i];
        size_t first = TVGC_FIRST_CELL / TVGC_BM_WORD_BITS;
        size_t end = (a->bump_cell + TVGC_BM_WORD_BITS - 1) / TVGC_BM_WORD_BITS;
        memset(tvgc_arena_block_bm(a) + first, 0, (end - first) * sizeof(tvgc_bmword));
        memset(tvgc_arena_mark_bm(a) + first, 0, (end - first) * sizeof(tvgc_bmword));
        TVGC_POISON(tvgc_arena_cell(a, TVGC_FIRST_CELL),
                    (a->bump_cell - TVGC_FIRST_CELL) * TVGC_CELL_BYTES);
        a->bump_cell = a->scavenge_cell = TVGC_FIRST_CELL;
    }
    gc->cells_allocated = gc->arena_cells_allocated = gc->blocks_allocated = 0;
    gc->alloc_cursor = 0; gc->alloc_trip = INT64_MAX / 2;
    return 1;
}

/* Detached objects and external buffers belong to the receiver now. The donor
 * still carries their allocation counters, which otherwise reject an empty
 * context at the pool gate. Only reset bounded, completely empty contexts:
 * intern tables/caches can retain stale references and need normal teardown. */
static void tv_message_reuse_moved(tv_gc* gc) {
    if (gc->arena_count || gc->huge.slots || gc->fin_count || gc->imm_count ||
        gc->fin_cap > 64 || gc->imm_cap > 64 || gc->strtab ||
        gc->ssb_top || gc->gray_q.size || gc->huge_gray_count ||
        gc->state != TVGC_PHASE_PAUSE) return;
    for (unsigned i = 0; i < TV_ARR_CACHE_CLASSES; i++)
        if (gc->arr_data_cache[i].count) return;
    gc->ext_cells = 0;
    gc->cells_allocated = gc->arena_cells_allocated = gc->blocks_allocated = 0;
    gc->cycle_alloc_start = 0;
    gc->ext_at_cycle_end = 0;
}

/* Read flags once per thread; reachable only from message delivery. */
static unsigned tv_message_import_options(void) {
    static _Thread_local int options = -1;
    if (options < 0) {
        options = (tv_env_first("TV_MESSAGE_RECYCLE_MOVED") == '1' ? 1 : 0) |
                  (tv_env_first("TV_MESSAGE_UNMARKED_IMPORT") == '1' ? 2 : 0);
    }
    return (unsigned)options;
}

#define TV_MESSAGE_CACHE_MAX 8
static _Thread_local tv_message* message_cache;
static _Thread_local unsigned message_cache_count;
static int message_pool_enabled(void) {
    /* Configuration is fixed for a VM run; do not search the environment on
     * every begin/delivery. No ordinary allocation reaches this helper. */
    static _Thread_local int enabled = -1;
    if (enabled < 0) {
        enabled = tv_env_first("TV_MESSAGE_POOL") == '1';
    }
    return enabled;
}
static void tv_message_cache_drain(void) {
    while (message_cache) {
        tv_message* m = message_cache;
        message_cache = m->next;
        tv_message_destroy(m);
    }
    message_cache_count = 0;
}
static void tv_message_recycle(tv_message* m) {
    if (!m->gc) { if (m->nullable == 3) TV_FREE((void*)m->root.ptr); TV_FREE(m); return; }
    if (m->pool) {
        struct tv_message_pool* pool = m->pool;
        if (!tv_message_reset_for_pool(m->gc)) {
            tv_message_destroy(m);
            tv_message_pool_release(pool);
            return;
        }
        m->root.u64 = 0;
        unsigned index = atomic_fetch_add_explicit(&pool->put, 1, memory_order_relaxed) & pool->mask;
        tv_message* evicted = atomic_exchange_explicit(&pool->slots[index], m, memory_order_acq_rel);
        if (evicted) tv_message_destroy(evicted);
        tv_message_pool_release(pool);
        return;
    }
    if (message_pool_enabled() && message_cache_count < TV_MESSAGE_CACHE_MAX) {
        m->gc->core = NULL; m->gc->ctx = NULL;
        tv_gc_reset(m->gc);
        m->root.u64 = 0;
        m->next = message_cache; message_cache = m; message_cache_count++;
    } else { tv_message_destroy(m); }
}

static int tv_message_begin_impl(tv_core* core, tv_channel* channel) {
    if (core->arena_parent_gc) return 0;
    struct tv_message_pool* pool = tv_message_pool_get(channel);
    tv_message* m = NULL;
    if (pool) {
        unsigned index = atomic_fetch_add_explicit(&pool->take, 1, memory_order_relaxed) & pool->mask;
        m = atomic_exchange_explicit(&pool->slots[index], NULL, memory_order_acq_rel);
    } else if (message_pool_enabled() && message_cache) {
        m = message_cache; message_cache = m->next; message_cache_count--;
    }
    if (!m) {
        m = TV_CALLOC(1, sizeof(*m));
        if (!m) { tv_message_pool_release(pool); return 0; }
        m->gc = tv_gc_init_message(core->gc);
        if (!m->gc) { TV_FREE(m); tv_message_pool_release(pool); return 0; }
    }
    m->pool = pool;
    m->next = NULL; m->nullable = m->is_null = m->compact = 0;
    core->arena_pending_msg = m;
    tv_gc* gc = m->gc;
    gc->core = core; gc->ctx = core;
    gc->alloc_trip = INT64_MAX / 2;
    static _Thread_local uint32_t extent_cells;
    static _Thread_local int extent_initialized;
    if (!extent_initialized) {
        char* limit = tv_env_get("TV_MESSAGE_ARENA_KIB");
        if (limit) {
            unsigned long kb = strtoul(limit, NULL, 10);
            if (kb >= 1 && kb <= TVGC_ARENA_SIZE / 1024)
                extent_cells = (uint32_t)(kb * 1024 / TVGC_CELL_BYTES);
        }
        tv_env_free(limit);
        extent_initialized = 1;
    }
    gc->message_arena_cells = extent_cells;
    core->arena_parent_gc = core->gc; core->gc = gc;
    return 1;
}

int tv_message_begin(tv_core* core) { return tv_message_begin_impl(core, NULL); }
int tv_message_begin_channel(tv_core* core, tv_channel* channel) {
    return tv_message_begin_impl(core, channel);
}

static int tv_message_can_compact(tv_core* core, tv_message* m, int flags) {
    if (!(flags & 2) || !m->root.ptr) return 0;
    static _Thread_local int limit = -1;
    if (limit < 0) {
        limit = tv_env_int("TV_MESSAGE_COPY_MAX_BYTES", 1024);
        if (limit < 0) limit = 0;
        if (limit > 4096) limit = 4096;
    }
    /* Bound reclamation work as well as root size: don't free a large builder
     * full of garbage while holding a channel lock on the receiver's behalf. */
    if (!limit || m->gc->arena_count > 2 ||
        m->gc->cells_allocated + (uint64_t)m->gc->ext_cells > 4096 / TVGC_CELL_BYTES) return 0;
    tv_obj_header* h = (void*)m->root.ptr;
    if (h->type == TV_OBJ_STRING) return ((tv_string*)h)->len <= (uint64_t)limit;
    if (h->type == TV_OBJ_ARRAY) {
        tv_array* a = (void*)h;
        return !a->isptr && a->esize == 1 && !a->nullbm && a->len <= (uint64_t)limit;
    }
    if (h->type == TV_OBJ_STRUCT || h->type == TV_OBJ_STRUCT_PTR) {
        tv_struct* r = (void*)h;
        if (!core->program || r->shape_id >= core->program->num_structs) return 0;
        tv_loaded_struct_shape* shape = &core->program->struct_shapes[r->shape_id];
        if (!shape->num_fields || shape->num_fields > 4 || shape->num_fields * 8 > (unsigned)limit) return 0;
        for (unsigned i = 0; i < sizeof(r->ptrbm); i++) if (r->ptrbm[i]) return 0;
        return 1;
    }
    return 0;
}

int tv_message_end(tv_core* core, uint8_t dst, uint8_t src, int nullable) {
    if (!core->arena_parent_gc) return 0;
    tv_message* m = core->arena_pending_msg;
    if (!m) return 0;
    m->gc = core->gc; m->root = core->base[src]; m->nullable = (uint8_t)(nullable & 1);
    m->root_is_ptr = !!(nullable & 2);
    tv_regfile* rf = core->active_regfile;
    if ((nullable & 1) && rf && rf->null_bits) {
        uint32_t abs = (uint32_t)(core->base - rf->regs) + src;
        m->is_null = !!(rf->null_bits[TV_NB_WORD(abs)] & TV_NB_BIT(abs));
    }
    m->compact = (uint8_t)tv_message_can_compact(core, m, nullable);
    core->gc = core->arena_parent_gc; core->arena_parent_gc = NULL;
    m->gc->core = NULL; m->gc->ctx = NULL;
    core->base[dst].ptr = (uintptr_t)m;
    return 1;
}

void tv_message_abort(tv_core* core) {
    if (core->arena_parent_gc) {
        core->gc = core->arena_parent_gc; core->arena_parent_gc = NULL;
    }
    if (core->arena_pending_msg) {
        tv_message_drop(core->arena_pending_msg); core->arena_pending_msg = NULL;
    }
}

void tv_message_drop(void* envelope) {
    tv_message* m = envelope;
    if (m) tv_message_recycle(m);
}

/* What field `i` of `s` carries into the packet: the string to copy, or NULL for the slot's
 * raw bits (a scalar or a null). The shape's field kind decides; any other pointer field holds an
 * object the message's element type does not name (a field of a wider value than the channel's
 * type), dropped to null. */
static const tv_string* field_string(const tv_loaded_struct_shape* shape, unsigned i,
                                     const tv_struct* s, int* drop) {
    *drop = 0;
    const tv_struct_field_shape* f = &shape->fields[i];
    if (f->type.tag != TV_TAG_PTR || !s->data[i]) return NULL;
    if (f->type.sub == TV_PTR_SUB_STRING) return (const tv_string*)(uintptr_t)s->data[i];
    *drop = 1;
    return NULL;
}

/* Native packets own copies, never pointers into the sender heap.
 * gc==NULL: nullable is the packet kind (0 record, 1 inline bytes, 2 string,
 * 3 independently allocated bytes transferred to receiver storage).
 * Byte/string payload follows the envelope; root.u64 is its length. */
void* tv_value_pack(tv_core* core, void* record) {
    if (!record) return NULL;
    uint8_t type = tvgc_hdr_load(record) & TVGC_TYPE_MASK;
    if (type == TV_OBJ_ARRAY || type == TV_OBJ_STRING) {
        uint64_t len; const void* data; uint8_t kind;
        if (type == TV_OBJ_ARRAY) {
            tv_array* a = record;
            if (a->isptr || a->esize != 1 || a->nullbm) return NULL;
            len = a->len; data = a->data; kind = 1;
        } else { tv_string* str = record; len = str->len; data = str->data; kind = 2; }
        if (len > SIZE_MAX - sizeof(tv_message)) return NULL;
        /* A native owned buffer can become receiver array storage directly.
         * No sender alias survives; only the first memcpy is needed. */
        static _Thread_local int single_copy = -1;
        static _Thread_local size_t single_copy_min;
        if (single_copy < 0) {
            single_copy = tv_env_first("TV_MESSAGE_SINGLE_COPY") != '0';
            char* min = tv_env_get("TV_MESSAGE_SINGLE_COPY_MIN_BYTES");
            single_copy_min = min ? strtoull(min, NULL, 10) : 1024;
            tv_env_free(min);
        }
        if (kind == 1 && len && len >= single_copy_min && single_copy) {
            tv_message* m = TV_CALLOC(1, sizeof(*m));
            if (!m) return NULL;
            void* data_copy = TV_MALLOC((size_t)len);
            if (!data_copy) { TV_FREE(m); return NULL; }
            memcpy(data_copy, data, (size_t)len);
            m->nullable = 3; m->root.ptr = (uintptr_t)data_copy; m->blen = len;
            return m;
        }
        tv_message* m = TV_CALLOC(1, sizeof(*m) + (size_t)len);
        if (!m) return NULL;
        m->nullable = kind; m->root.u64 = len;
        if (len) memcpy(m + 1, data, (size_t)len);
        return m;
    }
    if (type != TV_OBJ_STRUCT && type != TV_OBJ_STRUCT_PTR) return NULL;
    tv_struct* s = record;
    if (s->shape_id >= core->program->num_structs) return NULL;
    tv_loaded_struct_shape* shape = &core->program->struct_shapes[s->shape_id];
    unsigned n = shape->num_fields;
    size_t bytes = 0;
    for (unsigned i = 0; i < n; i++) {
        int drop;
        const tv_string* str = field_string(shape, i, s, &drop);
        if (!str) continue;
        if (str->len > UINT32_MAX) return NULL;
        bytes += str->len;
    }
    if (bytes > SIZE_MAX - sizeof(tv_message) - n * sizeof(tv_value_field)) return NULL;
    tv_message* m = TV_CALLOC(1, sizeof(*m) + n * sizeof(tv_value_field) + bytes);
    if (!m) return NULL;
    m->shape_id = s->shape_id;
    m->nfields = (uint16_t)n;
    tv_value_field* fv = tv_value_fields(m);
    uint8_t* sb = (uint8_t*)(fv + n);
    for (unsigned i = 0; i < n; i++) {
        int drop;
        const tv_string* str = field_string(shape, i, s, &drop);
        if (str) {
            fv[i].str = 1; fv[i].slen = (uint32_t)str->len;
            memcpy(sb, str->data, (size_t)str->len); sb += str->len;
        } else fv[i].v = drop ? 0 : s->data[i];
        if (shape->nullbm_bytes && (tv_struct_nullbm(s)[i / 8] & (1u << (i % 8)))) fv[i].null = 1;
    }
    return m;
}

extern void* tv_asm_struct_alloc(tv_gc*, tv_loaded_program*, uint32_t);

/* A record packet as a struct of the receiver's heap, every string field a fresh string. The
 * caller holds collection off while the struct is unrooted. */
static tv_struct* tv_value_unpack(tv_core* core, tv_message* m) {
    tv_struct* s = tv_asm_struct_alloc(core->gc, core->program, m->shape_id);
    if (!s) return NULL;
    tv_loaded_struct_shape* shape = &core->program->struct_shapes[m->shape_id];
    tv_value_field* fv = tv_value_fields(m);
    const uint8_t* sb = (const uint8_t*)(fv + m->nfields);
    for (unsigned i = 0; i < m->nfields; i++) {
        if (fv[i].str) {
            tv_string* cs = tv_string_new_copy(core, sb, fv[i].slen);
            if (!cs) return NULL;
            s->data[i] = (uintptr_t)cs;
            sb += fv[i].slen;
        } else s->data[i] = fv[i].v;
        if (shape->nullbm_bytes) {
            if (fv[i].null) tv_struct_nullbm(s)[i / 8] |= (uint8_t)(1u << (i % 8));
            else tv_struct_nullbm(s)[i / 8] &= (uint8_t)~(1u << (i % 8));
        }
    }
    return s;
}

int tv_message_copy(tv_core* core, uint8_t dest, uint8_t src) {
    tv_obj_header* h = (tv_obj_header*)core->base[src].ptr;
    if (!h) { core->base[dest].u64 = 0; return 0; }
    tv_gc* gc = core->gc;
    tv_gc_pacing saved = tv_gc_suspend_pacing(gc);
    uint64_t before = gc->cells_allocated;
    void* res = NULL;
    int lightweight = 1;
    uint8_t type = tvgc_hdr_load(h) & TVGC_TYPE_MASK;
    if (type == TV_OBJ_STRING) {
        tv_string* str = (tv_string*)h;
        res = tv_string_new_copy(core, str->data, (size_t)str->len);
    } else if ((type == TV_OBJ_STRUCT || type == TV_OBJ_STRUCT_PTR) &&
               ((tv_struct*)h)->shape_id < core->program->num_structs) {
        tv_struct* s = (tv_struct*)h;
        tv_loaded_struct_shape* shape = &core->program->struct_shapes[s->shape_id];
        tv_struct* copy = tv_asm_struct_alloc(gc, core->program, s->shape_id);
        if (copy) {
            memcpy(copy->data, s->data, shape->data_size);
            if (shape->nullbm_bytes) memcpy(tv_struct_nullbm(copy), tv_struct_nullbm(s), shape->nullbm_bytes);
        }
        for (unsigned i = 0; copy && i < shape->num_fields; i++) {
            int drop;
            const tv_string* fs = field_string(shape, i, s, &drop);
            if (fs) {
                tv_string* cs = tv_string_new_copy(core, fs->data, (size_t)fs->len);
                if (!cs) copy = NULL; else copy->data[i] = (uintptr_t)cs;
            } else if (drop) copy->data[i] = 0;
        }
        res = copy;
    } else lightweight = 0;
    tv_gc_resume_pacing(gc, saved, (int64_t)(gc->cells_allocated - before));
    if (gc->state != TVGC_PHASE_PAUSE || gc->alloc_trip <= 0) core->safepoint_counter = 1;
    if (!lightweight) { tv_set_capture_copy_error((tv_process*)core->owner_process); return -1; }
    if (!res) { fprintf(stderr, "FATAL: message capture copy allocation failed\n"); abort(); }
    core->base[dest].ptr = (uintptr_t)res;
    return 0;
}

extern int tv_message_compact_graph(tv_core*, tv_gc*, tv_reg*);
void tv_message_deliver(tv_core* core, uint8_t reg) {
    tv_message* m = (tv_message*)core->base[reg].ptr;
    if (m->gc && m->compact) {
        tv_gc* gc = core->gc;
        tv_gc_pacing saved = tv_gc_suspend_pacing(gc);
        uint64_t before = gc->cells_allocated;
        tv_obj_header* src = (void*)m->root.ptr;
        void* copy = NULL;
        if (src->type == TV_OBJ_ARRAY) {
            tv_array* a = (void*)src;
            copy = tv_array_new_u8_copy(core, a->data, (size_t)a->len);
        } else if (src->type == TV_OBJ_STRING) {
            tv_string* str = (void*)src;
            copy = tv_string_new_copy(core, str->data, (size_t)str->len);
        } else {
            tv_struct* from = (void*)src;
            tv_struct* to = tv_asm_struct_alloc(gc, core->program, from->shape_id);
            if (to) {
                tv_loaded_struct_shape* shape = &core->program->struct_shapes[from->shape_id];
                memcpy(to->data, from->data, shape->data_size);
                if (shape->nullbm_bytes) memcpy(tv_struct_nullbm(to), tv_struct_nullbm(from), shape->nullbm_bytes);
            }
            copy = to;
        }
        tv_gc_resume_pacing(gc, saved, (int64_t)(gc->cells_allocated - before));
        if (!copy) { fprintf(stderr, "FATAL: compact message allocation failed\n"); abort(); }
        core->base[reg].ptr = (uintptr_t)copy;
        if (gc->state != TVGC_PHASE_PAUSE || gc->alloc_trip <= 0) core->safepoint_counter = 1;
        tv_message_recycle(m);
        return;
    }
    if (!m->gc) {
        /* Delivery may be on the waker's thread with a channel locked. Defer
         * collection to the receiver's next existing safepoint. */
        tv_gc* gc = core->gc;
        tv_gc_pacing saved = tv_gc_suspend_pacing(gc);
        uint64_t before = gc->cells_allocated;
        int64_t external_before = gc->ext_cells;
        void* object;
        if (m->nullable == 3) {
            tv_array* arr = (void*)tv_array_alloc(core, 0);
            if (arr) {
                arr->data = (void*)m->root.ptr; arr->len = arr->cap = m->blen;
                arr->esize = 1; arr->ext_flags = TV_ARRAY_EXT_PACKET;
                gc->ext_cells += (int64_t)((arr->len + TVGC_CELL_BYTES - 1) / TVGC_CELL_BYTES);
                m->root.ptr = 0; /* the receiver's finalizer now owns the native buffer */
            }
            object = arr;
        } else if (m->nullable) {
            object = m->nullable == 1 ? (void*)tv_array_new_u8_copy(core, m + 1, (size_t)m->root.u64)
                   : (void*)tv_string_new_copy(core, m + 1, (size_t)m->root.u64);
        } else {
            object = tv_value_unpack(core, m);
        }
        tv_struct* value = object;
        tv_gc_resume_pacing(gc, saved, (int64_t)(gc->cells_allocated - before)
                                        + (gc->ext_cells - external_before));
        if (!value) { fprintf(stderr,"FATAL: value message allocation failed\n"); abort(); }
        core->base[reg].ptr = (uintptr_t)value;
        if (gc->state != TVGC_PHASE_PAUSE || gc->alloc_trip <= 0) core->safepoint_counter = 1;
        TV_FREE(m); return;
    }
    if (m->root_is_ptr && !m->is_null && tv_message_compact_graph(core, m->gc, &m->root)) {
        core->base[reg] = m->root;
        tv_regfile* rf = core->active_regfile;
        if (m->nullable && rf && rf->null_bits) {
            uint32_t abs = (uint32_t)(core->base - rf->regs) + reg;
            TV_NB_CLR(rf, abs);
        }
        tv_message_recycle(m);
        return;
    }
    tvgc_package pkg;
    int64_t external = m->gc->ext_cells;
    int64_t trip = core->gc->alloc_trip;
    uint64_t cells = m->gc->cells_allocated;
    uint64_t arena_cells = m->gc->arena_cells_allocated;
    uint64_t blocks = m->gc->blocks_allocated;
    tvgc_detach(m->gc, &pkg);
    unsigned import_options = tv_message_import_options();
    /* Both opt-in policies apply only to flat payloads. General graphs keep
     * established adoption/recycle behavior; they did not show a broad win. */
    if (import_options) {
        tv_obj_header* root = m->root_is_ptr && !m->is_null ? (void*)m->root.ptr : NULL;
        int flat = root && (root->type == TV_OBJ_STRING ||
                   (root->type == TV_OBJ_ARRAY && !((tv_array*)root)->isptr));
        if (!flat) import_options = 0;
    }
    int adopted = (import_options & 2) ? tvgc_adopt_unmarked(core->gc, &pkg)
                                      : tvgc_adopt(core->gc, &pkg);
    if (!adopted) {
        fprintf(stderr, "FATAL: message arena adoption failed\n"); abort();
    }
    core->gc->ext_cells += external;
    /* Process-exit adoption requests an immediate GC step. Message arrival instead
     * consumes the normal allocation budget; forcing a step per tiny message
     * makes the receive path pay for collection on almost every delivery. */
    core->gc->cells_allocated += cells;
    core->gc->arena_cells_allocated += arena_cells;
    core->gc->blocks_allocated += blocks;
    core->gc->alloc_trip = trip - (int64_t)cells - external;
    /* A sparse message can add an arena for only a few cells. Charge arena
     * growth as well, and advance an active cycle at the next existing
     * safepoint. Do not collect here: delivery can hold the channel lock on
     * another thread while this receiver is parked. */
    if (core->gc->state != TVGC_PHASE_PAUSE || core->gc->alloc_trip <= 0 ||
        core->gc->arena_count > core->gc->arenas_at_cycle_end + TVGC_ADOPT_ARENA_SLACK) {
        core->gc->alloc_trip = 0;
        core->safepoint_counter = 1;
    }
    core->base[reg] = m->root;
    tv_regfile* rf = core->active_regfile;
    if (m->nullable && rf && rf->null_bits) {
        uint32_t abs = (uint32_t)(core->base - rf->regs) + reg;
        if (m->is_null) TV_NB_SET(rf, abs); else TV_NB_CLR(rf, abs);
    }
    if (import_options & 1) tv_message_reuse_moved(m->gc);
    tv_message_recycle(m);
}

/* Dedicated native dispatch keeps message opcodes out of the large generic
 * fallback switch used by ordinary struct allocations. */
int tv_message_boundary(tv_core* core, uint32_t inst) {
    if ((inst & 255) == ARENA_BEGIN) {
        tv_channel* ch = ((inst >> 16) & 255) ? (void*)core->base[(inst >> 8) & 255].ptr : NULL;
        return tv_message_begin_channel(core, ch);
    }
    return tv_message_end(core, (inst >> 8) & 255, (inst >> 24) & 255, (inst >> 16) & 255);
}
