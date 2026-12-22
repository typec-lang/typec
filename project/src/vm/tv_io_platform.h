
#ifndef TV_IO_PLATFORM_H
#define TV_IO_PLATFORM_H

#include <stdint.h>
#include <stdatomic.h>

struct tv_process;
struct tv_worker;
struct tv_gc;


/* Linux has two arms. io_uring is the default; -DTV_IO_USE_EPOLL picks the
 * readiness arm, where sockets wait on epoll and file work goes to the IO
 * pool — the same split macOS runs. */
#if defined(__linux__) && defined(TV_IO_USE_EPOLL)
    #define TV_IO_HAS_URING  0
    #define TV_IO_HAS_KQUEUE 0
    #define TV_IO_HAS_EPOLL  1
    #define TV_IO_HAS_IOCP   0
    #define TV_IO_COMPLETION_BASED 0
#elif defined(__linux__)
    #define TV_IO_HAS_URING  1
    #define TV_IO_HAS_KQUEUE 0
    #define TV_IO_HAS_EPOLL  0
    #define TV_IO_HAS_IOCP   0
    #define TV_IO_COMPLETION_BASED 1
#elif defined(__APPLE__) || defined(__FreeBSD__) || defined(__OpenBSD__)
    #define TV_IO_HAS_URING  0
    #define TV_IO_HAS_KQUEUE 1
    #define TV_IO_HAS_EPOLL  0
    #define TV_IO_HAS_IOCP   0
    #define TV_IO_COMPLETION_BASED 0
#elif defined(_WIN32)
    #define TV_IO_HAS_URING  0
    #define TV_IO_HAS_KQUEUE 0
    #define TV_IO_HAS_EPOLL  0
    #define TV_IO_HAS_IOCP   1
    #define TV_IO_COMPLETION_BASED 1
#else
    #define TV_IO_HAS_URING  0
    #define TV_IO_HAS_KQUEUE 0
    #define TV_IO_HAS_EPOLL  0
    #define TV_IO_HAS_IOCP   0
    #define TV_IO_COMPLETION_BASED 0
#endif


#ifndef TV_IO_DRAIN_BATCH
#define TV_IO_DRAIN_BATCH         256
#endif
#define TV_IO_PENDING_BATCH        64

#define TV_IO_FD_REGS_INIT       4096

#define TV_IO_URING_SQ_DEPTH     4096
#define TV_IO_URING_CQ_DEPTH     8192

#define TV_IO_BUF_RING_GROUP        0
#define TV_IO_BUF_RING_ENTRIES   4096
#define TV_IO_BUF_RING_ENTRY_SZ  4096

#define TV_IO_IOCP_SLAB_SIZE     4096

#if TV_IO_HAS_URING
#define TV_IO_PARK_TIMEOUT_MS       5
#else
#define TV_IO_PARK_TIMEOUT_MS       1
#endif

typedef enum tv_io_op {
    TV_IO_OP_READ       = 0,
    TV_IO_OP_WRITE      = 1,
    TV_IO_OP_WRITEV     = 9,
    TV_IO_OP_ACCEPT     = 2,
    TV_IO_OP_CONNECT    = 3,
    TV_IO_OP_FSYNC      = 5,
    TV_IO_OP_OPEN       = 6,
    TV_IO_OP_POLL_READ  = 7,
    TV_IO_OP_POLL_WRITE = 8,
    TV_IO_OP_RECV_SEND_LINKED = 10,
    TV_IO_OP_RECV_BUFRING    = 11,
    TV_IO_OP_CLOSE_NOTICE = 13,
    TV_IO_OP_SLEEP           = 12,
    TV_IO_OP_READ_NEXT       = 14,
    TV_IO_OP_WRITE_NEXT      = 15,
} tv_io_op;


#define TV_IO_RES_I32   0
#define TV_IO_RES_I64   1
#define TV_IO_RES_PTR   2
#define TV_IO_RES_NONE  0xFF


#define TV_FD_SOCKET  0
#define TV_FD_FILE    1
#define TV_FD_TIMER   2


