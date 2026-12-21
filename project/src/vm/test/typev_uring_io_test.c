#include "../typev.h"
#include "../tv_io_platform.h"
#include "../tv_scheduler.h"
#include "../tv_process.h"
#include "../tv_ps_transitions.h"
#include "../tv_runtime.h"
#include "../tvbc.h"
#include "../tvloader.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <assert.h>
#include <stdatomic.h>
#include "tv_compat.h"
#include "tv_sock.h"
#include "tv_thread.h"

#if !TV_IO_HAS_URING
int main(void) {
    printf("Skipping io_uring IO tests (backend not built)\n");
    return 0;
}
#else

#include <sys/socket.h>
#include <netinet/in.h>
#include <arpa/inet.h>
#include "tvapi.h"
#include <unistd.h>
#include <fcntl.h>

static void build_function(tv_loaded_function* fn,
                           const uint32_t* code, uint32_t code_count,
                           uint8_t max_reg) {
    fn->name_index = 0xFFFF;
    fn->const_pool_slots = 0;
    fn->code_size = code_count;
    fn->num_params = 0;
    fn->num_returns = 1;
    fn->flags = 0;
    fn->max_reg = max_reg;
    fn->memory = calloc(code_count, sizeof(uint32_t));
    assert(fn->memory);
    memcpy(fn->memory, code, code_count * sizeof(uint32_t));
    fn->base = fn->memory;
}

typedef struct test_ctx {
    tv_loaded_program* prog;
    tv_runtime         rt;
    tv_scheduler       sched;
    tv_worker          worker;
} test_ctx;

static void ctx_init(test_ctx* ctx) {
    ctx->prog = calloc(1, sizeof(tv_loaded_program));
    assert(ctx->prog);
    ctx->prog->version = TVBC_VERSION;
    ctx->prog->num_functions = 1;
    ctx->prog->functions = calloc(1, sizeof(tv_loaded_function));
    assert(ctx->prog->functions);
    uint32_t code[] = { make_ad(MOV_RI, 0, 0), make_ad(FS_RET, 0, 1) };
    build_function(&ctx->prog->functions[0], code, 2, 1);
    ctx->prog->entry_func_index = 0;

    tv_runtime_init(&ctx->rt, ctx->prog, 256);
    memset(&ctx->sched, 0, sizeof(ctx->sched));
    ctx->sched.runtime = (struct tv_runtime*)&ctx->rt;
    tv_mutex_init(&ctx->sched.global_mutex);
    ctx->rt.scheduler = ctx->sched;
    tv_mutex_init(&ctx->rt.scheduler.global_mutex);   /* the copy gets its own lock, never a copied one */

    memset(&ctx->worker, 0, sizeof(ctx->worker));
    ctx->worker.id = 0;
    ctx->worker.scheduler = &ctx->sched;
    tv_deque_init(&ctx->worker.local_deque, 64);
    int rc = tv_io_backend_init(&ctx->worker.io, 0);
    assert(rc == 0);
}

static void ctx_destroy(test_ctx* ctx) {
    tv_io_backend_destroy(&ctx->worker.io);
    while (ctx->worker.process_cache) {
        tv_process* p = ctx->worker.process_cache;
        ctx->worker.process_cache = p->sched_next;
        tv_process_finalize_struct(NULL, NULL, p, NULL);
    }
    tv_deque_destroy(&ctx->worker.local_deque);
    tv_mutex_destroy(&ctx->sched.global_mutex);
    tv_mutex_destroy(&ctx->rt.scheduler.global_mutex);
    tv_runtime_shutdown(&ctx->rt);
    tv_program_free_literals(ctx->prog);
    free(ctx->prog->functions[0].memory);
    free(ctx->prog->functions);
    free(ctx->prog);
}

static tv_process* ctx_create_proc(test_ctx* ctx) {
    tv_process* proc = tv_process_create(&ctx->rt, NULL, 0);
    proc->core.scheduler = (struct tv_scheduler*)&ctx->sched;
    proc->core.current_worker = (struct tv_worker*)&ctx->worker;
    proc->current_worker_id = 0;
    tv_ps_dispatch(&proc->packed_state);
    return proc;
}

static void fill_writev(tv_io_request* req, int fd,
                        const char* a, const char* b) {
    memset(req, 0, sizeof(*req));
    req->op          = TV_IO_OP_WRITEV;
    req->fd          = fd;
    req->fd_kind     = TV_FD_SOCKET;
    req->buf         = (void*)a;
    req->len         = (uint32_t)strlen(a);
    req->buf2        = (void*)b;
    req->len2        = (uint32_t)strlen(b);
    req->result_type = TV_IO_RES_I32;
    req->status_type = TV_IO_RES_NONE;
}

__attribute__((noinline)) static unsigned clobber_stack(unsigned seed) {
    volatile unsigned char junk[16384];
    memset((void*)junk, 0xA5 ^ (seed & 0xFF), sizeof junk);
    return junk[seed % sizeof junk];
}

static int drain_until(test_ctx* ctx, int want) {
    int woken = 0;
    for (int i = 0; i < 500 && woken < want; i++) {
        woken += tv_io_drain(&ctx->worker);
        if (woken < want) tv_sleep_us(1000);
    }
    return woken;
}

