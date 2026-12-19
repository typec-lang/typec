#include "../typev.h"
#include "../tv_io_platform.h"
#include "../tv_scheduler.h"
#include "../tv_process.h"
#include "../tv_runtime.h"
#include "../tv_ps_transitions.h"
#include "../tvbc.h"
#include "../tvloader.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <assert.h>
#include "tv_compat.h"
#include "tv_sock.h"
#include "tv_thread.h"

#if !TV_IO_HAS_EPOLL && !TV_IO_HAS_KQUEUE
int main(void) {
    printf("Skipping close tests (needs the epoll or the kqueue backend)\n");
    return 0;
}
#else

#include <sys/socket.h>
#include <unistd.h>
#include <errno.h>

static void build_function(tv_loaded_function* fn, const uint32_t* code, uint32_t n, uint8_t max_reg) {
    fn->name_index = 0xFFFF; fn->const_pool_slots = 0; fn->code_size = n;
    fn->num_params = 0; fn->num_returns = 1; fn->flags = 0; fn->max_reg = max_reg;
    fn->memory = calloc(n, sizeof(uint32_t)); assert(fn->memory);
    memcpy(fn->memory, code, n * sizeof(uint32_t)); fn->base = fn->memory;
}

typedef struct test_ctx {
    tv_loaded_program* prog;
    tv_runtime         rt;
    tv_scheduler       sched;
    tv_worker          workers[2];
} test_ctx;

static void ctx_init(test_ctx* ctx) {
    ctx->prog = calloc(1, sizeof(tv_loaded_program)); assert(ctx->prog);
    ctx->prog->version = TVBC_VERSION; ctx->prog->num_functions = 1;
    ctx->prog->functions = calloc(1, sizeof(tv_loaded_function)); assert(ctx->prog->functions);
    uint32_t code[] = { make_ad(MOV_RI, 0, 0), make_ad(FS_RET, 0, 1) };
    build_function(&ctx->prog->functions[0], code, 2, 1);
    ctx->prog->entry_func_index = 0;
    tv_runtime_init(&ctx->rt, ctx->prog, 256);
    memset(&ctx->sched, 0, sizeof(ctx->sched));
    ctx->sched.runtime = (struct tv_runtime*)&ctx->rt;
    tv_mutex_init(&ctx->sched.global_mutex);
    ctx->sched.workers = ctx->workers;
    ctx->sched.num_workers = 2;
    ctx->rt.scheduler = ctx->sched;
    tv_mutex_init(&ctx->rt.scheduler.global_mutex);   /* the copy gets its own lock, never a copied one */
    for (uint32_t i = 0; i < 2; i++) {
        memset(&ctx->workers[i], 0, sizeof(ctx->workers[i]));
        ctx->workers[i].id = i;
        ctx->workers[i].scheduler = &ctx->sched;
        tv_deque_init(&ctx->workers[i].local_deque, 64);
        int rc = tv_io_backend_init(&ctx->workers[i].io, i);
        assert(rc == 0);
    }
}

static void ctx_destroy(test_ctx* ctx) {
    for (uint32_t i = 0; i < 2; i++) {
        tv_io_backend_destroy(&ctx->workers[i].io);
        tv_deque_destroy(&ctx->workers[i].local_deque);
    }
    tv_mutex_destroy(&ctx->sched.global_mutex);
    tv_mutex_destroy(&ctx->rt.scheduler.global_mutex);
    tv_runtime_shutdown(&ctx->rt);
    free(ctx->prog->functions[0].memory); free(ctx->prog->functions); free(ctx->prog);
}

static tv_process* create_proc(test_ctx* ctx, tv_worker* w) {
    tv_process* proc = tv_process_create(&ctx->rt, NULL, 0);
    proc->core.scheduler = (struct tv_scheduler*)&ctx->sched;
    proc->core.current_worker = (struct tv_worker*)w;
    proc->current_worker_id = w->id;
    tv_ps_dispatch(&proc->packed_state);
    return proc;
}

