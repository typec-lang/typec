#include "env/process_env.h"
#include "tv_sock.h"
#include "tv_time.h"

#include "tv_file.h"
#include "tv_io_platform.h"
#include "tv_malloc.h"
#include "tv_io_pool.h"
#include "tv_scheduler.h"
#include "tv_process.h"
#include "tv_runtime.h"
#include "typev.h"
#include "tvgc_cage.h"
#include "tvgc_hdr.h"
#include "tv_share_san.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <errno.h>

#if TV_IO_HAS_IOCP
#pragma comment(lib, "ws2_32.lib")
#pragma comment(lib, "mswsock.lib")
#endif

#if TV_IO_HAS_URING
/* Completion token layout: bits 0-31 pid, bits 32-62 the pid entry's io
 * generation, bit 63 set when the result is a descriptor (accept, open). */
#define TV_IO_TOKEN_FD_BIT (1ULL << 63)

static _Atomic size_t io_teardown_failures;
size_t tv_io_teardown_failures(void) {
    return atomic_load_explicit(&io_teardown_failures, memory_order_relaxed);
}

#if TV_IO_HAS_URING
static inline uint32_t io_uring_next_gen(tv_pid_entry* pe) {
    uint32_t g = (uint32_t)(atomic_fetch_add_explicit(&pe->io_gen, 1, memory_order_release) + 1);
    if ((g & 0x7FFFFFFFu) == 0)
        g = (uint32_t)(atomic_fetch_add_explicit(&pe->io_gen, 1, memory_order_release) + 1);
    return g;
}
#endif
/* An unpublished slot of the buffer-ring return queue; buffer ids stop at 4095. */
#define TV_IO_BUFRING_RETURN_EMPTY 0xFFFFu
#include <assert.h>
#include <liburing.h>
#include <sys/eventfd.h>
#include <sys/mman.h>
#include <unistd.h>
#include <poll.h>
#include <netinet/tcp.h>
#endif

#if TV_IO_HAS_KQUEUE
#include <sys/types.h>
#include <sys/event.h>
#include <sys/time.h>
#include <unistd.h>
#include <fcntl.h>
#endif

#if TV_IO_HAS_EPOLL
#include <sys/types.h>
#include <unistd.h>
#include <fcntl.h>
#endif

#if TV_IO_HAS_EPOLL || TV_IO_HAS_KQUEUE
#include <sys/resource.h>

/* Which workers registered a wait on this fd: bit id for workers 0-62, bit 63
 * for every worker from 63 up. Indexed by fd, so it is process-wide: descriptors
 * are, and an fd can be waited on from several workers. */
static _Atomic uint64_t* g_io_armed = NULL;
static uint32_t         g_io_armed_cap = 0;
static _Atomic uint32_t* g_io_fd_epoch = NULL;
static _Atomic uint8_t*  g_io_fd_stream = NULL;

static void tv_io_armed_table_init(void) {
    if (g_io_armed) return;
    struct rlimit rl;
    uint32_t cap = 65536;
    if (getrlimit(RLIMIT_NOFILE, &rl) == 0 && rl.rlim_cur != RLIM_INFINITY
            && rl.rlim_cur > cap)
        cap = (rl.rlim_cur > (1u << 20)) ? (1u << 20) : (uint32_t)rl.rlim_cur;
    g_io_armed = TV_CALLOC(cap, sizeof(_Atomic uint64_t));
    g_io_fd_epoch = TV_CALLOC(cap, sizeof(_Atomic uint32_t));
    g_io_fd_stream = TV_CALLOC(cap, sizeof(_Atomic uint8_t));
    if (g_io_armed && g_io_fd_epoch && g_io_fd_stream) g_io_armed_cap = cap;
}

/* A descriptor handed back by the kernel has no registration, whatever the
 * previous owner of that number did. Called from the FFI on every new socket. */
void tv_io_fd_armed_reset(int fd) {
    if (g_io_armed && (uint32_t)fd < g_io_armed_cap) {
        atomic_store_explicit(&g_io_armed[fd], 0, memory_order_relaxed);
        atomic_store_explicit(&g_io_fd_stream[fd], 0, memory_order_relaxed);
    }
}

void tv_io_fd_stream(int fd) {
    if (g_io_armed_cap && (uint32_t)fd < g_io_armed_cap)
        atomic_store_explicit(&g_io_fd_stream[fd], 1, memory_order_relaxed);
}

int tv_io_fd_is_stream(int fd) {
    return g_io_armed_cap && (uint32_t)fd < g_io_armed_cap
        && atomic_load_explicit(&g_io_fd_stream[fd], memory_order_relaxed);
}

static inline uint64_t io_armed_bit(uint32_t worker_id) {
    return 1ull << (worker_id < 63 ? worker_id : 63);
}

static uint64_t io_armed_mark(int fd, uint32_t worker_id) {
    uint64_t bit = io_armed_bit(worker_id);
    if (!g_io_armed || (uint32_t)fd >= g_io_armed_cap) return 0;
    uint64_t had = atomic_load_explicit(&g_io_armed[fd], memory_order_seq_cst);
    if (!(had & bit))
        had = atomic_fetch_or_explicit(&g_io_armed[fd], bit, memory_order_seq_cst);
    return had & bit;
}

static void io_armed_unmark(int fd, uint32_t worker_id) {
    if (worker_id >= 63) return;
    if (g_io_armed && (uint32_t)fd < g_io_armed_cap)
        atomic_fetch_and_explicit(&g_io_armed[fd], ~io_armed_bit(worker_id),
                                  memory_order_relaxed);
}

static uint32_t io_fd_epoch_now(int fd) {
    return (g_io_fd_epoch && (uint32_t)fd < g_io_armed_cap)
        ? atomic_load_explicit(&g_io_fd_epoch[fd], memory_order_seq_cst) : 0;
}

static int io_reg_reserve(tv_io_fd_reg* reg) {
    if (reg->n < reg->cap) return 0;
    uint32_t cap = reg->cap ? reg->cap * 2 : 2;
    tv_io_waiter* grown = TV_REALLOC(reg->waiters, cap * sizeof *grown);
    if (!grown) return -1;
    reg->waiters = grown;
    reg->cap = cap;
    return 0;
}

static inline int io_waiter_live(tv_runtime* rt, const tv_io_waiter* w) {
    return atomic_load_explicit(&rt->pid_table.entries[w->pid].io_gen,
                                memory_order_acquire) == w->io_gen;
}

static inline void io_reg_take(tv_io_fd_reg* reg, uint32_t k) {
    reg->waiters[k] = reg->waiters[--reg->n];
}

static tv_process* io_claim_waiter(tv_runtime* rt, const tv_io_waiter* w, int err) {
    tv_process* proc = tv_pid_lookup_exact_live(&rt->pid_table, w->pid);
    if (!proc || !tv_ps_wake_on(&proc->packed_state, TV_PROC_WAITING_FD,
                                (uintptr_t)(uint32_t)w->io_gen))
        return NULL;
    if (!err) {
        if (!w->retry || proc->core.io_req.op != TV_IO_OP_CONNECT) return proc;
        int fd = proc->core.io_req.fd;
        int len = (int)sizeof(err);
        if (w->fd_epoch != io_fd_epoch_now(fd)) err = EBADF;
        else if (tv_sock_getopt((tv_fd_t)fd, SOL_SOCKET, SO_ERROR, &err, &len) < 0)
            err = tv_sock_errno();
    }
    uint8_t base = proc->core.ffi_base;
    uint8_t rtype = proc->core.io_req.result_type;
    if (rtype == TV_IO_RES_I32 || rtype == TV_IO_RES_I64) {
        proc->core.base[base].i64 = (int64_t)-err;
        if (w->retry) {
            const tv_loaded_program* prog = proc->core.program;
            uint16_t d = bc_d(*proc->core.resume_pc);
            if (prog && d < prog->ffi_table_count)
                for (uint8_t i = 1; i < prog->ffi_table[d].nrets; i++)
                    proc->core.base[base + i].u64 = 0;
            proc->core.resume_pc++;
        }
    } else if (w->retry) {
        proc->core.base[base].i64 = (int64_t)-err;
    } else if (rtype == TV_IO_RES_PTR) {
        proc->core.base[base].ptr = 0;
    }
    return proc;
}

static void io_regs_free(tv_io_backend* io) {
    if (io->fd_regs) {
        for (uint32_t i = 0; i < io->fd_regs_cap; i++)
            TV_FREE(io->fd_regs[i].waiters);
    }
    TV_FREE(io->fd_regs);
    io->fd_regs = NULL;
    io->fd_regs_cap = 0;
}

#endif


#if TV_IO_HAS_URING || TV_IO_HAS_IOCP
static int timer_push(tv_io_backend* io, uint64_t delay_ms, uint64_t token) {
    uint64_t deadline_ns = tv_io_sleep_deadline_ns(tv_now_ns(), delay_ms);
    if (io->timer_n == io->timer_cap) {
        uint32_t cap = io->timer_cap ? io->timer_cap * 2 : 256;
        tv_io_timer* nt = (tv_io_timer*)TV_REALLOC(io->timers, cap * sizeof *nt);
        if (!nt) return -1;
        io->timers = nt; io->timer_cap = cap;
    }
    uint32_t i = io->timer_n++;
    while (i > 0) {
        uint32_t parent = (i - 1) / 2;
        if (io->timers[parent].deadline_ns <= deadline_ns) break;
        io->timers[i] = io->timers[parent];
        i = parent;
    }
    io->timers[i].deadline_ns = deadline_ns;
    io->timers[i].token = token;
    return 0;
}
static void timer_pop(tv_io_backend* io) {
    tv_io_timer last = io->timers[--io->timer_n];
    uint32_t i = 0, n = io->timer_n;
    while (1) {
        uint32_t l = 2 * i + 1, r = l + 1, m = i;
        uint64_t md = last.deadline_ns;
        if (l < n && io->timers[l].deadline_ns < md) { m = l; md = io->timers[l].deadline_ns; }
        if (r < n && io->timers[r].deadline_ns < md) { m = r; }
        if (m == i) break;
        io->timers[i] = io->timers[m];
        i = m;
    }
    if (n > 0) io->timers[i] = last;
}
uint64_t tv_io_next_deadline_ns(struct tv_worker* worker) {
    tv_io_backend* io = &worker->io;
    return io->timer_n ? io->timers[0].deadline_ns : 0;
}
#endif

#if TV_IO_HAS_IOCP


static void* iocp_load_extension(GUID* guid) {
    SOCKET s = socket(AF_INET, SOCK_STREAM, 0);
    if (s == INVALID_SOCKET) return NULL;
    void* fn = NULL;
    DWORD bytes = 0;
    WSAIoctl(s, SIO_GET_EXTENSION_FUNCTION_POINTER,
             guid, sizeof(*guid), &fn, sizeof(fn), &bytes, NULL, NULL);
    closesocket(s);
    return fn;
}

/* ONE completion port for the whole process, not one per worker.
 *
 * A handle can be associated with exactly one completion port for its lifetime:
 * a second CreateIoCompletionPort on the same socket fails with
 * ERROR_INVALID_PARAMETER -- which this code ignored -- and the completion goes
 * to whichever port claimed it first. With a port per worker, any descriptor
 * touched by two workers delivered its completions to the wrong one, and the
 * worker actually waiting never heard. That is the shape IOCP is built for
 * anyway: one port, many threads dequeuing, each running the process it wakes.
 *
 * Never closed. Runtimes are created and destroyed repeatedly in one process
 * and a closed port would break the next one; the generation check and the pid
 * lookup already discard completions from a runtime that is gone. */
static HANDLE  g_iocp = NULL;
static _Atomic unsigned long long g_epoch = 0;
static tv_once_t g_iocp_once = TV_ONCE_INIT;

static void iocp_create_once(void) {
    /* 0 concurrent threads: as many as there are processors. */
    g_iocp = CreateIoCompletionPort(INVALID_HANDLE_VALUE, NULL, 0, 0);
}

int tv_io_attach(intptr_t fd) {
    tv_once(&g_iocp_once, iocp_create_once);
    if (!g_iocp) return -1;
    if (CreateIoCompletionPort((HANDLE)fd, g_iocp, 0, 0)) return 0;
    return GetLastError() == ERROR_INVALID_PARAMETER ? 0 : -1;
}

int tv_io_backend_init(tv_io_backend* io, uint32_t worker_id) {


    /* Before anything creates a socket, including iocp_load_extension below:
       socket() answers WSANOTINITIALISED until this runs, which would leave both
       extension pointers NULL while this function still reported success. */
    tv_sock_startup();

    tv_once(&g_iocp_once, iocp_create_once);
    io->iocp = g_iocp;
    if (!io->iocp) {
        fprintf(stderr, "FATAL: tv_io_backend_init: CreateIoCompletionPort failed: %lu\n",
                GetLastError());
        return -1;
    }
    io->worker_id = worker_id;
    io->epoch = atomic_fetch_add_explicit(&g_epoch, 1, memory_order_relaxed) + 1;

    atomic_store_explicit(&io->file_completions, NULL, memory_order_relaxed);

    io->pending_io_count = 0;
    io->timers = NULL; io->timer_n = io->timer_cap = 0;

    GUID accept_ex_guid = WSAID_ACCEPTEX;
    GUID connect_ex_guid = WSAID_CONNECTEX;
    io->fn_accept_ex = (LPFN_ACCEPTEX)iocp_load_extension(&accept_ex_guid);
    io->fn_connect_ex = (LPFN_CONNECTEX)iocp_load_extension(&connect_ex_guid);
    if (!io->fn_accept_ex || !io->fn_connect_ex) {
        /* Not fatal: everything except accept and connect still works. Loud,
           because those two would otherwise fail one call at a time with
           nothing pointing back here. */
        fprintf(stderr, "typev: AcceptEx/ConnectEx unavailable (WSA %d); "
                        "accept and connect will fail\n", WSAGetLastError());
    }

    return 0;
}

void tv_io_backend_destroy(tv_io_backend* io) {
    /* The completion port is shared and deliberately outlives every runtime in
       the process, so it is not closed here. */
    io->iocp = NULL;
    TV_FREE(io->timers);
    io->timers = NULL; io->timer_n = io->timer_cap = 0;
    /* The records are process-wide and outlive every runtime, like the port
       they are queued on. Nothing to free here. */




    /* Anything the pool pushed and nobody collected. An OPEN that succeeded
       owns a descriptor nobody will ever read, so it is closed here. */
    tv_io_file_completion* fc = atomic_exchange_explicit(
        &io->file_completions, NULL, memory_order_acquire);
    while (fc) {
        tv_io_file_completion* next = atomic_load_explicit(&fc->next,
                                                            memory_order_relaxed);
        if (fc->req.op == TV_IO_OP_OPEN && fc->result >= 0)
            tv_close((tv_fd_t)fc->result);
        TV_FREE(fc);
        fc = next;
    }
}

void tv_io_set_bufring_gc_callback(tv_gc* gc) { (void)gc; }
void tv_io_backend_leave_thread(tv_io_backend* io) { (void)io; }
void tv_io_fd_closed(struct tv_worker* self, int fd) { (void)self; (void)fd; }
void tv_io_note_queued(tv_io_backend* io, struct tv_process* proc) { (void)io; (void)proc; }
void tv_io_release_bufring_array(struct tv_worker* w, tv_array* a) { (void)w; (void)a; }

#elif TV_IO_HAS_URING

static _Atomic size_t io_submit_failures;
size_t tv_io_submit_failures(void) {
    return atomic_load_explicit(&io_submit_failures, memory_order_relaxed);
}

void tv_io_note_queued(tv_io_backend* io, struct tv_process* proc) {
    io->pending_sqes++;
    if (io->sq_owner_count < TV_IO_URING_SQ_DEPTH) {
        uint32_t slot = (io->sq_owner_head + io->sq_owner_count) % TV_IO_URING_SQ_DEPTH;
        io->sq_owner[slot] = proc;
        io->sq_owner_count++;
    }
    if (proc) atomic_fetch_add_explicit(&proc->io_queued, 1, memory_order_release);
}

static void io_sq_release(tv_io_backend* io, uint32_t n) {
    while (n > 0 && io->sq_owner_count > 0) {
        struct tv_process* proc = io->sq_owner[io->sq_owner_head];
        io->sq_owner[io->sq_owner_head] = NULL;
        io->sq_owner_head = (io->sq_owner_head + 1) % TV_IO_URING_SQ_DEPTH;
        io->sq_owner_count--;
        if (proc) atomic_fetch_sub_explicit(&proc->io_queued, 1, memory_order_release);
        n--;
    }
}