static int test_writev_survives_the_submit_frame(void) {
    printf("\n=== io_uring IO Test 1: writev queued, stack reused, then flushed ===\n");
    int failed = 0;

    test_ctx ctx;
    ctx_init(&ctx);
    if (!(fcntl(ctx.worker.io.wake_eventfd, F_GETFD) & FD_CLOEXEC)) {
        printf("  FAILED: the wake eventfd is not close-on-exec\n"); failed = 1;
    }

    int sv[2];
    int rc = socketpair(AF_UNIX, SOCK_STREAM, 0, sv);
    assert(rc == 0);
    tv_sock_set_nonblocking((tv_fd_t)sv[1], 1);

    tv_process* proc = ctx_create_proc(&ctx);
    char* a = strdup("hello ");
    char* b = strdup("world");
    fill_writev(&proc->core.io_req, sv[0], a, b);

    rc = tv_io_submit(&ctx.worker, proc, &proc->core.io_req);
    if (rc != 0) { printf("  FAILED: submit returned %d\n", rc); failed = 1; }
    if (!failed && ps_state(tv_ps_load(&proc->packed_state)) != TV_PROC_WAITING_FD) {
        printf("  FAILED: process not parked in WAITING_FD\n"); failed = 1;
    }
    if (!failed && ctx.worker.io.pending_sqes != 1) {
        printf("  FAILED: pending_sqes %u, want 1 (the SQE must still be queued)\n",
               ctx.worker.io.pending_sqes); failed = 1;
    }
    if (!failed && (proc->core.io_req.iov[0].iov_base != a || proc->core.io_req.iov[0].iov_len != 6
                    || proc->core.io_req.iov[1].iov_base != b || proc->core.io_req.iov[1].iov_len != 5)) {
        printf("  FAILED: the request's iovec slots were not filled by the submit\n");
        failed = 1;
    }

    unsigned sink = clobber_stack(7);
    (void)sink;

    tv_io_flush(&ctx.worker);
    if (!failed && ctx.worker.io.pending_sqes != 0) {
        printf("  FAILED: flush left pending_sqes at %u\n", ctx.worker.io.pending_sqes);
        failed = 1;
    }

    int woken = drain_until(&ctx, 1);
    if (!failed && woken != 1) { printf("  FAILED: drained %d, want 1\n", woken); failed = 1; }
    if (!failed && ps_state(tv_ps_load(&proc->packed_state)) != TV_PROC_READY) {
        printf("  FAILED: process not READY after the drain\n"); failed = 1;
    }
    if (!failed && proc->core.base[0].i64 != 11) {
        printf("  FAILED: writev result %lld, want 11\n", (long long)proc->core.base[0].i64);
        failed = 1;
    }

    char got[32] = {0};
    long n = tv_sock_recv(sv[1], got, (int)sizeof(got));
    if (!failed && (n != 11 || memcmp(got, "hello world", 11) != 0)) {
        printf("  FAILED: peer received %ld bytes \"%.*s\", want \"hello world\"\n",
               n, (int)(n > 0 ? n : 0), got);
        failed = 1;
    }
    if (!failed) printf("  Peer received \"hello world\" from a flush after the frame died\n");

    close(sv[0]);
    close(sv[1]);
    free(a);
    free(b);
    tv_process_destroy(&ctx.rt, NULL, proc);
    ctx_destroy(&ctx);

    if (!failed) printf("  PASSED\n");
    return failed;
}

static int test_two_writevs_one_flush(void) {
    printf("\n=== io_uring IO Test 2: two processes, two writevs, one flush ===\n");
    int failed = 0;

    test_ctx ctx;
    ctx_init(&ctx);

    int s1[2], s2[2];
    int rc1 = socketpair(AF_UNIX, SOCK_STREAM, 0, s1);
    int rc2 = socketpair(AF_UNIX, SOCK_STREAM, 0, s2);
    if (rc1 != 0 || rc2 != 0) {
        printf("  FAILED: socketpair\n");
        ctx_destroy(&ctx);
        return 1;
    }
    tv_sock_set_nonblocking((tv_fd_t)s1[1], 1);
    tv_sock_set_nonblocking((tv_fd_t)s2[1], 1);

    tv_process* p1 = ctx_create_proc(&ctx);
    tv_process* p2 = ctx_create_proc(&ctx);
    fill_writev(&p1->core.io_req, s1[0], "ab", "cd");
    (void)clobber_stack(1);
    fill_writev(&p2->core.io_req, s2[0], "ef", "gh");

    if (tv_io_submit(&ctx.worker, p1, &p1->core.io_req) != 0
        || tv_io_submit(&ctx.worker, p2, &p2->core.io_req) != 0) {
        printf("  FAILED: a submit was refused\n"); failed = 1;
    }
    (void)clobber_stack(2);
    if (!failed && ctx.worker.io.pending_sqes != 2) {
        printf("  FAILED: pending_sqes %u, want 2\n", ctx.worker.io.pending_sqes); failed = 1;
    }

    tv_io_flush(&ctx.worker);
    int woken = drain_until(&ctx, 2);
    if (!failed && woken != 2) { printf("  FAILED: drained %d, want 2\n", woken); failed = 1; }
    if (!failed && (p1->core.base[0].i64 != 4 || p2->core.base[0].i64 != 4)) {
        printf("  FAILED: writev results %lld and %lld, want 4 and 4\n",
               (long long)p1->core.base[0].i64, (long long)p2->core.base[0].i64);
        failed = 1;
    }

    char g1[8] = {0}, g2[8] = {0};
    long n1 = tv_sock_recv(s1[1], g1, (int)sizeof(g1));
    long n2 = tv_sock_recv(s2[1], g2, (int)sizeof(g2));
    if (!failed && (n1 != 4 || memcmp(g1, "abcd", 4) != 0)) {
        printf("  FAILED: first peer got %ld bytes \"%.*s\"\n", n1, (int)(n1 > 0 ? n1 : 0), g1);
        failed = 1;
    }
    if (!failed && (n2 != 4 || memcmp(g2, "efgh", 4) != 0)) {
        printf("  FAILED: second peer got %ld bytes \"%.*s\"\n", n2, (int)(n2 > 0 ? n2 : 0), g2);
        failed = 1;
    }
    if (!failed) printf("  Both peers received their two buffers from one flush\n");

    close(s1[0]); close(s1[1]); close(s2[0]); close(s2[1]);
    tv_process_destroy(&ctx.rt, NULL, p1);
    tv_process_destroy(&ctx.rt, NULL, p2);
    ctx_destroy(&ctx);

    if (!failed) printf("  PASSED\n");
    return failed;
}

