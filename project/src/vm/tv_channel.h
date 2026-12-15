
#ifndef TV_CHANNEL_H
#define TV_CHANNEL_H

#include "typev.h"
#include "tv_malloc.h"
#include <stdint.h>
#include <stdatomic.h>
#include "tv_thread.h"
#include <stdlib.h>

struct tv_process;
struct tv_runtime;
typedef struct tv_export_control tv_export_control;
struct tv_scheduler;
struct tv_worker;
struct tv_channel;


#define TV_CHAN_OK        0
#define TV_CHAN_EMPTY     1
#define TV_CHAN_CLOSED    2
#define TV_CHAN_BLOCKED   3
#define TV_CHAN_FULL      4
/* Guest status registers only ever carry OK/EMPTY/CLOSED/FULL: BLOCKED parks the
   process and the waker writes the final status; KILLED is internal, turned into
   a run error by the opcode layer, never a status */
#define TV_CHAN_KILLED    6

#define TV_SELECT_READY       0
#define TV_SELECT_BLOCKED     1
#define TV_SELECT_ALL_CLOSED  2
#define TV_SELECT_DEFAULT     3
#define TV_SELECT_KILLED      4

#define TV_EXPORT_HANDLE_CHAN UINT32_MAX

#define TV_CHAN_NB_PRESENT 1u
#define TV_CHAN_NB_NULL    2u
/* The value is a closure image (vm_asm.c, tv_closure_image_make): a copy of a closure whose
 * upvalues are all scalars, carried outside any heap. The receiver builds a closure of its own
 * from it at delivery, so nothing is exported and no foreign reference exists. Like the null
 * states above it rides in `sender_pid` behind export handle zero. */
#define TV_CHAN_IMAGE      3u
#define TV_CHAN_ARENA      4u
#define TV_CHAN_VALUE      5u
void* tv_value_pack(tv_core* core, void* record);
/* STR_OP MESSAGE_COPY: R[dest] = a copy of the lightweight value in R[src], made in the active
 * collector (a builder's message storage); null stays null; -1 when the value is not lightweight */
int tv_message_copy(tv_core* core, uint8_t dest, uint8_t src);
int tv_message_begin(tv_core* core);
int tv_message_begin_channel(tv_core* core, struct tv_channel* channel);
int tv_message_boundary(tv_core* core, uint32_t inst);
int tv_message_end(tv_core* core, uint8_t dst, uint8_t src, int nullable);
void tv_message_abort(tv_core* core);
void tv_message_drop(void* envelope);
void tv_message_deliver(tv_core* core, uint8_t reg);

/* a body image with at most this many upvalues rides inside a mailbox slot (tv_mailbox.c) */
#define TV_IMG_INLINE_UPS   6u
/* A process spins this many pauses before parking on a mailbox when the other side runs
 * elsewhere, and a sender on a full mailbox backs off at most this many times (1, 2, 4...
 * pauses): a few microseconds either way. PAUSE costs on the order of 100 cycles on recent
 * x86-64 cores, YIELD on arm64 a few. */
#if defined(__x86_64__) || defined(_M_X64) || defined(__i386__) || defined(_M_IX86)
#define TV_CHAN_SPIN        256
#define TV_CHAN_BACKOFF     8
#else
#define TV_CHAN_SPIN        4096
#define TV_CHAN_BACKOFF     12
#endif
/* an owner wakes at most this many parked senders at once */
#define TV_CHAN_WAKE_BATCH  64

/* the image of a closure, or NULL when an upvalue is a pointer (vm_asm.c) */
void* tv_closure_image_make(tv_closure* cl);
/* a closure image, as a closure of the receiver's heap, into its register; frees the image when asked */
int tv_closure_image_materialize(tv_core* core, uint8_t reg, void* image, int free_it);
/* a malloc'd copy of an image */
void* tv_closure_image_dup(const void* image);
/* an image built in its sender's scratch (vm_asm.c): freeing it is a no-op, and a slot or a
 * node that keeps it past the send must keep a copy instead */
int   tv_closure_image_is_scratch(const void* image);
static inline tv_reg tv_chan_image_kept(tv_reg value, uint32_t export_handle, uint32_t nb) {
    if (!export_handle && nb == TV_CHAN_IMAGE && tv_closure_image_is_scratch((void*)value.ptr))
        value.ptr = (uintptr_t)tv_closure_image_dup((void*)value.ptr);
    return value;
}
void tv_closure_image_free(void* image);

/* Every delivery of a plain value (export handle zero) passes through here, right after the
 * value is written: the null flag of a nullable basic, or a closure image to build. */
void tv_chan_deliver_owned(tv_core* core, uint8_t reg, uint32_t sender_pid);
static inline void tv_chan_nb_deliver(tv_core* core, uint8_t reg, uint32_t export_handle,
                                      uint32_t sender_pid) {
    if (export_handle || !sender_pid) return;
    tv_chan_deliver_owned(core, reg, sender_pid);
}