static void io_deferred_run(tv_io_backend* io) {
    if (atomic_load_explicit(&io->deferred_free, memory_order_acquire) == NULL) return;
    struct tv_process* list = atomic_exchange_explicit(&io->deferred_free, NULL, memory_order_acq_rel);
    struct tv_worker* owner = io->owner_worker;
    tv_runtime* rt = owner ? owner->scheduler->runtime : NULL;
    while (list) {
        struct tv_process* next = list->io_defer_next;
        list->io_defer_next = NULL;
        if (atomic_load_explicit(&list->io_queued, memory_order_acquire) == 0 || !rt) {
            tv_process_finalize_struct(rt, owner, list, NULL);
        } else {
            struct tv_process* head;
            do {
                head = atomic_load_explicit(&io->deferred_free, memory_order_relaxed);
                list->io_defer_next = head;
            } while (!atomic_compare_exchange_weak_explicit(&io->deferred_free, &head, list,
                                                            memory_order_release, memory_order_relaxed));
        }
        list = next;
    }
}

static void io_submit_account(tv_io_backend* io, int rc) {
    if (rc >= 0) {
        io->pending_sqes = (uint32_t)rc >= io->pending_sqes ? 0 : io->pending_sqes - (uint32_t)rc;
        io_sq_release(io, (uint32_t)rc);
        io_deferred_run(io);
        return;
    }
    if (rc == -EINTR) return;
    if (atomic_fetch_add_explicit(&io_submit_failures, 1, memory_order_relaxed) == 0)
        fprintf(stderr, "tv_io: io_uring submit failed: %s (%u entries kept for the next flush)\n",
                strerror(-rc), io->pending_sqes);
}

static void io_submit_queued(tv_io_backend* io) {
    io_submit_account(io, io_uring_submit(&io->ring));
}

static void io_events_check(int rc) {
    if (rc >= 0 || rc == -EINTR || rc == -EAGAIN || rc == -ETIME) return;
    if (atomic_fetch_add_explicit(&io_submit_failures, 1, memory_order_relaxed) == 0)
        fprintf(stderr, "tv_io: io_uring get_events failed: %s\n", strerror(-rc));
}

static void io_bufring_add(tv_io_backend* io, uint16_t buf_id) {
    io_uring_buf_ring_add(io->buf_ring,
        io->buf_ring_base + (size_t)buf_id * TV_IO_BUF_RING_ENTRY_SZ,
        TV_IO_BUF_RING_ENTRY_SZ, buf_id,
        io_uring_buf_ring_mask(TV_IO_BUF_RING_ENTRIES), 0);
    io_uring_buf_ring_advance(io->buf_ring, 1);
}

int tv_io_bufring_complete(tv_io_backend* io, uint32_t worker_id, tv_io_request* req,
                           int32_t result, uint16_t buf_id) {
    uint8_t* buf = io->buf_ring_base + (size_t)buf_id * TV_IO_BUF_RING_ENTRY_SZ;
    if (req->op == TV_IO_OP_RECV_BUFRING) {
        tv_array* arr = (tv_array*)req->buf2;
        if (result > 0 && arr) {
            arr->data = buf;
            arr->len = (uint64_t)result;
            arr->cap = TV_IO_BUF_RING_ENTRY_SZ;
            arr->bufring_buf_id = buf_id;
            arr->bufring_worker = (uint16_t)worker_id;
            arr->ext_flags = TV_ARRAY_EXT_BUFRING;
            return 1;
        }
        if (arr) arr->ext_flags = 0;
    } else if (result > 0 && req->buf) {
        uint32_t copy_len = (uint32_t)result;
        if (copy_len > req->len) copy_len = req->len;
        memcpy(req->buf, buf, copy_len);
    }
    io_bufring_add(io, buf_id);
    return 0;
}

static int32_t io_send_after_recv(tv_io_backend* io, tv_io_request* req, int32_t received) {
    const uint8_t* resp = (const uint8_t*)req->buf2;
    uint32_t len = req->len2;
    if (!resp || len == 0) return received;
    ssize_t n = send(req->fd, resp, len, MSG_NOSIGNAL | MSG_DONTWAIT);
    if (n < 0) {
        if (errno != EAGAIN && errno != EWOULDBLOCK) return -(int32_t)errno;
        n = 0;
    }
    if ((uint32_t)n == len) return received;
    struct io_uring_sqe* sqe = io_uring_get_sqe(&io->ring);
    if (!sqe) {
        io_submit_queued(io);
        sqe = io_uring_get_sqe(&io->ring);
        if (!sqe) return -ENOBUFS;
    }
    io_uring_prep_send(sqe, req->fd, resp + n, len - (uint32_t)n, MSG_NOSIGNAL | MSG_WAITALL);
    sqe->flags |= IOSQE_CQE_SKIP_SUCCESS;
    io_uring_sqe_set_data64(sqe, 1);
    tv_io_note_queued(io, NULL);
    return received;
}

/* Owner only: hands every published foreign return back to the ring. A slot
 * that is reserved but not yet published ends the pass; the next one gets it. */
static void io_bufring_consume_returns(tv_io_backend* io) {
    uint32_t head = atomic_load_explicit(&io->bufring_return_head,
                                         memory_order_acquire);
    assert(head - io->bufring_return_tail <= TV_IO_BUF_RING_ENTRIES);
    while (io->bufring_return_tail != head) {
        _Atomic uint16_t* slot = &io->bufring_return_ids[
            io->bufring_return_tail & (TV_IO_BUF_RING_ENTRIES - 1)];
        uint16_t id = atomic_load_explicit(slot, memory_order_acquire);
        if (id == TV_IO_BUFRING_RETURN_EMPTY) break;
        atomic_store_explicit(slot, TV_IO_BUFRING_RETURN_EMPTY,
                              memory_order_relaxed);
        io->bufring_return_tail++;
        if (io->buf_ring_ok) io_bufring_add(io, id);
    }
}

/* The stack map of a parked process's frame: which registers hold live
 * pointers at the safepoint it stopped at (NULL when unknown). */
static const uint8_t* pf_frame_map(tv_process* pf) {
    tv_loaded_program* prog = pf->core.program;
    const uint32_t* pc = pf->core.gc_saved_pc;
    if (!prog || !pc || pf->core.current_func_idx >= prog->num_functions) return NULL;
    tv_loaded_function* fn = &prog->functions[pf->core.current_func_idx];
    if (pc < fn->base || pc >= fn->base + fn->code_size) return NULL;
    return tv_gcmap_lookup(fn, (uint32_t)(pc - fn->base));
}

static tv_worker* io_worker_by_id(tv_scheduler* sch, uint32_t id) {
    if (sch->main_worker && sch->main_worker->id == id) return sch->main_worker;
    if (id < sch->num_workers) return &sch->workers[id];
    return NULL;
}

/* Returns one buffer to the ring that lent it. On the owner's own thread that
 * is a direct ring add; from anywhere else the id goes through the owner's
 * return queue and the owner is woken, so a parked owner whose buffers all
 * sit in that queue is not starved into ENOBUFS. */
static void io_bufring_return(tv_scheduler* sch, tv_worker* self,
                              uint32_t owner_id, uint16_t buf_id) {
    tv_worker* owner = io_worker_by_id(sch, owner_id);
    if (!owner) return;
    if (owner == self) {
        if (owner->io.buf_ring_ok) io_bufring_add(&owner->io, buf_id);
        return;
    }
    uint32_t i = atomic_fetch_add_explicit(&owner->io.bufring_return_head, 1,
                                           memory_order_relaxed);
    atomic_store_explicit(
        &owner->io.bufring_return_ids[i & (TV_IO_BUF_RING_ENTRIES - 1)],
        buf_id, memory_order_release);
    tv_worker_wake(owner);
}

static void tv_io_bufring_return_cb(tv_gc* gc, void* arr_raw) {
    tv_array* arr = (tv_array*)arr_raw;
    if (!gc || !gc->core || !gc->core->scheduler) return;
    io_bufring_return((tv_scheduler*)gc->core->scheduler,
                      (tv_worker*)gc->core->current_worker,
                      arr->bufring_worker, arr->bufring_buf_id);
}

void tv_io_set_bufring_gc_callback(tv_gc* gc) {
    gc->bufring_return = tv_io_bufring_return_cb;
}

void tv_io_release_bufring_array(struct tv_worker* worker, tv_array* arr) {
    if (!(arr->ext_flags & TV_ARRAY_EXT_BUFRING)) return;
    if (worker->running) {
        TV_SAN_CHECK(tv_san_write(&worker->running->core, arr, "an array (release)", NULL));
        if (TV_UNLIKELY(tvgc_hdr_load(arr) & TVGC_SHARED_BIT))
            tv_guard_shape(&worker->running->core, arr, "an array (release)", NULL);
    }
    io_bufring_return(worker->scheduler, worker,
                      arr->bufring_worker, arr->bufring_buf_id);
    arr->ext_flags = 0;
    arr->data = NULL;
    arr->len = 0;
}


static int io_arm_wake_poll(tv_io_backend* io) {
    struct io_uring_sqe* sqe = io_uring_get_sqe(&io->ring);
    if (!sqe) {
        io_submit_queued(io);
        sqe = io_uring_get_sqe(&io->ring);
        if (!sqe) return -1;
    }
    io_uring_prep_poll_multishot(sqe, io->wake_eventfd, POLLIN);
    io_uring_sqe_set_data64(sqe, 0);
    tv_io_note_queued(io, NULL);
    return 0;
}

#ifdef TV_IO_DRAIN_STATS
static uint64_t ds_interval_ns;

static void read_drain_stats(void) {
    int seconds = tv_env_int("TV_DRAIN_STATS", 0);
    if (seconds > 0) ds_interval_ns = (uint64_t)seconds * 1000000000ull;
}
#endif

int tv_io_backend_init(tv_io_backend* io, uint32_t worker_id) {
    (void)worker_id;
#ifdef TV_IO_DRAIN_STATS
    static tv_once_t once = TV_ONCE_INIT;
    tv_once(&once, read_drain_stats);
#endif

    struct io_uring_params params;
    memset(&params, 0, sizeof(params));
    params.cq_entries = TV_IO_URING_CQ_DEPTH;
    params.flags = IORING_SETUP_CQSIZE
                 | IORING_SETUP_SINGLE_ISSUER
                 | IORING_SETUP_DEFER_TASKRUN
#ifdef IORING_SETUP_NO_SQARRAY
                 | IORING_SETUP_NO_SQARRAY
#endif
                 ;

    int ret = io_uring_queue_init_params(TV_IO_URING_SQ_DEPTH, &io->ring, &params);
    io->defer_taskrun = 0;
    if (ret == 0) {
        io->defer_taskrun = 1;
    } else {
        memset(&params, 0, sizeof(params));
        params.cq_entries = TV_IO_URING_CQ_DEPTH;
        params.flags = IORING_SETUP_CQSIZE
                     | IORING_SETUP_SINGLE_ISSUER
                     | IORING_SETUP_DEFER_TASKRUN;
        ret = io_uring_queue_init_params(TV_IO_URING_SQ_DEPTH, &io->ring, &params);
        if (ret == 0) io->defer_taskrun = 1;
    }
    if (ret < 0) {
        memset(&params, 0, sizeof(params));
        params.cq_entries = TV_IO_URING_CQ_DEPTH;
        params.flags = IORING_SETUP_CQSIZE
                     | IORING_SETUP_SINGLE_ISSUER
                     | IORING_SETUP_COOP_TASKRUN;
        ret = io_uring_queue_init_params(TV_IO_URING_SQ_DEPTH, &io->ring, &params);
    }
    if (ret < 0) {
        memset(&params, 0, sizeof(params));
        params.cq_entries = TV_IO_URING_CQ_DEPTH;
        params.flags = IORING_SETUP_CQSIZE | IORING_SETUP_COOP_TASKRUN;
        ret = io_uring_queue_init_params(TV_IO_URING_SQ_DEPTH, &io->ring, &params);
        if (ret < 0) {
            fprintf(stderr, "FATAL: tv_io_backend_init: io_uring_queue_init failed: %s\n",
                    strerror(-ret));
            return -1;
        }
    }

    io_uring_register_ring_fd(&io->ring);

    io->buf_ring = NULL;
    io->buf_ring_base = NULL;
    io->buf_ring_ok = 0;
    atomic_store_explicit(&io->bufring_return_head, 0, memory_order_relaxed);
    io->bufring_return_tail = 0;
    for (uint32_t i = 0; i < TV_IO_BUF_RING_ENTRIES; i++)
        atomic_store_explicit(&io->bufring_return_ids[i],
                              TV_IO_BUFRING_RETURN_EMPTY, memory_order_relaxed);
    {
        int br_ret;
        struct io_uring_buf_ring* br = io_uring_setup_buf_ring(
            &io->ring, TV_IO_BUF_RING_ENTRIES, TV_IO_BUF_RING_GROUP, 0, &br_ret);
        if (br) {
            void* base = mmap(NULL,
                (size_t)TV_IO_BUF_RING_ENTRIES * TV_IO_BUF_RING_ENTRY_SZ,
                PROT_READ | PROT_WRITE,
                MAP_ANONYMOUS | MAP_PRIVATE, -1, 0);
            if (base != MAP_FAILED) {
                for (int i = 0; i < TV_IO_BUF_RING_ENTRIES; i++) {
                    io_uring_buf_ring_add(br,
                        (uint8_t*)base + (size_t)i * TV_IO_BUF_RING_ENTRY_SZ,
                        TV_IO_BUF_RING_ENTRY_SZ, i,
                        io_uring_buf_ring_mask(TV_IO_BUF_RING_ENTRIES), i);
                }
                io_uring_buf_ring_advance(br, TV_IO_BUF_RING_ENTRIES);
                io->buf_ring = br;
                io->buf_ring_base = (uint8_t*)base;
                io->buf_ring_ok = 1;
            } else {
                io_uring_free_buf_ring(&io->ring, br,
                    TV_IO_BUF_RING_ENTRIES, TV_IO_BUF_RING_GROUP);
            }
        }
    }

    io->timers = NULL; io->timer_n = io->timer_cap = 0;
    io->wake_eventfd = eventfd(0, EFD_NONBLOCK | EFD_CLOEXEC);
    if (io->wake_eventfd < 0) {
        fprintf(stderr, "FATAL: tv_io_backend_init: eventfd() failed: %s\n",
                strerror(errno));
        io_uring_queue_exit(&io->ring);
        return -1;
    }

    io->pending_sqes = 0;
    io->sq_owner_head = io->sq_owner_count = 0;
    atomic_store_explicit(&io->deferred_free, NULL, memory_order_relaxed);
    if (io_arm_wake_poll(io) < 0) {
        fprintf(stderr, "FATAL: tv_io_backend_init: no SQE for wake poll\n");
        close(io->wake_eventfd);
        io_uring_queue_exit(&io->ring);
        return -1;
    }
    io_submit_queued(io);
    return 0;
}

static void io_bufring_teardown(tv_io_backend* io) {
    if (!io->buf_ring_ok) return;
    io_bufring_consume_returns(io);
    int rc = io_uring_free_buf_ring(&io->ring, io->buf_ring,
        TV_IO_BUF_RING_ENTRIES, TV_IO_BUF_RING_GROUP);
    if (rc < 0) {
        if (atomic_fetch_add_explicit(&io_teardown_failures, 1, memory_order_relaxed) == 0)
            fprintf(stderr, "tv_io: freeing a worker's buffer ring failed: %s\n",
                    strerror(-rc));
    }
    munmap(io->buf_ring_base,
        (size_t)TV_IO_BUF_RING_ENTRIES * TV_IO_BUF_RING_ENTRY_SZ);
    io->buf_ring = NULL;
    io->buf_ring_base = NULL;
    io->buf_ring_ok = 0;
}

void tv_io_fd_closed(struct tv_worker* self, int fd) { (void)self; (void)fd; }

void tv_io_backend_leave_thread(tv_io_backend* io) {
    io_bufring_teardown(io);
    int rc = io_uring_unregister_ring_fd(&io->ring);
    if (rc < 0 && rc != -EINVAL) {
        if (atomic_fetch_add_explicit(&io_teardown_failures, 1, memory_order_relaxed) == 0)
            fprintf(stderr, "tv_io: unregistering a worker's ring descriptor failed: %s\n",
                    strerror(-rc));
    }
}