static int test_connect_over_the_ring(void) {
    printf("\n=== io_uring IO Test 3: connect to a loopback listener through the ring ===\n");
    int failed = 0;

    test_ctx ctx;
    ctx_init(&ctx);

    int listener = socket(AF_INET, SOCK_STREAM, 0);
    assert(listener >= 0);
    struct sockaddr_in la;
    memset(&la, 0, sizeof la);
    la.sin_family = AF_INET;
    la.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    la.sin_port = 0;
    int rc = bind(listener, (struct sockaddr*)&la, sizeof la);
    assert(rc == 0);
    socklen_t ll = sizeof la;
    rc = getsockname(listener, (struct sockaddr*)&la, &ll);
    assert(rc == 0);
    rc = listen(listener, 4);
    assert(rc == 0);

    int client = socket(AF_INET, SOCK_STREAM, 0);
    assert(client >= 0);
    tv_sock_set_nonblocking((tv_fd_t)client, 1);

    tv_process* proc = ctx_create_proc(&ctx);
    tvffi_io_submit_connect(&proc->core, client, INADDR_LOOPBACK, ntohs(la.sin_port), TV_FD_SOCKET);
    if (proc->core.io_req.addr.sin6_family != AF_INET) {
        printf("  FAILED: the connect request is not AF_INET\n"); failed = 1;
    }
    rc = tv_io_submit(&ctx.worker, proc, &proc->core.io_req);
    if (rc != 0) { printf("  FAILED: submit returned %d\n", rc); failed = 1; }
    tv_io_flush(&ctx.worker);

    int woken = drain_until(&ctx, 1);
    if (!failed && woken != 1) { printf("  FAILED: drained %d, want 1\n", woken); failed = 1; }
    if (!failed && proc->core.base[0].i64 != 0) {
        printf("  FAILED: connect result %lld, want 0\n", (long long)proc->core.base[0].i64);
        failed = 1;
    }

    struct sockaddr_in pa;
    socklen_t pl = sizeof pa;
    int accepted = accept(listener, (struct sockaddr*)&pa, &pl);
    if (!failed && accepted < 0) { printf("  FAILED: the listener saw no connection\n"); failed = 1; }
    if (!failed) printf("  The ring connected the client; the listener accepted it\n");

    if (accepted >= 0) close(accepted);
    close(client);
    close(listener);
    tv_process_destroy(&ctx.rt, NULL, proc);
    ctx_destroy(&ctx);

    if (!failed) printf("  PASSED\n");
    return failed;
}

typedef struct ring_thread_arg { tv_io_backend io; int leave; } ring_thread_arg;

static void* ring_thread_main(void* p) {
    ring_thread_arg* a = (ring_thread_arg*)p;
    int rc = tv_io_backend_init(&a->io, 7);
    assert(rc == 0);
    if (a->leave) tv_io_backend_leave_thread(&a->io);
    return NULL;
}

static int test_ring_torn_down_from_another_thread(void) {
    printf("\n=== io_uring IO Test 4: a ring left by its thread is torn down from another ===\n");
    int failed = 0;

    ring_thread_arg a;
    memset(&a, 0, sizeof a);
    a.leave = 1;
    tv_thread_t t;
    int rc = tv_thread_create(&t, ring_thread_main, &a, 0);
    assert(rc == 0);
    tv_thread_join(t, NULL);
    size_t before = tv_io_teardown_failures();
    tv_io_backend_destroy(&a.io);
    if (tv_io_teardown_failures() != before) {
        printf("  FAILED: teardown after leave_thread reported a failed register call\n");
        failed = 1;
    }

    ring_thread_arg b;
    memset(&b, 0, sizeof b);
    b.leave = 0;
    rc = tv_thread_create(&t, ring_thread_main, &b, 0);
    assert(rc == 0);
    tv_thread_join(t, NULL);
    before = tv_io_teardown_failures();
    tv_io_backend_destroy(&b.io);
    if (tv_io_teardown_failures() == before) {
        printf("  FAILED: a ring still registered on a dead thread tore down without a failure, "
               "so this test cannot see the defect\n");
        failed = 1;
    } else {
        printf("  Control: the ring that did not leave its thread failed its register call, as expected\n");
    }

    if (!failed) printf("  PASSED\n");
    return failed;
}

typedef struct killer_arg { tv_process* proc; _Atomic int go; unsigned spins; } killer_arg;

static void* killer_main(void* p) {
    killer_arg* k = (killer_arg*)p;
    while (!atomic_load_explicit(&k->go, memory_order_acquire)) tv_thread_yield();
    for (volatile unsigned i = 0; i < k->spins; i++) { }
    tv_ps_or_kill_flags(&k->proc->packed_state, TV_KILL_FATAL);
    return NULL;
}

