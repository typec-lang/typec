/**
 * tv_mailbox.c — the ring behind `mailbox<T>(cap)`: the owner's inbox in std.concurrent.shared.
 *
 * A mailbox is a channel (tv_channel, capacity 0: the lock, the wait queues, close and kill
 * are the channel's) with a ring of its own beside it. Producers reserve a slot with a
 * compare-and-swap on the tail and publish it with the slot's sequence number (Vyukov's
 * bounded queue); the one consumer takes with plain loads and stores.
 * A body image small enough
 * (TV_IMG_INLINE_UPS upvalues) is copied into the slot, so nothing is malloc'd per message
 * and nothing is freed on the receiver's thread; anything else rides in the slot as a
 * channel slot would carry it (an exported pointer, a larger malloc'd image).
 *
 * Lost wakeups: a parked owner's node sits in the channel's receivers queue. A producer
 * publishes, fences, then looks at that queue; the owner pushes its node, fences, then looks
 * at the ring a last time. One of the two always sees the other. The same pair holds for a
 * producer parking on a full ring and the owner's wake of parked senders, which happens once
 * per drained half ring, all senders together, never once per message.
 */
#include "tv_channel.h"
#include "tv_process.h"
#include "tv_scheduler.h"
#include "tv_runtime.h"
#include "tv_malloc.h"
#include "vm_asm.h"
#include "tv_chaos.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static inline void mb_slot_capture_export(tv_channel_slot* slot,
                                          tv_process* sender) {
    slot->export_generation = 0;
    slot->export_control = NULL;
    if (slot->export_handle && slot->export_handle != TV_EXPORT_HANDLE_CHAN)
        slot->export_control = tv_export_capture_owner_lease(
            &sender->export_table, slot->export_handle,
            &slot->export_generation);
}

tv_mailbox* tv_mailbox_create(size_t cap) {
    size_t pow2 = 2;
    while (pow2 < cap) pow2 <<= 1;
    tv_mailbox* mb = (tv_mailbox*)TV_CALLOC(1, sizeof(tv_mailbox));
    if (!mb) return NULL;
    mb->slots = (tv_mb_slot*)TV_CALLOC(pow2, sizeof(tv_mb_slot));
    if (!mb->slots) { TV_FREE(mb); return NULL; }
    for (size_t i = 0; i < pow2; i++) atomic_init(&mb->slots[i].seq, i);
    mb->mask = pow2 - 1;
    mb->limit = cap ? cap : 1;
    return mb;
}

/* what the ring still holds goes the way a released channel's slots go */
void tv_mailbox_destroy(tv_mailbox* mb, struct tv_runtime* rt) {
    if (!mb) return;
    size_t h = atomic_load_explicit(&mb->head, memory_order_relaxed);
    size_t t = atomic_load_explicit(&mb->tail, memory_order_relaxed);
    for (; h < t; h++) {
        tv_mb_slot* slot = &mb->slots[h & mb->mask];
        if (atomic_load_explicit(&slot->seq, memory_order_acquire) != h + 1) continue;   /* reserved, never published */
        if (slot->kind == TV_MB_SLOT) tv_chan_slots_drop(rt, &slot->u.ex, 1);
    }
    TV_FREE(mb->slots);
    TV_FREE(mb);
}

/* Give a taken slot back to the producers and move the head past it. */
static inline void mb_release_head(tv_mailbox* mb, size_t h, tv_mb_slot* slot) {
    atomic_store_explicit(&slot->seq, h + mb->mask + 1, memory_order_seq_cst);
    atomic_store_explicit(&mb->head, h + 1, memory_order_release);
}

/* Whether a message is waiting at the head: skip slots in the way are stepped over here, by
 * the consumer role (the owner, or whoever holds the lock while the owner is parked). */
static int mb_has_message(tv_mailbox* mb) {
    for (;;) {
        size_t h = atomic_load_explicit(&mb->head, memory_order_relaxed);
        tv_mb_slot* slot = &mb->slots[h & mb->mask];
        if (atomic_load_explicit(&slot->seq, memory_order_acquire) != h + 1) return 0;
        if (slot->kind != TV_MB_SKIP) return 1;
        mb_release_head(mb, h, slot);
    }
}

static inline size_t mb_count(const tv_mailbox* mb) {
    return atomic_load_explicit(&mb->tail, memory_order_seq_cst)
         - atomic_load_explicit(&mb->head, memory_order_seq_cst);
}

/* the woken process onto a worker, the way every channel wake does it */
static void mb_place(struct tv_process* by, struct tv_process* w) {
    if (by->core.current_worker) {
        if (tv_scheduler_handoff_local(by->core.current_worker, w))
            tv_scheduler_notify_work(by->core.current_worker->scheduler);
    } else {
        tv_scheduler_submit(w->core.scheduler, w);
    }
}