void tv_io_backend_destroy(tv_io_backend* io) {

    struct io_uring_cqe* cqe;
    while (io_uring_peek_cqe(&io->ring, &cqe) == 0) {
        io_uring_cqe_seen(&io->ring, cqe);
    }

    io_bufring_teardown(io);

    TV_FREE(io->timers);
    io->timers = NULL; io->timer_n = io->timer_cap = 0;
    {
        struct tv_process* list = atomic_exchange_explicit(&io->deferred_free, NULL, memory_order_acq_rel);
        while (list) {
            struct tv_process* next = list->io_defer_next;
            tv_process_finalize_struct(NULL, NULL, list, NULL);
            list = next;
        }
    }
    close(io->wake_eventfd);
    io_uring_queue_exit(&io->ring);
}

#elif TV_IO_HAS_EPOLL

int tv_io_backend_init(tv_io_backend* io, uint32_t worker_id) {
    io->worker_id = worker_id;
    io->owner_worker = NULL;   /* set on the first submit; the worker owns this */
    tv_io_armed_table_init();

    io->ep_fd = epoll_create1(EPOLL_CLOEXEC);
    if (io->ep_fd < 0) {
        fprintf(stderr, "FATAL: tv_io_backend_init: epoll_create1 failed: %s\n",
                strerror(errno));
        return -1;
    }

    /* The worker parks in epoll_wait; this is how another thread gets it out. */
    io->wake_eventfd = eventfd(0, EFD_NONBLOCK | EFD_CLOEXEC);
    if (io->wake_eventfd < 0) {
        fprintf(stderr, "FATAL: tv_io_backend_init: eventfd failed: %s\n",
                strerror(errno));
        close(io->ep_fd);
        return -1;
    }

    struct epoll_event ev;
    ev.events = EPOLLIN;
    ev.data.u64 = TV_EPOLL_TAG_WAKE;
    if (epoll_ctl(io->ep_fd, EPOLL_CTL_ADD, io->wake_eventfd, &ev) < 0) {
        fprintf(stderr, "FATAL: tv_io_backend_init: epoll_ctl wake failed: %s\n",
                strerror(errno));
        close(io->wake_eventfd);
        close(io->ep_fd);
        return -1;
    }

    io->fd_regs_cap = TV_IO_FD_REGS_INIT;
    io->fd_regs = TV_CALLOC(io->fd_regs_cap, sizeof(tv_io_fd_reg));
    if (!io->fd_regs) {
        fprintf(stderr, "FATAL: tv_io_backend_init: calloc fd_regs failed\n");
        close(io->wake_eventfd);
        close(io->ep_fd);
        return -1;
    }

    atomic_store_explicit(&io->file_completions, NULL, memory_order_relaxed);
    io->pending_io_count = 0;
    return 0;
}

void tv_io_backend_destroy(tv_io_backend* io) {
    if (io->wake_eventfd >= 0) {
        close(io->wake_eventfd);
        io->wake_eventfd = -1;
    }
    if (io->ep_fd >= 0) {
        close(io->ep_fd);
        io->ep_fd = -1;
    }
    io_regs_free(io);

    tv_io_file_completion* fc = atomic_exchange_explicit(
        &io->file_completions, NULL, memory_order_acquire);
    while (fc) {
        tv_io_file_completion* next = atomic_load_explicit(&fc->next,
                                                            memory_order_relaxed);
        if (fc->req.op == TV_IO_OP_OPEN && fc->result >= 0)
            tv_close((tv_fd_t)fc->result);
        TV_FREE(fc);
        fc = next;
    }
}

void tv_io_set_bufring_gc_callback(tv_gc* gc) { (void)gc; }
void tv_io_backend_leave_thread(tv_io_backend* io) { (void)io; }
void tv_io_note_queued(tv_io_backend* io, struct tv_process* proc) { (void)io; (void)proc; }
void tv_io_release_bufring_array(struct tv_worker* w, tv_array* a) { (void)w; (void)a; }

#elif TV_IO_HAS_KQUEUE

int tv_io_backend_init(tv_io_backend* io, uint32_t worker_id) {
    io->worker_id = worker_id;
    tv_io_armed_table_init();
    io->kq_fd = kqueue();
    if (io->kq_fd < 0) {
        fprintf(stderr, "FATAL: tv_io_backend_init: kqueue() failed: %s\n",
                strerror(errno));
        return -1;
    }
    (void)fcntl(io->kq_fd, F_SETFD, FD_CLOEXEC);

    io->user_event_ident = (int)(worker_id + 1);
    io->ev_error_reported = 0;
    io->kevent_failed_reported = 0;
    struct kevent kev;
    EV_SET(&kev, (uintptr_t)io->user_event_ident, EVFILT_USER,
           EV_ADD | EV_CLEAR, 0, 0, NULL);
    if (kevent(io->kq_fd, &kev, 1, NULL, 0, NULL) < 0) {
        fprintf(stderr, "FATAL: tv_io_backend_init: EVFILT_USER register failed: %s\n",
                strerror(errno));
        close(io->kq_fd);
        io->kq_fd = -1;
        return -1;
    }

    io->fd_regs_cap = TV_IO_FD_REGS_INIT;
    io->fd_regs = TV_CALLOC(io->fd_regs_cap, sizeof(tv_io_fd_reg));
    if (!io->fd_regs) {
        fprintf(stderr, "FATAL: tv_io_backend_init: calloc fd_regs failed\n");
        close(io->kq_fd);
        io->kq_fd = -1;
        return -1;
    }

    atomic_store_explicit(&io->file_completions, NULL, memory_order_relaxed);


    io->pending_io_count = 0;

    io->pending_changes = TV_CALLOC(TV_IO_PENDING_BATCH, sizeof(struct kevent));
    if (!io->pending_changes) {
        fprintf(stderr, "FATAL: tv_io_backend_init: calloc pending_changes failed\n");
        TV_FREE(io->fd_regs);
        close(io->kq_fd);
        io->kq_fd = -1;
        return -1;
    }
    io->pending_nchanges = 0;

    return 0;
}

void tv_io_backend_destroy(tv_io_backend* io) {
    if (io->kq_fd >= 0) {
        close(io->kq_fd);
        io->kq_fd = -1;
    }
    io_regs_free(io);
    TV_FREE(io->pending_changes);
    io->pending_changes = NULL;

    tv_io_file_completion* fc = atomic_exchange_explicit(
        &io->file_completions, NULL, memory_order_acquire);
    while (fc) {
        tv_io_file_completion* next = atomic_load_explicit(&fc->next,
                                                            memory_order_relaxed);
        if (fc->req.op == TV_IO_OP_OPEN && fc->result >= 0)
            tv_close((tv_fd_t)fc->result);
        TV_FREE(fc);
        fc = next;
    }
}

void tv_io_set_bufring_gc_callback(tv_gc* gc) { (void)gc; }
void tv_io_backend_leave_thread(tv_io_backend* io) { (void)io; }
void tv_io_release_bufring_array(struct tv_worker* w, tv_array* a) { (void)w; (void)a; }

#else

int tv_io_backend_init(tv_io_backend* io, uint32_t worker_id) {
    (void)io; (void)worker_id;
    return 0;
}

void tv_io_backend_destroy(tv_io_backend* io) {
    (void)io;
}

void tv_io_set_bufring_gc_callback(tv_gc* gc) { (void)gc; }
void tv_io_backend_leave_thread(tv_io_backend* io) { (void)io; }
void tv_io_fd_closed(struct tv_worker* self, int fd) { (void)self; (void)fd; }
void tv_io_note_queued(tv_io_backend* io, struct tv_process* proc) { (void)io; (void)proc; }
void tv_io_release_bufring_array(struct tv_worker* w, tv_array* a) { (void)w; (void)a; }

#endif


#if TV_IO_HAS_IOCP


/* The overlapped records live as long as the completion port, not as long as a
 * runtime.
 *
 * The other two backends keep a completion queue and the records it points at
 * paired: kqueue closes its queue before freeing its registrations, io_uring
 * drains its ring before freeing its buffers. This arm cannot close its port --
 * it is process-wide -- so the records have to be process-wide too. Freeing
 * them per runtime left a live port holding pointers into freed memory, and a
 * completion arriving afterwards landed on whatever the next runtime had put
 * there.
 *
 * One slab per worker index, allocated on first use and never freed. A record
 * still in flight when its runtime dies is simply not on the free list; when
 * its completion finally arrives the drain recognises the dead runtime, takes
 * nothing from it, and returns the record here. Self-healing rather than
 * raced. */
#define TV_IO_IOCP_MAX_WORKERS 256

typedef struct iocp_slab {
    tv_overlapped*          mem;
    uint32_t                count;
    tv_overlapped*          free_list;   /* owner worker only */
    _Atomic(tv_overlapped*) returned;    /* pushed by any other worker */
} iocp_slab;

static iocp_slab g_slabs[TV_IO_IOCP_MAX_WORKERS];

static iocp_slab* iocp_slab_for(uint32_t worker_id) {
    if (worker_id >= TV_IO_IOCP_MAX_WORKERS) return NULL;
    iocp_slab* s = &g_slabs[worker_id];
    if (!s->mem) {
        s->mem = TV_CALLOC(TV_IO_IOCP_SLAB_SIZE, sizeof(tv_overlapped));
        if (!s->mem) return NULL;
        s->count = TV_IO_IOCP_SLAB_SIZE;
        for (uint32_t i = 0; i < s->count - 1; i++)
            s->mem[i].next_free = &s->mem[i + 1];
        s->mem[s->count - 1].next_free = NULL;
        s->free_list = &s->mem[0];
        atomic_store_explicit(&s->returned, NULL, memory_order_relaxed);
    }
    return s;
}

static tv_overlapped* iocp_alloc_overlapped(struct tv_worker* worker) {
    iocp_slab* s = iocp_slab_for(worker->io.worker_id);
    if (!s) return NULL;
    if (!s->free_list) {
        tv_overlapped* r = atomic_exchange_explicit(&s->returned, NULL,
                                                     memory_order_acquire);
        while (r) {
            tv_overlapped* next = r->next_free;
            r->next_free = s->free_list;
            s->free_list = r;
            r = next;
        }
    }
    tv_overlapped* tov = s->free_list;
    if (tov) {
        s->free_list = tov->next_free;
        memset(&tov->ov, 0, sizeof(OVERLAPPED));
        /* Only an ACCEPT sets this; the sentinel keeps the drop path from
           closing a stale socket left by whatever used the slot before. */
        tov->accept_socket = INVALID_SOCKET;
        tov->rt = NULL;   /* set once the pid ref at submit is taken */
        tov->submit_worker = worker->io.worker_id;
        tov->next_free = NULL;
    }
    return tov;
}

static void iocp_free_overlapped(struct tv_worker* worker, tv_overlapped* tov) {
    (void)worker;
    iocp_slab* s = iocp_slab_for(tov->submit_worker);
    if (!s) return;
    tv_overlapped* head;
    do {
        head = atomic_load_explicit(&s->returned, memory_order_relaxed);
        tov->next_free = head;
    } while (!atomic_compare_exchange_weak_explicit(
        &s->returned, &head, tov,
        memory_order_release, memory_order_relaxed));
}

/* A completion that will not be delivered to anyone, and the single point at
   which an overlapped record is released.
   Releasing it drops the pid reference taken at submit. That reference is what
   keeps the kernel from writing into recycled memory: a pid ref defers
   tv_process_finalize_struct, which calls tv_gc_reset and hands the guest's
   arenas back to the cage for another process to use. An in-flight WSARecv
   holds a pointer into those arenas, so the process must not be finalized while
   one is outstanding.
   An ACCEPT that is dropped also owns a socket the guest will never receive, so
   it is closed here; the success paths clear the field once it is handed over. */
static void iocp_drop_overlapped(struct tv_worker* worker, tv_overlapped* tov) {
    if (tov->accept_socket != INVALID_SOCKET) {
        closesocket(tov->accept_socket);
        tov->accept_socket = INVALID_SOCKET;
    }
    if (tov->rt) {
        tv_pid_ref_dec(tov->rt, tov->pid);
    }
    iocp_free_overlapped(worker, tov);
}