static int test_refused_park_keeps_the_count(void) {
    printf("\n=== io_uring IO Test 5: a kill racing the submit leaves the count consistent ===\n");
    int failed = 0;

    test_ctx ctx;
    ctx_init(&ctx);

    int sv[2];
    int rc = socketpair(AF_UNIX, SOCK_STREAM, 0, sv);
    assert(rc == 0);
    tv_sock_set_nonblocking((tv_fd_t)sv[1], 1);

    const int rounds = 200;
    int refused_after_queue = 0, refused_early = 0, parked = 0;
    char* a = strdup("x");
    char* b = strdup("y");
    for (int r = 0; r < rounds && !failed; r++) {
        tv_process* proc = ctx_create_proc(&ctx);
        fill_writev(&proc->core.io_req, sv[0], a, b);

        killer_arg k;
        k.proc = proc;
        atomic_store_explicit(&k.go, 0, memory_order_relaxed);
        k.spins = (unsigned)(r % 64) * 8u;
        tv_thread_t t;
        rc = tv_thread_create(&t, killer_main, &k, 0);
        assert(rc == 0);
        atomic_store_explicit(&k.go, 1, memory_order_release);

        uint32_t sqes_before = ctx.worker.io.pending_sqes;
        rc = tv_io_submit(&ctx.worker, proc, &proc->core.io_req);
        tv_thread_join(t, NULL);
        tv_ps_or_kill_flags(&proc->packed_state, TV_KILL_FATAL);

        uint32_t queued = ctx.worker.io.pending_sqes - sqes_before;
        if (rc == 0) parked++;
        else if (queued) refused_after_queue++;
        else refused_early++;

        if (queued != ctx.worker.io.pending_io_count) {
            printf("  FAILED: round %d: %u entries queued but pending_io_count is %u\n",
                   r, queued, ctx.worker.io.pending_io_count); failed = 1;
        }

        tv_io_flush(&ctx.worker);
        for (int i = 0; i < 500 && ctx.worker.io.pending_io_count != 0; i++) {
            tv_io_drain(&ctx.worker);
            if (ctx.worker.io.pending_io_count != 0) tv_sleep_us(200);
        }
        if (!failed && ctx.worker.io.pending_io_count != 0) {
            printf("  FAILED: round %d: pending_io_count %u after the drain, want 0\n",
                   r, ctx.worker.io.pending_io_count); failed = 1;
        }
        char got[8];
        if (queued) {
            long n = tv_sock_recv(sv[1], got, (int)sizeof(got));
            if (!failed && n != 2) {
                printf("  FAILED: round %d: a queued entry did not run (%ld bytes)\n", r, n);
                failed = 1;
            }
        }
        if (rc == 0 && ps_state(tv_ps_load(&proc->packed_state)) == TV_PROC_WAITING_FD)
            tv_ps_recover_if_killed(&proc->packed_state, TV_PROC_WAITING_FD, true, NULL);
        tv_process_destroy(&ctx.rt, NULL, proc);
    }
    printf("  rounds: %d parked, %d refused before an entry was taken, %d refused after\n",
           parked, refused_early, refused_after_queue);
    if (refused_after_queue == 0)
        printf("  (the kill never landed between the entry and the park in this build; "
               "the chaos build is where that window opens)\n");

    close(sv[0]);
    close(sv[1]);
    free(a);
    free(b);
    ctx_destroy(&ctx);

    if (!failed) printf("  PASSED\n");
    return failed;
}

static int test_short_submit_keeps_the_tail(void) {
    printf("\n=== io_uring IO Test 6: a short submit leaves the tail for the next flush ===\n");
    int failed = 0;

    test_ctx ctx;
    ctx_init(&ctx);

    int sv[2];
    int rc = socketpair(AF_UNIX, SOCK_STREAM, 0, sv);
    assert(rc == 0);
    tv_sock_set_nonblocking((tv_fd_t)sv[1], 1);

    struct io_uring_sqe* bad = io_uring_get_sqe(&ctx.worker.io.ring);
    assert(bad);
    io_uring_prep_nop(bad);
    bad->opcode = 255;
    io_uring_sqe_set_data64(bad, 1);
    tv_io_note_queued(&ctx.worker.io, NULL);

    tv_process* proc = ctx_create_proc(&ctx);
    char* a = strdup("tail ");
    char* b = strdup("sent");
    fill_writev(&proc->core.io_req, sv[0], a, b);
    rc = tv_io_submit(&ctx.worker, proc, &proc->core.io_req);
    if (rc != 0) { printf("  FAILED: submit returned %d\n", rc); failed = 1; }
    if (!failed && ctx.worker.io.pending_sqes != 2) {
        printf("  FAILED: pending_sqes %u before the flush, want 2\n", ctx.worker.io.pending_sqes);
        failed = 1;
    }

    tv_io_flush(&ctx.worker);
    if (!failed && ctx.worker.io.pending_sqes != 1) {
        printf("  FAILED: pending_sqes %u after the short flush, want 1 (the kernel stops at the bad entry)\n",
               ctx.worker.io.pending_sqes);
        failed = 1;
    }

    int woken = drain_until(&ctx, 1);
    if (!failed && woken != 1) { printf("  FAILED: drained %d, want 1\n", woken); failed = 1; }
    if (!failed && proc->core.base[0].i64 != 9) {
        printf("  FAILED: writev result %lld, want 9\n", (long long)proc->core.base[0].i64);
        failed = 1;
    }
    char got[32] = {0};
    long n = tv_sock_recv(sv[1], got, (int)sizeof(got));
    if (!failed && (n != 9 || memcmp(got, "tail sent", 9) != 0)) {
        printf("  FAILED: peer received %ld bytes, want \"tail sent\"\n", n);
        failed = 1;
    }
    if (!failed) printf("  The entry behind the bad one was sent by the next drain\n");

    close(sv[0]);
    close(sv[1]);
    free(a);
    free(b);
    tv_process_destroy(&ctx.rt, NULL, proc);
    ctx_destroy(&ctx);

    if (!failed) printf("  PASSED\n");
    return failed;
}