/* Reserve the next slot. The slot's sequence equals the position while it is free for the
 * producer at that position, position + 1 once published, and position + ring size once the
 * consumer has taken it. NULL when the slot at the tail still holds an unread message. */
static tv_mb_slot* mb_reserve(tv_mailbox* mb, size_t* pos) {
    for (;;) {
        size_t t = atomic_load_explicit(&mb->tail, memory_order_relaxed);
        if (t - atomic_load_explicit(&mb->head, memory_order_acquire) >= mb->limit) {
            if (t == atomic_load_explicit(&mb->tail, memory_order_relaxed)) return NULL;   /* full */
            continue;
        }
        tv_mb_slot* slot = &mb->slots[t & mb->mask];
        size_t s = atomic_load_explicit(&slot->seq, memory_order_acquire);
        intptr_t d = (intptr_t)s - (intptr_t)t;
        if (d == 0) {
            if (atomic_compare_exchange_weak_explicit(&mb->tail, &t, t + 1,
                                                      memory_order_relaxed, memory_order_relaxed)) {
                *pos = t;
                return slot;
            }
        } else if (d < 0) {
            return NULL;                                   /* full */
        }
        /* d > 0: another producer took this position; read the tail again */
    }
}

/* The reply token a body carries: the last upvalue of a `when` expression's body
 * (TV_FUNC_ASK_BODY), 0 for any other body. */
static uint64_t mb_ask_token(const tv_loaded_program* prog, uint16_t func_index, uint8_t envsize,
                             const tv_reg* ups) {
    if (!envsize || func_index >= prog->num_functions) return 0;
    if (!(prog->functions[func_index].flags & TV_FUNC_ASK_BODY)) return 0;
    return ups[envsize - 1].u64;
}

/* The same for a body that rides in a slot as a channel slot carries it: a malloc'd image, or a
 * closure exported from the sender's heap, which its export keeps alive until it is cleared. */
static uint64_t mb_slot_token(const tv_loaded_program* prog, const tv_channel_slot* ex) {
    if (!ex->value.ptr) return 0;
    if (!ex->export_handle && ex->sender_pid == TV_CHAN_IMAGE) {
        const tv_closure_image* im = (const tv_closure_image*)ex->value.ptr;
        return mb_ask_token(prog, im->func_index, im->envsize, im->ups);
    }
    if (ex->export_handle && ex->export_handle != TV_EXPORT_HANDLE_CHAN) {
        const tv_closure* cl = (const tv_closure*)ex->value.ptr;
        if ((tvgc_hdr_load(cl) & TVGC_TYPE_MASK) != TV_OBJ_CLOSURE) return 0;
        return mb_ask_token(prog, cl->func_index, cl->envsize, cl->ups);
    }
    return 0;
}

/* The oldest message into a process's register. The consumer role is exclusive: the owner
 * when it runs, or whoever holds the channel's lock while the owner is parked (tv_mb_take and
 * select refuse any other process). A body refills the owner's resident closure, and the body's
 * reply token, if it has one, is kept until the reply (tv_process.serve_tok). */
static int mb_take_into(tv_channel* ch, struct tv_process* p, uint8_t dest_reg) {
    tv_mailbox* mb = ch->mb;
    if (!mb_has_message(mb)) return 0;
    size_t h = atomic_load_explicit(&mb->head, memory_order_relaxed);
    tv_mb_slot* slot = &mb->slots[h & mb->mask];
    int own = ch == atomic_load_explicit(&p->owned_mb, memory_order_relaxed);
    if (slot->kind == TV_MB_IMAGE) {
        /* copied into the process's closure now, before the slot is given back */
        tv_closure* cl = tv_closure_for_image(&p->core, dest_reg, slot->func_index, slot->envsize, slot->offset, own);
        if (cl) {
            memcpy(cl->ups, slot->u.ups, (size_t)slot->envsize * sizeof(tv_reg));
            cl->upbm[0] = slot->upbm;
        }
        if (own) p->serve_tok = mb_ask_token(p->core.program, slot->func_index, slot->envsize, slot->u.ups);
    } else {
        if (own) p->serve_tok = mb_slot_token(p->core.program, &slot->u.ex);
        tv_chan_deliver_slot(p, dest_reg, &slot->u.ex);
    }
    mb_release_head(mb, h, slot);
    if (own) p->in_body = 1;                             /* the owner runs a body until its next take */
    return 1;
}

/* tail minus head: a reservation still being written counts too, so an owner with a post in
 * flight is seen as busy rather than about to park */
int tv_mb_pending(tv_channel* ch) {
    return ch && ch->mb && mb_count(ch->mb) != 0;
}

/* The oldest message into a select token's pending value, which must outlive the slot: an
 * inline image is duplicated and goes on as a malloc'd one. */