#define TV_FILE_RDONLY    0x0000
#define TV_FILE_WRONLY    0x0001
#define TV_FILE_RDWR      0x0002
#define TV_FILE_CREATE    0x0010
#define TV_FILE_TRUNCATE  0x0020
#define TV_FILE_APPEND    0x0040
#define TV_FILE_EXCL      0x0080


#if TV_IO_HAS_URING
#include <liburing.h>
#include <sys/eventfd.h>
#include <sys/uio.h>
#endif

#if TV_IO_HAS_IOCP
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#include <winsock2.h>
#include <mswsock.h>
#include <ws2tcpip.h>
#endif

#if TV_IO_HAS_EPOLL
#include <sys/epoll.h>
#include <sys/eventfd.h>
#include <sys/timerfd.h>
#endif

#if TV_IO_HAS_KQUEUE || TV_IO_HAS_URING || TV_IO_HAS_EPOLL
#include <sys/socket.h>
#include <netinet/in.h>
#endif

typedef struct tv_io_request {
    uint8_t         op;
    uint8_t         result_type;
    uint8_t         status_type;
    uint8_t         fd_kind;
    int             fd;
    void*           buf;
    uint32_t        len;
    uint8_t         retry;
    uint8_t         short_read;      /* wait_first_fd: 1 its last receive took less than it asked for, 2 and a send followed */
    uint8_t         wait_first_left; /* receives after a short one that still park without trying */
    void*           buf2;
    uint32_t        len2;
    int32_t         wait_first_fd;   /* descriptor + 1 the two bytes above describe, 0 = none */
    uint64_t        offset;
/* Every backend that issues a connect needs somewhere to put the address, and
 * the completion port is one of them — its TV_IO_OP_CONNECT hands &req->addr to
 * ConnectEx. The guard asked "is this kqueue or io_uring" where it meant "does
 * this backend do sockets", so the field was missing on the one arm that had
 * never been compiled. */
#if TV_IO_HAS_URING
    union {
        struct sockaddr_in6 addr;
        struct iovec iov[2];
    };
#elif TV_IO_HAS_KQUEUE || TV_IO_HAS_IOCP || TV_IO_HAS_EPOLL
    struct sockaddr_in6 addr;
#endif
} tv_io_request;


#if TV_IO_HAS_IOCP
typedef struct tv_overlapped {
    OVERLAPPED          ov;
    uint32_t            io_gen;
    uint32_t            pid;        /* looked up on completion; the process may be gone */
    uint32_t            submit_worker;  /* whose pending count this completion belongs to */
    unsigned long long  epoch;      /* the backend incarnation that submitted it */
    struct tv_runtime*  rt;         /* needed on release, to drop the pid ref taken at submit */
    tv_io_request       req;
    SOCKET              accept_socket;
    char                accept_buf[2 * (sizeof(struct sockaddr_in) + 16)];
    struct tv_overlapped* next_free;
} tv_overlapped;
#endif


#if TV_IO_HAS_KQUEUE
static inline void* tv_io_pack_udata(uint32_t pid, uint64_t gen) {
    return (void*)(((uint64_t)pid << 32) | (uint32_t)gen);
}
static inline uint32_t tv_io_udata_pid(void* udata) {
    return (uint32_t)((uint64_t)udata >> 32);
}
static inline uint32_t tv_io_udata_gen(void* udata) {
    return (uint32_t)(uint64_t)udata;
}
#endif


#if TV_IO_HAS_KQUEUE || TV_IO_HAS_EPOLL
typedef struct tv_io_waiter {
    uint64_t            io_gen;
    uint32_t            pid;
    uint32_t            fd_epoch;
#if TV_IO_HAS_EPOLL
    uint32_t            mask;
#else
    int16_t             filter;
#endif
    uint8_t             retry;
} tv_io_waiter;

typedef struct tv_io_fd_reg {
    tv_io_waiter*       waiters;
    uint32_t            n;
    uint32_t            cap;
#if TV_IO_HAS_EPOLL
    uint32_t            armed_mask;
#endif
} tv_io_fd_reg;
#endif

#if TV_IO_HAS_EPOLL
/* epoll_event carries one u64 and no fd, so the fd travels in it: bit 63 marks
 * a timerfd (closed once it fires), the rest holds the fd. The registration is
 * edge-triggered and permanent, so the event cannot carry a per-wait
 * generation — fd_regs[fd] holds the pid and the generation. */