static int test_bufring_completion_returns_or_hands_over(void) {
    printf("\n=== io_uring IO Test 7: a buffer-ring completion returns the buffer unless an array takes it ===\n");
    int failed = 0;

    test_ctx ctx;
    ctx_init(&ctx);
    if (!ctx.worker.io.buf_ring_ok) {
        printf("  skipped: no provided buffer ring on this kernel\n");
        ctx_destroy(&ctx);
        return 0;
    }
    tv_io_backend* io = &ctx.worker.io;
    tv_array arr;
    memset(&arr, 0, sizeof arr);
    tv_io_request req;
    memset(&req, 0, sizeof req);
    req.op = TV_IO_OP_RECV_BUFRING;
    req.buf2 = &arr;

    uint16_t tail0 = io->buf_ring->tail;
    int handed = tv_io_bufring_complete(io, 0, &req, 0, 5);
    if (handed != 0 || io->buf_ring->tail != (uint16_t)(tail0 + 1)) {
        printf("  FAILED: result 0 with the buffer flag did not return buffer 5 (tail %u -> %u)\n",
               tail0, io->buf_ring->tail); failed = 1;
    }
    if (!failed && arr.ext_flags != 0) { printf("  FAILED: the array kept a buffer flag\n"); failed = 1; }

    uint16_t tail1 = io->buf_ring->tail;
    req.buf2 = NULL;
    handed = tv_io_bufring_complete(io, 0, &req, 100, 6);
    if (!failed && (handed != 0 || io->buf_ring->tail != (uint16_t)(tail1 + 1))) {
        printf("  FAILED: a completion with no array did not return buffer 6\n"); failed = 1;
    }

    uint16_t tail2 = io->buf_ring->tail;
    req.buf2 = &arr;
    handed = tv_io_bufring_complete(io, 0, &req, 100, 7);
    if (!failed && (handed != 1 || io->buf_ring->tail != tail2 || arr.bufring_buf_id != 7
                    || arr.len != 100 || arr.ext_flags != TV_ARRAY_EXT_BUFRING)) {
        printf("  FAILED: a completion with data and an array did not hand buffer 7 over\n"); failed = 1;
    }

    uint16_t tail3 = io->buf_ring->tail;
    req.op = TV_IO_OP_READ;
    char plain[16] = {0};
    req.buf = plain; req.len = sizeof plain;
    memcpy(io->buf_ring_base + (size_t)8 * TV_IO_BUF_RING_ENTRY_SZ, "copied", 6);
    handed = tv_io_bufring_complete(io, 0, &req, 6, 8);
    if (!failed && (handed != 0 || io->buf_ring->tail != (uint16_t)(tail3 + 1)
                    || memcmp(plain, "copied", 6) != 0)) {
        printf("  FAILED: an ordinary request did not copy out and return buffer 8\n"); failed = 1;
    }
    if (!failed) printf("  Buffers 5, 6 and 8 went back to the ring; buffer 7 went to the array\n");

    ctx_destroy(&ctx);
    if (!failed) printf("  PASSED\n");
    return failed;
}

static void fill_recv_send(tv_io_request* req, int fd, char* rbuf, uint32_t rlen,
                           const char* resp, uint32_t resp_len) {
    memset(req, 0, sizeof(*req));
    req->op          = TV_IO_OP_RECV_SEND_LINKED;
    req->fd          = fd;
    req->fd_kind     = TV_FD_SOCKET;
    req->buf         = rbuf;
    req->len         = rlen;
    req->buf2        = (void*)resp;
    req->len2        = resp_len;
    req->result_type = TV_IO_RES_I32;
    req->status_type = TV_IO_RES_NONE;
}

static long recv_all(int fd, char* out, long cap, int wait_ms) {
    long got = 0;
    for (int i = 0; i < wait_ms && got < cap; i++) {
        long n = tv_sock_recv(fd, out + got, (int)(cap - got));
        if (n > 0) got += n; else tv_sleep_us(1000);
    }
    return got;
}