static int mb_take_pending(tv_channel* ch, tv_select_token* tok, uint8_t dest_reg) {
    tv_mailbox* mb = ch->mb;
    if (!mb_has_message(mb)) return 0;
    size_t h = atomic_load_explicit(&mb->head, memory_order_relaxed);
    tv_mb_slot* slot = &mb->slots[h & mb->mask];
    if (slot->kind == TV_MB_IMAGE) {
        tok->pending_value.ptr = (uintptr_t)tv_closure_image_from_parts(slot->func_index, slot->envsize,
                                                                        slot->offset, &slot->upbm, slot->u.ups);
        tok->pending_export_handle = 0;
        tok->pending_export_generation = 0;
        tok->pending_export_control = NULL;
        tok->pending_sender_pid = TV_CHAN_IMAGE;
    } else {
        tok->pending_value = slot->u.ex.value;
        tok->pending_export_handle = slot->u.ex.export_handle;
        tok->pending_export_generation = slot->u.ex.export_generation;
        tok->pending_export_control = slot->u.ex.export_control;
        tok->pending_sender_pid = slot->u.ex.sender_pid;   /* the slot's pid reference goes with it */
    }
    tok->pending_dest_reg = dest_reg;
    atomic_store_explicit(&tok->has_pending, 1, memory_order_release);
    mb_release_head(mb, h, slot);
    return 1;
}

/* Under the lock, with the ring non-empty: give the oldest message to a parked receiver and
 * return it to be scheduled, or NULL when no receiver could be woken. */
static struct tv_process* mb_wake_receiver(tv_channel* ch) {
    while (ch->receivers.head) {
        tv_wait_node* node = wq_pop(&ch->receivers);
        if (!node) break;
        if (node->select_token) {
            tv_select_token* tok = node->select_token;
            uint8_t dreg = node->dest_reg;
            struct tv_process* w = NULL;
            if (chan_try_claim_select(node, ch, &w)) continue;
            if (!mb_take_pending(ch, tok, dreg)) {
                fprintf(stderr, "FATAL: mailbox: a won select claim found the ring empty\n");
                abort();
            }
            return w;
        }
        struct tv_process* r = node->process;
        if (!tv_ps_wake(&r->packed_state, TV_PROC_WAITING_CHAN)) {
            tv_wait_node_consume(node);
            continue;
        }
        if (!mb_take_into(ch, r, node->dest_reg)) {
            fprintf(stderr, "FATAL: mailbox: a parked receiver found the ring empty\n");
            abort();
        }
        r->core.base[node->status_reg].u64 = TV_CHAN_OK;
        tv_wait_node_consume(node);
        return r;
    }
    return NULL;
}

/* Claim the next slot for a post: TV_CHAN_OK with *slot and *t set, TV_CHAN_FULL, or
 * TV_CHAN_CLOSED (a slot claimed after the close is published as a skip). */
static int mb_post_claim(tv_channel* ch, uint16_t worker_id, tv_mb_slot** slot_out, size_t* t_out) {
    tv_mailbox* mb = ch->mb;
    if (atomic_load_explicit(&ch->closed, memory_order_relaxed)) return TV_CHAN_CLOSED;   /* the cheap answer */
    /* bodies queued by `when` bodies that would not wait were sent before this post: it goes
     * behind them (a post that happens after one of them sees the count) */
    if (atomic_load_explicit(&mb->queued, memory_order_relaxed)) return TV_CHAN_FULL;
    TV_CHAOS_YIELD();                                    /* a close can land here... */
    size_t t;
    tv_mb_slot* slot = mb_reserve(mb, &t);
    if (!slot) return TV_CHAN_FULL;
    TV_CHAOS_YIELD();                                    /* ...or here, between the claim and the look */
    /* The deciding look at `closed` comes after the reservation and pairs with the closer's
     * look at the tail after its store (both seq_cst): either this producer sees the close
     * and leaves a skip, or the closer and the owner's drain see the reservation and wait
     * for its publish. Nothing sent before the close is lost, nothing after it is kept. */
    atomic_thread_fence(memory_order_seq_cst);
    if (atomic_load_explicit(&ch->closed, memory_order_seq_cst)) {
        slot->kind = TV_MB_SKIP;
        atomic_store_explicit(&slot->seq, t + 1, memory_order_seq_cst);
        return TV_CHAN_CLOSED;
    }
    /* the channel line is what the owner reads after every take: written only when it changes */
    if (atomic_load_explicit(&ch->send_worker, memory_order_relaxed) != worker_id)
        atomic_store_explicit(&ch->send_worker, worker_id, memory_order_relaxed);
    *slot_out = slot;
    *t_out = t;
    return TV_CHAN_OK;
}

/* Publish a filled slot; a parked owner gets the oldest message from this thread (see the file
 * comment): the seq_cst store and load pair with the fence the owner puts between its node and
 * its last look at the ring */