static int io_submit_backend(struct tv_worker* worker, struct tv_process* proc,
                             tv_io_request* req) {
    if (ps_kill_flags(tv_ps_load(&proc->packed_state)) & TV_KILL_FATAL)
        return -1;

    tv_io_backend* io = &worker->io;

    /* Regular files do not go to the completion port. IOCP can only do
       overlapped IO on a handle opened with FILE_FLAG_OVERLAPPED, and the
       descriptors reaching here come from the CRT's open, so the read would
       fail -- and it failed silently, because WSARecv on a file descriptor
       returns WSAENOTSOCK and nothing looked. The pool's threads do it
       instead, exactly as they do on kqueue. */
    if (req->fd_kind == TV_FD_FILE) {
        tv_runtime* rt_file = worker->scheduler->runtime;
        if (!rt_file || !rt_file->io_pool) return -1;

        tv_pid_entry* pe_file = &rt_file->pid_table.entries[proc->pid];
        uint64_t new_gen64_file = atomic_fetch_add_explicit(&pe_file->io_gen, 1,
                                                              memory_order_release) + 1;
        uint64_t token = ((uint64_t)(uint32_t)new_gen64_file << 32) | (uint64_t)proc->pid;

        tv_pid_ref_inc(&rt_file->pid_table, proc->pid);
        if (!tv_ps_park_on(&proc->packed_state, TV_PROC_WAITING_FD,
                           (uintptr_t)(uint32_t)new_gen64_file, true)) {
            tv_pid_ref_dec(rt_file, proc->pid);
            return -1;
        }

        int submit_rc = tv_io_pool_submit_file(rt_file->io_pool,
                                req->op, req->result_type, req->status_type,
                                req->fd, req->buf, req->len, req->offset,
                                token, worker,
                                rt_file, proc->pid, new_gen64_file);
        if (submit_rc < 0) {
            tv_pid_ref_dec(rt_file, proc->pid);
            tv_ps_or_kill_flags(&proc->packed_state, TV_KILL_FATAL);
            proc->error_code = TV_ERR_FFI_ERROR;
            atomic_fetch_add_explicit(&pe_file->io_gen, 1, memory_order_release);
            if (tv_ps_wake(&proc->packed_state, TV_PROC_WAITING_FD))
                tv_scheduler_submit(proc->core.scheduler, proc);
        } else {
            io->pending_io_count++;
        }
        return 0;
    }

    tv_overlapped* tov = iocp_alloc_overlapped(worker);
    if (!tov) {
        fprintf(stderr, "tv_io_submit: IOCP overlapped pool exhausted\n");
        return -1;
    }

    tv_runtime* rt_iocp = worker->scheduler->runtime;
    tv_pid_entry* pe_iocp = &rt_iocp->pid_table.entries[proc->pid];
    uint64_t new_gen64 = atomic_fetch_add_explicit(&pe_iocp->io_gen, 1,
                                                     memory_order_release) + 1;
    uint32_t new_gen = (uint32_t)new_gen64;
    tov->pid = proc->pid;
    tov->submit_worker = worker->id;

    /* The pid reference that keeps this process from being finalized while the
       kernel still holds a pointer into its heap. Taken here, before any path
       that can drop the record, and released in iocp_drop_overlapped. */
    tv_pid_ref_inc(&rt_iocp->pid_table, proc->pid);
    tov->epoch = io->epoch;
    tov->rt = rt_iocp;
    tov->io_gen = new_gen;
    tov->req = *req;

    HANDLE h = (HANDLE)(intptr_t)req->fd;
#ifndef NDEBUG
    /* Every socket is attached when it is made; debug builds check it here. */
    if (CreateIoCompletionPort(h, io->iocp, (ULONG_PTR)0, 0)
            || GetLastError() != ERROR_INVALID_PARAMETER) {
        fprintf(stderr, "tv_io_submit: fd %d reached the port unattached\n", req->fd);
        abort();
    }
#endif

    BOOL ok = FALSE;
    DWORD bytes = 0;
    DWORD flags = 0;

    switch (req->op) {
        case TV_IO_OP_READ: {
            WSABUF wsabuf = { .len = req->len, .buf = (char*)req->buf };
            int rc = WSARecv((SOCKET)req->fd, &wsabuf, 1, NULL, &flags,
                             &tov->ov, NULL);
            ok = (rc == 0 || WSAGetLastError() == WSA_IO_PENDING);
            break;
        }
        case TV_IO_OP_WRITE: {
            WSABUF wsabuf = { .len = req->len, .buf = (char*)req->buf };
            int rc = WSASend((SOCKET)req->fd, &wsabuf, 1, NULL, 0,
                             &tov->ov, NULL);
            ok = (rc == 0 || WSAGetLastError() == WSA_IO_PENDING);
            break;
        }
        /* The fused pair: the recv is issued here and the send runs in the drain
           when it completes, which is the same order the inline POSIX arm uses --
           read, then send the prepared reply. The second buffer travels in the
           request, so the drain has it. */
        case TV_IO_OP_RECV_SEND_LINKED: {
            WSABUF wsabuf = { .len = req->len, .buf = (char*)req->buf };
            int rc = WSARecv((SOCKET)req->fd, &wsabuf, 1, NULL, &flags,
                             &tov->ov, NULL);
            ok = (rc == 0 || WSAGetLastError() == WSA_IO_PENDING);
            break;
        }
        /* Readiness as a zero-byte transfer. Borrows the accept buffer because
           the pointer must outlive the call; no poll uses it otherwise. */
        case TV_IO_OP_POLL_READ: {
            WSABUF wsabuf = { .len = 0, .buf = tov->accept_buf };
            if (req->offset == 1) flags = MSG_PEEK;
            int rc = WSARecv((SOCKET)req->fd, &wsabuf, 1, NULL, &flags,
                             &tov->ov, NULL);
            ok = (rc == 0 || WSAGetLastError() == WSA_IO_PENDING);
            break;
        }
        case TV_IO_OP_POLL_WRITE: {
            WSABUF wsabuf = { .len = 0, .buf = tov->accept_buf };
            int rc = WSASend((SOCKET)req->fd, &wsabuf, 1, NULL, 0,
                             &tov->ov, NULL);
            ok = (rc == 0 || WSAGetLastError() == WSA_IO_PENDING);
            break;
        }
        case TV_IO_OP_WRITEV: {
            WSABUF wsabufs[2];
            wsabufs[0].len = req->len;
            wsabufs[0].buf = (char*)req->buf;
            wsabufs[1].len = req->len2;
            wsabufs[1].buf = (char*)req->buf2;
            int rc = WSASend((SOCKET)req->fd, wsabufs, 2, NULL, 0,
                             &tov->ov, NULL);
            ok = (rc == 0 || WSAGetLastError() == WSA_IO_PENDING);
            break;
        }
        case TV_IO_OP_ACCEPT: {
            if (!io->fn_accept_ex) {
                iocp_drop_overlapped(worker, tov);
                return -1;
            }
            tov->accept_socket = socket(AF_INET, SOCK_STREAM, 0);
            if (tov->accept_socket == INVALID_SOCKET) {
                iocp_drop_overlapped(worker, tov);
                return -1;
            }
            ok = io->fn_accept_ex((SOCKET)req->fd, tov->accept_socket,
                                  tov->accept_buf, 0,
                                  sizeof(struct sockaddr_in) + 16,
                                  sizeof(struct sockaddr_in) + 16,
                                  &bytes, &tov->ov);
            if (!ok && WSAGetLastError() == ERROR_IO_PENDING) ok = TRUE;
            break;
        }
        case TV_IO_OP_CONNECT: {
            if (!io->fn_connect_ex) {
                iocp_drop_overlapped(worker, tov);
                return -1;
            }
            struct sockaddr_in bind_addr = {0};
            bind_addr.sin_family = AF_INET;
            bind((SOCKET)req->fd, (struct sockaddr*)&bind_addr, sizeof(bind_addr));

            ok = io->fn_connect_ex((SOCKET)req->fd,
                                   (struct sockaddr*)&req->addr,
                                   req->addr.sin6_family == AF_INET6
                                       ? (int)sizeof(struct sockaddr_in6)
                                       : (int)sizeof(struct sockaddr_in),
                                   NULL, 0, &bytes, &tov->ov);
            if (!ok && WSAGetLastError() == ERROR_IO_PENDING) ok = TRUE;
            break;
        }
        case TV_IO_OP_FSYNC:
            ok = FlushFileBuffers(h);
            if (!ok && GetLastError() == ERROR_IO_PENDING) ok = TRUE;
            break;
        case TV_IO_OP_SLEEP: {
            iocp_drop_overlapped(worker, tov);

            tv_runtime* rt_s = worker->scheduler->runtime;
            tv_pid_entry* pe_s = &rt_s->pid_table.entries[proc->pid];
            uint64_t new_gen_s = atomic_fetch_add_explicit(&pe_s->io_gen, 1,
                                                            memory_order_release) + 1;
            uint64_t token_s = ((uint64_t)(uint32_t)new_gen_s << 32) | (uint64_t)proc->pid;

            if (!tv_ps_park_on(&proc->packed_state, TV_PROC_WAITING_FD,
                               (uintptr_t)(uint32_t)new_gen_s, true))
                return -1;
            if (timer_push(io, req->offset, token_s) < 0) {
                tv_ps_unpark_self(&proc->packed_state, TV_PROC_RUNNING);
                tv_ps_set_token(&proc->packed_state, 0);
                return -1;
            }
            io->pending_io_count++;
            return 0;
        }
        default:
            iocp_drop_overlapped(worker, tov);
            return -1;
    }

    if (!ok) {
        DWORD err = GetLastError();
        if (err != ERROR_IO_PENDING) {
            iocp_drop_overlapped(worker, tov);
            proc->error_code = TV_ERR_FFI_ERROR;
            tv_ps_or_kill_flags(&proc->packed_state, TV_KILL_FATAL);
            return -1;
        }
    }
    /* Counted before the abort below, which returns with the op in flight. */
    io->pending_io_count++;

    switch (tv_ps_park_fd_unless_early(&proc->packed_state, (uintptr_t)new_gen)) {
    case TV_PS_TOOK_EARLY:
        tv_scheduler_submit(proc->core.scheduler, proc);
        return 0;
    case TV_PS_KILLED:
        return -1;
    case TV_PS_PARKED:
        break;
    }

    return 0;
}

#elif TV_IO_HAS_URING


static inline int io_uring_op_known(uint8_t op) {
    switch (op) {
        case TV_IO_OP_READ:
        case TV_IO_OP_WRITE:
        case TV_IO_OP_READ_NEXT:
        case TV_IO_OP_WRITE_NEXT:
        case TV_IO_OP_WRITEV:
        case TV_IO_OP_RECV_SEND_LINKED:
        case TV_IO_OP_ACCEPT:
        case TV_IO_OP_CONNECT:
        case TV_IO_OP_FSYNC:
        case TV_IO_OP_OPEN:
        case TV_IO_OP_POLL_READ:
        case TV_IO_OP_POLL_WRITE:
        case TV_IO_OP_SLEEP:
        case TV_IO_OP_RECV_BUFRING:
            return 1;
        default:
            return 0;
    }
}

static int io_submit_backend(struct tv_worker* worker, struct tv_process* proc,
                             tv_io_request* req) {
    if (ps_kill_flags(tv_ps_load(&proc->packed_state)) & TV_KILL_FATAL)
        return -1;
    if (!io_uring_op_known(req->op)) return -1;

    tv_io_backend* io = &worker->io;
    io->owner_worker = worker;
    proc->io_queue_worker = worker;

    if (req->op == TV_IO_OP_RECV_SEND_LINKED && req->fd_kind != TV_FD_SOCKET) return -1;

    /* A sleep takes no SQE: it goes to the ring's timer heap and the drain
     * completes it when its deadline passes. */
    int is_sleep = req->op == TV_IO_OP_SLEEP;
    struct io_uring_sqe* sqe = is_sleep ? NULL : io_uring_get_sqe(&io->ring);
    if (!sqe && !is_sleep) {
        io_submit_queued(io);
        sqe = io_uring_get_sqe(&io->ring);
        if (!sqe) {
            fprintf(stderr, "tv_io_submit: SQ exhausted after flush\n");
            return -1;
        }
    }

    switch (req->op) {
        case TV_IO_OP_READ:
            if (req->fd_kind == TV_FD_SOCKET) {
                io_uring_prep_recv(sqe, req->fd, req->buf, req->len, 0);
            } else {
                io_uring_prep_read(sqe, req->fd, req->buf, req->len, req->offset);
            }
            break;
        case TV_IO_OP_WRITE:
            if (req->fd_kind == TV_FD_SOCKET) {
                io_uring_prep_send(sqe, req->fd, req->buf, req->len, MSG_NOSIGNAL);
            } else {
                io_uring_prep_write(sqe, req->fd, req->buf, req->len, req->offset);
            }
            break;
        case TV_IO_OP_READ_NEXT:
            io_uring_prep_read(sqe, req->fd, req->buf, req->len, UINT64_MAX);
            break;
        case TV_IO_OP_WRITE_NEXT:
            io_uring_prep_write(sqe, req->fd, req->buf, req->len, UINT64_MAX);
            break;
        case TV_IO_OP_WRITEV: {
            req->iov[0].iov_base = req->buf;
            req->iov[0].iov_len  = req->len;
            req->iov[1].iov_base = req->buf2;
            req->iov[1].iov_len  = req->len2;
            if (req->fd_kind == TV_FD_SOCKET) {
                io_uring_prep_writev(sqe, req->fd, req->iov, 2, 0);
            } else {
                io_uring_prep_writev(sqe, req->fd, req->iov, 2, req->offset);
            }
            break;
        }
        case TV_IO_OP_RECV_SEND_LINKED:
            io_uring_prep_recv(sqe, req->fd, req->buf, req->len, 0);
            break;
        case TV_IO_OP_ACCEPT:
            io_uring_prep_accept(sqe, req->fd, NULL, NULL, SOCK_NONBLOCK | SOCK_CLOEXEC);
            break;
        case TV_IO_OP_CONNECT:
            io_uring_prep_connect(sqe, req->fd,
                                  (struct sockaddr*)&req->addr,
                                  req->addr.sin6_family == AF_INET6
                                      ? (socklen_t)sizeof(struct sockaddr_in6)
                                      : (socklen_t)sizeof(struct sockaddr_in));
            break;
        case TV_IO_OP_FSYNC:
            io_uring_prep_fsync(sqe, req->fd, 0);
            break;
        case TV_IO_OP_OPEN:
            io_uring_prep_openat(sqe, AT_FDCWD, (const char*)req->buf,
                                 (int)req->len, (mode_t)req->offset);
            break;
        case TV_IO_OP_POLL_READ:
            io_uring_prep_poll_add(sqe, req->fd, POLLIN);
            break;
        case TV_IO_OP_POLL_WRITE:
            io_uring_prep_poll_add(sqe, req->fd, POLLOUT);
            break;
        case TV_IO_OP_SLEEP:
            break;                     /* heap, below */
        case TV_IO_OP_RECV_BUFRING:
            if (io->buf_ring_ok) {
                io_uring_prep_recv(sqe, req->fd, NULL, TV_IO_BUF_RING_ENTRY_SZ, 0);
                sqe->flags |= IOSQE_BUFFER_SELECT;
                sqe->buf_group = TV_IO_BUF_RING_GROUP;
            } else {
                io_uring_prep_recv(sqe, req->fd, req->buf, req->len, 0);
            }
            break;
        default:
            return -1;
    }

    tv_runtime* rt_uring = worker->scheduler->runtime;
    tv_pid_entry* pe_uring = &rt_uring->pid_table.entries[proc->pid];
    uint32_t new_gen = io_uring_next_gen(pe_uring);
    uint64_t token = (((uint64_t)new_gen & 0x7FFFFFFFULL) << 32)
                     | (uint64_t)proc->pid;
    /* Bit 63 marks a completion whose result is a fresh descriptor, so a
     * dropped one can still be closed without reading the process's request,
     * which by then may belong to a newer submission. */
    if (req->op == TV_IO_OP_ACCEPT || req->op == TV_IO_OP_OPEN)
        token |= TV_IO_TOKEN_FD_BIT;
    if (sqe) {
        io_uring_sqe_set_data64(sqe, token);
        /* The entry points into this process (its heap for the data, its slab
         * for the request), and the kernel reads or writes there until the
         * completion is posted. The reference keeps the process from being
         * finalized before then; the drain releases it when it takes the
         * completion, delivered or dropped. A sleep has no entry. */
        tv_pid_ref_inc(&rt_uring->pid_table, proc->pid);
    }

    if (!tv_ps_park_on(&proc->packed_state, TV_PROC_WAITING_FD,
                       (uintptr_t)(new_gen & 0x7FFFFFFFu), true)) {
        if (sqe) {
            tv_io_note_queued(io, proc);
            io->pending_io_count++;
        }
        return -1;
    }

    if (is_sleep) {
        if (timer_push(io, req->offset, token) < 0) {
            tv_ps_unpark_self(&proc->packed_state, TV_PROC_RUNNING);
            tv_ps_set_token(&proc->packed_state, 0);
            return -1;
        }
        io->pending_io_count++;
        return 0;
    }
    tv_io_note_queued(io, proc);
    io->pending_io_count++;
    return 0;
}

#elif TV_IO_HAS_EPOLL

static int tv_io_process_events(struct tv_worker* worker,
                                struct epoll_event* events, int nevents);

static int io_grow_fd_regs(tv_io_backend* io, int fd) {
    uint32_t new_cap = io->fd_regs_cap;
    while ((uint32_t)fd >= new_cap) {
        new_cap *= 2;
    }
    tv_io_fd_reg* new_regs = TV_REALLOC(io->fd_regs, new_cap * sizeof(tv_io_fd_reg));
    if (!new_regs) return -1;
    memset(&new_regs[io->fd_regs_cap], 0,
           (new_cap - io->fd_regs_cap) * sizeof(tv_io_fd_reg));
    io->fd_regs = new_regs;
    io->fd_regs_cap = new_cap;
    return 0;
}

/* One registration per park: a one-shot entry, re-armed every time. */
static int io_epoll_arm(tv_io_backend* io, tv_io_fd_reg* reg, int fd,
                        uint32_t base_mask, uint64_t held) {
    uint32_t mask = base_mask | EPOLLONESHOT;

    struct epoll_event ev;
    ev.events = mask;
    ev.data.u64 = tv_epoll_pack(fd, 0);

    int op = held ? EPOLL_CTL_MOD : EPOLL_CTL_ADD;
    if (epoll_ctl(io->ep_fd, op, fd, &ev) < 0) {
        /* The table is a hint; the kernel is the authority. */
        if (errno == EEXIST) {
            if (epoll_ctl(io->ep_fd, EPOLL_CTL_MOD, fd, &ev) < 0) return -1;
        } else if (errno == ENOENT) {
            if (epoll_ctl(io->ep_fd, EPOLL_CTL_ADD, fd, &ev) < 0) return -1;
        } else {
            return -1;
        }
    }

    reg->armed_mask = mask;
    return 0;
}

static uint32_t io_epoll_reap(tv_io_backend* io, tv_runtime* rt, tv_io_fd_reg* reg) {
    uint32_t live = 0;
    for (uint32_t k = 0; k < reg->n; ) {
        if (io_waiter_live(rt, &reg->waiters[k])) {
            live |= reg->waiters[k].mask;
            k++;
            continue;
        }
        io_reg_take(reg, k);
        if (io->pending_io_count > 0) io->pending_io_count--;
    }
    return live;
}