static void fill_read(tv_io_request* req, int fd, char* buf, uint32_t len) {
    memset(req, 0, sizeof(*req));
    req->op = TV_IO_OP_READ; req->fd = fd; req->fd_kind = TV_FD_SOCKET;
    req->buf = buf; req->len = len;
    req->result_type = TV_IO_RES_I32; req->status_type = TV_IO_RES_NONE;
}

static int park_on_socket(test_ctx* ctx, tv_worker* w, tv_process* proc, int fd, char* buf) {
    fill_read(&proc->core.io_req, fd, buf, 64);
    tv_io_attach((intptr_t)fd);
    return tv_io_submit(w, proc, &proc->core.io_req);
}

static int test_same_worker(void) {
    printf("\n=== close Test 1: a close on the holder's own worker wakes the waiter ===\n");
    int failed = 0;
    test_ctx ctx; ctx_init(&ctx);
    tv_worker* w = &ctx.workers[0];
    int sv[2]; int rc = socketpair(AF_UNIX, SOCK_STREAM, 0, sv); assert(rc == 0);
    tv_sock_set_nonblocking((tv_fd_t)sv[0], 1);
    char buf[64];
    tv_process* a = create_proc(&ctx, w);
    rc = park_on_socket(&ctx, w, a, sv[0], buf);
    if (rc != 0) { printf("  FAILED: submit returned %d\n", rc); failed = 1; }
    if (!failed && w->io.pending_io_count != 1) { printf("  FAILED: pending_io_count %u\n", w->io.pending_io_count); failed = 1; }

    tv_io_fd_closed(w, sv[0]);
    close(sv[0]);
    if (!failed && ps_state(tv_ps_load(&a->packed_state)) != TV_PROC_READY) {
        printf("  FAILED: the waiter is not READY after the close\n"); failed = 1;
    }
    if (!failed && a->core.base[0].i64 != -EBADF) {
        printf("  FAILED: result %lld, want -EBADF\n", (long long)a->core.base[0].i64); failed = 1;
    }
    if (!failed && w->io.pending_io_count != 0) {
        printf("  FAILED: pending_io_count %u after the close, want 0\n", w->io.pending_io_count); failed = 1;
    }

    /* the same number comes back from the next socketpair; a new waiter must be accepted */
    int nv[2]; rc = socketpair(AF_UNIX, SOCK_STREAM, 0, nv); assert(rc == 0);
    if (nv[0] != sv[0]) printf("  (note: the number was not reused: %d vs %d)\n", nv[0], sv[0]);
    tv_sock_set_nonblocking((tv_fd_t)nv[0], 1);
    tv_process* b = create_proc(&ctx, w);
    char buf2[64];
    rc = park_on_socket(&ctx, w, b, nv[0], buf2);
    if (!failed && rc != 0) { printf("  FAILED: a new waiter on the reused number was refused (%d)\n", rc); failed = 1; }
    if (!failed) {
        long n = tv_sock_send(nv[1], "x", 1); assert(n == 1);
        int woken = 0;
        for (int i = 0; i < 500 && woken < 1; i++) { woken += tv_io_drain(w); if (woken < 1) tv_sleep_us(1000); }
        char got[4];
        long m = woken == 1 ? tv_sock_recv(nv[0], got, 4) : 0;
        if (woken != 1 || m != 1) { printf("  FAILED: the new waiter was not woken for its byte (woken %d, read %ld)\n", woken, m); failed = 1; }
    }
    if (!failed && w->io.pending_io_count != 0) {
        printf("  FAILED: pending_io_count %u after the second waiter, want 0\n", w->io.pending_io_count); failed = 1;
    }
    if (!failed) printf("  The waiter woke with -EBADF, the number was free, the next waiter read its byte\n");
    close(nv[0]); close(nv[1]); close(sv[1]);
    tv_process_destroy(&ctx.rt, NULL, a); tv_process_destroy(&ctx.rt, NULL, b);
    ctx_destroy(&ctx);
    if (!failed) printf("  PASSED\n");
    return failed;
}