#define SELECT_OP_RECV     0
#define SELECT_OP_SEND     1
#define SELECT_OP_SEND_CH  2

#define SELECT_IS_SEND_DIR(op) ((op) == SELECT_OP_SEND || (op) == SELECT_OP_SEND_CH)


typedef struct tv_channel_slot {
    tv_reg       value;
    uint32_t     sender_pid;
    uint32_t     export_handle;
    uint32_t     export_generation;
    tv_export_control* export_control;
} tv_channel_slot;


typedef struct tv_select_token {
    _Atomic int32_t  winner;
    _Atomic int32_t  refcount;
    uint8_t          result_reg;
    _Atomic uint8_t  has_pending;
    uint8_t          pending_dest_reg;
    uint32_t         pending_export_handle;
    uint32_t         pending_export_generation;
    tv_export_control* pending_export_control;
    uint32_t         pending_sender_pid;
    tv_reg           pending_value;
    _Atomic uint64_t epoch;
} tv_select_token;


typedef struct tv_wait_node {
    struct tv_process*   process;
    tv_reg               value;
    uint32_t             export_handle;
    uint32_t             export_generation;
    tv_export_control*   export_control;
    uint8_t              dest_reg;
    uint8_t              status_reg;
    uint8_t              is_inline;
    uint32_t             sender_pid;
    tv_select_token*     select_token;
    uint32_t             select_gen;
    uint64_t             token_epoch;
    uint32_t             case_index;
    struct tv_wait_node* next;
    struct tv_wait_node* prev;
} tv_wait_node;


typedef struct tv_wait_queue {
    _Atomic(tv_wait_node*)  head;
    tv_wait_node*           tail;
} tv_wait_queue;


typedef struct tv_select_case {
    struct tv_channel*  channel;
    uint8_t             is_send;
    tv_reg              value;
    uint32_t            export_handle;
    uint8_t             dest_reg;
    uint8_t             nb;
} tv_select_case;


typedef struct tv_select_ctx {
    tv_select_case*     cases;
    uint32_t            num_cases;
    tv_select_token*    token;
    uint8_t             cases_inline;
    uint8_t             armed;          /* SELECT_BEGIN ran and SELECT_WAIT has not finished: a dying process abandons it */
} tv_select_ctx;


typedef struct tv_channel {
    _Atomic uint32_t   refcount;
    /* capacity - reserved: ordinary sends stop here so a reserved death
       notification can never find the ring full. Maintained under the lock
       at reserve/unreserve. Occupies capacity's old slot so head/tail/lock
       keep their pre-notify offsets — moving those atomics measurably
       costs more than the field it saves. */
    size_t             send_limit;
    size_t             mask;
    tv_channel_slot*   buffer;
    _Atomic uint8_t    closed;
    /* slots promised to death notifications; fits the padding after closed */
    uint32_t           reserved;

    _Atomic size_t     head;
    _Atomic size_t     tail;
    tv_fastlock_t      lock;
    tv_wait_queue      receivers;
    tv_wait_queue      senders;
    /* ring size; read at create/release and on the cold reserve path */
    size_t             capacity;
    /* the worker of the last sender and of the last receiver: a mailbox side spins before
     * it parks only when the other side last ran elsewhere (tv_mailbox.c) */
    _Atomic uint16_t   send_worker;
    _Atomic uint16_t   recv_worker;
    /* `mailbox<T>(cap)`: the ring the messages really go through (tv_mailbox.c); the channel
     * itself has capacity 0 and lends its lock, wait queues, close and kill */
    struct tv_mailbox* mb;
    _Atomic(struct tv_message_pool*) message_pool; /* allocated only by builders */
} tv_channel;
#define TV_CHAN_WORKER_NONE 0xFFFFu