static void mb_post_publish(tv_channel* ch, struct tv_process* sender, tv_mb_slot* slot, size_t t,
                            int locked, struct tv_process** woken_out) {
    tv_mailbox* mb = ch->mb;
    atomic_store_explicit(&slot->seq, t + 1, memory_order_seq_cst);
    if (atomic_load_explicit(&ch->receivers.head, memory_order_seq_cst)) {
        if (!locked) chan_lock(ch);
        struct tv_process* w = ch->receivers.head && mb_has_message(mb) ? mb_wake_receiver(ch) : NULL;
        if (!locked) chan_unlock(ch);
        if (w) {
            if (woken_out) *woken_out = w;
            else mb_place(sender, w);
        }
    }
}

int tv_mb_post(tv_channel* ch, struct tv_process* sender, tv_reg value, uint32_t export_handle,
               uint32_t nb, int locked, int pinned, struct tv_process** woken_out) {
    tv_mb_slot* slot;
    size_t t;
    int r = mb_post_claim(ch, sender->current_worker_id, &slot, &t);
    if (r != TV_CHAN_OK) return r;
    const tv_closure_image* im = (!export_handle && nb == TV_CHAN_IMAGE) ? (const tv_closure_image*)value.ptr : NULL;
    if (im && im->envsize <= TV_IMG_INLINE_UPS) {
        slot->kind = TV_MB_IMAGE;
        slot->func_index = im->func_index;
        slot->envsize = im->envsize;
        slot->offset = im->offset;
        slot->upbm = im->upbm[0];
        memcpy(slot->u.ups, im->ups, (size_t)im->envsize * sizeof(tv_reg));
        tv_closure_image_free((void*)value.ptr);          /* on the thread that made it */
    } else {
        slot->kind = TV_MB_SLOT;
        slot->u.ex.value = tv_chan_image_kept(value, export_handle, nb);   /* a larger body: the slot keeps a copy */
        slot->u.ex.export_handle = export_handle;
        if (pinned && export_handle && export_handle != TV_EXPORT_HANDLE_CHAN) {
            tv_wait_node* node = &sender->inline_wait_node;
            slot->u.ex.export_control = node->export_control;
            slot->u.ex.export_generation = node->export_generation;
            node->export_control = NULL;
            node->export_generation = 0;
        } else {
            mb_slot_capture_export(&slot->u.ex, sender);
        }
        slot->u.ex.sender_pid = (export_handle && export_handle != TV_EXPORT_HANDLE_CHAN) ? sender->pid : nb;
        if (export_handle && export_handle != TV_EXPORT_HANDLE_CHAN && !pinned)
            tv_pid_ref_inc(&((tv_runtime*)sender->core.runtime)->pid_table, sender->pid);
    }
    mb_post_publish(ch, sender, slot, t, locked, woken_out);
    return TV_CHAN_OK;
}

int tv_mb_post_caps(tv_channel* ch, struct tv_process* sender, uint16_t func_index, uint8_t envsize,
                    uint8_t offset, uint8_t upbm, const tv_reg* ups) {
    tv_mb_slot* slot;
    size_t t;
    int r = mb_post_claim(ch, sender->current_worker_id, &slot, &t);
    if (r != TV_CHAN_OK) return r;
    slot->kind = TV_MB_IMAGE;
    slot->func_index = func_index;
    slot->envsize = envsize;
    slot->offset = offset;
    slot->upbm = upbm;
    memcpy(slot->u.ups, ups, (size_t)envsize * sizeof(tv_reg));
    mb_post_publish(ch, sender, slot, t, 0, NULL);
    return TV_CHAN_OK;
}

/* Under the lock: parked senders' messages into the ring, the senders woken, at most a
 * batch of them; the woken processes are handed back to be scheduled after the unlock. */
static int mb_refill_locked(tv_channel* ch, struct tv_process** woken) {
    tv_mailbox* mb = ch->mb;
    int nw = 0;
    while (ch->senders.head && nw < TV_CHAN_WAKE_BATCH) {
        /* The slot first: running senders fill the ring meanwhile, and a reservation cannot
         * be given back, so a node that turns out undeliverable publishes a skip. The message
         * goes in before the sender's wake is tried, so a wake that loses (a killer owns it)
         * drops nothing, as the channel's own backfill promises. */
        size_t t;
        tv_mb_slot* slot = mb_reserve(mb, &t);
        if (!slot) break;                                   /* full again: the rest stay parked */
        tv_wait_node* node = wq_pop(&ch->senders);
        struct tv_process* w = NULL;
        slot->kind = TV_MB_SKIP;
        if (node) {
            tv_channel_slot ex;
            ex.value = node->value;
            ex.export_handle = node->export_handle;
            ex.export_generation = node->export_generation;
            ex.export_control = node->export_control;
            ex.sender_pid = node->sender_pid;
            if (node->select_token) {
                if (!chan_try_claim_select(node, ch, &w)) { slot->kind = TV_MB_SLOT; slot->u.ex = ex; }
            } else if (!node->process) {                /* a `when` body's send that did not wait */
                slot->kind = TV_MB_SLOT;
                slot->u.ex = ex;
                tv_wait_node_free(node);
                atomic_fetch_sub_explicit(&mb->queued, 1, memory_order_relaxed);
            } else {
                slot->kind = TV_MB_SLOT;
                slot->u.ex = ex;
                w = node->process;
                if (tv_ps_wake(&w->packed_state, TV_PROC_WAITING_CHAN))
                    w->core.base[node->status_reg].u64 = TV_CHAN_OK;
                else
                    w = NULL;
                tv_wait_node_consume(node);
            }
        }
        atomic_store_explicit(&slot->seq, t + 1, memory_order_release);
        if (w) woken[nw++] = w;
    }
    return nw;
}

