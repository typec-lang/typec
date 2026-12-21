
#include "tv_runtime.h"
#include "tv_malloc.h"
#include "tv_process.h"
#include "tv_channel.h"

/* Registration and delivery serialize on the target's notify_mutex; the
   delivered flag makes them two-state: a registration either lands in the
   pre-death list or observes the drain already done and sends immediately
   from the wrapper's recorded data. */

static void notify_send_now(tv_proc_wrapper* w, struct tv_process* sender,
                            tv_channel* tx) {
    tv_reg v;
    v.u64 = TV_EXIT_PACK(w->public_pid, w->exit_code_raw, w->exit_crashed);
    tv_chan_send_reserved(tx, sender, v);
}

/* Guest status: 0 registered, 1 channel full, 2 bad argument (self or null),
   3 channel closed, 4 channel unbuffered. */
int tv_proc_notify(tv_process* self, tv_proc_wrapper* w,
                   tv_channel* tx, tv_runtime* rt) {
    if (!self || !w || !tx) return 2;
    if (w->pid == self->pid &&
        !tv_pid_recycled(&rt->pid_table, w->pid, w->pid_gen)) return 2;

    int reserve_status = tv_chan_notify_reserve(tx);
    if (reserve_status) return reserve_status;

    tv_process* target = tv_pid_table_get_ref(&rt->pid_table, w->pid);
    if (target && tv_pid_recycled(&rt->pid_table, w->pid, w->pid_gen)) {
        tv_pid_ref_dec(rt, w->pid);
        target = NULL;
    }

    if (target) {
        tv_mutex_lock(&target->notify_mutex);
        if (!target->notify_delivered) {
            tv_notify_node* node = TV_MALLOC(sizeof(tv_notify_node));
            node->tx = tx;
            node->next = target->notify_head;
            target->notify_head = node;
            atomic_fetch_add(&tx->refcount, 1);
            tv_mutex_unlock(&target->notify_mutex);
            tv_pid_ref_dec(rt, w->pid);
            return 0;
        }
        tv_mutex_unlock(&target->notify_mutex);
        tv_pid_ref_dec(rt, w->pid);
    }

    notify_send_now(w, self, tx);
    return 0;
}

/* A registration needs the target's handle (tv_proc_notify takes the wrapper). A process started
 * without one has no handle anywhere, so its list is empty for good and its lock has no taker. */
void tv_notify_deliver_all(tv_process* proc, tv_runtime* rt) {
    if (!proc->wrapper) { proc->notify_delivered = 1; return; }
    tv_mutex_lock(&proc->notify_mutex);
    proc->notify_delivered = 1;
    tv_notify_node* head = proc->notify_head;
    proc->notify_head = NULL;
    tv_mutex_unlock(&proc->notify_mutex);
    if (!head) return;

    tv_proc_wrapper* w = proc->wrapper;
    tv_reg v;
    v.u64 = TV_EXIT_PACK(proc->public_pid,
                         w ? w->exit_code_raw : 0,
                         w ? w->exit_crashed : 0);
    while (head) {
        tv_notify_node* next = head->next;
        tv_chan_send_reserved(head->tx, proc, v);
        tv_channel_release(head->tx, rt);
        TV_FREE(head);
        head = next;
    }
}

void tv_notify_abandon_all(tv_process* proc, tv_runtime* rt) {
    if (!proc->wrapper) { proc->notify_delivered = 1; return; }
    tv_mutex_lock(&proc->notify_mutex);
    tv_notify_node* head = proc->notify_head;
    proc->notify_head = NULL;
    proc->notify_delivered = 1;
    tv_mutex_unlock(&proc->notify_mutex);
    while (head) {
        tv_notify_node* next = head->next;
        tv_chan_notify_unreserve(head->tx);
        tv_channel_release(head->tx, rt);
        TV_FREE(head);
        head = next;
    }
}