static int test_recv_send_is_done_by_the_drain(void) {
    printf("\n=== io_uring IO Test 8: the response is sent before the wake, never on EOF ===\n");
    int failed = 0;

    test_ctx ctx;
    ctx_init(&ctx);
    char rbuf[64];
    static char resp[4096];
    memset(resp, 'R', sizeof resp);

    /* a: the process closes right after it wakes; the peer still gets the whole reply */
    int sv[2];
    int rc = socketpair(AF_UNIX, SOCK_STREAM, 0, sv);
    assert(rc == 0);
    tv_sock_set_nonblocking((tv_fd_t)sv[0], 1);
    tv_sock_set_nonblocking((tv_fd_t)sv[1], 1);
    tv_process* proc = ctx_create_proc(&ctx);
    fill_recv_send(&proc->core.io_req, sv[0], rbuf, sizeof rbuf, resp, 64);
    rc = tv_io_submit(&ctx.worker, proc, &proc->core.io_req);
    if (rc != 0) { printf("  FAILED: submit returned %d\n", rc); failed = 1; }
    if (!failed && ctx.worker.io.pending_sqes != 1) {
        printf("  FAILED: pending_sqes %u, want 1 (one receive entry)\n", ctx.worker.io.pending_sqes); failed = 1;
    }
    tv_io_flush(&ctx.worker);
    long w = tv_sock_send(sv[1], "ping", 4);
    assert(w == 4);
    int woken = drain_until(&ctx, 1);
    if (!failed && woken != 1) { printf("  FAILED: drained %d, want 1\n", woken); failed = 1; }
    if (!failed && proc->core.base[0].i64 != 4) {
        printf("  FAILED: result %lld, want 4\n", (long long)proc->core.base[0].i64); failed = 1;
    }
    close(sv[0]);
    char got[4096];
    long n = recv_all(sv[1], got, 64, 200);
    if (!failed && n != 64) { printf("  FAILED: peer got %ld of 64 reply bytes after the close\n", n); failed = 1; }
    close(sv[1]);
    tv_process_destroy(&ctx.rt, NULL, proc);

    /* b: EOF: no reply is sent */
    rc = socketpair(AF_UNIX, SOCK_STREAM, 0, sv);
    assert(rc == 0);
    tv_sock_set_nonblocking((tv_fd_t)sv[0], 1);
    tv_sock_set_nonblocking((tv_fd_t)sv[1], 1);
    proc = ctx_create_proc(&ctx);
    fill_recv_send(&proc->core.io_req, sv[0], rbuf, sizeof rbuf, resp, 64);
    rc = tv_io_submit(&ctx.worker, proc, &proc->core.io_req);
    assert(rc == 0);
    tv_io_flush(&ctx.worker);
    shutdown(sv[1], SHUT_WR);
    woken = drain_until(&ctx, 1);
    if (!failed && (woken != 1 || proc->core.base[0].i64 != 0)) {
        printf("  FAILED: EOF: woken %d result %lld, want 1 and 0\n", woken, (long long)proc->core.base[0].i64); failed = 1;
    }
    n = recv_all(sv[1], got, 64, 50);
    if (!failed && n != 0) { printf("  FAILED: EOF: the peer received %ld bytes, want none\n", n); failed = 1; }
    close(sv[0]); close(sv[1]);
    tv_process_destroy(&ctx.rt, NULL, proc);

    /* c: a full send buffer: the remainder goes out through the ring */
    rc = socketpair(AF_UNIX, SOCK_STREAM, 0, sv);
    assert(rc == 0);
    tv_sock_set_nonblocking((tv_fd_t)sv[0], 1);
    tv_sock_set_nonblocking((tv_fd_t)sv[1], 1);
    int small = 1;
    setsockopt(sv[0], SOL_SOCKET, SO_SNDBUF, &small, sizeof small);
    static char big[256 * 1024];
    memset(big, 'B', sizeof big);
    proc = ctx_create_proc(&ctx);
    fill_recv_send(&proc->core.io_req, sv[0], rbuf, sizeof rbuf, big, sizeof big);
    rc = tv_io_submit(&ctx.worker, proc, &proc->core.io_req);
    assert(rc == 0);
    tv_io_flush(&ctx.worker);
    w = tv_sock_send(sv[1], "go", 2);
    assert(w == 2);
    woken = drain_until(&ctx, 1);
    if (!failed && (woken != 1 || proc->core.base[0].i64 != 2)) {
        printf("  FAILED: short send: woken %d result %lld\n", woken, (long long)proc->core.base[0].i64); failed = 1;
    }
    static char sink[256 * 1024];
    long total = 0;
    for (int i = 0; i < 2000 && total < (long)sizeof big; i++) {
        tv_io_flush(&ctx.worker);
        tv_io_drain(&ctx.worker);
        long m = tv_sock_recv(sv[1], sink + total, (int)(sizeof sink - total));
        if (m > 0) total += m; else tv_sleep_us(500);
    }
    if (!failed && total != (long)sizeof big) {
        printf("  FAILED: short send: peer got %ld of %zu bytes\n", total, sizeof big); failed = 1;
    }
    if (!failed) printf("  Reply survives a close after the wake, none on EOF, a short send is completed by the ring\n");
    close(sv[0]); close(sv[1]);
    tv_process_destroy(&ctx.rt, NULL, proc);
    ctx_destroy(&ctx);

    if (!failed) printf("  PASSED\n");
    return failed;
}