static int test_other_worker(void) {
    printf("\n=== close Test 2: a close from another worker reaches the holder's drain ===\n");
    int failed = 0;
    test_ctx ctx; ctx_init(&ctx);
    tv_worker* holder = &ctx.workers[1];
    tv_worker* closer = &ctx.workers[0];
    int sv[2]; int rc = socketpair(AF_UNIX, SOCK_STREAM, 0, sv); assert(rc == 0);
    tv_sock_set_nonblocking((tv_fd_t)sv[0], 1);
    char buf[64];
    tv_process* a = create_proc(&ctx, holder);
    rc = park_on_socket(&ctx, holder, a, sv[0], buf);
    if (rc != 0) { printf("  FAILED: submit returned %d\n", rc); failed = 1; }
    int ov[2]; rc = socketpair(AF_UNIX, SOCK_STREAM, 0, ov); assert(rc == 0);
    tv_sock_set_nonblocking((tv_fd_t)ov[0], 1);
    char obuf[64];
    tv_process* c = create_proc(&ctx, holder);
    rc = park_on_socket(&ctx, holder, c, ov[0], obuf); assert(rc == 0);

    tv_io_fd_closed(closer, sv[0]);
    close(sv[0]);
    if (!failed && ps_state(tv_ps_load(&a->packed_state)) != TV_PROC_WAITING_FD) {
        printf("  FAILED: the closer woke the waiter itself; the holder's drain should\n"); failed = 1;
    }
    int woken = 0;
    for (int i = 0; i < 500 && woken < 1; i++) { woken += tv_io_drain(holder); if (woken < 1) tv_sleep_us(1000); }
    if (!failed && (woken != 1 || a->core.base[0].i64 != -EBADF)) {
        printf("  FAILED: holder woke %d, result %lld, want 1 and -EBADF\n", woken, (long long)a->core.base[0].i64); failed = 1;
    }
    for (int i = 0; i < 20; i++) { tv_io_drain(holder); tv_sleep_us(1000); }
    if (!failed && holder->io.pending_io_count != 1) {
        printf("  FAILED: holder pending_io_count %u, want 1 (the unrelated waiter)\n", holder->io.pending_io_count); failed = 1;
    }

    /* a notice for a number nobody waits on changes nothing */
    uint32_t before = holder->io.pending_io_count;
    tv_io_fd_closed(closer, sv[1]);
    tv_io_drain(holder);
    if (!failed && holder->io.pending_io_count != before) {
        printf("  FAILED: a notice with no waiter moved the count\n"); failed = 1;
    }
    if (!failed) printf("  The holder's drain woke the waiter with -EBADF; an idle notice is harmless\n");
    close(sv[1]); close(ov[0]); close(ov[1]);
    tv_process_destroy(&ctx.rt, NULL, a); tv_process_destroy(&ctx.rt, NULL, c);
    ctx_destroy(&ctx);
    if (!failed) printf("  PASSED\n");
    return failed;
}