/* Under the lock, on a closed mailbox: the bodies still queued come into the ring. The close
 * woke every parked sender and no sender parks on a closed mailbox, so only bodies that did not
 * wait are left, and nobody is woken. */
static void mb_refill_closed_locked(tv_channel* ch) {
    struct tv_process* woken[TV_CHAN_WAKE_BATCH];
    if (mb_refill_locked(ch, woken)) {
        fprintf(stderr, "FATAL: mailbox: a closed mailbox still had a parked sender\n");
        abort();
    }
}

/* A `when` body's send into a full mailbox: an owner never waits, so the body is queued with the
 * parked senders' nodes, in a node of its own with no sender behind it, and the mailbox's owner
 * moves it into the ring with them (mb_refill_locked). The mailbox counts what is queued this
 * way (tv_mailbox.queued), and while the count is not zero every post goes behind the queue:
 * the send has returned, so a send that happens after it, from any process, must run after it.
 * Under the lock: a closed mailbox refuses it; the ring is tried once more, and a parked owner
 * gets the body from that post, since an owner parks on an empty ring only after taking what
 * is queued. TV_CHAN_OK or TV_CHAN_CLOSED; the caller drops a refused value as for any refused
 * send. */
int tv_mb_post_overflow(tv_channel* ch, struct tv_process* sender, tv_reg value, uint32_t export_handle,
                        uint32_t nb) {
    tv_runtime* rt = (tv_runtime*)sender->core.runtime;
    chan_lock(ch);
    if (ch->closed) {
        chan_unlock(ch);
        return TV_CHAN_CLOSED;
    }
    {
        struct tv_process* w = NULL;
        int r = tv_mb_post(ch, sender, value, export_handle, nb, 1, 0, &w);
        if (r != TV_CHAN_FULL) {
            chan_unlock(ch);
            if (w) mb_place(sender, w);
            return r;
        }
    }
    tv_wait_node* node = tv_wait_node_alloc();
    if (!node) {
        fprintf(stderr, "FATAL: mailbox: no memory for a queued body\n");
        abort();
    }
    memset(node, 0, sizeof(*node));
    node->process = NULL;
    node->value = tv_chan_image_kept(value, export_handle, nb);     /* the node outlives the scratch */
    node->export_handle = export_handle;
    node->export_generation = 0;
    node->export_control = NULL;
    if (export_handle && export_handle != TV_EXPORT_HANDLE_CHAN)
        node->export_control = tv_export_capture_owner_lease(
            &sender->export_table, export_handle,
            &node->export_generation);
    node->sender_pid = (export_handle && export_handle != TV_EXPORT_HANDLE_CHAN) ? sender->pid : nb;
    if (export_handle && export_handle != TV_EXPORT_HANDLE_CHAN) tv_pid_ref_inc(&rt->pid_table, sender->pid);
    wq_push(&ch->senders, node);
    atomic_fetch_add_explicit(&ch->mb->queued, 1, memory_order_relaxed);
    TV_STAT_INC(rt, mb_overflow_queued);
    chan_unlock(ch);
    return TV_CHAN_OK;
}

/* What a body's queued node carries goes the way a released slot goes, and the node is freed:
 * the owner ended, or the mailbox was released, before the owner moved it in. */
void tv_mb_drop_overflow_node(tv_channel* ch, struct tv_runtime* rt, tv_wait_node* node) {
    atomic_fetch_sub_explicit(&ch->mb->queued, 1, memory_order_relaxed);
    tv_channel_slot ex;
    ex.value = node->value;
    ex.export_handle = node->export_handle;
    ex.export_generation = node->export_generation;
    ex.export_control = node->export_control;
    ex.sender_pid = node->sender_pid;
    tv_chan_slots_drop(rt, &ex, 1);
    tv_wait_node_free(node);
}