static int test_dead_process_slab_stays_until_the_flush(void) {
    printf("\n=== io_uring IO Test 9: a dead process's slab waits for the flush of its entry ===\n");
    int failed = 0;

    test_ctx ctx;
    ctx_init(&ctx);
    int sv[2];
    int rc = socketpair(AF_UNIX, SOCK_STREAM, 0, sv);
    assert(rc == 0);
    tv_sock_set_nonblocking((tv_fd_t)sv[1], 1);

    tv_process* a = tv_process_create(&ctx.rt, NULL, 0);
    a->core.scheduler = (struct tv_scheduler*)&ctx.sched;
    a->core.current_worker = (struct tv_worker*)&ctx.worker;
    a->current_worker_id = 0;
    tv_ps_dispatch(&a->packed_state);
    char* p1 = strdup("AAAA"); char* p2 = strdup("BBBB");
    fill_writev(&a->core.io_req, sv[0], p1, p2);
    rc = tv_io_submit(&ctx.worker, a, &a->core.io_req);
    if (rc != 0) { printf("  FAILED: submit returned %d\n", rc); failed = 1; }
    if (!failed && atomic_load(&a->io_queued) != 1) {
        printf("  FAILED: io_queued %u after the submit, want 1\n", (unsigned)atomic_load(&a->io_queued)); failed = 1;
    }

    /* the process dies before the owner flushes: its slab must not be reused yet */
    tv_ps_or_kill_flags(&a->packed_state, TV_KILL_FATAL);
    tv_ps_recover_if_killed(&a->packed_state, TV_PROC_WAITING_FD, true, NULL);
    void* slab_a = TV_PROC_SLAB_BASE(a);
    tv_ps_claim_destroy(&a->packed_state);
    tv_process_destroy(&ctx.rt, &ctx.worker, a);
    if (!failed && ctx.worker.process_cache != NULL) {
        printf("  FAILED: the slab went to the worker cache while its entry was still queued\n"); failed = 1;
    }

    /* a new process, with a different pattern in the same place a reused slab would put it */
    tv_process* b = tv_process_create(&ctx.rt, NULL, 0);
    b->core.scheduler = (struct tv_scheduler*)&ctx.sched;
    b->core.current_worker = (struct tv_worker*)&ctx.worker;
    char* q1 = strdup("XXXX"); char* q2 = strdup("YYYY");
    fill_writev(&b->core.io_req, sv[0], q1, q2);
    if (!failed && TV_PROC_SLAB_BASE(b) == slab_a) {
        printf("  FAILED: the new process got the dead one's slab before the flush\n"); failed = 1;
    }

    tv_io_flush(&ctx.worker);
    for (int i = 0; i < 200 && ctx.worker.process_cache == NULL; i++) { tv_io_drain(&ctx.worker); tv_sleep_us(500); }
    if (!failed && ctx.worker.process_cache == NULL) {
        printf("  FAILED: the dead process was not finalized after the flush\n"); failed = 1;
    }
    char got[16] = {0};
    long n = recv_all(sv[1], got, 8, 200);
    if (!failed && (n != 8 || memcmp(got, "AAAABBBB", 8) != 0)) {
        printf("  FAILED: peer got %ld bytes \"%.8s\", want AAAABBBB\n", n, got); failed = 1;
    }
    if (!failed) printf("  The slab waited for the flush; the peer received the dead process's data intact\n");

    close(sv[0]); close(sv[1]);
    free(p1); free(p2); free(q1); free(q2);
    tv_process_destroy(&ctx.rt, NULL, b);
    ctx_destroy(&ctx);
    if (!failed) printf("  PASSED\n");
    return failed;
}

static void fill_recv(tv_io_request* req, int fd, char* buf, uint32_t len) {
    memset(req, 0, sizeof(*req));
    req->op          = TV_IO_OP_READ;
    req->fd          = fd;
    req->fd_kind     = TV_FD_SOCKET;
    req->buf         = buf;
    req->len         = len;
    req->result_type = TV_IO_RES_I32;
    req->status_type = TV_IO_RES_NONE;
}

static int test_dead_process_waits_for_its_completion(void) {
    printf("\n=== io_uring IO Test 10: a killed process's recv buffer is not reclaimed before the completion ===\n");
    int failed = 0;

    test_ctx ctx;
    ctx_init(&ctx);
    int sv[2];
    int rc = socketpair(AF_UNIX, SOCK_STREAM, 0, sv);
    assert(rc == 0);

    tv_process* a = tv_process_create(&ctx.rt, NULL, 0);
    a->core.scheduler = (struct tv_scheduler*)&ctx.sched;
    a->core.current_worker = (struct tv_worker*)&ctx.worker;
    a->current_worker_id = 0;
    uint32_t pid = a->pid;
    tv_ps_dispatch(&a->packed_state);
    char* buf = calloc(1, 64);
    fill_recv(&a->core.io_req, sv[0], buf, 64);
    rc = tv_io_submit(&ctx.worker, a, &a->core.io_req);
    if (rc != 0) { printf("  FAILED: submit returned %d\n", rc); failed = 1; }
    tv_io_flush(&ctx.worker);                       /* the kernel now owns the receive */
    uint32_t held = atomic_load(&ctx.rt.pid_table.entries[pid].refcount);
    if (!failed && held != 2) {
        printf("  FAILED: refcount %u with the receive in flight, want 2: the struct's own pin and the receive's\n", held); failed = 1;
    }

    /* killed and destroyed while the receive is in flight: the struct must wait */
    tv_ps_or_kill_flags(&a->packed_state, TV_KILL_FATAL);
    tv_ps_recover_if_killed(&a->packed_state, TV_PROC_WAITING_FD, true, NULL);
    tv_ps_claim_destroy(&a->packed_state);
    tv_process_destroy(&ctx.rt, &ctx.worker, a);
    if (!failed && ctx.worker.process_cache != NULL) {
        printf("  FAILED: the slab was recycled while the kernel still had the buffer\n"); failed = 1;
    }
    if (!failed && atomic_load(&ctx.rt.pid_table.entries[pid].pending_destroy_proc) != a) {
        printf("  FAILED: the destroy was not deferred into the pid entry\n"); failed = 1;
    }

    /* the peer writes: the kernel lands the bytes in memory the process still owns */
    long n = send(sv[1], "PING", 4, 0);
    if (n != 4) { printf("  FAILED: peer send returned %ld\n", n); failed = 1; }
    for (int i = 0; i < 200 && ctx.worker.process_cache == NULL; i++) { tv_io_drain(&ctx.worker); tv_sleep_us(500); }
    if (!failed && ctx.worker.process_cache == NULL) {
        printf("  FAILED: the process was not finalized after its completion was taken\n"); failed = 1;
    }
    if (!failed && memcmp(buf, "PING", 4) != 0) {
        printf("  FAILED: the buffer holds \"%.4s\", the receive did not land\n", buf); failed = 1;
    }
    if (!failed && atomic_load(&ctx.rt.pid_table.entries[pid].pending_destroy_proc) != NULL) {
        printf("  FAILED: the deferred destroy is still pending after the completion\n"); failed = 1;
    }
    if (!failed) printf("  The struct waited for the completion; the receive landed in memory still owned\n");

    close(sv[0]); close(sv[1]);
    free(buf);
    ctx_destroy(&ctx);
    if (!failed) printf("  PASSED\n");
    return failed;
}