static int test_after_flush(void) {
    printf("\n=== close Test 3: a close after the registration reached the kernel ===\n");
    int failed = 0;
    test_ctx ctx; ctx_init(&ctx);
    tv_worker* w = &ctx.workers[0];
    int sv[2]; int rc = socketpair(AF_UNIX, SOCK_STREAM, 0, sv); assert(rc == 0);
    tv_sock_set_nonblocking((tv_fd_t)sv[0], 1);
    int keep = dup(sv[0]); assert(keep >= 0);
    char buf[64];
    tv_process* a = create_proc(&ctx, w);
    rc = park_on_socket(&ctx, w, a, sv[0], buf);
    if (rc != 0) { printf("  FAILED: submit returned %d\n", rc); failed = 1; }
    tv_io_drain(w);
    if (!failed && ps_state(tv_ps_load(&a->packed_state)) != TV_PROC_WAITING_FD) {
        printf("  FAILED: the waiter woke before the close\n"); failed = 1;
    }

    tv_io_fd_closed(w, sv[0]);
    close(sv[0]);
    if (!failed && (ps_state(tv_ps_load(&a->packed_state)) != TV_PROC_READY || a->core.base[0].i64 != -EBADF)) {
        printf("  FAILED: the waiter did not wake with -EBADF\n"); failed = 1;
    }
    int ov[2]; rc = socketpair(AF_UNIX, SOCK_STREAM, 0, ov); assert(rc == 0);
    tv_sock_set_nonblocking((tv_fd_t)ov[0], 1);
    char obuf[64];
    tv_process* c = create_proc(&ctx, w);
    rc = park_on_socket(&ctx, w, c, ov[0], obuf); assert(rc == 0);
    long n = tv_sock_send(sv[1], "x", 1); assert(n == 1);
    for (int i = 0; i < 20; i++) { tv_io_drain(w); tv_sleep_us(1000); }
    if (!failed && w->io.pending_io_count != 1) {
        printf("  FAILED: pending_io_count %u, want 1 (the unrelated waiter)\n", w->io.pending_io_count); failed = 1;
    }
    if (!failed) printf("  The flushed registration was removed and the waiter woke with -EBADF\n");
    close(keep); close(sv[1]); close(ov[0]); close(ov[1]);
    tv_process_destroy(&ctx.rt, NULL, a); tv_process_destroy(&ctx.rt, NULL, c);
    ctx_destroy(&ctx);
    if (!failed) printf("  PASSED\n");
    return failed;
}

static int test_notice_before_close(void) {
    printf("\n=== close Test 4: the notice is delivered before the closer's close() ===\n");
    int failed = 0;
    test_ctx ctx; ctx_init(&ctx);
    tv_worker* holder = &ctx.workers[1];
    tv_worker* closer = &ctx.workers[0];
    int sv[2]; int rc = socketpair(AF_UNIX, SOCK_STREAM, 0, sv); assert(rc == 0);
    tv_sock_set_nonblocking((tv_fd_t)sv[0], 1);
    char buf[64];
    tv_process* a = create_proc(&ctx, holder);
    rc = park_on_socket(&ctx, holder, a, sv[0], buf);
    if (rc != 0) { printf("  FAILED: submit returned %d\n", rc); failed = 1; }
    tv_io_drain(holder);
    int ov[2]; rc = socketpair(AF_UNIX, SOCK_STREAM, 0, ov); assert(rc == 0);
    tv_sock_set_nonblocking((tv_fd_t)ov[0], 1);
    char obuf[64];
    tv_process* c = create_proc(&ctx, holder);
    rc = park_on_socket(&ctx, holder, c, ov[0], obuf); assert(rc == 0);

    tv_io_fd_closed(closer, sv[0]);
    int woken = 0;
    for (int i = 0; i < 500 && woken < 1; i++) { woken += tv_io_drain(holder); if (woken < 1) tv_sleep_us(1000); }
    if (!failed && (woken != 1 || a->core.base[0].i64 != -EBADF)) {
        printf("  FAILED: holder woke %d, result %lld, want 1 and -EBADF\n", woken, (long long)a->core.base[0].i64); failed = 1;
    }
    long n = tv_sock_send(sv[1], "x", 1); assert(n == 1);
    for (int i = 0; i < 20; i++) { tv_io_drain(holder); tv_sleep_us(1000); }
    if (!failed && holder->io.pending_io_count != 1) {
        printf("  FAILED: holder pending_io_count %u, want 1 (the unrelated waiter)\n", holder->io.pending_io_count); failed = 1;
    }
    close(sv[0]);
    if (!failed) printf("  The registration was removed at delivery; readiness before the close woke nobody\n");
    close(sv[1]); close(ov[0]); close(ov[1]);
    tv_process_destroy(&ctx.rt, NULL, a); tv_process_destroy(&ctx.rt, NULL, c);
    ctx_destroy(&ctx);
    if (!failed) printf("  PASSED\n");
    return failed;
}