static int io_submit_backend(struct tv_worker* worker, struct tv_process* proc,
                             tv_io_request* req) {
    if (ps_kill_flags(tv_ps_load(&proc->packed_state)) & TV_KILL_FATAL)
        return -1;

    tv_io_backend* io = &worker->io;
    io->owner_worker = worker;

    if (req->fd_kind == TV_FD_TIMER) {
        uint64_t ms = req->offset;

        int tfd = timerfd_create(CLOCK_MONOTONIC, TFD_NONBLOCK | TFD_CLOEXEC);
        if (tfd < 0) return -1;

        struct itimerspec its;
        its.it_interval.tv_sec = 0;
        its.it_interval.tv_nsec = 0;
        its.it_value.tv_sec  = (time_t)(ms / 1000u);
        its.it_value.tv_nsec = (long)((ms % 1000u) * 1000000L);
        /* An all-zero it_value disarms the timer instead of firing it. */
        if (its.it_value.tv_sec == 0 && its.it_value.tv_nsec == 0)
            its.it_value.tv_nsec = 1;
        if (timerfd_settime(tfd, 0, &its, NULL) < 0) {
            close(tfd);
            return -1;
        }

        if ((uint32_t)tfd >= io->fd_regs_cap) {
            if (io_grow_fd_regs(io, tfd) < 0) { close(tfd); return -1; }
        }

        tv_runtime* rt_timer = worker->scheduler->runtime;
        tv_io_fd_reg* treg = &io->fd_regs[tfd];
        io_epoll_reap(io, rt_timer, treg);
        if (io_reg_reserve(treg) < 0) { close(tfd); return -1; }
        tv_pid_entry* pe_timer = &rt_timer->pid_table.entries[proc->pid];
        uint64_t op_gen = atomic_fetch_add_explicit(&pe_timer->io_gen, 1,
                                                      memory_order_release) + 1;

        treg->waiters[treg->n++] = (tv_io_waiter){
            .io_gen = op_gen, .pid = proc->pid, .fd_epoch = 0, .mask = EPOLLIN };

        struct epoll_event ev;
        ev.events = EPOLLIN;
        ev.data.u64 = tv_epoll_pack(tfd, 1);
        if (epoll_ctl(io->ep_fd, EPOLL_CTL_ADD, tfd, &ev) < 0) {
            treg->n--;
            tv_io_fd_armed_reset(tfd);
            close(tfd);
            return -1;
        }

        if (!tv_ps_park_on(&proc->packed_state, TV_PROC_WAITING_FD,
                           (uintptr_t)(uint32_t)op_gen, true)) {
            treg->n--;
            epoll_ctl(io->ep_fd, EPOLL_CTL_DEL, tfd, NULL);
            tv_io_fd_armed_reset(tfd);
            close(tfd);
            return -1;
        }

        io->pending_io_count++;
        return 0;
    }

    if (req->fd_kind == TV_FD_SOCKET) {
        int fd = req->fd;
        if (fd < 0) return -1;

        uint32_t mask;
        /* Every socket wait is level-triggered oneshot. An edge is reported once
         * and is lost if it lands while no process is registered for that fd —
         * which happens whenever readiness arrives while the handler is running
         * rather than parked. Harmless for data, which the next read picks up;
         * fatal for a peer close, which never repeats, so the handler parks
         * forever holding the descriptor. A oneshot re-arm re-reports readiness
         * that is already present, so the close cannot be missed. It costs one
         * epoll_ctl per park, measured at about 10% of throughput. */
        switch (req->op) {
            case TV_IO_OP_READ:
            case TV_IO_OP_ACCEPT:
            case TV_IO_OP_RECV_SEND_LINKED:
            case TV_IO_OP_RECV_BUFRING:
                mask = EPOLLIN;
                break;
            case TV_IO_OP_WRITE:
            case TV_IO_OP_WRITEV:
            case TV_IO_OP_CONNECT:
                mask = EPOLLOUT;
                break;
            case TV_IO_OP_POLL_READ:
                mask = EPOLLIN;  break;
            case TV_IO_OP_POLL_WRITE:
                mask = EPOLLOUT; break;
            default:
                return -1;
        }

        if ((uint32_t)fd >= io->fd_regs_cap) {
            if (io_grow_fd_regs(io, fd) < 0) {
                return -1;
            }
        }

        tv_runtime* rt_ep = worker->scheduler->runtime;
        tv_io_fd_reg* reg = &io->fd_regs[fd];
        uint32_t live_mask = io_epoll_reap(io, rt_ep, reg);
        if (io_reg_reserve(reg) < 0) return -1;
        tv_pid_entry* pe_ep = &rt_ep->pid_table.entries[proc->pid];
        uint64_t op_gen = atomic_fetch_add_explicit(&pe_ep->io_gen, 1,
                                                      memory_order_release) + 1;

        uint64_t held = io_armed_mark(fd, io->worker_id);
        reg->waiters[reg->n++] = (tv_io_waiter){
            .io_gen = op_gen, .pid = proc->pid,
            .fd_epoch = io_fd_epoch_now(fd), .mask = mask, .retry = req->retry };

        if (io_epoll_arm(io, reg, fd, live_mask | mask, held) < 0) {
            reg->n--;
            return -1;
        }

        if (!tv_ps_park_on(&proc->packed_state, TV_PROC_WAITING_FD,
                           (uintptr_t)(uint32_t)op_gen, true)) {
            reg->n--;
            if (reg->n == 0) {
                epoll_ctl(io->ep_fd, EPOLL_CTL_DEL, fd, NULL);
                reg->armed_mask = 0;
                io_armed_unmark(fd, io->worker_id);
            }
            return -1;
        }

        io->pending_io_count++;
        return 0;
    }

    {
        tv_runtime* rt = worker->scheduler->runtime;
        if (!rt || !rt->io_pool) {
            return -1;
        }

        tv_runtime* rt_file = worker->scheduler->runtime;
        tv_pid_entry* pe_file = &rt_file->pid_table.entries[proc->pid];
        uint64_t new_gen64_file = atomic_fetch_add_explicit(&pe_file->io_gen, 1,
                                                              memory_order_release) + 1;
        uint32_t new_gen = (uint32_t)new_gen64_file;
        uint64_t token = ((uint64_t)new_gen << 32) | (uint64_t)proc->pid;

        tv_pid_ref_inc(&rt->pid_table, proc->pid);
        if (!tv_ps_park_on(&proc->packed_state, TV_PROC_WAITING_FD,
                           (uintptr_t)new_gen, true)) {
            tv_pid_ref_dec(rt, proc->pid);
            return -1;
        }

        int submit_rc = tv_io_pool_submit_file(rt->io_pool,
                                req->op, req->result_type, req->status_type,
                                req->fd, req->buf, req->len, req->offset,
                                token, worker,
                                rt, proc->pid, new_gen64_file);
        if (submit_rc < 0) {
            tv_pid_ref_dec(rt, proc->pid);
            tv_ps_or_kill_flags(&proc->packed_state, TV_KILL_FATAL);
            proc->error_code = TV_ERR_FFI_ERROR;
            atomic_fetch_add_explicit(&pe_file->io_gen, 1, memory_order_release);
            if (tv_ps_wake(&proc->packed_state, TV_PROC_WAITING_FD))
                tv_scheduler_submit(proc->core.scheduler, proc);
        } else {
            io->pending_io_count++;
        }
        return 0;
    }
}

#elif TV_IO_HAS_KQUEUE

static int tv_io_process_events(struct tv_worker* worker,
                                struct kevent* events, int nevents);
static void io_kq_forget(tv_io_backend* io, int fd, int16_t filter);

static int io_grow_fd_regs(tv_io_backend* io, int fd) {
    uint32_t new_cap = io->fd_regs_cap;
    while ((uint32_t)fd >= new_cap) {
        new_cap *= 2;
    }
    tv_io_fd_reg* new_regs = TV_REALLOC(io->fd_regs, new_cap * sizeof(tv_io_fd_reg));
    if (!new_regs) return -1;
    memset(&new_regs[io->fd_regs_cap], 0,
           (new_cap - io->fd_regs_cap) * sizeof(tv_io_fd_reg));
    io->fd_regs = new_regs;
    io->fd_regs_cap = new_cap;
    return 0;
}

static void io_kq_report_failure(tv_io_backend* io, const char* who) {
    if (io->kevent_failed_reported) return;
    io->kevent_failed_reported = 1;
    fprintf(stderr, "%s: kevent failed: %s\n", who, strerror(errno));
}

static int io_kq_flush_full(struct tv_worker* worker) {
    tv_io_backend* io = &worker->io;
    if (io->pending_nchanges < TV_IO_PENDING_BATCH) return 0;
    struct kevent overflow_events[TV_IO_DRAIN_BATCH];
    struct timespec zero = {0, 0};
    int n = kevent(io->kq_fd, (struct kevent*)io->pending_changes, io->pending_nchanges,
                   overflow_events, TV_IO_DRAIN_BATCH, &zero);
    if (n < 0 && errno != EINTR) {
        io_kq_report_failure(io, "tv_io_submit");
        return -1;
    }
    io->pending_nchanges = 0;
    if (n > 0) tv_io_process_events(worker, overflow_events, n);
    return 0;
}

static int io_kq_reap(tv_io_backend* io, tv_runtime* rt, int fd, tv_io_fd_reg* reg,
                      int16_t filter, uint32_t epoch) {
    int dropped_read = 0, dropped_write = 0, live_read = 0, live_write = 0, armed = 0;
    for (uint32_t k = 0; k < reg->n; ) {
        tv_io_waiter* w = &reg->waiters[k];
        int is_read = w->filter == EVFILT_READ;
        if (io_waiter_live(rt, w)) {
            if (is_read) live_read = 1; else live_write = 1;
            if (w->filter == filter && w->fd_epoch == epoch) armed = 1;
            k++;
            continue;
        }
        if (is_read) dropped_read = 1; else dropped_write = 1;
        io_reg_take(reg, k);
        if (io->pending_io_count > 0) io->pending_io_count--;
    }
    if (dropped_read && !live_read) io_kq_forget(io, fd, EVFILT_READ);
    if (dropped_write && !live_write) io_kq_forget(io, fd, EVFILT_WRITE);
    return armed;
}

static int io_submit_backend(struct tv_worker* worker, struct tv_process* proc,
                             tv_io_request* req) {
    if (ps_kill_flags(tv_ps_load(&proc->packed_state)) & TV_KILL_FATAL)
        return -1;

    tv_io_backend* io = &worker->io;

    if (req->fd_kind == TV_FD_TIMER) {
        uint64_t ms = req->offset;

        if (io_kq_flush_full(worker) < 0) return -1;

        tv_runtime* rt_timer = worker->scheduler->runtime;
        tv_pid_entry* pe_timer = &rt_timer->pid_table.entries[proc->pid];
        uint64_t op_gen = atomic_fetch_add_explicit(&pe_timer->io_gen, 1,
                                                      memory_order_release) + 1;

        void* udata = tv_io_pack_udata(proc->pid, op_gen);

        struct kevent* changes = (struct kevent*)io->pending_changes;
        intptr_t data = ms > UINT64_MAX / 1000000u ? (intptr_t)(UINT64_MAX / 1000000u)
                                                   : (intptr_t)ms;
        EV_SET(&changes[io->pending_nchanges], (uintptr_t)proc->pid,
               EVFILT_TIMER, EV_ADD | EV_ONESHOT, 0, data, udata);
        io->pending_nchanges++;

        if (!tv_ps_park_on(&proc->packed_state, TV_PROC_WAITING_FD,
                           (uintptr_t)(uint32_t)op_gen, true)) {
            io->pending_nchanges--;
            return -1;
        }

        io->pending_io_count++;
        return 0;
    }

    if (req->fd_kind == TV_FD_SOCKET) {
        int fd = req->fd;
        if (fd < 0) return -1;

        int16_t filter;
        switch (req->op) {
            case TV_IO_OP_READ:
            case TV_IO_OP_ACCEPT:
            case TV_IO_OP_POLL_READ:
            case TV_IO_OP_RECV_SEND_LINKED:
                filter = EVFILT_READ;
                break;
            case TV_IO_OP_WRITE:
            case TV_IO_OP_WRITEV:
            case TV_IO_OP_CONNECT:
            case TV_IO_OP_POLL_WRITE:
                filter = EVFILT_WRITE;
                break;
            default:
                return -1;
        }

        if (io_kq_flush_full(worker) < 0) return -1;

        if ((uint32_t)fd >= io->fd_regs_cap) {
            if (io_grow_fd_regs(io, fd) < 0) {
                return -1;
            }
        }

        tv_runtime* rt_kq = worker->scheduler->runtime;
        tv_io_fd_reg* reg = &io->fd_regs[fd];
        io_armed_mark(fd, io->worker_id);
        uint32_t epoch = io_fd_epoch_now(fd);
        int armed = io_kq_reap(io, rt_kq, fd, reg, filter, epoch);
        if (io_reg_reserve(reg) < 0) return -1;

        tv_pid_entry* pe_kq = &rt_kq->pid_table.entries[proc->pid];
        uint64_t op_gen = atomic_fetch_add_explicit(&pe_kq->io_gen, 1,
                                                      memory_order_release) + 1;
        reg->waiters[reg->n++] = (tv_io_waiter){
            .io_gen = op_gen, .pid = proc->pid, .fd_epoch = epoch, .filter = filter,
            .retry = req->retry };

        if (!armed) {
            struct kevent* changes = (struct kevent*)io->pending_changes;
            EV_SET(&changes[io->pending_nchanges], (uintptr_t)fd, filter,
                   EV_ADD | EV_ONESHOT, 0, 0, NULL);
            io->pending_nchanges++;
        }

        if (!tv_ps_park_on(&proc->packed_state, TV_PROC_WAITING_FD,
                           (uintptr_t)(uint32_t)op_gen, true)) {
            reg->n--;
            if (!armed) io->pending_nchanges--;
            return -1;
        }

        io->pending_io_count++;
        return 0;
    }

    {
        tv_runtime* rt = worker->scheduler->runtime;
        if (!rt || !rt->io_pool) {
            return -1;
        }

        tv_runtime* rt_file = worker->scheduler->runtime;
        tv_pid_entry* pe_file = &rt_file->pid_table.entries[proc->pid];
        uint64_t new_gen64_file = atomic_fetch_add_explicit(&pe_file->io_gen, 1,
                                                              memory_order_release) + 1;
        uint32_t new_gen = (uint32_t)new_gen64_file;
        uint64_t token = ((uint64_t)new_gen << 32) | (uint64_t)proc->pid;

        tv_pid_ref_inc(&rt->pid_table, proc->pid);
        if (!tv_ps_park_on(&proc->packed_state, TV_PROC_WAITING_FD,
                           (uintptr_t)new_gen, true)) {
            tv_pid_ref_dec(rt, proc->pid);
            return -1;
        }

        io->pending_io_count++;
        int submit_rc = tv_io_pool_submit_file(rt->io_pool,
                                req->op, req->result_type, req->status_type,
                                req->fd, req->buf, req->len, req->offset,
                                token, worker,
                                rt, proc->pid, new_gen64_file);
        if (submit_rc < 0) {
            tv_pid_ref_dec(rt, proc->pid);
            tv_ps_or_kill_flags(&proc->packed_state, TV_KILL_FATAL);
            proc->error_code = TV_ERR_FFI_ERROR;
            atomic_fetch_add_explicit(&pe_file->io_gen, 1, memory_order_release);
            io->pending_io_count--;
            if (tv_ps_wake(&proc->packed_state, TV_PROC_WAITING_FD))
                tv_scheduler_submit(proc->core.scheduler, proc);
        }
        return 0;
    }
}

#else

static int io_submit_backend(struct tv_worker* worker, struct tv_process* proc,
                             tv_io_request* req) {
    (void)worker; (void)proc; (void)req;
    return -1;
}

#endif


/* Record the entry function before parking hands the process to another thread.
 * A resumed process can finish on a short dispatch even after many socket waits. */
int tv_io_submit(struct tv_worker* worker, struct tv_process* proc,
                 tv_io_request* req) {
    if (req->fd_kind == TV_FD_SOCKET) {
        proc->accepting = req->op == TV_IO_OP_ACCEPT;
        if (!proc->accepting)
            tv_scheduler_note_io(worker->scheduler, proc->spawn_func_idx, TV_SITE_SOCKET);
    } else if (req->fd_kind == TV_FD_TIMER) {
        tv_scheduler_note_io(worker->scheduler, proc->spawn_func_idx, TV_SITE_TIMER);
    }
    return io_submit_backend(worker, proc, req);
}

void tv_io_flush(struct tv_worker* worker) {
#if TV_IO_HAS_URING
    if (worker->io.pending_sqes > 0) {
        io_submit_queued(&worker->io);
    }
#else
    (void)worker;
#endif
}

#if TV_IO_HAS_KQUEUE || TV_IO_HAS_IOCP || TV_IO_HAS_EPOLL
/* File work the backend cannot express goes to the IO pool's threads, which push
 * a completion here for the owning worker to collect. kqueue cannot watch a
 * regular file at all; IOCP could, but only on a handle opened with
 * FILE_FLAG_OVERLAPPED, and the descriptors arriving here come from the CRT's
 * open. So both backends take the pool, and both drain it the same way.
 *
 * Returns the number of processes woken and adds to *consumed, which the caller
 * subtracts from its pending count. */