/* ---- the mailbox ring (tv_mailbox.c) ---- */
#define TV_MB_IMAGE 1u      /* the body is in the slot */
#define TV_MB_SLOT  2u      /* ex holds what a channel slot would: a pointer with its export, a malloc'd image */
#define TV_MB_SKIP  3u      /* a reserved slot nothing was put in; the owner steps over it */
typedef struct tv_mb_slot {              /* one cache line */
    _Atomic size_t   seq;       /* position while free, position + 1 once published, + ring size once taken */
    uint8_t          kind;
    uint8_t          envsize;   /* TV_MB_IMAGE: the body's function, upvalue count, offset and null bits */
    uint8_t          offset;
    uint8_t          upbm;
    uint16_t         func_index;
    uint16_t         pad;
    union {
        tv_reg          ups[TV_IMG_INLINE_UPS];   /* TV_MB_IMAGE */
        tv_channel_slot ex;                       /* TV_MB_SLOT */
    } u;
} tv_mb_slot;
_Static_assert(sizeof(tv_mb_slot) == 64, "a mailbox slot is one cache line");
typedef struct tv_mailbox {
    _Atomic size_t   tail;      /* producers reserve here with a compare-and-swap */
    char             pad0[56];
    _Atomic size_t   head;      /* the one consumer takes here */
    char             pad1[56];
    size_t           mask;      /* ring size - 1; the ring size is the capacity rounded up to a power of two */
    size_t           limit;     /* the logical capacity: at most this many messages sit in the ring */
    tv_mb_slot*      slots;
    /* bodies queued with the parked senders by `when` bodies that would not wait
     * (tv_mb_post_overflow): while there are any, every post goes behind them */
    _Atomic uint32_t queued;
    uint32_t         consumer_slot;
    _Atomic uint64_t consumer;
} tv_mailbox;
tv_mailbox* tv_mailbox_create(size_t cap);
void        tv_mailbox_destroy(tv_mailbox* mb, struct tv_runtime* rt);
/* TV_CHAN_OK, TV_CHAN_CLOSED, or TV_CHAN_FULL; with `locked` the channel's lock is already held
 * and a woken receiver is handed back through woken_out instead of being scheduled; with
 * `pinned` transfers the inline parked node's existing PID pin and publication lease */
int tv_mb_post(tv_channel* ch, struct tv_process* sender, tv_reg value, uint32_t export_handle,
               uint32_t nb, int locked, int pinned, struct tv_process** woken_out);
/* A body of at most TV_IMG_INLINE_UPS captures, its slot filled straight from the captures
 * (MB_POST): TV_CHAN_OK, TV_CHAN_CLOSED, or TV_CHAN_FULL with nothing posted */
int tv_mb_post_caps(tv_channel* ch, struct tv_process* sender, uint16_t func_index, uint8_t envsize,
                    uint8_t offset, uint8_t upbm, const tv_reg* ups);
/* Under the lock, closing: the parked owner, if any, gets what the ring holds (waiting for a
 * reservation in flight to publish), or the first body still queued, and comes back to be
 * scheduled; NULL when nothing to do. */
struct tv_process* tv_mb_close_wake(tv_channel* ch);
/* TV_CHAN_OK, TV_CHAN_CLOSED, TV_CHAN_KILLED or TV_CHAN_BLOCKED, as tv_channel_recv */
int tv_mb_take(tv_channel* ch, struct tv_process* receiver, uint8_t dest_reg, uint8_t status_reg);
/* May this process receive from the mailbox? Its owner may; anyone else only if it is the first
 * to try (it is recorded) or the one recorded. */
int tv_mb_consumer_ok(tv_channel* ch, struct tv_process* p);
/* tryRecv: TV_CHAN_OK with the message in dest_reg, TV_CHAN_EMPTY, TV_CHAN_CLOSED once the ring
 * is drained to its tail and nothing is queued, or TV_CHAN_KILLED (another process receives from it) */
int tv_mb_try_take(tv_channel* ch, struct tv_process* receiver, uint8_t dest_reg);
/* select, under the channel's lock: whether a message waits, taking it into a register or into a
 * select token's pending value, whether a send has room; after the unlock, the refill of parked
 * senders that follows a take */
int  tv_mb_has_message(tv_channel* ch);
int  tv_mb_take_locked(tv_channel* ch, struct tv_process* p, uint8_t dest_reg);
int  tv_mb_take_pending_locked(tv_channel* ch, struct tv_select_token* tok, uint8_t dest_reg);
int  tv_mb_has_room(tv_channel* ch);
void tv_mb_after_take(tv_channel* ch, struct tv_process* receiver);
/* whether a mailbox channel holds anything, a message still being written included */
int tv_mb_pending(tv_channel* ch);
/* the owner of the mailbox (tv_process.owned_mb) ends: close it, fail the askers it leaves */
void tv_mb_owner_end(struct tv_process* owner);
/* a `when` body's send into a full mailbox, queued instead of waiting: TV_CHAN_OK or TV_CHAN_CLOSED */
int tv_mb_post_overflow(tv_channel* ch, struct tv_process* sender, tv_reg value, uint32_t export_handle,
                        uint32_t nb);
/* a queued body the owner never moved in (the owner ended, or the mailbox was released) */
void tv_mb_drop_overflow_node(tv_channel* ch, struct tv_runtime* rt, tv_wait_node* node);
/* a received slot into the receiver's register, with what it carries */
void tv_chan_deliver_slot(struct tv_process* receiver, uint8_t dest_reg, const tv_channel_slot* slot);

static inline void chan_lock(tv_channel* ch) {
    tv_fastlock_lock(&ch->lock);
}
static inline void chan_unlock(tv_channel* ch) {
    tv_fastlock_unlock(&ch->lock);
}