static int test_two_workers_one_fd(void) {
    printf("\n=== close Test 5: a reader on one worker and a writer on another both wake ===\n");
    int failed = 0;
    test_ctx ctx; ctx_init(&ctx);
    tv_worker* w0 = &ctx.workers[0];
    tv_worker* w1 = &ctx.workers[1];
    int sv[2]; int rc = socketpair(AF_UNIX, SOCK_STREAM, 0, sv); assert(rc == 0);
    tv_sock_set_nonblocking((tv_fd_t)sv[0], 1);
    char fill[4096]; memset(fill, 'x', sizeof fill);
    while (tv_sock_send(sv[0], fill, sizeof fill) > 0) { }

    char rbuf[64], wbuf[64];
    tv_process* reader = create_proc(&ctx, w0);
    rc = park_on_socket(&ctx, w0, reader, sv[0], rbuf);
    if (rc != 0) { printf("  FAILED: reader submit returned %d\n", rc); failed = 1; }
    tv_process* writer = create_proc(&ctx, w1);
    memset(&writer->core.io_req, 0, sizeof writer->core.io_req);
    writer->core.io_req.op = TV_IO_OP_WRITE; writer->core.io_req.fd = sv[0];
    writer->core.io_req.fd_kind = TV_FD_SOCKET; writer->core.io_req.buf = wbuf;
    writer->core.io_req.len = 64; writer->core.io_req.result_type = TV_IO_RES_I32;
    rc = tv_io_submit(w1, writer, &writer->core.io_req);
    if (rc != 0) { printf("  FAILED: writer submit returned %d\n", rc); failed = 1; }
    tv_io_drain(w0); tv_io_drain(w1);
    if (!failed && (ps_state(tv_ps_load(&reader->packed_state)) != TV_PROC_WAITING_FD
                    || ps_state(tv_ps_load(&writer->packed_state)) != TV_PROC_WAITING_FD)) {
        printf("  FAILED: a waiter woke before the close\n"); failed = 1;
    }

    tv_io_fd_closed(w0, sv[0]);
    close(sv[0]);
    int woken = 0;
    for (int i = 0; i < 500 && woken < 1; i++) { woken += tv_io_drain(w1); if (woken < 1) tv_sleep_us(1000); }
    if (!failed && (ps_state(tv_ps_load(&reader->packed_state)) != TV_PROC_READY
                    || reader->core.base[0].i64 != -EBADF)) {
        printf("  FAILED: the reader on worker 0 did not wake with -EBADF\n"); failed = 1;
    }
    if (!failed && (ps_state(tv_ps_load(&writer->packed_state)) != TV_PROC_READY
                    || writer->core.base[0].i64 != -EBADF)) {
        printf("  FAILED: the writer on worker 1 did not wake with -EBADF\n"); failed = 1;
    }
    if (!failed && (w0->io.pending_io_count != 0 || w1->io.pending_io_count != 0)) {
        printf("  FAILED: counts %u and %u, want 0 and 0\n", w0->io.pending_io_count, w1->io.pending_io_count); failed = 1;
    }
    if (!failed) printf("  One close woke both waiters with -EBADF\n");
    close(sv[1]);
    tv_process_destroy(&ctx.rt, NULL, reader); tv_process_destroy(&ctx.rt, NULL, writer);
    ctx_destroy(&ctx);
    if (!failed) printf("  PASSED\n");
    return failed;
}