/* Wakes the process a pool file result belongs to, then frees the record. */
static int file_completion_deliver(struct tv_worker* worker, tv_io_file_completion* fc) {
    tv_runtime* rt = worker->scheduler->runtime;
    int woken = 0;
    {
        uint32_t cqe_gen = (uint32_t)(fc->io_token >> 32);
        uint32_t pid = (uint32_t)(fc->io_token & 0xFFFFFFFF);

        tv_process* proc = tv_pid_lookup_exact_live(&rt->pid_table, pid);
        int fc_taken = 0;
        if (proc) {
            bool io_cas_ok = tv_ps_wake_on(&proc->packed_state, TV_PROC_WAITING_FD,
                                           (uintptr_t)cqe_gen);
            if (io_cas_ok) {
                {
                    uint8_t base = proc->core.ffi_base;
                    if (fc->req.result_type == TV_IO_RES_I32) {
                        proc->core.base[base].i64 = (int64_t)(int32_t)fc->result;
                    } else if (fc->req.result_type == TV_IO_RES_I64) {
                        proc->core.base[base].i64 = (int64_t)fc->result;
                    }
                    if (fc->req.status_type != TV_IO_RES_NONE) {
                        int32_t err = (fc->result < 0) ? -fc->result : 0;
                        if (fc->req.status_type == TV_IO_RES_I32) {
                            proc->core.base[base + 1].i64 = (int64_t)(int32_t)err;
                        } else if (fc->req.status_type == TV_IO_RES_I64) {
                            proc->core.base[base + 1].i64 = (int64_t)err;
                        }
                    }
                }

                tv_scheduler_place_woken(worker, proc);
                woken++;
                fc_taken = 1;
            }
        }
        if (!fc_taken && fc->req.op == TV_IO_OP_OPEN && fc->result >= 0)
            tv_close((tv_fd_t)fc->result);

        TV_FREE(fc);
    }
    return woken;
}

#if TV_IO_HAS_KQUEUE
static void io_kq_forget(tv_io_backend* io, int fd, int16_t filter) {
    struct kevent* changes = (struct kevent*)io->pending_changes;
    int kept = 0, found = 0;
    for (int i = 0; i < io->pending_nchanges; i++) {
        if (changes[i].ident == (uintptr_t)fd && changes[i].filter == filter) {
            found = 1;
            continue;
        }
        changes[kept++] = changes[i];
    }
    io->pending_nchanges = kept;
    if (found) return;
    struct kevent del;
    EV_SET(&del, (uintptr_t)fd, filter, EV_DELETE, 0, 0, NULL);
    (void)kevent(io->kq_fd, &del, 1, NULL, 0, NULL);
}

static int io_kq_reg_has(const tv_io_fd_reg* reg, int16_t filter) {
    for (uint32_t k = 0; k < reg->n; k++)
        if (reg->waiters[k].filter == filter) return 1;
    return 0;
}
#endif

#if TV_IO_HAS_EPOLL || TV_IO_HAS_KQUEUE
/* Returns how many waiters it took out of the slot; *woken counts those it woke. */
static int io_deliver_closed(struct tv_worker* worker, int fd, uint32_t epoch, int* woken) {
    tv_io_backend* io = &worker->io;
    if ((uint32_t)fd >= io->fd_regs_cap) return 0;
    tv_io_fd_reg* reg = &io->fd_regs[fd];
    tv_runtime* rt = worker->scheduler->runtime;
    int taken = 0;
#if TV_IO_HAS_KQUEUE
    int took_read = 0, took_write = 0;
#endif
    for (uint32_t k = 0; k < reg->n; ) {
        tv_io_waiter w = reg->waiters[k];
        if ((int32_t)(epoch - w.fd_epoch) <= 0) { k++; continue; }
        io_reg_take(reg, k);
        taken++;
#if TV_IO_HAS_KQUEUE
        if (w.filter == EVFILT_READ) took_read = 1; else took_write = 1;
#endif
        tv_process* proc = io_claim_waiter(rt, &w, EBADF);
        if (proc) {
            tv_scheduler_place_woken(worker, proc);
            (*woken)++;
        }
    }
    if (!taken) return 0;
#if TV_IO_HAS_EPOLL
    if (reg->n == 0) {
        reg->armed_mask = 0;
        epoll_ctl(io->ep_fd, EPOLL_CTL_DEL, fd, NULL);
    }
#else
    if (took_read && !io_kq_reg_has(reg, EVFILT_READ)) io_kq_forget(io, fd, EVFILT_READ);
    if (took_write && !io_kq_reg_has(reg, EVFILT_WRITE)) io_kq_forget(io, fd, EVFILT_WRITE);
#endif
    if (reg->n == 0) io_armed_unmark(fd, io->worker_id);
    return taken;
}

static void io_send_close_notice(tv_scheduler* sch, struct tv_worker* target,
                                 int fd, uint32_t epoch) {
    tv_io_file_completion* fc = TV_MALLOC(sizeof *fc);
    memset(fc, 0, sizeof *fc);
    fc->io_token = epoch;
    fc->req.op = TV_IO_OP_CLOSE_NOTICE;
    fc->req.fd = fd;
    fc->owner = target;
    fc->rt = sch->runtime;
    tv_io_file_completion* old_head;
    do {
        old_head = atomic_load_explicit(&target->io.file_completions, memory_order_relaxed);
        atomic_store_explicit(&fc->next, old_head, memory_order_relaxed);
    } while (!atomic_compare_exchange_weak_explicit(&target->io.file_completions, &old_head, fc,
                                                    memory_order_release, memory_order_relaxed));
    tv_worker_wake(target);
}

static void io_close_notify(struct tv_worker* self, struct tv_worker* target,
                            int fd, uint32_t epoch) {
    if (target == self) {
        int woken = 0;
        uint32_t taken = (uint32_t)io_deliver_closed(self, fd, epoch, &woken);
        uint32_t pending = self->io.pending_io_count;
        self->io.pending_io_count = pending >= taken ? pending - taken : 0;
        return;
    }
    io_send_close_notice(self->scheduler, target, fd, epoch);
}

void tv_io_fd_closed(struct tv_worker* self, int fd) {
    if (!self || !self->scheduler || !g_io_armed || fd < 0 || (uint32_t)fd >= g_io_armed_cap)
        return;
    uint32_t epoch = atomic_fetch_add_explicit(&g_io_fd_epoch[fd], 1, memory_order_seq_cst) + 1;
    uint64_t marks = atomic_load_explicit(&g_io_armed[fd], memory_order_seq_cst);
    if (!marks) return;
    tv_scheduler* sch = self->scheduler;
    uint32_t last = sch->num_workers;
    for (uint32_t id = 0; id <= last; id++) {
        if (!(marks & io_armed_bit(id))) continue;
        struct tv_worker* target = id < sch->num_workers ? &sch->workers[id]
                                                         : sch->main_worker;
        if (target && target->id == id) io_close_notify(self, target, fd, epoch);
    }
}
#endif

static int tv_io_take_file_completions(struct tv_worker* worker, int* consumed) {
    tv_io_backend* io = &worker->io;
    int woken = 0;

    tv_io_file_completion* fc = NULL;
    if (atomic_load_explicit(&io->file_completions, memory_order_relaxed) != NULL) {
        fc = atomic_exchange_explicit(
            &io->file_completions, NULL, memory_order_acquire);
    }
    while (fc) {
        tv_io_file_completion* next = atomic_load_explicit(&fc->next,
                                                            memory_order_relaxed);
#if TV_IO_HAS_EPOLL || TV_IO_HAS_KQUEUE
        if (fc->req.op == TV_IO_OP_CLOSE_NOTICE) {
            *consumed += io_deliver_closed(worker, fc->req.fd, (uint32_t)fc->io_token, &woken);
            TV_FREE(fc);
            fc = next;
            continue;
        }
#endif
        woken += file_completion_deliver(worker, fc);
        (*consumed)++;
        fc = next;
    }

    return woken;
}
#endif


#if TV_IO_HAS_IOCP


/* The main worker's id is num_workers and it sits outside workers[]. */
static struct tv_worker* iocp_worker_by_id(struct tv_worker* w, uint32_t id) {
    if (id < w->scheduler->num_workers) return &w->scheduler->workers[id];
    if (id == w->scheduler->num_workers) return w->scheduler->main_worker;
    return NULL;
}

/* Credits the submitting worker, not the draining one. */
static void iocp_finish(struct tv_worker* worker, tv_overlapped* tov) {
    int foreign = tov->rt
               && tov->rt != (struct tv_runtime*)worker->scheduler->runtime;
    if (foreign) {
        tov->rt = NULL;
    } else {
        struct tv_worker* owner = iocp_worker_by_id(worker, tov->submit_worker);
        if (owner && owner->io.pending_io_count > 0) owner->io.pending_io_count--;
    }
    iocp_drop_overlapped(worker, tov);
}

static void iocp_store_result(tv_process* proc, tv_overlapped* tov, int32_t result) {
    uint8_t base = proc->core.ffi_base;
    if (tov->req.result_type == TV_IO_RES_I32) {
        proc->core.base[base].i64 = (int64_t)(int32_t)result;
    } else if (tov->req.result_type == TV_IO_RES_I64) {
        proc->core.base[base].i64 = (int64_t)result;
    } else if (tov->req.result_type == TV_IO_RES_PTR) {
        tv_array* arr_out = (tv_array*)tov->req.buf2;
        if (arr_out) arr_out->len = result > 0 ? (uint64_t)result : 0;
        proc->core.base[base].ptr = (uintptr_t)arr_out;
    }
    if (tov->req.status_type != TV_IO_RES_NONE) {
        int32_t err = (result < 0) ? -result : 0;
        if (tov->req.status_type == TV_IO_RES_I32) {
            proc->core.base[base + 1].i64 = (int64_t)(int32_t)err;
        } else if (tov->req.status_type == TV_IO_RES_I64) {
            proc->core.base[base + 1].i64 = (int64_t)err;
        }
    }
}

int tv_io_fire_timers(struct tv_worker* worker) {
    tv_io_backend* io = &worker->io;
    if (!io->timer_n) return 0;
    tv_runtime* rt = worker->scheduler->runtime;
    uint64_t now = tv_now_ns();
    int woken = 0;
    while (io->timer_n && io->timers[0].deadline_ns <= now) {
        uint64_t token = io->timers[0].token;
        timer_pop(io);
        if (io->pending_io_count > 0) io->pending_io_count--;
        tv_process* proc = tv_pid_lookup_exact_live(&rt->pid_table, (uint32_t)token);
        if (proc && tv_ps_wake_on(&proc->packed_state, TV_PROC_WAITING_FD,
                                  (uintptr_t)(uint32_t)(token >> 32))) {
            tv_scheduler_place_woken(worker, proc);
            woken++;
        }
    }
    return woken;
}

/* timeout_ms is what GetQueuedCompletionStatusEx waits: 0 polls, anything else
   sleeps. Pool file results arrive here too, under TV_IO_IOCP_KEY_FILE. */
static int iocp_drain(struct tv_worker* worker, DWORD timeout_ms) {
    tv_io_backend* io = &worker->io;
    int woken = 0;
    int consumed = 0;

    OVERLAPPED_ENTRY entries[TV_IO_DRAIN_BATCH];
    ULONG count = 0;

    if (io->timer_n && timeout_ms) {
        timeout_ms = tv_io_timer_wait_ms(tv_now_ns(), io->timers[0].deadline_ns, timeout_ms);
    }

    BOOL ok = GetQueuedCompletionStatusEx(io->iocp, entries,
                                          TV_IO_DRAIN_BATCH, &count,
                                          timeout_ms, FALSE);
    if (!ok) count = 0;

    tv_runtime* rt = worker->scheduler->runtime;

    for (ULONG i = 0; i < count; i++) {
        if (entries[i].lpCompletionKey == TV_IO_IOCP_KEY_FILE) {
            tv_io_file_completion* fc = (tv_io_file_completion*)entries[i].lpOverlapped;
            if (fc->rt != (struct tv_runtime*)rt) {
                if (fc->req.op == TV_IO_OP_OPEN && fc->result >= 0)
                    tv_close((tv_fd_t)fc->result);
                TV_FREE(fc);
                continue;
            }
            struct tv_worker* owner = fc->owner;
            woken += file_completion_deliver(worker, fc);
            if (owner->io.pending_io_count > 0) owner->io.pending_io_count--;
            continue;
        }
        if (entries[i].lpOverlapped == NULL) continue;

        tv_overlapped* tov = (tv_overlapped*)entries[i].lpOverlapped;
        /* Two tests, because they catch different things. The epoch says the
           submitting backend has been torn down and rebuilt -- a new runtime.
           The runtime pointer catches a record whose runtime is simply not the
           one draining. Neither subsumes the other, and both are cheap. */
        {
            struct tv_worker* owner = iocp_worker_by_id(worker, tov->submit_worker);
            if (!owner || tov->epoch != owner->io.epoch) {
                iocp_finish(worker, tov);
                continue;
            }
        }
        if (tov->rt && tov->rt != (struct tv_runtime*)rt) {
            iocp_finish(worker, tov);
            continue;
        }



        /* The process is found by pid, not read out of the completion. The one
           the completion was submitted for may be dead and freed by now, and
           reading its pid to run the generation test would be the very access
           the test exists to prevent. */
        tv_process* proc = tv_pid_lookup_exact_live(&rt->pid_table, tov->pid);
        if (!proc) {
            iocp_finish(worker, tov);
            continue;
        }
        {
            tv_pid_entry* pe = &rt->pid_table.entries[tov->pid];
            uint64_t cur_gen = atomic_load_explicit(&pe->io_gen,
                                                      memory_order_acquire);
            if ((uint32_t)cur_gen != tov->io_gen) {
                iocp_finish(worker, tov);
                continue;
            }
        }

        /* The result, for both the local and the foreign-worker path. A failed
           operation transfers zero bytes, so without asking why it would read
           as a clean end of file rather than as the error it is. */
        int32_t result = (int32_t)entries[i].dwNumberOfBytesTransferred;
        {
            DWORD transferred, ov_flags = 0;
            int is_file = tov->req.op == TV_IO_OP_FSYNC;
            BOOL done = is_file
                ? GetOverlappedResult((HANDLE)(intptr_t)tov->req.fd, &tov->ov, &transferred, FALSE)
                : WSAGetOverlappedResult((SOCKET)tov->req.fd, &tov->ov, &transferred, FALSE, &ov_flags);
            if (!done) {
                if (is_file) {
                    DWORD ov_err = GetLastError();
                    result = ov_err == ERROR_OPERATION_ABORTED ? -EBADF
                                                               : -(int32_t)tv_win_errno_(ov_err);
                } else {
                    int wsa = WSAGetLastError();
                    result = wsa == WSA_OPERATION_ABORTED
                        ? -EBADF : -(int32_t)tv_sock_errno();
                }
            } else if (tov->req.op == TV_IO_OP_ACCEPT) {
                setsockopt(tov->accept_socket, SOL_SOCKET,
                           SO_UPDATE_ACCEPT_CONTEXT,
                           (char*)&tov->req.fd, sizeof(tov->req.fd));
                /* Same socket contract as the inline accept. */
                {
                    u_long nb = 1;
                    int one = 1;
                    tv_io_attach((intptr_t)tov->accept_socket);
                    ioctlsocket(tov->accept_socket, FIONBIO, &nb);
                    setsockopt(tov->accept_socket, IPPROTO_TCP, TCP_NODELAY,
                               (const char*)&one, sizeof(one));
                }
                result = (int32_t)tov->accept_socket;
            } else if (tov->req.op == TV_IO_OP_RECV_SEND_LINKED && result > 0) {
                /* Second half of the fused pair: the completion is the link.
                   The send's result is discarded, as the POSIX arm does. */
                (void)tv_sock_send((tv_fd_t)tov->req.fd,
                                   tov->req.buf2, (int)tov->req.len2);
            }
        }

        /* Wake a parked process, or leave the result for one still submitting. */
        int delivered = 0;
        {
            tv_packed_state_t ps_exp = tv_ps_load(&proc->packed_state);
            uint8_t st = ps_state(ps_exp);
            if (st == TV_PROC_WAITING_FD || (st == TV_PROC_RUNNING && !ps_early(ps_exp))) {
                iocp_store_result(proc, tov, result);
                tv_ps_deliver d = tv_ps_deliver_or_mark_early(&proc->packed_state,
                                                              (uintptr_t)tov->io_gen);
                delivered = d == TV_PS_DELIVERED ? 1 : d == TV_PS_MARKED_EARLY ? 2 : 0;
            }
        }
        /* The accepted socket now belongs to the guest. */
        if (delivered && tov->req.op == TV_IO_OP_ACCEPT && result >= 0)
            tov->accept_socket = INVALID_SOCKET;

        /* The drainer runs it; one shared port means the owner rarely drains. */
        if (delivered == 1) {
            tv_scheduler_place_woken(worker, proc);
            woken++;
        }

        iocp_finish(worker, tov);
    }

    woken += tv_io_fire_timers(worker);
    woken += tv_io_take_file_completions(worker, &consumed);

    if (consumed > 0) {
        if (io->pending_io_count >= (uint32_t)consumed)
            io->pending_io_count -= (uint32_t)consumed;
        else
            io->pending_io_count = 0;
    }

    return woken;
}