/* After a take: parked senders are moved into the ring and woken, all together, once the
 * ring is at most half full. The owner only ever waits on its mailbox, so a sender left
 * parked a while blocks nothing the owner needs. The seq_cst load pairs with the fence a
 * sender puts between its node and its last look at the ring. */
static void mb_after_take(tv_channel* ch, struct tv_process* receiver) {
    tv_mailbox* mb = ch->mb;
    if (!atomic_load_explicit(&ch->senders.head, memory_order_seq_cst)) return;
    if (mb_count(mb) > mb->limit / 2) return;
    struct tv_process* woken[TV_CHAN_WAKE_BATCH];
    chan_lock(ch);
    int nw = mb_refill_locked(ch, woken);
    chan_unlock(ch);
    for (int i = 0; i < nw; i++) mb_place(receiver, woken[i]);
}

int tv_mb_consumer_ok(tv_channel* ch, struct tv_process* p) {
    if (ch == atomic_load_explicit(&p->owned_mb, memory_order_relaxed)) return 1;
    tv_mailbox* mb = ch->mb;
    uint64_t me = p->public_pid + 1;
    uint64_t cur = atomic_load_explicit(&mb->consumer, memory_order_acquire);
    if (cur == me) return 1;

    tv_runtime* rt = (tv_runtime*)p->core.runtime;
    if (!rt) return 0;
    if (!cur) {
        chan_lock(ch);
        cur = atomic_load_explicit(&mb->consumer, memory_order_acquire);
        if (!cur) {
            mb->consumer_slot = p->pid;
            atomic_store_explicit(&mb->consumer, me, memory_order_release);
        }
        chan_unlock(ch);
        if (!cur || cur == me) return 1;
    }

    /* claimers of one mailbox take turns on its own lock; the consumer they may replace is
     * pinned through the pid entry, so its struct stays while its number is read */
    tv_pid_table* table = &rt->pid_table;
    chan_lock(ch);
    cur = atomic_load_explicit(&mb->consumer, memory_order_acquire);
    uint32_t pinned_slot = mb->consumer_slot;
    tv_process* live = tv_pid_table_get_ref(table, pinned_slot);
    int ok = !live || live->public_pid + 1 != cur || cur == me;
    if (ok) {
        mb->consumer_slot = p->pid;
        atomic_store_explicit(&mb->consumer, me, memory_order_release);
    }
    chan_unlock(ch);
    if (live) tv_pid_ref_dec(rt, pinned_slot);
    return ok;
}

/* Under the lock. A closed mailbox whose ring is drained brings its queued bodies in first. */
int tv_mb_has_message(tv_channel* ch) {
    if (mb_has_message(ch->mb)) return 1;
    if (!ch->closed || !ch->senders.head || mb_count(ch->mb) != 0) return 0;
    mb_refill_closed_locked(ch);
    return mb_has_message(ch->mb);
}

int tv_mb_take_locked(tv_channel* ch, struct tv_process* p, uint8_t dest_reg) {
    return mb_take_into(ch, p, dest_reg);
}

int tv_mb_take_pending_locked(tv_channel* ch, tv_select_token* tok, uint8_t dest_reg) {
    return mb_take_pending(ch, tok, dest_reg);
}

/* room for one more post: nothing queued ahead of it and a free slot at the tail */
int tv_mb_has_room(tv_channel* ch) {
    tv_mailbox* mb = ch->mb;
    if (atomic_load_explicit(&mb->queued, memory_order_relaxed)) return 0;
    return mb_count(mb) < mb->limit;
}

void tv_mb_after_take(tv_channel* ch, struct tv_process* receiver) { mb_after_take(ch, receiver); }

int tv_mb_try_take(tv_channel* ch, struct tv_process* receiver, uint8_t dest_reg) {
    if (!tv_mb_consumer_ok(ch, receiver)) {
        tv_set_not_owner_error(receiver, "a tryRecv");
        return TV_CHAN_KILLED;
    }
    if (mb_take_into(ch, receiver, dest_reg)) { mb_after_take(ch, receiver); return TV_CHAN_OK; }
    if (!atomic_load_explicit(&ch->closed, memory_order_acquire)) return TV_CHAN_EMPTY;
    /* closed: a slot reserved before the close is published a few instructions later (see
     * tv_mb_take); Closed only once the ring is drained to its tail and nothing is queued */
    atomic_thread_fence(memory_order_seq_cst);
    for (;;) {
        while (mb_count(ch->mb) != 0) {
            if (mb_take_into(ch, receiver, dest_reg)) { mb_after_take(ch, receiver); return TV_CHAN_OK; }
            tv_cpu_pause();
        }
        if (!atomic_load_explicit(&ch->mb->queued, memory_order_relaxed)) return TV_CHAN_CLOSED;
        chan_lock(ch);
        mb_refill_closed_locked(ch);
        chan_unlock(ch);
    }
}