static int test_reused_number_other_worker(void) {
    printf("\n=== close Test 6: a re-run call closed from another worker names no descriptor ===\n");
    int failed = 0;
    test_ctx ctx; ctx_init(&ctx);
    tv_worker* holder = &ctx.workers[1];
    tv_worker* closer = &ctx.workers[0];
    int sv[2]; int rc = socketpair(AF_UNIX, SOCK_STREAM, 0, sv); assert(rc == 0);
    tv_sock_set_nonblocking((tv_fd_t)sv[0], 1);
    tv_io_attach((intptr_t)sv[0]);

    tv_process* rerun = create_proc(&ctx, holder);
    tv_process* poll = create_proc(&ctx, holder);
    tv_process* procs[2] = { rerun, poll };
    for (int k = 0; k < 2; k++) {
        tv_io_request* req = &procs[k]->core.io_req;
        memset(req, 0, sizeof *req);
        req->op = TV_IO_OP_POLL_READ; req->fd = sv[0]; req->fd_kind = TV_FD_SOCKET;
        req->result_type = TV_IO_RES_NONE; req->status_type = TV_IO_RES_NONE;
        req->retry = (uint8_t)(k == 0);
        procs[k]->core.base[procs[k]->core.ffi_base].i64 = sv[0];
        rc = tv_io_submit(holder, procs[k], req);
        if (rc != 0) { printf("  FAILED: waiter %d submit returned %d\n", k, rc); failed = 1; }
    }
    tv_io_drain(holder);

    tv_io_fd_closed(closer, sv[0]);
    close(sv[0]);
    int nv[2]; rc = socketpair(AF_UNIX, SOCK_STREAM, 0, nv); assert(rc == 0);
    if (nv[0] != sv[0] && nv[1] != sv[0]) {
        printf("  FAILED: the number %d was not reused (%d, %d)\n", sv[0], nv[0], nv[1]); failed = 1;
    }
    long n = tv_sock_send(nv[0] == sv[0] ? nv[1] : nv[0], "x", 1); assert(n == 1);

    int woken = 0;
    for (int i = 0; i < 500 && woken < 2; i++) { woken += tv_io_drain(holder); if (woken < 2) tv_sleep_us(1000); }
    if (!failed && woken != 2) { printf("  FAILED: holder woke %d, want 2\n", woken); failed = 1; }
    if (!failed && rerun->core.base[rerun->core.ffi_base].i64 != -EBADF) {
        printf("  FAILED: the re-run call's descriptor argument is %lld, want -EBADF\n",
               (long long)rerun->core.base[rerun->core.ffi_base].i64); failed = 1;
    }
    if (!failed && poll->core.base[poll->core.ffi_base].i64 != sv[0]) {
        printf("  FAILED: a wait resumed past its instruction had a register written\n"); failed = 1;
    }
    for (int i = 0; i < 20; i++) { woken += tv_io_drain(holder); tv_sleep_us(1000); }
    if (!failed && (woken != 2 || holder->io.pending_io_count != 0)) {
        printf("  FAILED: woken %d, count %u after the reuse; want 2 and 0\n",
               woken, holder->io.pending_io_count); failed = 1;
    }
    if (!failed) printf("  The re-run waiter woke with -EBADF as its descriptor; the reused number woke nobody\n");
    close(sv[1]); close(nv[0]); close(nv[1]);
    tv_process_destroy(&ctx.rt, NULL, rerun); tv_process_destroy(&ctx.rt, NULL, poll);
    ctx_destroy(&ctx);
    if (!failed) printf("  PASSED\n");
    return failed;
}

#if TV_IO_HAS_EPOLL
static int refused_calls;
static void fake_stream_recv(tv_core* core, tv_reg* args) {
    refused_calls++;
    if (args[0].i64 < 0) { args[0].u64 = 0xE0; return; }
    core->io_request_pending = 1;
    core->io_req.op = TV_IO_OP_POLL_READ;
    core->io_req.fd = (int)args[0].i64;
    core->io_req.fd_kind = TV_FD_SOCKET;
    core->io_req.result_type = TV_IO_RES_NONE;
    core->io_req.status_type = TV_IO_RES_NONE;
}