int tv_io_drain(struct tv_worker* worker) {
    return iocp_drain(worker, 0);
}

int tv_io_drain_blocking(struct tv_worker* worker, int timeout_ms) {
    return iocp_drain(worker, timeout_ms < 0 ? INFINITE : (DWORD)timeout_ms);
}

#elif TV_IO_HAS_URING


#ifdef TV_IO_DRAIN_STATS
static const uint32_t ds_edges_us[16] = {5, 10, 20, 50, 100, 200, 500, 1000, 2000, 5000,
                                        10000, 20000, 50000, 100000, 500000, 0xFFFFFFFFu};

static inline void ds_hist(uint32_t* h, uint64_t ns) {
    uint64_t us = ns / 1000u;
    unsigned b = 0;
    while (b < 15 && us >= ds_edges_us[b]) b++;
    h[b]++;
}

static uint32_t ds_pct(const uint32_t* h, uint32_t total, unsigned pct) {
    if (!total) return 0;
    uint64_t need = ((uint64_t)total * pct + 99) / 100, seen = 0;
    for (unsigned b = 0; b < 16; b++) { seen += h[b]; if (seen >= need) return ds_edges_us[b]; }
    return ds_edges_us[15];
}

/* A GC collection on this worker's thread: duration and when the longest one
 * happened (ms since the last report), to line it up with long gaps. */
void tv_ds_note_gc(struct tv_worker* w, uint64_t t0, uint64_t t1) {
    w->ds_gc_n++;
    ds_hist(w->ds_gc, t1 - t0);
    uint32_t us = (uint32_t)((t1 - t0) / 1000u);
    if (us > w->ds_gc_max_us) {
        w->ds_gc_max_us = us;
        w->ds_gc_max_at_ms = w->ds_report_ns ? (uint32_t)((t0 - w->ds_report_ns) / 1000000u) : 0;
    }
}

void tv_ds_note_run(struct tv_worker* w, uint64_t t0, uint64_t t1, uint32_t pid, uint32_t fn) {
    w->ds_inline_runs++;
    ds_hist(w->ds_run, t1 - t0);
    uint32_t us = (uint32_t)((t1 - t0) / 1000u);
    if (us > w->ds_run_max_us) {
        w->ds_run_max_us = us; w->ds_run_max_pid = pid; w->ds_run_max_fn = fn;
        w->ds_run_max_at_ms = w->ds_report_ns ? (uint32_t)((t0 - w->ds_report_ns) / 1000000u) : 0;
    }
}

/* The worker a process's GC should account to, or NULL when stats are off. */
struct tv_worker* tv_ds_worker(struct tv_core* core) {
    struct tv_worker* w = core ? (struct tv_worker*)core->current_worker : NULL;
    return (w && w->ds_on) ? w : NULL;
}
void tv_ds_note_gc_cycle(struct tv_worker* w) { w->ds_gc_cycles++; }

static void ds_note(struct tv_worker* w, uint64_t t0, unsigned count, int inline_ran, int normal_woken) {
    uint64_t t1 = tv_now_ns();
    w->ds_drains++;
    if (count == 0) w->ds_empty++;
    w->ds_cqes += count;
    if (count >= TV_IO_DRAIN_BATCH) w->ds_cap++;
    if (count > w->ds_max_cqes) w->ds_max_cqes = count;
    w->ds_inline += (uint32_t)inline_ran;
    w->ds_normal += (uint32_t)normal_woken;
    ds_hist(w->ds_dur, t1 - t0);
    if (w->ds_last_t1) ds_hist(w->ds_gap, t0 - w->ds_last_t1);
    if (w->ds_last_t0) ds_hist(w->ds_int, t0 - w->ds_last_t0);
    ds_hist(w->ds_runs, (uint64_t)w->ds_runs_since * 1000u);   /* counts, same edges */
    if (w->ds_runs_since > w->ds_max_runs) w->ds_max_runs = w->ds_runs_since;
    w->ds_runs_since = 0;
    w->ds_last_t0 = t0; w->ds_last_t1 = t1;
    if (!w->ds_report_ns) w->ds_report_ns = t1;
    if (t1 - w->ds_report_ns >= ds_interval_ns) {
        uint32_t n = w->ds_drains, ng = n > 1 ? n - 1 : 0;
        fprintf(stderr, "ds w=%u armed=%u drains=%u empty=%u cqes=%u max=%u cap=%u inline=%u normal=%u "
                "loop_runs=%u inline_runs=%u runs_between=%u/%u/%u/%u dur_us=%u/%u/%u/%u gap_us=%u/%u/%u/%u int_us=%u/%u/%u/%u gc_cycles=%u gc_steps=%u gc_us=%u/%u/%u at_ms=%u run_us=%u/%u/%u/%u kern_us=%u/%u/%u/%u run_max=%uus pid=%u fn=%u at_ms=%u kern_max=%uus sqes=%u at_ms=%u\n",
                w->id, (unsigned)atomic_load_explicit(&w->io.pending_io_count, memory_order_relaxed), n, w->ds_empty, w->ds_cqes, w->ds_max_cqes, w->ds_cap, w->ds_inline, w->ds_normal,
                w->ds_loop_runs, w->ds_inline_runs,
                ds_pct(w->ds_runs, n, 50), ds_pct(w->ds_runs, n, 90), ds_pct(w->ds_runs, n, 99), w->ds_max_runs,
                ds_pct(w->ds_dur, n, 50), ds_pct(w->ds_dur, n, 90), ds_pct(w->ds_dur, n, 99), ds_pct(w->ds_dur, n, 100),
                ds_pct(w->ds_gap, ng, 50), ds_pct(w->ds_gap, ng, 90), ds_pct(w->ds_gap, ng, 99), ds_pct(w->ds_gap, ng, 100),
                ds_pct(w->ds_int, ng, 50), ds_pct(w->ds_int, ng, 90), ds_pct(w->ds_int, ng, 99), ds_pct(w->ds_int, ng, 100),
                w->ds_gc_cycles, w->ds_gc_n, ds_pct(w->ds_gc, w->ds_gc_n, 50), ds_pct(w->ds_gc, w->ds_gc_n, 99), w->ds_gc_max_us, w->ds_gc_max_at_ms,
                ds_pct(w->ds_run, w->ds_inline_runs, 50), ds_pct(w->ds_run, w->ds_inline_runs, 90), ds_pct(w->ds_run, w->ds_inline_runs, 99), ds_pct(w->ds_run, w->ds_inline_runs, 100),
                ds_pct(w->ds_kern, n, 50), ds_pct(w->ds_kern, n, 90), ds_pct(w->ds_kern, n, 99), ds_pct(w->ds_kern, n, 100),
                w->ds_run_max_us, w->ds_run_max_pid, w->ds_run_max_fn, w->ds_run_max_at_ms,
                w->ds_kern_max_us, w->ds_kern_max_sqes, w->ds_kern_max_at_ms);
        w->ds_run_max_us = w->ds_run_max_pid = w->ds_run_max_fn = w->ds_run_max_at_ms = 0;
        w->ds_kern_max_us = w->ds_kern_max_sqes = w->ds_kern_max_at_ms = 0;
        w->ds_drains = w->ds_empty = w->ds_cqes = w->ds_cap = w->ds_max_cqes = 0;
        w->ds_inline = w->ds_normal = w->ds_loop_runs = w->ds_inline_runs = w->ds_max_runs = 0;
        memset(w->ds_dur, 0, sizeof w->ds_dur); memset(w->ds_gap, 0, sizeof w->ds_gap);
        memset(w->ds_int, 0, sizeof w->ds_int); memset(w->ds_runs, 0, sizeof w->ds_runs);
        memset(w->ds_gc, 0, sizeof w->ds_gc); w->ds_gc_n = w->ds_gc_max_us = w->ds_gc_max_at_ms = w->ds_gc_cycles = 0;
        memset(w->ds_run, 0, sizeof w->ds_run); memset(w->ds_kern, 0, sizeof w->ds_kern);
        w->ds_report_ns = t1;
    }
}
#endif

int tv_io_drain(struct tv_worker* worker) {
    tv_io_backend* io = &worker->io;
    int normal_woken = 0;
    int dropped = 0;
    int rearm_wake = 0;
    int inline_left = worker->inline_budget;
    int inline_ran = 0;
    worker->drain_seq++;
    if (worker->drain_seq == 0) worker->drain_seq = 1;
#ifdef TV_IO_DRAIN_STATS
    worker->ds_on = ds_interval_ns > 0;
    uint64_t ds_t0 = worker->ds_on ? tv_now_ns() : 0;
    uint32_t ds_sqes = io->pending_sqes;
#endif

    if (io->buf_ring_ok) io_bufring_consume_returns(io);

    /* One call submits what is queued and collects completions; under
     * DEFER_TASKRUN a bare get_events is itself a syscall, so merging saves one. */
    if (io->pending_sqes > 0) {
        int rc = io_uring_submit_and_get_events(&io->ring);
        io_submit_account(io, rc);
        if (rc < 0) io_events_check(rc);
    } else if (io->defer_taskrun) {
        io_events_check(io_uring_get_events(&io->ring));
    }
#ifdef TV_IO_DRAIN_STATS
    if (worker->ds_on) {
        uint64_t t1 = tv_now_ns();
        ds_hist(worker->ds_kern, t1 - ds_t0);
        uint32_t us = (uint32_t)((t1 - ds_t0) / 1000u);
        if (us > worker->ds_kern_max_us) {
            worker->ds_kern_max_us = us; worker->ds_kern_max_sqes = ds_sqes;
            worker->ds_kern_max_at_ms = worker->ds_report_ns ? (uint32_t)((ds_t0 - worker->ds_report_ns) / 1000000u) : 0;
        }
    }
#endif

    struct io_uring_cqe* cqes[TV_IO_DRAIN_BATCH];
    unsigned count = io_uring_peek_batch_cqe(&io->ring, cqes, TV_IO_DRAIN_BATCH);
    unsigned real = count;
    /* Expired sleeps join the batch as completions with -ETIME, exactly what
     * a ring timeout would have posted; what does not fit waits a drain. */
    struct io_uring_cqe synth[TV_IO_DRAIN_BATCH];
    if (io->timer_n) {
        uint64_t now = tv_now_ns();
        unsigned k = 0;
        while (io->timer_n && io->timers[0].deadline_ns <= now && count < TV_IO_DRAIN_BATCH) {
            synth[k].user_data = io->timers[0].token;
            synth[k].res = -ETIME;
            synth[k].flags = 0;
            cqes[count++] = &synth[k++];
            timer_pop(io);
        }
    }
    if (count == 0) {
#ifdef TV_IO_DRAIN_STATS
        if (worker->ds_on) ds_note(worker, ds_t0, 0, 0, 0);
#endif
        return 0;
    }

    tv_runtime* rt = worker->scheduler->runtime;

    /* Warm the lines a completion's process will need, a few completions
     * ahead. Stage one fetches the slab lines that sit at fixed offsets from
     * the process (state, core, registers); stage two, half as far ahead,
     * reads the now-cached core for the receive buffer's address. Worth ~2%
     * of user cycles at a fixed rate.
     * TV_DRAIN_PREFETCH=<distance>, 0 = off. */
    static _Atomic int cached_pf_dist = -1;
    int pf_dist = atomic_load_explicit(&cached_pf_dist, memory_order_relaxed);
    if (pf_dist < 0) {
        pf_dist = tv_env_int("TV_DRAIN_PREFETCH", 4);
        if (pf_dist < 0) pf_dist = 0;
        atomic_store_explicit(&cached_pf_dist, pf_dist, memory_order_relaxed);
    }

    for (unsigned i = 0; i < count; i++) {
        struct io_uring_cqe* cqe = cqes[i];
        uint64_t token = cqe->user_data;

        if (pf_dist > 0) {
            if (i + (unsigned)pf_dist < count && cqes[i + pf_dist]->user_data > 1) {
                tv_process* pf = tv_pid_lookup_exact_live(&rt->pid_table,
                                     (uint32_t)(cqes[i + pf_dist]->user_data & 0xFFFFFFFF));
                if (pf) {
                    char* slab = (char*)TV_PROC_SLAB_BASE(pf);
                    char* regs = slab + TV_REGFILE_RESIDUE + TV_PROC_SLAB_COLOUR(slab);
                    __builtin_prefetch(pf, 1);
                    __builtin_prefetch((char*)pf + 64, 0);
                    __builtin_prefetch(&pf->core, 1);
                    __builtin_prefetch((char*)&pf->core + 64, 0);
                    __builtin_prefetch((char*)&pf->core + 128, 1);
                    __builtin_prefetch((char*)&pf->core + 192, 1);
                    __builtin_prefetch(regs, 1);
                    __builtin_prefetch(regs + 64, 1);
                    __builtin_prefetch(regs + 128, 1);
                    __builtin_prefetch(regs + 192, 1);
                }
            }
            unsigned h = (unsigned)pf_dist / 2;
            if (h > 0 && i + h < count && cqes[i + h]->user_data > 1) {
                tv_process* pf = tv_pid_lookup_exact_live(&rt->pid_table,
                                     (uint32_t)(cqes[i + h]->user_data & 0xFFFFFFFF));
                if (pf && pf->core.io_req.buf) {
                    __builtin_prefetch(pf->core.io_req.buf, 1);
                    __builtin_prefetch((char*)pf->core.io_req.buf + 64, 1);
                }
                if (pf && pf->core.gc) {
                    __builtin_prefetch(pf->core.gc, 1);
                    __builtin_prefetch((char*)pf->core.gc + 64, 1);
                }
            }
            /* One ahead: the arenas the collector allocates from, and the
             * object behind every frame register that points into the cage
             * according to the frame's stack map (the registers arrived with
             * the first stage). For this completion: the bitmap word and cell
             * at the bump cursor, and the data of every array those registers
             * hold (its header is now cached). */
            if (i + 1 < count && cqes[i + 1]->user_data > 1) {
                tv_process* pf = tv_pid_lookup_exact_live(&rt->pid_table,
                                     (uint32_t)(cqes[i + 1]->user_data & 0xFFFFFFFF));
                if (pf) {
                    if (pf->core.gc) tvgc_prefetch_arena(pf->core.gc);
                    tv_reg* R = pf->core.base;
                    const uint8_t* map = pf_frame_map(pf);
                    unsigned nr = (unsigned)pf->core.current_max_reg + 1;
                    if (nr > 48) nr = 48;
                    if (R && map) for (unsigned r = 0; r < nr; r++) {
                        if (!((map[r >> 3] >> (r & 7)) & 1)) continue;
                        void* v = (void*)(uintptr_t)R[r].ptr;
                        if (tvgc_in_cage(v)) __builtin_prefetch(v, 0);
                    }
                }
            }
            if (token > 1) {
                tv_process* pf = tv_pid_lookup_exact_live(&rt->pid_table, (uint32_t)(token & 0xFFFFFFFF));
                if (pf) {
                    if (pf->core.gc) tvgc_prefetch_cell(pf->core.gc);
                    tv_reg* R = pf->core.base;
                    const uint8_t* map = pf_frame_map(pf);
                    unsigned nr = (unsigned)pf->core.current_max_reg + 1;
                    if (nr > 48) nr = 48;
                    if (R && map) for (unsigned r = 0; r < nr; r++) {
                        if (!((map[r >> 3] >> (r & 7)) & 1)) continue;
                        void* v = (void*)(uintptr_t)R[r].ptr;
                        if (!tvgc_in_cage(v)) continue;
                        uint8_t t = tvgc_hdr_load(v) & TVGC_TYPE_MASK;
                        if (t == TV_OBJ_ARRAY || t == TV_OBJ_ARRAY_PTR) {
                            uint8_t* d = ((tv_array*)v)->data;
                            if (d) { __builtin_prefetch(d, 1); __builtin_prefetch(d + 64, 1); }
                        }
                    }
                }
            }
        }

        if (token == 0) {
            uint64_t val;
            read(io->wake_eventfd, &val, sizeof(val));
            if (!(cqe->flags & IORING_CQE_F_MORE))
                rearm_wake = 1;
            continue;
        }

        if (token == 1) {
            continue;
        }

        uint32_t cqe_gen = (uint32_t)(token >> 32) & 0x7FFFFFFFu;
        uint32_t pid = (uint32_t)(token & 0xFFFFFFFF);

        tv_process* proc = tv_pid_lookup_exact_live(&rt->pid_table, pid);
        if (!proc) goto buf_reclaim;

        if (!tv_ps_wake_on(&proc->packed_state, TV_PROC_WAITING_FD, (uintptr_t)cqe_gen))
            goto buf_reclaim;

        int32_t result = cqe->res;

        if (proc->core.io_req.op == TV_IO_OP_SLEEP && result == -ETIME)
            result = 0;
        if (proc->core.io_req.op == TV_IO_OP_RECV_SEND_LINKED && result > 0)
            result = io_send_after_recv(io, &proc->core.io_req, result);


        if ((cqe->flags & IORING_CQE_F_BUFFER) && io->buf_ring_ok)
            tv_io_bufring_complete(io, worker->id, &proc->core.io_req, result,
                                   (uint16_t)(cqe->flags >> IORING_CQE_BUFFER_SHIFT));

        if (result >= 0 && proc->core.io_req.op == TV_IO_OP_ACCEPT) {
            int opt = 1;
            setsockopt(result, IPPROTO_TCP, TCP_NODELAY,
                       &opt, sizeof(opt));
#ifdef TCP_QUICKACK
            setsockopt(result, IPPROTO_TCP, TCP_QUICKACK,
                       &opt, sizeof(opt));
#endif
        }

        {
            uint8_t base = proc->core.ffi_base;
            if (proc->core.io_req.result_type == TV_IO_RES_I32) {
                proc->core.base[base].i64 = (int64_t)(int32_t)result;
            } else if (proc->core.io_req.result_type == TV_IO_RES_I64) {
                proc->core.base[base].i64 = (int64_t)result;
            } else if (proc->core.io_req.result_type == TV_IO_RES_PTR) {
                tv_array* arr_out = (tv_array*)proc->core.io_req.buf2;
                if (arr_out) {
                    if (result > 0) {
                        arr_out->len = (uint64_t)result;
                    } else {
                        arr_out->len = 0;
                        arr_out->ext_flags = 0;
                        if (result == -ENOBUFS) {
                            static _Atomic int said;
                            if (atomic_fetch_add_explicit(&said, 1, memory_order_relaxed) == 0)
                                fprintf(stderr, "tv_io: the provided buffer ring is exhausted; "
                                        "a receive returned ENOBUFS and the program sees an empty array\n");
                        }
                    }
                }
                proc->core.base[base].ptr = (uintptr_t)arr_out;
            }

            if (proc->core.io_req.status_type != TV_IO_RES_NONE) {
                int32_t err = (result < 0) ? -result : 0;
                if (proc->core.io_req.status_type == TV_IO_RES_I32) {
                    proc->core.base[base + 1].i64 = (int64_t)(int32_t)err;
                } else if (proc->core.io_req.status_type == TV_IO_RES_I64) {
                    proc->core.base[base + 1].i64 = (int64_t)err;
                }
            }
        }

        /* The completion is taken: the reference from the submit goes back.
         * A synthetic sleep completion (i >= real) never took one. */
        if (i < real) tv_pid_ref_dec_w(rt, pid, worker);

        if (inline_left > 0 && proc->inline_seq != worker->drain_seq) {
            /* Run it here, before the next completion is even looked at;
             * a connection gets one turn per batch. */
            proc->inline_seq = worker->drain_seq;
            inline_left--;
            inline_ran++;
            tv_scheduler_run_inline(worker, proc);
            normal_woken++;
            continue;
        }
        if (worker->io_hot_proc) {
            tv_scheduler_push_local(worker, worker->io_hot_proc);
        }
        worker->io_hot_proc = proc;
        normal_woken++;
        continue;

    buf_reclaim:
        /* A dropped completion was still submitted once: it counts toward the
         * decrement below, and a descriptor it carries has no owner left. */
        dropped++;
        if (i < real) tv_pid_ref_dec_w(rt, pid, worker);
        if ((token & TV_IO_TOKEN_FD_BIT) && cqe->res >= 0)
            close(cqe->res);
        if ((cqe->flags & IORING_CQE_F_BUFFER) && io->buf_ring_ok) {
            uint16_t bid = cqe->flags >> IORING_CQE_BUFFER_SHIFT;
            io_uring_buf_ring_add(io->buf_ring,
                io->buf_ring_base + (size_t)bid * TV_IO_BUF_RING_ENTRY_SZ,
                TV_IO_BUF_RING_ENTRY_SZ, bid,
                io_uring_buf_ring_mask(TV_IO_BUF_RING_ENTRIES), 0);
            io_uring_buf_ring_advance(io->buf_ring, 1);
        }
    }

    io_uring_cq_advance(&io->ring, real);

    /* What the inline runs queued — their responses — goes to the kernel now,
     * not at the loop's next IO check up to 61 runs later. Bun sends before it
     * reads the next socket; this is the same rule. TV_INLINE_FLUSH=0 turns it
     * off for measurement. */
    if (inline_ran > 0 && io->pending_sqes > 0) {
        static _Atomic int cached_flush = -1;
        int flush = atomic_load_explicit(&cached_flush, memory_order_relaxed);
        if (flush < 0) {
            flush = tv_env_first("TV_INLINE_FLUSH") != '0';
            atomic_store_explicit(&cached_flush, flush, memory_order_relaxed);
        }
        if (flush) {
            io_submit_queued(io);
        }
    }

    if (rearm_wake) {
        if (io_arm_wake_poll(io) < 0) {
            fprintf(stderr, "tv_io_drain: no SQE to re-arm the wake poll\n");
        } else {
            io_submit_queued(io);
        }
    }

    uint32_t dec = (uint32_t)(normal_woken + dropped);
    if (io->pending_io_count >= dec)
        io->pending_io_count -= dec;
    else
        io->pending_io_count = 0;
#ifdef TV_IO_DRAIN_STATS
    if (worker->ds_on) ds_note(worker, ds_t0, count, inline_ran, normal_woken - inline_ran);
#endif

    return normal_woken;
}