int tv_mb_take(tv_channel* ch, struct tv_process* receiver, uint8_t dest_reg, uint8_t status_reg) {
    tv_runtime* rt = (tv_runtime*)receiver->core.runtime;
    int own = ch == atomic_load_explicit(&receiver->owned_mb, memory_order_relaxed);
    if (!own && !tv_mb_consumer_ok(ch, receiver)) {
        tv_set_not_owner_error(receiver, "a receive");   /* the ring has one consumer */
        return TV_CHAN_KILLED;
    }
    if (own) receiver->in_body = 0;                      /* back for the next body */
    if (mb_take_into(ch, receiver, dest_reg)) { mb_after_take(ch, receiver); return TV_CHAN_OK; }
    if (receiver->in_body) {                             /* an owner's body, on an empty inbox */
        tv_set_body_wait_error(receiver, "a receive");
        return TV_CHAN_KILLED;
    }

    /* a sender running on another worker is about to publish: a bounded wait before the park,
     * only while this worker has nothing else to run (an asker this owner just answered may
     * sit in its runnext, and no other worker can take it from there) */
    uint16_t sw = atomic_load_explicit(&ch->send_worker, memory_order_relaxed);
    tv_worker* w = (tv_worker*)receiver->core.current_worker;
    if (sw != receiver->current_worker_id && sw != TV_CHAN_WORKER_NONE
        && w && tv_scheduler_worker_may_sleep(w)) {
        for (int i = 0; i < TV_CHAN_SPIN; i++) {
            if (mb_take_into(ch, receiver, dest_reg)) { mb_after_take(ch, receiver); return TV_CHAN_OK; }
            if ((i & 63) == 63 && !tv_scheduler_worker_may_sleep(w)) break;
            tv_cpu_pause();
        }
    }

    chan_lock(ch);
    atomic_store_explicit(&ch->recv_worker, receiver->current_worker_id, memory_order_relaxed);
    if (mb_take_into(ch, receiver, dest_reg)) {
        chan_unlock(ch);
        mb_after_take(ch, receiver);
        return TV_CHAN_OK;
    }
    if (ch->senders.head) {
        /* senders parked on a ring that is empty now: their messages come in first */
        struct tv_process* woken[TV_CHAN_WAKE_BATCH];
        int nw = mb_refill_locked(ch, woken);
        int took = mb_take_into(ch, receiver, dest_reg);
        chan_unlock(ch);
        for (int i = 0; i < nw; i++) mb_place(receiver, woken[i]);
        if (took) return TV_CHAN_OK;
        chan_lock(ch);
        if (mb_take_into(ch, receiver, dest_reg)) { chan_unlock(ch); return TV_CHAN_OK; }
    }
    if (ch->closed) {
        TV_CHAOS_YIELD();                                /* a producer's claim can land here */
        /* closed, but a slot reserved before the close is published a few instructions
         * later, as a message or as a skip: the ring is drained to its tail before Closed
         * is returned (the fence pairs with a producer's post-reservation look at `closed`) */
        atomic_thread_fence(memory_order_seq_cst);
        for (;;) {
            while (mb_count(ch->mb) != 0) {
                if (mb_take_into(ch, receiver, dest_reg)) {
                    chan_unlock(ch);
                    mb_after_take(ch, receiver);
                    return TV_CHAN_OK;
                }
                tv_cpu_pause();
            }
            if (!ch->senders.head) break;                /* bodies queued before the close run too */
            mb_refill_closed_locked(ch);
        }
        chan_unlock(ch);
        return TV_CHAN_CLOSED;
    }
    if (ps_kill_flags(tv_ps_load(&receiver->packed_state)) & TV_KILL_FATAL) {
        chan_unlock(ch);
        return TV_CHAN_KILLED;
    }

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
    atomic_store_explicit(&receiver->blocked_channel, ch, memory_order_relaxed);
    atomic_store_explicit(&receiver->blocked_queue, &ch->receivers, memory_order_relaxed);
    tv_pid_ref_inc(&rt->pid_table, receiver->pid);
    if (!tv_ps_park(&receiver->packed_state, TV_PROC_WAITING_CHAN)) {
        tv_pid_ref_dec(rt, receiver->pid);
        atomic_store_explicit(&receiver->blocked_channel, (tv_channel*)NULL, memory_order_relaxed);
        atomic_store_explicit(&receiver->blocked_queue, (tv_wait_queue*)NULL, memory_order_relaxed);
        chan_unlock(ch);
        return TV_CHAN_KILLED;
    }
    wq_push(&ch->receivers, node);

    /* the last look at the ring, with the node visible: pairs with a producer's fence */
    atomic_thread_fence(memory_order_seq_cst);
    if (mb_has_message(ch->mb)) {
        /* a message landed meanwhile: take the park back, unless a killer already owns the
         * wake (then it removes the node after this unlock and runs the process) */
        if (tv_ps_wake(&receiver->packed_state, TV_PROC_WAITING_CHAN)) {
            wq_remove_node(&ch->receivers, node, rt);
            atomic_store_explicit(&receiver->blocked_channel, (tv_channel*)NULL, memory_order_relaxed);
            atomic_store_explicit(&receiver->blocked_queue, (tv_wait_queue*)NULL, memory_order_relaxed);
            tv_pid_ref_dec(rt, receiver->pid);
            tv_ps_dispatch(&receiver->packed_state);        /* READY back to RUNNING: it never left */
            if (!mb_take_into(ch, receiver, dest_reg)) {
                fprintf(stderr, "FATAL: mailbox: the ring emptied under the lock\n");
                abort();
            }
            chan_unlock(ch);
            mb_after_take(ch, receiver);
            return TV_CHAN_OK;
        }
    }
    chan_unlock(ch);
    return TV_CHAN_BLOCKED;
}