#define TV_EPOLL_TAG_WAKE   0xFFFFFFFFFFFFFFFFULL
#define TV_EPOLL_TAG_TIMER  (1ULL << 63)

static inline uint64_t tv_epoll_pack(int fd, int is_timer) {
    return (is_timer ? TV_EPOLL_TAG_TIMER : 0ULL) | (uint64_t)(uint32_t)fd;
}
static inline int tv_epoll_data_fd(uint64_t d) {
    return (int)(d & 0x7FFFFFFFULL);
}
static inline int tv_epoll_data_is_timer(uint64_t d) {
    return (d & TV_EPOLL_TAG_TIMER) != 0;
}

#endif
#if TV_IO_HAS_EPOLL || TV_IO_HAS_KQUEUE
/* Which workers registered a wait on a descriptor, one bit each (bit 63 for every
 * worker from 63 up): on epoll a worker's own bit is the hint for MOD over ADD,
 * where the kernel's answer wins; on both, the workers a close notice goes to. */
void tv_io_fd_armed_reset(int fd);
void tv_io_fd_stream(int fd);
int  tv_io_fd_is_stream(int fd);
#define TV_IO_WAIT_FIRST_RUNS 16
#endif
/* The socket plugin says a descriptor is about to close: a process parked on
   it, on any worker, wakes with -EBADF and the number is free at once. Empty
   on io_uring, where the kernel completes the wait itself. */
void tv_io_fd_closed(struct tv_worker* self, int fd);


#if TV_IO_HAS_KQUEUE || TV_IO_HAS_IOCP || TV_IO_HAS_EPOLL
typedef struct tv_io_file_completion {
    uint64_t        io_token;
    int32_t         result;
    tv_io_request   req;
    _Atomic(struct tv_io_file_completion*) next;
    struct tv_worker*  owner;   /* the submitter, whose pending count it holds */
    struct tv_runtime* rt;      /* a packet from a dead runtime is dropped */
} tv_io_file_completion;
#endif

#if TV_IO_HAS_IOCP
/* Completion key of a pool file result posted to the port; sockets use 0. */
#define TV_IO_IOCP_KEY_FILE 1
#endif


typedef struct tv_io_timer { uint64_t deadline_ns; uint64_t token; } tv_io_timer;

static inline uint64_t tv_io_sleep_deadline_ns(uint64_t now, uint64_t delay_ms) {
    if (delay_ms > (UINT64_MAX - now) / 1000000u) return UINT64_MAX;
    return now + delay_ms * 1000000u;
}

static inline long tv_io_timer_wait_ns(uint64_t now, uint64_t deadline, long limit_ns) {
    if (deadline <= now) return 0;
    uint64_t left = deadline - now;
    return left < (uint64_t)limit_ns ? (long)left : limit_ns;
}

static inline uint32_t tv_io_timer_wait_ms(uint64_t now, uint64_t deadline, uint32_t limit_ms) {
    if (deadline <= now) return 0;
    uint64_t left = (deadline - now - 1u) / 1000000u + 1u;
    if (limit_ms == UINT32_MAX) limit_ms--;
    return left < limit_ms ? (uint32_t)left : limit_ms;
}