int tv_io_drain_blocking(struct tv_worker* worker, int timeout_ms) {
    (void)timeout_ms;
    return tv_io_drain(worker);
}

#elif TV_IO_HAS_EPOLL

static int tv_io_process_events(struct tv_worker* worker,
                                struct epoll_event* events, int nevents) {
    tv_io_backend* io = &worker->io;
    int woken = 0;
    int consumed = 0;

    tv_runtime* rt = worker->scheduler->runtime;

    for (int i = 0; i < nevents; i++) {
        uint64_t data = events[i].data.u64;

        if (data == TV_EPOLL_TAG_WAKE) {
            uint64_t sink;
            while (read(io->wake_eventfd, &sink, sizeof(sink)) == (ssize_t)sizeof(sink)) { }
            continue;
        }

        int fd = tv_epoll_data_fd(data);
        int is_timer = tv_epoll_data_is_timer(data);

        if ((uint32_t)fd < io->fd_regs_cap) {
            tv_io_fd_reg* reg = &io->fd_regs[fd];
            reg->armed_mask = 0;
            while (reg->n > 0) {
                tv_io_waiter w = reg->waiters[--reg->n];
                consumed++;
                tv_process* proc = io_claim_waiter(rt, &w, 0);
                if (proc) {
                    tv_scheduler_push_local(worker, proc);
                    woken++;
                }
            }
        }

        if (is_timer) {
            epoll_ctl(io->ep_fd, EPOLL_CTL_DEL, fd, NULL);
            tv_io_fd_armed_reset(fd);
            close(fd);
        }
    }

    woken += tv_io_take_file_completions(worker, &consumed);

    if (consumed > 0) {
        if (io->pending_io_count >= (uint32_t)consumed)
            io->pending_io_count -= (uint32_t)consumed;
        else
            io->pending_io_count = 0;
    }

    return woken;
}

static int tv_io_epoll_wait(struct tv_worker* worker, int timeout_ms,
                            const char* who) {
    struct epoll_event events[TV_IO_DRAIN_BATCH];
    tv_io_backend* io = &worker->io;

    int nevents = epoll_wait(io->ep_fd, events, TV_IO_DRAIN_BATCH, timeout_ms);
    if (nevents < 0) {
        if (errno != EINTR)
            fprintf(stderr, "%s: epoll_wait failed: %s\n", who, strerror(errno));
        nevents = 0;
    }

    return tv_io_process_events(worker, events, nevents);
}

int tv_io_drain(struct tv_worker* worker) {
    return tv_io_epoll_wait(worker, 0, "tv_io_drain");
}

int tv_io_drain_blocking(struct tv_worker* worker, int timeout_ms) {
    return tv_io_epoll_wait(worker, timeout_ms, "tv_io_drain_blocking");
}

#elif TV_IO_HAS_KQUEUE

static void io_kq_wake_filter(struct tv_worker* worker, int fd, int16_t filter, int err,
                              int* woken, int* consumed) {
    tv_io_backend* io = &worker->io;
    if (fd < 0 || (uint32_t)fd >= io->fd_regs_cap) return;
    tv_runtime* rt = worker->scheduler->runtime;
    tv_io_fd_reg* reg = &io->fd_regs[fd];
    for (uint32_t k = 0; k < reg->n; ) {
        if (reg->waiters[k].filter != filter) { k++; continue; }
        tv_io_waiter w = reg->waiters[k];
        io_reg_take(reg, k);
        (*consumed)++;
        tv_process* proc = io_claim_waiter(rt, &w, err);
        if (proc) {
            tv_scheduler_push_local(worker, proc);
            (*woken)++;
        }
    }
}

static int tv_io_process_events(struct tv_worker* worker,
                                struct kevent* events, int nevents) {
    tv_io_backend* io = &worker->io;
    int woken = 0;
    int consumed = 0;

    tv_runtime* rt = worker->scheduler->runtime;

    for (int i = 0; i < nevents; i++) {
        if (events[i].filter == EVFILT_USER) {
            continue;
        }

        if (events[i].flags & EV_ERROR) {
            int err = (int)events[i].data;
            int is_timer = events[i].filter == EVFILT_TIMER;
            uint32_t err_pid = tv_io_udata_pid(events[i].udata);
            uint32_t err_gen = tv_io_udata_gen(events[i].udata);

            if (!io->ev_error_reported) {
                io->ev_error_reported = 1;
                fprintf(stderr, "typev: kevent refused a %s registration: %s\n",
                        is_timer ? "timer" : "socket", strerror(err));
            }

            if (!is_timer) {
                io_kq_wake_filter(worker, (int)events[i].ident, events[i].filter,
                                  err, &woken, &consumed);
                continue;
            }

            tv_process* err_proc = tv_pid_lookup_exact_live(&rt->pid_table, err_pid);
            if (err_proc && tv_ps_wake_on(&err_proc->packed_state, TV_PROC_WAITING_FD,
                                          (uintptr_t)err_gen)) {
                tv_ps_or_kill_flags(&err_proc->packed_state, TV_KILL_FATAL);
                if (err_proc->error_code == TV_ERR_NONE)
                    err_proc->error_code = TV_ERR_FFI_ERROR;
                tv_scheduler_push_local(worker, err_proc);
                woken++;
            }
            consumed++;
            continue;
        }

        if (events[i].filter == EVFILT_TIMER) {
            uint32_t pid = tv_io_udata_pid(events[i].udata);
            uint32_t cqe_gen32 = tv_io_udata_gen(events[i].udata);

            tv_process* proc = tv_pid_lookup_exact_live(&rt->pid_table, pid);
            if (!proc) { consumed++; continue; }

            bool io_cas_ok = tv_ps_wake_on(&proc->packed_state, TV_PROC_WAITING_FD,
                                           (uintptr_t)cqe_gen32);
            if (io_cas_ok) {
                tv_scheduler_push_local(worker, proc);
                woken++;
            }
            consumed++;
            continue;
        }

        io_kq_wake_filter(worker, (int)events[i].ident, events[i].filter, 0,
                          &woken, &consumed);
    }

    woken += tv_io_take_file_completions(worker, &consumed);

    if (consumed > 0) {
        if (io->pending_io_count >= (uint32_t)consumed)
            io->pending_io_count -= (uint32_t)consumed;
        else
            io->pending_io_count = 0;
    }

    return woken;
}

static int io_kq_wait(struct tv_worker* worker, const struct timespec* timeout,
                      const char* who) {
    struct kevent events[TV_IO_DRAIN_BATCH];
    tv_io_backend* io = &worker->io;
    int woken = 0;

    if (atomic_load_explicit(&io->file_completions, memory_order_relaxed) != NULL) {
        int consumed = 0;
        woken = tv_io_take_file_completions(worker, &consumed);
        io->pending_io_count = io->pending_io_count >= (uint32_t)consumed
            ? io->pending_io_count - (uint32_t)consumed : 0;
    }

    int nevents = kevent(io->kq_fd, (struct kevent*)io->pending_changes,
                         io->pending_nchanges, events, TV_IO_DRAIN_BATCH, timeout);
    if (nevents >= 0 || errno == EINTR) {
        io->pending_nchanges = 0;
    } else {
        io_kq_report_failure(io, who);
    }
    if (nevents < 0) nevents = 0;

    return woken + tv_io_process_events(worker, events, nevents);
}

int tv_io_drain(struct tv_worker* worker) {
    struct timespec zero_timeout = {0, 0};
    return io_kq_wait(worker, &zero_timeout, "tv_io_drain");
}

int tv_io_drain_blocking(struct tv_worker* worker, int timeout_ms) {
    struct timespec timeout = {
        timeout_ms / 1000,
        (timeout_ms % 1000) * 1000000L
    };
    return io_kq_wait(worker, &timeout, "tv_io_drain_blocking");
}

#else

int tv_io_drain(struct tv_worker* worker) {
    (void)worker;
    return 0;
}

int tv_io_drain_blocking(struct tv_worker* worker, int timeout_ms) {
    (void)worker; (void)timeout_ms;
    return 0;
}

#endif



#if TV_IO_HAS_IOCP

void tv_worker_wake(struct tv_worker* w) {
    PostQueuedCompletionStatus(w->io.iocp, 0, 0, NULL);
    atomic_store_explicit(&w->park_word, TV_PARK_AWAKE, memory_order_release);
    tv_futex_wake_one(&w->park_word);
}

#elif TV_IO_HAS_URING

void tv_worker_wake(struct tv_worker* w) {
    uint64_t val = 1;
    write(w->io.wake_eventfd, &val, sizeof(val));
    atomic_store_explicit(&w->park_word, TV_PARK_AWAKE, memory_order_release);
    tv_futex_wake_one(&w->park_word);
}

#elif TV_IO_HAS_EPOLL

void tv_worker_wake(struct tv_worker* w) {
    if (w->io.pending_io_count > 0) {
        uint64_t val = 1;
        ssize_t wr = write(w->io.wake_eventfd, &val, sizeof(val));
        (void)wr;
    }
    atomic_store_explicit(&w->park_word, TV_PARK_AWAKE, memory_order_release);
    tv_futex_wake_one(&w->park_word);
}

#elif TV_IO_HAS_KQUEUE

void tv_worker_wake(struct tv_worker* w) {
    if (w->io.pending_io_count > 0) {
        struct kevent kev;
        EV_SET(&kev, (uintptr_t)w->io.user_event_ident, EVFILT_USER,
               0, NOTE_TRIGGER, 0, NULL);
        kevent(w->io.kq_fd, &kev, 1, NULL, 0, NULL);
    }
    atomic_store_explicit(&w->park_word, TV_PARK_AWAKE, memory_order_release);
    tv_futex_wake_one(&w->park_word);
}

#else

void tv_worker_wake(struct tv_worker* w) {
    atomic_store_explicit(&w->park_word, TV_PARK_AWAKE, memory_order_release);
    tv_futex_wake_one(&w->park_word);
}

#endif

#if !TV_IO_HAS_IOCP
int tv_io_attach(intptr_t fd) {
#if TV_IO_HAS_EPOLL || TV_IO_HAS_KQUEUE
    tv_io_fd_armed_reset((int)fd);
#else
    (void)fd;
#endif
    return 0;
}
#endif