static int test_refused_submission_results(void) {
    printf("\n=== close Test 7: a refused submission sets every result of the call ===\n");
    int failed = 0;

    tv_core core; memset(&core, 0, sizeof core);
    tv_reg r[3];
    r[0].i64 = 5; r[1].u64 = 77; r[2].u64 = 77;
    core.io_req.result_type = TV_IO_RES_I32;
    if (tv_io_refused_result(&core, r, 3, 1) != 0 || r[0].i64 != -EBUSY || r[1].u64 != 0 || r[2].u64 != 0) {
        printf("  FAILED: numeric results got %lld, %llu, %llu\n", (long long)r[0].i64, (unsigned long long)r[1].u64, (unsigned long long)r[2].u64);
        failed = 1;
    }
    r[0].i64 = 5; r[1].u64 = 77;
    core.io_req.result_type = TV_IO_RES_NONE;
    if (tv_io_refused_result(&core, r, 1, 1) != 1 || r[0].i64 != -EBUSY || r[1].u64 != 77) {
        printf("  FAILED: a call that runs again got %lld and lost an argument\n", (long long)r[0].i64);
        failed = 1;
    }
    r[0].i64 = 5;
    if (tv_io_refused_result(&core, r, 1, 0) != 0 || r[0].i64 != 5) {
        printf("  FAILED: a call that does not run again was written\n");
        failed = 1;
    }
    core.io_req.result_type = TV_IO_RES_PTR;
    if (tv_io_refused_result(&core, r, 1, 1) != 0 || r[0].i64 != 5) {
        printf("  FAILED: a pointer result was written\n");
        failed = 1;
    }

    test_ctx ctx;
    ctx_init(&ctx);
    tv_worker* w = &ctx.workers[0];
    free(ctx.prog->functions[0].memory);
    uint32_t code[] = { make_ad(FFI_CALL_D, 0, 0), make_ad(FS_RET, 0, 1) };
    build_function(&ctx.prog->functions[0], code, 2, 2);
    tv_ffi_entry recv_entry = { .fn = fake_stream_recv, .nargs = 1, .nrets = 1 };
    ctx.prog->ffi_table = &recv_entry;
    ctx.prog->ffi_table_count = 1;
    int pair[2];
    int rc = socketpair(AF_UNIX, SOCK_STREAM, 0, pair);
    assert(rc == 0);
    tv_io_attach((intptr_t)pair[0]);
    tv_process* p = create_proc(&ctx, w);
    int queue = w->io.ep_fd;
    int saved = dup(queue);
    assert(saved >= 0);
    close(queue);
    p->core.base[0].i64 = pair[0];
    refused_calls = 0;
    rc = tv_core_run(&p->core);
    if (refused_calls != 2 || p->core.base[0].u64 != 0xE0 || rc == TV_BLOCKED) {
        printf("  FAILED: run gave %d after %d calls with result 0x%llx; want two calls and the marker of an empty result\n",
               rc, refused_calls, (unsigned long long)p->core.base[0].u64);
        failed = 1;
    }
    rc = dup2(saved, queue);
    assert(rc == queue);
    close(saved);
    close(pair[0]); close(pair[1]);
    tv_process_destroy(&ctx.rt, NULL, p);
    ctx.prog->ffi_table = NULL; ctx.prog->ffi_table_count = 0;
    ctx_destroy(&ctx);
    if (!failed) printf("  PASSED\n");
    return failed;
}
#endif

int main(void) {
    printf("=== Type-V close tests (%s) ===\n", TV_IO_HAS_EPOLL ? "epoll" : "kqueue");
    int failed = 0;
    failed += test_same_worker();
    failed += test_other_worker();
    failed += test_after_flush();
    failed += test_notice_before_close();
    failed += test_two_workers_one_fd();
    failed += test_reused_number_other_worker();
#if TV_IO_HAS_EPOLL
    failed += test_refused_submission_results();
#endif
    if (failed) { printf("\n%d test(s) FAILED\n", failed); return 1; }
    printf("\nAll close tests PASSED\n");
    return 0;
}
#endif