typedef struct tv_io_backend {
#if TV_IO_HAS_IOCP
    HANDLE          iocp;
    uint32_t        worker_id;      /* which process-wide slab this backend uses */
    unsigned long long epoch;      /* bumped per init; identifies this incarnation */
    LPFN_ACCEPTEX        fn_accept_ex;
    LPFN_CONNECTEX       fn_connect_ex;
    _Atomic(tv_io_file_completion*) file_completions;
    _Atomic uint32_t pending_io_count;
    tv_io_timer*     timers;
    uint32_t         timer_n;
    uint32_t         timer_cap;
#elif TV_IO_HAS_URING
    struct io_uring ring;
    int             wake_eventfd;
    uint32_t        pending_sqes;
    struct tv_process* sq_owner[TV_IO_URING_SQ_DEPTH];
    uint32_t        sq_owner_head;
    uint32_t        sq_owner_count;
    _Atomic(struct tv_process*) deferred_free;
    struct tv_worker* owner_worker;
    _Atomic uint32_t pending_io_count;
    uint8_t         defer_taskrun;
    struct io_uring_buf_ring* buf_ring;
    uint8_t*        buf_ring_base;
    uint8_t         buf_ring_ok;
    /* Buffers coming back from other threads. A producer reserves a slot with
     * fetch_add on the head and publishes the id with a release store; only the
     * owning worker consumes from the tail. Each buffer is in flight at most
     * once, so the ring's own size bounds the queue. */
    _Atomic uint32_t bufring_return_head;
    uint32_t         bufring_return_tail;
    _Atomic uint16_t bufring_return_ids[TV_IO_BUF_RING_ENTRIES];
    /* Sleeps. A min-heap of deadlines with the request's token, instead of
     * one ring timeout per sleep: the drain hands expired entries to its own
     * completion loop, and the park bounds its wait by the nearest one. */
    tv_io_timer*     timers;
    uint32_t         timer_n;
    uint32_t         timer_cap;
#elif TV_IO_HAS_EPOLL
    int             ep_fd;
    int             wake_eventfd;
    uint32_t        worker_id;
    struct tv_worker* owner_worker;
    tv_io_fd_reg*   fd_regs;
    uint32_t        fd_regs_cap;
    _Atomic(tv_io_file_completion*) file_completions;
    _Atomic uint32_t pending_io_count;
#elif TV_IO_HAS_KQUEUE
    int             kq_fd;
    int             user_event_ident;
    uint32_t        worker_id;
    tv_io_fd_reg*   fd_regs;
    uint32_t        fd_regs_cap;
    _Atomic(tv_io_file_completion*) file_completions;
    _Atomic uint32_t pending_io_count;
    int             pending_nchanges;
    void*           pending_changes;
    uint8_t         ev_error_reported;
    uint8_t         kevent_failed_reported;
#else
    _Atomic uint32_t pending_io_count;
#endif
} tv_io_backend;


int  tv_io_backend_init(tv_io_backend* io, uint32_t worker_id);

void tv_io_backend_destroy(tv_io_backend* io);
/* One more queue entry was prepared; proc is the process whose slab it points
   into, or NULL for an entry that points nowhere (wake poll, a remainder send). */
void tv_io_note_queued(tv_io_backend* io, struct tv_process* proc);
/* Called by the owning thread just before it exits, when the backend will be
   destroyed from another thread. */
void tv_io_backend_leave_thread(tv_io_backend* io);
/* Process-wide count of teardown register calls that failed. */
size_t tv_io_teardown_failures(void);

void tv_io_set_bufring_gc_callback(struct tv_gc* gc);
#if TV_IO_HAS_URING
/* A completion that carries a provided buffer: hands it to the request's array
   (returns 1) or puts it back on the ring (returns 0). */
int  tv_io_bufring_complete(tv_io_backend* io, uint32_t worker_id, tv_io_request* req,
                            int32_t result, uint16_t buf_id);
#endif

struct tv_array;
void tv_io_release_bufring_array(struct tv_worker* worker, struct tv_array* arr);

int  tv_io_submit(struct tv_worker* worker, struct tv_process* proc,
                  tv_io_request* req);

void tv_io_flush(struct tv_worker* worker);

int  tv_io_drain(struct tv_worker* worker);

int  tv_io_drain_blocking(struct tv_worker* worker, int timeout_ms);


void tv_worker_wake(struct tv_worker* worker);
/* Inline dispatch: the drain runs the processes it wakes itself. */
int  tv_inline_dispatch_budget(void);
void tv_scheduler_run_inline(struct tv_worker* worker, struct tv_process* proc);

/* Binds a new socket to the completion port; every other backend returns 0. */
int  tv_io_attach(intptr_t fd);

/* The nearest sleep deadline on this worker's ring, 0 when there is none. */
uint64_t tv_io_next_deadline_ns(struct tv_worker* worker);

#if TV_IO_HAS_IOCP
int tv_io_fire_timers(struct tv_worker* worker);
#endif

#endif