struct tv_process* tv_mb_close_wake(tv_channel* ch) {
    tv_mailbox* mb = ch->mb;
    if (!ch->receivers.head) return NULL;
    atomic_thread_fence(memory_order_seq_cst);            /* after the closer's store of `closed` */
    while (!mb_has_message(mb)) {
        if (mb_count(mb) == 0) {
            if (!ch->senders.head) return NULL;      /* truly empty: the owner hears Closed */
            mb_refill_closed_locked(ch);             /* the bodies queued before the close */
            continue;
        }
        tv_cpu_pause();                              /* reserved, about to be published */
    }
    return mb_wake_receiver(ch);
}

/* The owner's end, however it comes: its loop saw Closed, a body failed, it was killed, or it
 * failed while building its value (tv_process.c, handle_completion). Nothing in the mailbox will
 * run any more, so it is closed (a post now returns Closed, a parked sender is woken with it),
 * and every asker left unanswered fails instead of waiting forever: the one whose body was
 * running (tv_process.serve_tok, cleared by the reply), then those whose bodies are still in
 * the ring or queued behind it, which are drained here and their bodies dropped. A process
 * that is not running has no other consumer: only a parked owner is taken for, and this one is
 * not parked. The fence pairs with a producer's look at `closed` after its reservation, as for
 * the owner's own drain: a post that missed the close is seen here and waited for. At shutdown
 * nothing may be woken, and the teardown releases the ring. */
void tv_mb_owner_end(struct tv_process* owner) {
    tv_channel* ch = atomic_load_explicit(&owner->owned_mb, memory_order_acquire);
    tv_runtime* rt = (tv_runtime*)owner->core.runtime;
    if (!ch || !ch->mb || !rt) return;
    if (atomic_load_explicit(&rt->scheduler.shutdown, memory_order_acquire)) return;
    tv_channel_close_if_open(ch, rt);
    if (owner->serve_tok) {
        tv_ask_fail(rt, owner->serve_tok);
        owner->serve_tok = 0;
    }
    tv_mailbox* mb = ch->mb;
    const tv_loaded_program* prog = owner->core.program;
    atomic_thread_fence(memory_order_seq_cst);
    for (;;) {
        size_t h = atomic_load_explicit(&mb->head, memory_order_relaxed);
        if (h == atomic_load_explicit(&mb->tail, memory_order_seq_cst)) break;
        tv_mb_slot* slot = &mb->slots[h & mb->mask];
        if (atomic_load_explicit(&slot->seq, memory_order_acquire) != h + 1) {
            tv_cpu_pause();                              /* reserved, about to be published */
            continue;
        }
        uint64_t tok = 0;
        if (slot->kind == TV_MB_IMAGE) {
            tok = mb_ask_token(prog, slot->func_index, slot->envsize, slot->u.ups);
        } else if (slot->kind == TV_MB_SLOT) {
            tok = mb_slot_token(prog, &slot->u.ex);
            tv_chan_slots_drop(rt, &slot->u.ex, 1);
        }
        mb_release_head(mb, h, slot);
        if (tok) tv_ask_fail(rt, tok);
    }
    chan_lock(ch);
    tv_wait_node* queued = NULL;
    while (ch->senders.head) {
        tv_wait_node* node = wq_pop(&ch->senders);
        if (!node) break;
        if (node->process || node->select_token) {
            fprintf(stderr, "FATAL: mailbox: a closed mailbox still had a parked sender\n");
            abort();
        }
        node->next = queued;
        queued = node;
    }
    chan_unlock(ch);
    while (queued) {
        tv_wait_node* node = queued;
        queued = node->next;
        tv_channel_slot ex;
        ex.value = node->value;
        ex.export_handle = node->export_handle;
        ex.sender_pid = node->sender_pid;
        uint64_t tok = mb_slot_token(prog, &ex);
        tv_mb_drop_overflow_node(ch, rt, node);
        if (tok) tv_ask_fail(rt, tok);
    }
}