static int test_unknown_operation_takes_no_entry(void) {
    printf("\n=== io_uring IO Test 11: an unknown operation is refused before an entry is taken ===\n");
    int failed = 0;

    test_ctx ctx;
    ctx_init(&ctx);

    tv_process* a = tv_process_create(&ctx.rt, NULL, 0);
    a->core.scheduler = (struct tv_scheduler*)&ctx.sched;
    a->core.current_worker = (struct tv_worker*)&ctx.worker;
    a->current_worker_id = 0;
    tv_ps_dispatch(&a->packed_state);

    char buf[8] = {0};
    fill_recv(&a->core.io_req, -1, buf, sizeof buf);
    uint32_t sqes_before = ctx.worker.io.pending_sqes;
    uint32_t io_before = ctx.worker.io.pending_io_count;
    /* 250 is no operation; 13 is the close notice, which the ring arm has no case for */
    static const uint8_t bad_ops[] = { 250, TV_IO_OP_CLOSE_NOTICE, 4 };
    for (unsigned k = 0; k < sizeof bad_ops; k++) {
        a->core.io_req.op = bad_ops[k];
        int rc = tv_io_submit(&ctx.worker, a, &a->core.io_req);
        unsigned ready = io_uring_sq_ready(&ctx.worker.io.ring);
        if (rc != -1 || ready != 0 || ctx.worker.io.pending_sqes != sqes_before
                || ctx.worker.io.pending_io_count != io_before) {
            printf("  FAILED: op %u: rc=%d, %u entries queued, pending_sqes %u -> %u, pending_io %u -> %u\n",
                   bad_ops[k], rc, ready, sqes_before, ctx.worker.io.pending_sqes,
                   io_before, ctx.worker.io.pending_io_count);
            failed = 1;
        }
    }
    if (!failed && ps_state(tv_ps_load(&a->packed_state)) != TV_PROC_RUNNING) {
        printf("  FAILED: the refusal moved the process out of the running state\n"); failed = 1;
    }
    if (!failed && atomic_load(&ctx.rt.pid_table.entries[a->pid].refcount) != 1) {
        printf("  FAILED: the refusal left a pid reference beside the struct's own pin\n"); failed = 1;
    }
    if (!failed) printf("  Three unknown operations refused; the queue, the counts and the process are untouched\n");

    tv_process_destroy(&ctx.rt, NULL, a);
    ctx_destroy(&ctx);
    if (!failed) printf("  PASSED\n");
    return failed;
}

static int ptr_calls;
static void* ptr_array;
static void fake_ptr_recv(tv_core* core, tv_reg* args) {
    ptr_calls++;
    args[0].ptr = (uintptr_t)ptr_array;
    core->io_request_pending = 1;
    memset(&core->io_req, 0, sizeof core->io_req);
    core->io_req.op = 250;
    core->io_req.fd = -1;
    core->io_req.fd_kind = TV_FD_SOCKET;
    core->io_req.result_type = TV_IO_RES_PTR;
    core->io_req.status_type = TV_IO_RES_NONE;
}

static int test_refused_pointer_result_keeps_the_array(void) {
    printf("\n=== io_uring IO Test 12: a refused submission leaves a pointer result in its register ===\n");
    int failed = 0;
    test_ctx ctx;
    ctx_init(&ctx);
    free(ctx.prog->functions[0].memory);
    uint32_t code[] = { make_ad(FFI_CALL_D, 0, 0), make_ad(FS_RET, 0, 1) };
    build_function(&ctx.prog->functions[0], code, 2, 2);
    tv_ffi_entry entry = { .fn = fake_ptr_recv, .nargs = 1, .nrets = 1 };
    ctx.prog->ffi_table = &entry;
    ctx.prog->ffi_table_count = 1;
    tv_process* p = ctx_create_proc(&ctx);
    ptr_array = tv_gc_alloc(p->core.gc, 48, TV_OBJ_ARRAY);
    assert(ptr_array);
    memset((char*)ptr_array + 8, 0, 40);
    p->core.base[0].i64 = 0;
    ptr_calls = 0;
    int rc = tv_core_run(&p->core);
    if (ptr_calls != 1 || p->core.base[0].ptr != (uintptr_t)ptr_array || rc == TV_BLOCKED) {
        printf("  FAILED: run gave %d after %d calls; register holds %p, want %p after one call\n",
               rc, ptr_calls, (void*)p->core.base[0].ptr, ptr_array);
        failed = 1;
    }
    tv_process_destroy(&ctx.rt, NULL, p);
    ctx.prog->ffi_table = NULL; ctx.prog->ffi_table_count = 0;
    ctx_destroy(&ctx);
    if (!failed) printf("  PASSED\n");
    return failed;
}

int main(void) {
    printf("=== Type-V io_uring IO Tests ===\n");
    int failed = 0;
    failed += test_writev_survives_the_submit_frame();
    failed += test_two_writevs_one_flush();
    failed += test_connect_over_the_ring();
    failed += test_ring_torn_down_from_another_thread();
    failed += test_refused_park_keeps_the_count();
    failed += test_short_submit_keeps_the_tail();
    failed += test_bufring_completion_returns_or_hands_over();
    failed += test_recv_send_is_done_by_the_drain();
    failed += test_dead_process_slab_stays_until_the_flush();
    failed += test_dead_process_waits_for_its_completion();
    failed += test_unknown_operation_takes_no_entry();
    failed += test_refused_pointer_result_keeps_the_array();
    if (failed) {
        printf("\n%d test(s) FAILED\n", failed);
        return 1;
    }
    printf("\nAll io_uring IO tests PASSED\n");
    return 0;
}

#endif