#define TV_TL_NODE_CACHE_CAP 8

extern _Thread_local tv_wait_node*    tv_tl_node_freelist;
extern _Thread_local uint32_t         tv_tl_node_count;
extern _Thread_local tv_select_token* tv_tl_token_cache;

void tv_tl_select_cache_drain(void);


static inline tv_wait_node* tv_wait_node_alloc(void) {
    tv_wait_node* node = tv_tl_node_freelist;
    if (node) {
        tv_tl_node_freelist = node->next;
        tv_tl_node_count--;
        node->export_generation = 0;
        node->export_control = NULL;
        return node;
    }
    node = (tv_wait_node*)TV_MALLOC(sizeof(tv_wait_node));
    node->export_generation = 0;
    node->export_control = NULL;
    return node;
}

static inline void tv_wait_node_free(tv_wait_node* node) {
    if (node->is_inline) return;
    if (tv_tl_node_count < TV_TL_NODE_CACHE_CAP) {
        node->next = tv_tl_node_freelist;
        tv_tl_node_freelist = node;
        tv_tl_node_count++;
    } else {
        TV_FREE(node);
    }
}

static inline tv_select_token* tv_select_token_alloc(void) {
    tv_select_token* tok = tv_tl_token_cache;
    if (tok) {
        tv_tl_token_cache = NULL;
        return tok;
    }
    return (tv_select_token*)TV_MALLOC(sizeof(tv_select_token));
}

static inline void tv_select_token_release(tv_select_token* token) {
    if (atomic_fetch_sub(&token->refcount, 1) == 1) {
        if (!tv_tl_token_cache) {
            tv_tl_token_cache = token;
        } else {
            TV_FREE(token);
        }
    }
}


tv_channel* tv_channel_create(size_t capacity);
void        tv_channel_release(tv_channel* ch, struct tv_runtime* rt);

int  tv_channel_send(tv_channel* ch, struct tv_process* sender,
                     tv_reg value, uint32_t export_handle, uint8_t status_reg);
int  tv_channel_send_nb(tv_channel* ch, struct tv_process* sender,
                        tv_reg value, uint32_t export_handle, uint8_t status_reg,
                        uint32_t nb);

int  tv_channel_recv(tv_channel* ch, struct tv_process* receiver,
                     uint8_t dest_reg, uint8_t status_reg);

void tv_channel_close(tv_channel* ch, struct tv_runtime* rt);
/* the same, for a close the program did not ask for (an owner's end, a drop hook): a channel
 * already closed is left as it is */
void tv_channel_close_if_open(tv_channel* ch, struct tv_runtime* rt);

/* release what n undelivered slots hold: a channel's reference, a sender's export, an image */
void tv_chan_slots_drop(struct tv_runtime* rt, tv_channel_slot* slots, size_t n);

int  tv_channel_send_locked(tv_channel* ch, struct tv_process* sender,
                            tv_reg value, uint32_t export_handle,
                            struct tv_process** woken_out);
int  tv_channel_send_locked_nb(tv_channel* ch, struct tv_process* sender,
                               tv_reg value, uint32_t export_handle,
                               struct tv_process** woken_out, uint32_t nb);

int  tv_chan_notify_reserve(tv_channel* ch);
void tv_chan_notify_unreserve(tv_channel* ch);
int  tv_chan_send_reserved(tv_channel* ch, struct tv_process* dying,
                           tv_reg value);

int  tv_channel_recv_locked(tv_channel* ch, struct tv_process* receiver,
                            uint8_t dest_reg, struct tv_process** woken_out);


void         wq_push(tv_wait_queue* q, tv_wait_node* node);
tv_wait_node* wq_pop(tv_wait_queue* q);
void tv_wait_node_consume(tv_wait_node* node);

void wq_remove_node(tv_wait_queue* q, tv_wait_node* node,
                     struct tv_runtime* rt);


int chan_try_claim_select(tv_wait_node* node, tv_channel* ch,
                          struct tv_process** woken_out);


int  tv_select_wait(tv_select_ctx* ctx, struct tv_process* proc,
                    int has_default);

int  tv_select_wait_slow(tv_select_ctx* ctx, struct tv_process* proc);

void tv_select_cleanup_roots(tv_select_ctx* ctx, struct tv_process* proc,
                             int32_t winner);

/* a select its process never finished: packets dropped, nodes swept, token released (handle_completion) */
void tv_select_abandon(tv_select_ctx* ctx, struct tv_process* proc);
void tv_select_sweep_attempt(tv_select_ctx* ctx, struct tv_process* proc,
                             tv_select_token* token, struct tv_runtime* rt);

void tv_select_deliver_pending(tv_select_token* token, struct tv_process* proc);

#endif
