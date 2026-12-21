
#include "../tv_io_platform.h"
#include "../tv_io_pool.h"
#include "../tv_scheduler.h"
#include "../tv_process.h"
#include "../tv_runtime.h"
#include "../tvbc.h"
#include "../tvloader.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <assert.h>
#include "tv_compat.h"
#include <errno.h>
#include "tv_sock.h"
#include <fcntl.h>
#include "tv_thread.h"
#include <sys/types.h>
#include <sys/event.h>
#include <sys/time.h>
#include <signal.h>
#include <pthread.h>

#if !TV_IO_HAS_KQUEUE
int main(void) {
    printf("Skipping kqueue IO tests (not on macOS/BSD)\n");
    return 0;
}
#else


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
    tv_mutex_destroy(&ctx->sched.global_mutex);
    tv_mutex_destroy(&ctx->rt.scheduler.global_mutex);
    tv_runtime_shutdown(&ctx->rt);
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

static uint32_t slot_count(test_ctx* ctx, int fd) {
    return (uint32_t)fd < ctx->worker.io.fd_regs_cap ? ctx->worker.io.fd_regs[fd].n : 0;
}

static int slot_holds(test_ctx* ctx, int fd, tv_process* proc) {
    if ((uint32_t)fd >= ctx->worker.io.fd_regs_cap) return 0;
    tv_io_fd_reg* reg = &ctx->worker.io.fd_regs[fd];
    for (uint32_t k = 0; k < reg->n; k++)
        if (reg->waiters[k].pid == proc->pid) return 1;
    return 0;
}


static int test_init_destroy(void) {
    printf("\n=== Kqueue IO Test 1: Init/Destroy ===\n");

    tv_io_backend io;
    int rc = tv_io_backend_init(&io, 42);
    assert(rc == 0);
    assert(io.kq_fd >= 0);
    assert(io.fd_regs != NULL);
    assert(io.fd_regs_cap == TV_IO_FD_REGS_INIT);
    assert(io.user_event_ident == 43);
    if (!(fcntl(io.kq_fd, F_GETFD) & FD_CLOEXEC)) {
        printf("  FAILED: the kqueue descriptor is not close-on-exec\n");
        tv_io_backend_destroy(&io);
        return 1;
    }

    tv_io_backend_destroy(&io);
    assert(io.kq_fd == -1);
    assert(io.fd_regs == NULL);

    printf("  PASSED\n");
    return 0;
}


static int test_read_socketpair(void) {
    printf("\n=== Kqueue IO Test 2: Read on socketpair ===\n");

    test_ctx ctx;
    ctx_init(&ctx);

    int sv[2];
    int rc = socketpair(AF_UNIX, SOCK_STREAM, 0, sv);
    assert(rc == 0);

    fcntl(sv[0], F_SETFL, fcntl(sv[0], F_GETFL) | O_NONBLOCK);
    fcntl(sv[1], F_SETFL, fcntl(sv[1], F_GETFL) | O_NONBLOCK);

    tv_process* proc = ctx_create_proc(&ctx);

    tv_io_request req = {0};
    proc->accepting = 1;   /* a new read must clear a previous accept hint */
    req.op = TV_IO_OP_POLL_READ;
    req.fd = sv[0];
    req.fd_kind = TV_FD_SOCKET;
    req.result_type = TV_IO_RES_NONE;

    rc = tv_io_submit(&ctx.worker, proc, &req);
    assert(rc == 0);
    assert(ps_state(tv_ps_load(&proc->packed_state)) == TV_PROC_WAITING_FD);
    int wrong_hint = proc->accepting;
    printf("  Submitted POLL_READ, process in WAITING_FD\n");

    const char* msg = "hello";
    write(sv[1], msg, 5);

    tv_sleep_us(5000);
    int woken = tv_io_drain(&ctx.worker);
    assert(woken == 1);
    assert(ps_state(tv_ps_load(&proc->packed_state)) == TV_PROC_READY);
    printf("  Drained: %d woken, process READY\n", woken);

    char buf[16];
    ssize_t n = read(sv[0], buf, sizeof(buf));
    assert(n == 5);
    assert(memcmp(buf, "hello", 5) == 0);
    printf("  Data intact after drain (readiness-based): \"%.*s\"\n", (int)n, buf);

    close(sv[0]);
    close(sv[1]);
    tv_process_destroy(&ctx.rt, NULL, proc);
    ctx_destroy(&ctx);

    if (wrong_hint) {
        printf("  FAIL: wrong accept hint after socket submission\n");
        return 1;
    }
    printf("  PASSED\n");
    return 0;
}


static int test_write_readiness(void) {
    printf("\n=== Kqueue IO Test 3: Write readiness ===\n");

    test_ctx ctx;
    ctx_init(&ctx);

    int sv[2];
    int rc = socketpair(AF_UNIX, SOCK_STREAM, 0, sv);
    assert(rc == 0);
    fcntl(sv[0], F_SETFL, fcntl(sv[0], F_GETFL) | O_NONBLOCK);

    tv_process* proc = ctx_create_proc(&ctx);

    tv_io_request req = {0};
    req.op = TV_IO_OP_POLL_WRITE;
    req.fd = sv[0];
    req.fd_kind = TV_FD_SOCKET;
    req.result_type = TV_IO_RES_NONE;

    rc = tv_io_submit(&ctx.worker, proc, &req);
    assert(rc == 0);

    tv_sleep_us(5000);
    int woken = tv_io_drain(&ctx.worker);
    assert(woken == 1);
    assert(ps_state(tv_ps_load(&proc->packed_state)) == TV_PROC_READY);
    printf("  Write readiness fired immediately: PASSED\n");

    close(sv[0]);
    close(sv[1]);
    tv_process_destroy(&ctx.rt, NULL, proc);
    ctx_destroy(&ctx);

    printf("  PASSED\n");
    return 0;
}


static int test_accept_readiness(void) {
    printf("\n=== Kqueue IO Test 4: Accept readiness ===\n");

    test_ctx ctx;
    ctx_init(&ctx);

    int srv = socket(AF_INET, SOCK_STREAM, 0);
    assert(srv >= 0);
    int opt = 1;
    setsockopt(srv, SOL_SOCKET, SO_REUSEADDR, &opt, sizeof(opt));
    fcntl(srv, F_SETFL, fcntl(srv, F_GETFL) | O_NONBLOCK);

    struct sockaddr_in addr = {0};
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    addr.sin_port = 0;
    int rc = bind(srv, (struct sockaddr*)&addr, sizeof(addr));
    assert(rc == 0);
    socklen_t alen = sizeof(addr);
    getsockname(srv, (struct sockaddr*)&addr, &alen);
    uint16_t port = ntohs(addr.sin_port);
    listen(srv, 8);

    tv_process* proc = ctx_create_proc(&ctx);

    tv_io_request req = {0};
    req.op = TV_IO_OP_ACCEPT;
    req.fd = srv;
    req.fd_kind = TV_FD_SOCKET;
    req.result_type = TV_IO_RES_NONE;

    rc = tv_io_submit(&ctx.worker, proc, &req);
    assert(rc == 0);
    int wrong_hint = !proc->accepting;
    printf("  Submitted ACCEPT on port %u\n", port);

    int cli = socket(AF_INET, SOCK_STREAM, 0);
    struct sockaddr_in caddr = {0};
    caddr.sin_family = AF_INET;
    caddr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    caddr.sin_port = htons(port);
    rc = connect(cli, (struct sockaddr*)&caddr, sizeof(caddr));
    assert(rc == 0 || errno == EINPROGRESS);

    tv_sleep_us(10000);
    int woken = tv_io_drain(&ctx.worker);
    assert(woken == 1);
    assert(ps_state(tv_ps_load(&proc->packed_state)) == TV_PROC_READY);
    printf("  Accept readiness fired after connect\n");

    int accepted = accept(srv, NULL, NULL);
    assert(accepted >= 0);
    printf("  Accepted fd=%d\n", accepted);

    close(accepted);
    close(cli);
    close(srv);
    tv_process_destroy(&ctx.rt, NULL, proc);
    ctx_destroy(&ctx);

    if (wrong_hint) {
        printf("  FAIL: wrong accept hint after socket submission\n");
        return 1;
    }
    printf("  PASSED\n");
    return 0;
}


static int test_gen_mismatch(void) {
    printf("\n=== Kqueue IO Test 5: Generation mismatch (ABA safety) ===\n");

    test_ctx ctx;
    ctx_init(&ctx);

    int sv[2];
    socketpair(AF_UNIX, SOCK_STREAM, 0, sv);
    fcntl(sv[0], F_SETFL, fcntl(sv[0], F_GETFL) | O_NONBLOCK);

    tv_process* proc = ctx_create_proc(&ctx);
    tv_pid_entry* pe = &ctx.rt.pid_table.entries[proc->pid];
    uint64_t old_gen = atomic_load_explicit(&pe->io_gen, memory_order_acquire);

    tv_io_request req = {0};
    req.op = TV_IO_OP_POLL_READ;
    req.fd = sv[0];
    req.fd_kind = TV_FD_SOCKET;
    req.result_type = TV_IO_RES_NONE;

    int rc = tv_io_submit(&ctx.worker, proc, &req);
    assert(rc == 0);
    uint64_t submit_gen = atomic_load_explicit(&pe->io_gen, memory_order_acquire);
    assert(submit_gen == old_gen + 1);
    printf("  Submitted with io_gen=%llu\n", (unsigned long long)submit_gen);

    atomic_fetch_add_explicit(&pe->io_gen, 1, memory_order_release);
    uint64_t bumped_gen = atomic_load_explicit(&pe->io_gen, memory_order_acquire);
    tv_ps_set_token(&proc->packed_state, (uintptr_t)(uint32_t)bumped_gen);
    printf("  Bumped io_gen to %llu and moved the token (simulate stale event)\n",
           (unsigned long long)bumped_gen);

    write(sv[1], "x", 1);
    tv_sleep_us(5000);

    int woken = tv_io_drain(&ctx.worker);
    assert(woken == 0);
    printf("  Stale event correctly dropped (woken=%d)\n", woken);

    uint8_t state = ps_state(tv_ps_load(&proc->packed_state));
    printf("  Process state: %u (WAITING_FD=%u)\n", state, TV_PROC_WAITING_FD);

    close(sv[0]);
    close(sv[1]);
    {
        tv_packed_state_t ps_old = tv_ps_load(&proc->packed_state);
        while (1) {
            tv_packed_state_t ps_des = ps_set_state(ps_old, TV_PROC_READY);
            if (tv_ps_cas(&proc->packed_state, &ps_old, ps_des))
                break;
        }
    }
    tv_process_destroy(&ctx.rt, NULL, proc);
    ctx_destroy(&ctx);

    printf("  PASSED\n");
    return 0;
}


static int test_several_waiters_per_fd(void) {
    printf("\n=== Kqueue IO Test 6: several waiters on one fd share one registration ===\n");

    test_ctx ctx;
    ctx_init(&ctx);
    int failed = 0;

    int sv[2];
    socketpair(AF_UNIX, SOCK_STREAM, 0, sv);
    fcntl(sv[0], F_SETFL, fcntl(sv[0], F_GETFL) | O_NONBLOCK);

    tv_process* procs[3];
    for (int k = 0; k < 3; k++) procs[k] = ctx_create_proc(&ctx);

    tv_io_request req = {0};
    req.op = TV_IO_OP_POLL_READ;
    req.fd = sv[0];
    req.fd_kind = TV_FD_SOCKET;
    req.result_type = TV_IO_RES_NONE;

    for (int k = 0; k < 3; k++) {
        int rc = tv_io_submit(&ctx.worker, procs[k], &req);
        if (rc != 0) {
            printf("  FAILED: waiter %d was refused (rc=%d)\n", k, rc);
            failed = 1;
        }
    }
    if (ctx.worker.io.pending_nchanges != 1) {
        printf("  FAILED: %d changes batched, want 1\n", ctx.worker.io.pending_nchanges);
        failed = 1;
    }
    if (slot_count(&ctx, sv[0]) != 3 || ctx.worker.io.pending_io_count != 3) {
        printf("  FAILED: slot %u, count %u; want 3 and 3\n",
               slot_count(&ctx, sv[0]), ctx.worker.io.pending_io_count);
        failed = 1;
    }

    write(sv[1], "x", 1);
    int woken = 0;
    for (int i = 0; i < 100 && woken < 3; i++) {
        woken += tv_io_drain(&ctx.worker);
        if (woken < 3) usleep(1000);
    }
    if (woken != 3) {
        printf("  FAILED: readiness woke %d of 3\n", woken);
        failed = 1;
    }
    for (int k = 0; k < 3; k++) {
        if (ps_state(tv_ps_load(&procs[k]->packed_state)) != TV_PROC_READY) {
            printf("  FAILED: waiter %d is not READY\n", k);
            failed = 1;
        }
    }
    if (slot_count(&ctx, sv[0]) != 0 || ctx.worker.io.pending_io_count != 0) {
        printf("  FAILED: slot %u, count %u after the wake; want 0 and 0\n",
               slot_count(&ctx, sv[0]), ctx.worker.io.pending_io_count);
        failed = 1;
    }

    close(sv[0]);
    close(sv[1]);
    for (int k = 0; k < 3; k++) tv_process_destroy(&ctx.rt, NULL, procs[k]);
    ctx_destroy(&ctx);

    if (!failed) printf("  PASSED\n");
    return failed;
}

static int test_reader_and_writer_per_fd(void) {
    printf("\n=== Kqueue IO Test 24: a reader and a writer on one fd wake on their own filter ===\n");

    test_ctx ctx;
    ctx_init(&ctx);
    int failed = 0;

    int sv[2];
    socketpair(AF_UNIX, SOCK_STREAM, 0, sv);
    fcntl(sv[0], F_SETFL, fcntl(sv[0], F_GETFL) | O_NONBLOCK);

    tv_process* reader = ctx_create_proc(&ctx);
    tv_process* writer = ctx_create_proc(&ctx);

    tv_io_request rreq = {0};
    rreq.op = TV_IO_OP_POLL_READ;
    rreq.fd = sv[0];
    rreq.fd_kind = TV_FD_SOCKET;
    rreq.result_type = TV_IO_RES_NONE;
    tv_io_request wreq = rreq;
    wreq.op = TV_IO_OP_POLL_WRITE;

    if (tv_io_submit(&ctx.worker, reader, &rreq) != 0
            || tv_io_submit(&ctx.worker, writer, &wreq) != 0) {
        printf("  FAILED: a submission was refused\n");
        failed = 1;
    }

    int woken = 0;
    for (int i = 0; i < 100 && woken < 1; i++) {
        woken += tv_io_drain(&ctx.worker);
        if (woken < 1) usleep(1000);
    }
    for (int i = 0; i < 10; i++) { woken += tv_io_drain(&ctx.worker); usleep(1000); }
    if (woken != 1 || ps_state(tv_ps_load(&writer->packed_state)) != TV_PROC_READY
            || ps_state(tv_ps_load(&reader->packed_state)) != TV_PROC_WAITING_FD) {
        printf("  FAILED: writability woke %d; want the writer alone\n", woken);
        failed = 1;
    }

    write(sv[1], "x", 1);
    for (int i = 0; i < 100 && woken < 2; i++) {
        woken += tv_io_drain(&ctx.worker);
        if (woken < 2) usleep(1000);
    }
    if (woken != 2 || ps_state(tv_ps_load(&reader->packed_state)) != TV_PROC_READY) {
        printf("  FAILED: readability did not wake the reader\n");
        failed = 1;
    }
    if (ctx.worker.io.pending_io_count != 0) {
        printf("  FAILED: pending_io_count %u, want 0\n", ctx.worker.io.pending_io_count);
        failed = 1;
    }

    close(sv[0]);
    close(sv[1]);
    tv_process_destroy(&ctx.rt, NULL, reader);
    tv_process_destroy(&ctx.rt, NULL, writer);
    ctx_destroy(&ctx);

    if (!failed) printf("  PASSED\n");
    return failed;
}

static int test_close_wakes_every_waiter(void) {
    printf("\n=== Kqueue IO Test 25: a close notice wakes every waiter with -EBADF ===\n");

    test_ctx ctx;
    ctx_init(&ctx);
    ctx.sched.num_workers = 0;
    ctx.sched.main_worker = &ctx.worker;
    int failed = 0;

    int sv[2];
    socketpair(AF_UNIX, SOCK_STREAM, 0, sv);
    fcntl(sv[0], F_SETFL, fcntl(sv[0], F_GETFL) | O_NONBLOCK);
    tv_io_fd_armed_reset(sv[0]);

    tv_process* a = ctx_create_proc(&ctx);
    tv_process* b = ctx_create_proc(&ctx);
    tv_process* procs[2] = { a, b };
    for (int k = 0; k < 2; k++) {
        procs[k]->core.io_req.op = TV_IO_OP_ACCEPT;
        procs[k]->core.io_req.fd = sv[0];
        procs[k]->core.io_req.fd_kind = TV_FD_SOCKET;
        procs[k]->core.io_req.result_type = TV_IO_RES_I32;
        if (tv_io_submit(&ctx.worker, procs[k], &procs[k]->core.io_req) != 0) {
            printf("  FAILED: waiter %d was refused\n", k);
            failed = 1;
        }
    }
    tv_io_drain(&ctx.worker);

    tv_io_fd_closed(&ctx.worker, sv[0]);
    for (int k = 0; k < 2; k++) {
        if (ps_state(tv_ps_load(&procs[k]->packed_state)) != TV_PROC_READY
                || procs[k]->core.base[procs[k]->core.ffi_base].i64 != -EBADF) {
            printf("  FAILED: waiter %d was not woken with -EBADF\n", k);
            failed = 1;
        }
    }
    if (slot_count(&ctx, sv[0]) != 0 || ctx.worker.io.pending_io_count != 0) {
        printf("  FAILED: slot %u, count %u after the close; want 0 and 0\n",
               slot_count(&ctx, sv[0]), ctx.worker.io.pending_io_count);
        failed = 1;
    }

    close(sv[0]);
    close(sv[1]);
    tv_process_destroy(&ctx.rt, NULL, a);
    tv_process_destroy(&ctx.rt, NULL, b);
    ctx_destroy(&ctx);

    if (!failed) printf("  PASSED\n");
    return failed;
}


static int test_close_rerun_gets_no_descriptor(void) {
    printf("\n=== Kqueue IO Test 26: a close leaves a re-run call no descriptor to reuse ===\n");

    test_ctx ctx;
    ctx_init(&ctx);
    ctx.sched.num_workers = 0;
    ctx.sched.main_worker = &ctx.worker;
    int failed = 0;

    int sv[2];
    socketpair(AF_UNIX, SOCK_STREAM, 0, sv);
    fcntl(sv[0], F_SETFL, fcntl(sv[0], F_GETFL) | O_NONBLOCK);
    tv_io_fd_armed_reset(sv[0]);

    tv_process* rerun = ctx_create_proc(&ctx);
    tv_process* poll = ctx_create_proc(&ctx);
    tv_process* procs[2] = { rerun, poll };
    for (int k = 0; k < 2; k++) {
        procs[k]->core.io_req.op = TV_IO_OP_POLL_READ;
        procs[k]->core.io_req.fd = sv[0];
        procs[k]->core.io_req.fd_kind = TV_FD_SOCKET;
        procs[k]->core.io_req.result_type = TV_IO_RES_NONE;
        procs[k]->core.io_req.retry = (uint8_t)(k == 0);
        procs[k]->core.base[procs[k]->core.ffi_base].i64 = sv[0];
        if (tv_io_submit(&ctx.worker, procs[k], &procs[k]->core.io_req) != 0) {
            printf("  FAILED: waiter %d was refused\n", k);
            failed = 1;
        }
    }
    tv_io_drain(&ctx.worker);

    tv_io_fd_closed(&ctx.worker, sv[0]);
    close(sv[0]);
    int nv[2];
    socketpair(AF_UNIX, SOCK_STREAM, 0, nv);
    if (nv[0] != sv[0] && nv[1] != sv[0]) {
        printf("  FAILED: the number %d was not reused (%d, %d)\n", sv[0], nv[0], nv[1]);
        failed = 1;
    }
    write(nv[0] == sv[0] ? nv[1] : nv[0], "x", 1);

    for (int k = 0; k < 2; k++) {
        if (ps_state(tv_ps_load(&procs[k]->packed_state)) != TV_PROC_READY) {
            printf("  FAILED: waiter %d was not woken by the close\n", k);
            failed = 1;
        }
    }
    int64_t arg = rerun->core.base[rerun->core.ffi_base].i64;
    if (arg != -EBADF) {
        printf("  FAILED: the re-run call's descriptor argument is %lld, want -EBADF\n",
               (long long)arg);
        failed = 1;
    }
    if (poll->core.base[poll->core.ffi_base].i64 != sv[0]) {
        printf("  FAILED: a wait resumed past its instruction had a register written\n");
        failed = 1;
    }
    if (slot_count(&ctx, sv[0]) != 0 || ctx.worker.io.pending_io_count != 0) {
        printf("  FAILED: slot %u, count %u after the close; want 0 and 0\n",
               slot_count(&ctx, sv[0]), ctx.worker.io.pending_io_count);
        failed = 1;
    }
    if (tv_io_drain(&ctx.worker) != 0) {
        printf("  FAILED: data on the socket that reused the number woke a waiter\n");
        failed = 1;
    }

    close(nv[0]);
    close(nv[1]);
    close(sv[1]);
    tv_process_destroy(&ctx.rt, NULL, rerun);
    tv_process_destroy(&ctx.rt, NULL, poll);
    ctx_destroy(&ctx);

    if (!failed) printf("  PASSED\n");
    return failed;
}


typedef struct wake_ctx {
    tv_worker* worker;
    int        triggered;
} wake_ctx;

static void* wake_thread(void* arg) {
    wake_ctx* wc = (wake_ctx*)arg;
    tv_sleep_us(50000);
    tv_worker_wake(wc->worker);
    wc->triggered = 1;
    return NULL;
}

static int test_wake_signal(void) {
    printf("\n=== Kqueue IO Test 7: Wake signal (EVFILT_USER) ===\n");

    test_ctx ctx;
    ctx_init(&ctx);

    ctx.worker.io.pending_io_count = 1;

    wake_ctx wc = { .worker = &ctx.worker, .triggered = 0 };
    tv_thread_t thr;
    tv_thread_create(&thr, wake_thread, &wc, 0);

    struct kevent events[8];
    struct timespec timeout = {1, 0};
    int nevents = kevent(ctx.worker.io.kq_fd, NULL, 0, events, 8, &timeout);
    assert(nevents >= 1);
    printf("  Received %d event(s) from kqueue\n", nevents);

    int found_user = 0;
    for (int i = 0; i < nevents; i++) {
        if (events[i].filter == EVFILT_USER) {
            found_user = 1;
            break;
        }
    }
    assert(found_user);
    printf("  EVFILT_USER event received correctly\n");

    int woken = tv_io_drain(&ctx.worker);
    assert(woken == 0);
    printf("  tv_io_drain correctly skipped EVFILT_USER (woken=%d)\n", woken);

    tv_thread_join(thr, NULL);
    ctx_destroy(&ctx);

    printf("  PASSED\n");
    return 0;
}


static int test_empty_drain(void) {
    printf("\n=== Kqueue IO Test 8: Empty drain ===\n");

    test_ctx ctx;
    ctx_init(&ctx);

    int woken = tv_io_drain(&ctx.worker);
    assert(woken == 0);
    printf("  Empty drain returned 0: PASSED\n");

    ctx_destroy(&ctx);
    printf("  PASSED\n");
    return 0;
}


static int test_bad_fd(void) {
    printf("\n=== Kqueue IO Test 9: Bad fd is accepted at submit ===\n");

    test_ctx ctx;
    ctx_init(&ctx);

    tv_process* proc = ctx_create_proc(&ctx);
    int failed = 0;

    int fd = socket(AF_UNIX, SOCK_STREAM, 0);
    close(fd);

    tv_io_request req = {0};
    req.op = TV_IO_OP_POLL_READ;
    req.fd = -1;
    req.fd_kind = TV_FD_SOCKET;
    req.result_type = TV_IO_RES_NONE;
    if (tv_io_submit(&ctx.worker, proc, &req) != -1) {
        printf("  FAILED: a negative descriptor was accepted\n");
        failed = 1;
    }
    req.fd = fd;

    int rc = tv_io_submit(&ctx.worker, proc, &req);
    if (rc != 0) {
        printf("  FAILED: submit rc=%d\n", rc);
        failed = 1;
    }
    if (ps_state(tv_ps_load(&proc->packed_state)) != TV_PROC_WAITING_FD) {
        printf("  FAILED: the process did not park\n");
        failed = 1;
    }
    if (!slot_holds(&ctx, fd, proc)) {
        printf("  FAILED: the registration was not recorded\n");
        failed = 1;
    }
    printf("  Submit batched the change and parked the process\n");

    (void)tv_io_drain(&ctx.worker);

    tv_process_destroy(&ctx.rt, NULL, proc);
    ctx_destroy(&ctx);

    if (!failed) printf("  PASSED\n");
    return failed;
}


static int test_fd_regs_grow(void) {
    printf("\n=== Kqueue IO Test 10: fd_regs grow ===\n");

    test_ctx ctx;
    ctx_init(&ctx);

    assert(ctx.worker.io.fd_regs_cap == TV_IO_FD_REGS_INIT);
    printf("  Initial cap: %u\n", ctx.worker.io.fd_regs_cap);

    int sv[2];
    socketpair(AF_UNIX, SOCK_STREAM, 0, sv);
    fcntl(sv[0], F_SETFL, fcntl(sv[0], F_GETFL) | O_NONBLOCK);

    int high_fd = TV_IO_FD_REGS_INIT + 100;
    int rc = dup2(sv[0], high_fd);
    if (rc < 0) {
        printf("  dup2 to fd %d failed (ulimit too low?), SKIPPED\n", high_fd);
        close(sv[0]);
        close(sv[1]);
        ctx_destroy(&ctx);
        return 0;
    }
    fcntl(high_fd, F_SETFL, fcntl(high_fd, F_GETFL) | O_NONBLOCK);

    tv_process* proc = ctx_create_proc(&ctx);

    tv_io_request req = {0};
    req.op = TV_IO_OP_POLL_READ;
    req.fd = high_fd;
    req.fd_kind = TV_FD_SOCKET;
    req.result_type = TV_IO_RES_NONE;

    rc = tv_io_submit(&ctx.worker, proc, &req);
    assert(rc == 0);
    assert(ctx.worker.io.fd_regs_cap > TV_IO_FD_REGS_INIT);
    printf("  After submit on fd %d, cap grew to %u\n",
           high_fd, ctx.worker.io.fd_regs_cap);

    write(sv[1], "x", 1);
    tv_sleep_us(5000);
    int woken = tv_io_drain(&ctx.worker);
    assert(woken == 1);
    printf("  High-fd event drained successfully\n");

    close(high_fd);
    close(sv[0]);
    close(sv[1]);
    {
        tv_packed_state_t ps_old = tv_ps_load(&proc->packed_state);
        while (1) {
            tv_packed_state_t ps_des = ps_set_state(ps_old, TV_PROC_READY);
            if (tv_ps_cas(&proc->packed_state, &ps_old, ps_des))
                break;
        }
    }
    tv_process_destroy(&ctx.rt, NULL, proc);
    ctx_destroy(&ctx);

    printf("  PASSED\n");
    return 0;
}


static int test_cancel_ev_delete(void) {
    printf("\n=== Kqueue IO Test 11: Cancel via EV_DELETE ===\n");

    test_ctx ctx;
    ctx_init(&ctx);

    int sv[2];
    socketpair(AF_UNIX, SOCK_STREAM, 0, sv);
    fcntl(sv[0], F_SETFL, fcntl(sv[0], F_GETFL) | O_NONBLOCK);

    tv_process* proc = ctx_create_proc(&ctx);

    tv_io_request req = {0};
    req.op = TV_IO_OP_POLL_READ;
    req.fd = sv[0];
    req.fd_kind = TV_FD_SOCKET;
    req.result_type = TV_IO_RES_NONE;

    int rc = tv_io_submit(&ctx.worker, proc, &req);
    int failed = 0;
    if (rc != 0) {
        printf("  FAILED: submit rc=%d\n", rc);
        failed = 1;
    }
    printf("  Submitted POLL_READ on fd %d\n", sv[0]);

    int woken = tv_io_drain(&ctx.worker);
    if (woken != 0) {
        printf("  FAILED: the arming drain woke %d\n", woken);
        failed = 1;
    }

    struct kevent kev;
    EV_SET(&kev, (uintptr_t)sv[0], EVFILT_READ, EV_DELETE, 0, 0, NULL);
    rc = kevent(ctx.worker.io.kq_fd, &kev, 1, NULL, 0, NULL);
    if (rc != 0) {
        printf("  FAILED: EV_DELETE on the armed filter rc=%d errno=%d\n",
               rc, errno);
        failed = 1;
    }

    if ((uint32_t)sv[0] < ctx.worker.io.fd_regs_cap)
        ctx.worker.io.fd_regs[sv[0]].n = 0;
    {
        tv_pid_entry* pe = &ctx.rt.pid_table.entries[proc->pid];
        uint64_t g = atomic_fetch_add_explicit(&pe->io_gen, 1, memory_order_release) + 1;
        tv_ps_set_token(&proc->packed_state, (uintptr_t)(uint32_t)g);
    }

    write(sv[1], "x", 1);
    tv_sleep_us(10000);
    woken = tv_io_drain(&ctx.worker);
    if (woken != 0) {
        printf("  FAILED: a cancelled filter woke %d\n", woken);
        failed = 1;
    }
    printf("  After cancel: drain returned 0 (event cancelled)\n");

    close(sv[0]);
    close(sv[1]);
    {
        tv_packed_state_t ps_old = tv_ps_load(&proc->packed_state);
        while (1) {
            tv_packed_state_t ps_des = ps_set_state(ps_old, TV_PROC_READY);
            if (tv_ps_cas(&proc->packed_state, &ps_old, ps_des))
                break;
        }
    }
    tv_process_destroy(&ctx.rt, NULL, proc);
    ctx_destroy(&ctx);

    if (!failed) printf("  PASSED\n");
    return failed;
}


static int test_ev_error_wakes(void) {
    printf("\n=== Kqueue IO Test 12: EV_ERROR wakes the parked process with the errno ===\n");

    test_ctx ctx;
    ctx_init(&ctx);
    tv_process* proc = ctx_create_proc(&ctx);
    tv_process* other = ctx_create_proc(&ctx);
    int failed = 0;

    int sv[2];
    int rc = socketpair(AF_UNIX, SOCK_STREAM, 0, sv);
    assert(rc == 0);
    int fd = socket(AF_UNIX, SOCK_STREAM, 0);
    close(fd);

    proc->core.io_req.op = TV_IO_OP_POLL_READ;
    proc->core.io_req.fd = fd;
    proc->core.io_req.fd_kind = TV_FD_SOCKET;
    proc->core.io_req.result_type = TV_IO_RES_I32;
    rc = tv_io_submit(&ctx.worker, proc, &proc->core.io_req);
    if (rc != 0) {
        printf("  FAILED: submit rc=%d\n", rc);
        failed = 1;
    }
    other->core.io_req.op = TV_IO_OP_POLL_READ;
    other->core.io_req.fd = sv[0];
    other->core.io_req.fd_kind = TV_FD_SOCKET;
    other->core.io_req.result_type = TV_IO_RES_NONE;
    rc = tv_io_submit(&ctx.worker, other, &other->core.io_req);
    assert(rc == 0);
    if (!failed &&
        ps_state(tv_ps_load(&proc->packed_state)) != TV_PROC_WAITING_FD) {
        printf("  FAILED: the process did not park\n");
        failed = 1;
    }
    write(sv[1], "x", 1);

    int woken = 0;
    for (int i = 0; i < 100 && woken < 2; i++) {
        woken += tv_io_drain(&ctx.worker);
        if (woken < 2) usleep(1000);
    }

    if (woken != 2) {
        printf("  FAILED: woken=%d, want 2 (the refused one and the valid one)\n", woken);
        failed = 1;
    }
    if (ps_state(tv_ps_load(&proc->packed_state)) != TV_PROC_READY) {
        printf("  FAILED: the process is still parked after the error\n");
        failed = 1;
    }
    if (ps_kill_flags(tv_ps_load(&proc->packed_state)) & TV_KILL_FATAL) {
        printf("  FAILED: a refused socket registration killed the process\n");
        failed = 1;
    }
    if (proc->core.base[proc->core.ffi_base].i64 != -EBADF) {
        printf("  FAILED: result %lld, want -EBADF\n",
               (long long)proc->core.base[proc->core.ffi_base].i64);
        failed = 1;
    }
    if (ps_state(tv_ps_load(&other->packed_state)) != TV_PROC_READY) {
        printf("  FAILED: the valid change in the same batch did not complete\n");
        failed = 1;
    }
    if (slot_count(&ctx, fd) != 0) {
        printf("  FAILED: the fd registration was not cleared\n");
        failed = 1;
    }
    if (ctx.worker.io.pending_io_count != 0) {
        printf("  FAILED: pending_io_count %u, want 0\n",
               ctx.worker.io.pending_io_count);
        failed = 1;
    }

    close(sv[0]);
    close(sv[1]);
    tv_process_destroy(&ctx.rt, NULL, proc);
    tv_process_destroy(&ctx.rt, NULL, other);
    ctx_destroy(&ctx);

    if (!failed) printf("  PASSED\n");
    return failed;
}


static int test_ev_error_timer(void) {
    printf("\n=== Kqueue IO Test 19: a refused timer is an error, not an elapsed sleep ===\n");

    test_ctx ctx;
    ctx_init(&ctx);
    tv_process* proc = ctx_create_proc(&ctx);
    int failed = 0;

    _Atomic uint64_t sites[1] = {0};
    ctx.sched.io_sites = sites;
    tv_io_request req = {0};
    req.op = TV_IO_OP_SLEEP;
    req.fd = -1;
    req.fd_kind = TV_FD_TIMER;
    req.offset = 10;
    req.result_type = TV_IO_RES_NONE;
    int rc = tv_io_submit(&ctx.worker, proc, &req);
    assert(rc == 0);
    if (tv_scheduler_io_site(&ctx.sched, 0) != TV_SITE_TIMER) {
        printf("  FAILED: sleep must record only the timer flag\n");
        failed = 1;
    }
    struct kevent* changes = (struct kevent*)ctx.worker.io.pending_changes;
    changes[ctx.worker.io.pending_nchanges - 1].fflags = NOTE_SECONDS | NOTE_USECONDS;

    int woken = tv_io_drain(&ctx.worker);
    if (woken != 1) {
        printf("  FAILED: woken=%d, want 1\n", woken);
        failed = 1;
    }
    tv_process* sleeper = ctx_create_proc(&ctx);
    tv_io_request forever = req;
    forever.offset = UINT64_MAX;
    rc = tv_io_submit(&ctx.worker, sleeper, &forever);
    assert(rc == 0);
    tv_io_drain(&ctx.worker);
    if (ps_state(tv_ps_load(&sleeper->packed_state)) != TV_PROC_WAITING_FD
            || (ps_kill_flags(tv_ps_load(&sleeper->packed_state)) & TV_KILL_FATAL)) {
        printf("  FAILED: a sleep of UINT64_MAX ms did not stay parked\n");
        failed = 1;
    }
    if (!(ps_kill_flags(tv_ps_load(&proc->packed_state)) & TV_KILL_FATAL)
            || proc->error_code != TV_ERR_FFI_ERROR) {
        printf("  FAILED: the sleeper was not killed with the foreign-call error\n");
        failed = 1;
    }
    if (ctx.worker.io.pending_io_count != 1) {
        printf("  FAILED: pending_io_count %u, want 1 (the long sleeper)\n",
               ctx.worker.io.pending_io_count);
        failed = 1;
    }

    tv_process_destroy(&ctx.rt, NULL, proc);
    tv_process_destroy(&ctx.rt, NULL, sleeper);
    ctx_destroy(&ctx);

    if (!failed) printf("  PASSED\n");
    return failed;
}


static int stale_slot_case(int flushed) {
    printf("  (the dead registration %s)\n", flushed ? "reached the kernel" : "is still in the batch");

    test_ctx ctx;
    ctx_init(&ctx);
    int failed = 0;

    int sv[2];
    socketpair(AF_UNIX, SOCK_STREAM, 0, sv);
    fcntl(sv[0], F_SETFL, fcntl(sv[0], F_GETFL) | O_NONBLOCK);

    tv_process* proc_a = ctx_create_proc(&ctx);
    tv_process* proc_b = ctx_create_proc(&ctx);

    tv_io_request req = {0};
    req.op = TV_IO_OP_POLL_READ;
    req.fd = sv[0];
    req.fd_kind = TV_FD_SOCKET;
    req.result_type = TV_IO_RES_NONE;

    int rc = tv_io_submit(&ctx.worker, proc_a, &req);
    if (rc != 0) {
        printf("  FAILED: first submit rc=%d\n", rc);
        failed = 1;
    }
    if (flushed) tv_io_drain(&ctx.worker);

    /* what a fatal force-wake does to the waiter's registration */
    {
        tv_pid_entry* pe = &ctx.rt.pid_table.entries[proc_a->pid];
        atomic_fetch_add_explicit(&pe->io_gen, 1, memory_order_release);
    }
    {
        tv_packed_state_t ps = tv_ps_load(&proc_a->packed_state);
        while (ps_state(ps) == TV_PROC_WAITING_FD) {
            tv_packed_state_t d = ps_set_state(ps, TV_PROC_READY);
            if (tv_ps_cas(&proc_a->packed_state, &ps, d)) break;
        }
    }

    rc = tv_io_submit(&ctx.worker, proc_b, &req);
    if (rc != 0) {
        printf("  FAILED: the dead registration's slot was not reclaimed "
               "(rc=%d)\n", rc);
        failed = 1;
    }
    if (slot_count(&ctx, sv[0]) != 1 || !slot_holds(&ctx, sv[0], proc_b)) {
        printf("  FAILED: the slot holds %u waiters, want the new one alone\n",
               slot_count(&ctx, sv[0]));
        failed = 1;
    }
    if (ctx.worker.io.pending_io_count != 1) {
        printf("  FAILED: pending_io_count %u after the reclaim, want 1\n",
               ctx.worker.io.pending_io_count);
        failed = 1;
    }

    write(sv[1], "x", 1);
    tv_sleep_us(5000);
    int woken = tv_io_drain(&ctx.worker);
    if (woken != 1) {
        printf("  FAILED: the reclaimed registration woke %d\n", woken);
        failed = 1;
    }
    if (ps_state(tv_ps_load(&proc_b->packed_state)) != TV_PROC_READY) {
        printf("  FAILED: the new waiter is not READY\n");
        failed = 1;
    }
    if (ctx.worker.io.pending_io_count != 0) {
        printf("  FAILED: pending_io_count %u, want 0\n", ctx.worker.io.pending_io_count);
        failed = 1;
    }

    close(sv[0]);
    close(sv[1]);
    tv_process_destroy(&ctx.rt, NULL, proc_a);
    tv_process_destroy(&ctx.rt, NULL, proc_b);
    ctx_destroy(&ctx);
    return failed;
}

static int test_stale_slot_reclaimed(void) {
    printf("\n=== Kqueue IO Test 13: a dead registration's slot is reclaimed ===\n");
    int failed = stale_slot_case(0) + stale_slot_case(1);
    if (!failed) printf("  PASSED\n");
    return failed ? 1 : 0;
}


static int test_pool_request_pins_pid(void) {
    printf("\n=== Kqueue IO Test 14: a pool request pins its process's pid ===\n");

    test_ctx ctx;
    ctx_init(&ctx);
    ctx.rt.io_pool = tv_io_pool_init(2, &ctx.sched);
    tv_process* proc = ctx_create_proc(&ctx);
    int failed = 0;

    uint32_t base = atomic_load_explicit(
        &ctx.rt.pid_table.entries[proc->pid].refcount, memory_order_acquire);

    tv_io_request req = {0};
    req.op = TV_IO_OP_SLEEP;
    req.fd = -1;
    req.fd_kind = TV_FD_FILE;
    req.result_type = TV_IO_RES_NONE;
    req.status_type = TV_IO_RES_NONE;
    req.offset = 150;

    int rc = tv_io_submit(&ctx.worker, proc, &req);
    if (rc != 0) {
        printf("  FAILED: submit rc=%d\n", rc);
        failed = 1;
    }

    uint32_t held = atomic_load_explicit(
        &ctx.rt.pid_table.entries[proc->pid].refcount, memory_order_acquire);
    if (held != base + 1) {
        printf("  FAILED: the request holds no pin (%u, want %u)\n",
               held, base + 1);
        failed = 1;
    }
    if (ps_state(tv_ps_load(&proc->packed_state)) != TV_PROC_WAITING_FD) {
        printf("  FAILED: the process did not park\n");
        failed = 1;
    }

    int woken = 0;
    for (int i = 0; i < 400 && woken == 0; i++) {
        tv_sleep_us(10000);
        woken = tv_io_drain(&ctx.worker);
    }
    if (woken != 1) {
        printf("  FAILED: the sleep completion never arrived (woken=%d)\n",
               woken);
        failed = 1;
    }

    uint32_t after = base + 1;
    for (int i = 0; i < 400; i++) {
        after = atomic_load_explicit(
            &ctx.rt.pid_table.entries[proc->pid].refcount,
            memory_order_acquire);
        if (after == base) break;
        tv_sleep_us(10000);
    }
    if (after != base) {
        printf("  FAILED: the pin was not dropped after the syscall "
               "(%u, want %u)\n", after, base);
        failed = 1;
    }
    if (ctx.worker.io.pending_io_count != 0) {
        printf("  FAILED: pending_io_count %u, want 0\n",
               ctx.worker.io.pending_io_count);
        failed = 1;
    }

    tv_process_destroy(&ctx.rt, NULL, proc);
    tv_io_pool_shutdown(ctx.rt.io_pool);
    ctx.rt.io_pool = NULL;
    ctx_destroy(&ctx);

    if (!failed) printf("  PASSED\n");
    return failed;
}


static int test_dropped_open_closes_fd(void) {
    printf("\n=== Kqueue IO Test 15: a dropped open's descriptor is closed ===\n");

    test_ctx ctx;
    ctx_init(&ctx);
    ctx.rt.io_pool = tv_io_pool_init(2, &ctx.sched);
    tv_process* proc = ctx_create_proc(&ctx);
    int failed = 0;

    int probe_before = dup(0);
    close(probe_before);

    tv_io_request req = {0};
    req.op = TV_IO_OP_OPEN;
    req.fd = -1;
    req.fd_kind = TV_FD_FILE;
    req.result_type = TV_IO_RES_I32;
    req.status_type = TV_IO_RES_NONE;
    req.buf = (void*)"/dev/null";
    req.len = O_RDONLY;
    req.offset = 0;

    int rc = tv_io_submit(&ctx.worker, proc, &req);
    if (rc != 0) {
        printf("  FAILED: submit rc=%d\n", rc);
        failed = 1;
    }

    /* what a fatal force-wake does: the completion must now be dropped */
    {
        tv_pid_entry* pe = &ctx.rt.pid_table.entries[proc->pid];
        atomic_fetch_add_explicit(&pe->io_gen, 1, memory_order_release);
        tv_ps_wake(&proc->packed_state, TV_PROC_WAITING_FD);
    }

    int settled = 0;
    for (int i = 0; i < 400 && !settled; i++) {
        tv_sleep_us(10000);
        (void)tv_io_drain(&ctx.worker);
        settled = (ctx.worker.io.pending_io_count == 0);
    }
    if (!settled) {
        printf("  FAILED: the open's completion never arrived\n");
        failed = 1;
    }

    int probe_after = dup(0);
    close(probe_after);
    if (probe_after != probe_before) {
        printf("  FAILED: the dropped open leaked its descriptor "
               "(lowest free fd %d -> %d)\n", probe_before, probe_after);
        failed = 1;
    }

    {
        tv_packed_state_t ps = tv_ps_load(&proc->packed_state);
        while (ps_state(ps) == TV_PROC_WAITING_FD) {
            tv_packed_state_t d = ps_set_state(ps, TV_PROC_READY);
            if (tv_ps_cas(&proc->packed_state, &ps, d)) break;
        }
    }
    tv_process_destroy(&ctx.rt, NULL, proc);
    tv_io_pool_shutdown(ctx.rt.io_pool);
    ctx.rt.io_pool = NULL;
    ctx_destroy(&ctx);

    if (!failed) printf("  PASSED\n");
    return failed;
}


static int test_teardown_closes_undrained_open(void) {
    printf("\n=== Kqueue IO Test 16: teardown closes an undrained open ===\n");

    test_ctx ctx;
    ctx_init(&ctx);
    ctx.rt.io_pool = tv_io_pool_init(2, &ctx.sched);
    tv_process* proc = ctx_create_proc(&ctx);
    int failed = 0;

    uint32_t base = atomic_load_explicit(
        &ctx.rt.pid_table.entries[proc->pid].refcount, memory_order_acquire);

    tv_io_request req = {0};
    req.op = TV_IO_OP_OPEN;
    req.fd = -1;
    req.fd_kind = TV_FD_FILE;
    req.result_type = TV_IO_RES_I32;
    req.status_type = TV_IO_RES_NONE;
    req.buf = (void*)"/dev/null";
    req.len = O_RDONLY;
    req.offset = 0;

    int rc = tv_io_submit(&ctx.worker, proc, &req);
    if (rc != 0) {
        printf("  FAILED: submit rc=%d\n", rc);
        failed = 1;
    }

    /* the pin drops only after the pool thread pushed the completion */
    uint32_t held = base + 1;
    for (int i = 0; i < 400; i++) {
        held = atomic_load_explicit(
            &ctx.rt.pid_table.entries[proc->pid].refcount,
            memory_order_acquire);
        if (held == base) break;
        tv_sleep_us(10000);
    }
    if (held != base) {
        printf("  FAILED: the open's completion was never pushed\n");
        failed = 1;
    }

    tv_io_file_completion* fc = atomic_load_explicit(
        &ctx.worker.io.file_completions, memory_order_acquire);
    int opened = fc ? fc->result : -1;
    if (!fc || opened < 0) {
        printf("  FAILED: no completion node carries the open's fd\n");
        failed = 1;
    }

    /* never drained: the node is still on the stack at teardown */
    {
        tv_packed_state_t ps = tv_ps_load(&proc->packed_state);
        while (ps_state(ps) == TV_PROC_WAITING_FD) {
            tv_packed_state_t d = ps_set_state(ps, TV_PROC_READY);
            if (tv_ps_cas(&proc->packed_state, &ps, d)) break;
        }
    }
    tv_process_destroy(&ctx.rt, NULL, proc);
    tv_io_pool_shutdown(ctx.rt.io_pool);
    ctx.rt.io_pool = NULL;
    ctx_destroy(&ctx);

    if (!failed && (fcntl(opened, F_GETFD) != -1 || errno != EBADF)) {
        printf("  FAILED: the undrained open's descriptor %d survived "
               "teardown\n", opened);
        failed = 1;
    }

    if (!failed) printf("  PASSED\n");
    return failed;
}


static int test_result_full_width(void) {
    printf("\n=== Kqueue IO Test 17: a delivered result fills the whole register ===\n");

    test_ctx ctx;
    ctx_init(&ctx);
    ctx.rt.io_pool = tv_io_pool_init(2, &ctx.sched);
    int failed = 0;

    /* a delivered open: positive result, the poisoned high half must be zeroed */
    tv_process* proc = ctx_create_proc(&ctx);
    tv_io_request req = {0};
    req.op = TV_IO_OP_OPEN;
    req.fd = -1;
    req.fd_kind = TV_FD_FILE;
    req.result_type = TV_IO_RES_I32;
    req.status_type = TV_IO_RES_NONE;
    req.buf = (void*)"/dev/null";
    req.len = O_RDONLY;
    req.offset = 0;

    int rc = tv_io_submit(&ctx.worker, proc, &req);
    if (rc != 0) { printf("  FAILED: submit rc=%d\n", rc); failed = 1; }
    proc->core.base[proc->core.ffi_base].u64 = 0xDEADBEEF00000000ull;
    if (!failed && ctx.worker.io.pending_io_count != 1) {
        printf("  FAILED: pending_io_count %u after submit, want 1\n",
               ctx.worker.io.pending_io_count);
        failed = 1;
    }

    int woken = 0;
    for (int i = 0; i < 400 && woken == 0; i++) {
        tv_sleep_us(10000);
        woken = tv_io_drain(&ctx.worker);
    }
    if (woken != 1) { printf("  FAILED: the open never completed\n"); failed = 1; }
    if (!failed && ctx.worker.io.pending_io_count != 0) {
        printf("  FAILED: pending_io_count %u after the drain, want 0\n",
               ctx.worker.io.pending_io_count);
        failed = 1;
    }

    uint64_t slot = proc->core.base[proc->core.ffi_base].u64;
    int32_t fd_low = (int32_t)(uint32_t)(slot & 0xFFFFFFFFull);
    if (!failed && (slot >> 32) != 0) {
        printf("  FAILED: a positive result left the high half dirty (0x%llx)\n",
               (unsigned long long)slot);
        failed = 1;
    }
    if (!failed && fd_low < 0) {
        printf("  FAILED: open reported %d\n", fd_low);
        failed = 1;
    }
    if (!failed && fd_low >= 0) close(fd_low);

    /* a failing open: the negated error number, sign-extended */
    tv_process* proc2 = ctx_create_proc(&ctx);
    req.buf = (void*)"/nonexistent/typev_t39_probe";
    rc = tv_io_submit(&ctx.worker, proc2, &req);
    if (rc != 0) { printf("  FAILED: second submit rc=%d\n", rc); failed = 1; }
    proc2->core.base[proc2->core.ffi_base].u64 = 0xDEADBEEF00000000ull;

    woken = 0;
    for (int i = 0; i < 400 && woken == 0; i++) {
        tv_sleep_us(10000);
        woken = tv_io_drain(&ctx.worker);
    }
    if (woken != 1) { printf("  FAILED: the failing open never completed\n"); failed = 1; }

    uint64_t want = (uint64_t)(int64_t)-ENOENT;
    if (!failed && proc2->core.base[proc2->core.ffi_base].u64 != want) {
        printf("  FAILED: a negative result is not the sign-extended negated error "
               "(0x%llx, want 0x%llx)\n",
               (unsigned long long)proc2->core.base[proc2->core.ffi_base].u64,
               (unsigned long long)want);
        failed = 1;
    }

    tv_process_destroy(&ctx.rt, NULL, proc);
    tv_process_destroy(&ctx.rt, NULL, proc2);
    tv_io_pool_shutdown(ctx.rt.io_pool);
    ctx.rt.io_pool = NULL;
    ctx_destroy(&ctx);

    if (!failed) printf("  PASSED\n");
    return failed;
}


static int test_linked_recv_send_parks(void) {
    printf("\n=== Kqueue IO Test 18: the linked recv-send parks on readability ===\n");

    test_ctx ctx;
    ctx_init(&ctx);
    int failed = 0;

    int sv[2];
    socketpair(AF_UNIX, SOCK_STREAM, 0, sv);
    fcntl(sv[0], F_SETFL, fcntl(sv[0], F_GETFL) | O_NONBLOCK);

    tv_process* proc = ctx_create_proc(&ctx);

    static char rb[64];
    static char sb[] = "response";
    tv_io_request req = {0};
    req.op = TV_IO_OP_RECV_SEND_LINKED;
    req.fd = sv[0];
    req.fd_kind = TV_FD_SOCKET;
    req.result_type = TV_IO_RES_I32;
    req.status_type = TV_IO_RES_NONE;
    req.buf = rb;
    req.len = sizeof(rb);
    req.buf2 = sb;
    req.len2 = sizeof(sb) - 1;

    int rc = tv_io_submit(&ctx.worker, proc, &req);
    if (rc != 0) {
        printf("  FAILED: the linked op was refused (rc=%d)\n", rc);
        failed = 1;
    }
    if (!failed && ps_state(tv_ps_load(&proc->packed_state)) != TV_PROC_WAITING_FD) {
        printf("  FAILED: the process did not park\n");
        failed = 1;
    }
    if (!failed && !slot_holds(&ctx, sv[0], proc)) {
        printf("  FAILED: the registration was not recorded\n");
        failed = 1;
    }

    write(sv[1], "x", 1);
    tv_sleep_us(5000);
    int woken = tv_io_drain(&ctx.worker);
    if (!failed && woken != 1) {
        printf("  FAILED: readability woke %d\n", woken);
        failed = 1;
    }
    if (!failed && ps_state(tv_ps_load(&proc->packed_state)) != TV_PROC_READY) {
        printf("  FAILED: the process is not READY after the wake\n");
        failed = 1;
    }
    if (!failed && ctx.worker.io.pending_io_count != 0) {
        printf("  FAILED: pending_io_count %u, want 0\n",
               ctx.worker.io.pending_io_count);
        failed = 1;
    }
    if (!failed && slot_count(&ctx, sv[0]) != 0) {
        printf("  FAILED: the wake did not release the registration\n");
        failed = 1;
    }

    close(sv[0]);
    close(sv[1]);
    {
        tv_packed_state_t ps = tv_ps_load(&proc->packed_state);
        while (ps_state(ps) == TV_PROC_WAITING_FD) {
            tv_packed_state_t d = ps_set_state(ps, TV_PROC_READY);
            if (tv_ps_cas(&proc->packed_state, &ps, d)) break;
        }
    }
    tv_process_destroy(&ctx.rt, NULL, proc);
    ctx_destroy(&ctx);

    if (!failed) printf("  PASSED\n");
    return failed;
}


static int park_read(test_ctx* ctx, tv_process* proc, int fd) {
    proc->core.io_req.op = TV_IO_OP_POLL_READ;
    proc->core.io_req.fd = fd;
    proc->core.io_req.fd_kind = TV_FD_SOCKET;
    proc->core.io_req.result_type = TV_IO_RES_NONE;
    return tv_io_submit(&ctx->worker, proc, &proc->core.io_req);
}

static int test_batch_survives_failure(void) {
    printf("\n=== Kqueue IO Test 20: a batch survives a kevent that fails ===\n");

    test_ctx ctx;
    ctx_init(&ctx);
    tv_process* proc = ctx_create_proc(&ctx);
    int failed = 0;
    int sv[2];
    int rc = socketpair(AF_UNIX, SOCK_STREAM, 0, sv);
    assert(rc == 0);
    rc = park_read(&ctx, proc, sv[0]);
    assert(rc == 0);

    int kq = ctx.worker.io.kq_fd;
    int saved = dup(kq);
    assert(saved >= 0);
    close(kq);
    tv_io_drain(&ctx.worker);
    if (ctx.worker.io.pending_nchanges != 1) {
        printf("  FAILED: %d changes left after the failed call, want 1\n",
               ctx.worker.io.pending_nchanges);
        failed = 1;
    }
    rc = dup2(saved, kq);
    assert(rc == kq);
    close(saved);

    write(sv[1], "x", 1);
    int woken = 0;
    for (int i = 0; i < 100 && woken < 1; i++) {
        woken += tv_io_drain(&ctx.worker);
        if (woken < 1) usleep(1000);
    }
    if (woken != 1) {
        printf("  FAILED: the kept change never woke its process\n");
        failed = 1;
    }

    close(sv[0]);
    close(sv[1]);
    tv_process_destroy(&ctx.rt, NULL, proc);
    ctx_destroy(&ctx);
    if (!failed) printf("  PASSED\n");
    return failed;
}

static int test_refused_full_flush(void) {
    printf("\n=== Kqueue IO Test 22: a full batch that cannot be flushed refuses the submission ===\n");

    test_ctx ctx;
    ctx_init(&ctx);
    int failed = 0;
    enum { N = TV_IO_PENDING_BATCH };
    int pairs[N + 1][2];
    tv_process* procs[N + 1];
    for (int k = 0; k <= N; k++) {
        int rc = socketpair(AF_UNIX, SOCK_STREAM, 0, pairs[k]);
        assert(rc == 0);
        procs[k] = ctx_create_proc(&ctx);
    }
    for (int k = 0; k < N; k++) {
        int rc = park_read(&ctx, procs[k], pairs[k][0]);
        assert(rc == 0);
    }

    int kq = ctx.worker.io.kq_fd;
    int saved = dup(kq);
    assert(saved >= 0);
    close(kq);
    int rc = park_read(&ctx, procs[N], pairs[N][0]);
    if (rc != -1) {
        printf("  FAILED: submit with an unflushable full batch returned %d, want -1\n", rc);
        failed = 1;
    }
    if (ctx.worker.io.pending_nchanges != N || ctx.worker.io.pending_io_count != N) {
        printf("  FAILED: batch %d, count %u, want %d and %d\n",
               ctx.worker.io.pending_nchanges, ctx.worker.io.pending_io_count, N, N);
        failed = 1;
    }
    rc = dup2(saved, kq);
    assert(rc == kq);
    close(saved);

    for (int k = 0; k < N; k++) write(pairs[k][1], "x", 1);
    int woken = 0;
    for (int i = 0; i < 200 && woken < N; i++) {
        woken += tv_io_drain(&ctx.worker);
        if (woken < N) usleep(1000);
    }
    if (woken != N) {
        printf("  FAILED: %d of %d kept waiters woke\n", woken, N);
        failed = 1;
    }

    for (int k = 0; k <= N; k++) {
        close(pairs[k][0]);
        close(pairs[k][1]);
        tv_process_destroy(&ctx.rt, NULL, procs[k]);
    }
    ctx_destroy(&ctx);
    if (!failed) printf("  PASSED\n");
    return failed;
}

static int test_stale_slot_other_filter(void) {
    printf("\n=== Kqueue IO Test 23: a reclaimed slot removes the dead waiter's other filter ===\n");

    test_ctx ctx;
    ctx_init(&ctx);
    int failed = 0;
    int sv[2], ov[2];
    int rc = socketpair(AF_UNIX, SOCK_STREAM, 0, sv);
    assert(rc == 0);
    rc = socketpair(AF_UNIX, SOCK_STREAM, 0, ov);
    assert(rc == 0);
    tv_process* dead = ctx_create_proc(&ctx);
    tv_process* writer = ctx_create_proc(&ctx);
    tv_process* other = ctx_create_proc(&ctx);

    rc = park_read(&ctx, dead, sv[0]);
    assert(rc == 0);
    tv_io_drain(&ctx.worker);
    atomic_fetch_add_explicit(&ctx.rt.pid_table.entries[dead->pid].io_gen, 1,
                              memory_order_release);
    rc = park_read(&ctx, other, ov[0]);
    assert(rc == 0);

    writer->core.io_req.op = TV_IO_OP_POLL_WRITE;
    writer->core.io_req.fd = sv[0];
    writer->core.io_req.fd_kind = TV_FD_SOCKET;
    writer->core.io_req.result_type = TV_IO_RES_NONE;
    rc = tv_io_submit(&ctx.worker, writer, &writer->core.io_req);
    if (rc != 0) {
        printf("  FAILED: the write waiter was refused (%d)\n", rc);
        failed = 1;
    }
    {
        struct kevent del;
        EV_SET(&del, (uintptr_t)sv[0], EVFILT_READ, EV_DELETE, 0, 0, NULL);
        if (kevent(ctx.worker.io.kq_fd, &del, 1, NULL, 0, NULL) != -1 || errno != ENOENT) {
            printf("  FAILED: the dead waiter's read filter is still registered\n");
            failed = 1;
        }
    }
    int woken = 0;
    for (int i = 0; i < 100 && woken < 1; i++) {
        woken += tv_io_drain(&ctx.worker);
        if (woken < 1) usleep(1000);
    }
    write(sv[1], "x", 1);
    for (int i = 0; i < 20; i++) { tv_io_drain(&ctx.worker); usleep(1000); }
    if (woken != 1 || ctx.worker.io.pending_io_count != 1) {
        printf("  FAILED: woken %d, count %u; want 1 and 1 (the unrelated waiter)\n",
               woken, ctx.worker.io.pending_io_count);
        failed = 1;
    }

    close(sv[0]); close(sv[1]); close(ov[0]); close(ov[1]);
    tv_process_destroy(&ctx.rt, NULL, dead);
    tv_process_destroy(&ctx.rt, NULL, writer);
    tv_process_destroy(&ctx.rt, NULL, other);
    ctx_destroy(&ctx);
    if (!failed) printf("  PASSED\n");
    return failed;
}

static void on_sigusr1(int sig) { (void)sig; }

static void* send_signal(void* arg) {
    usleep(100000);
    pthread_kill(*(pthread_t*)arg, SIGUSR1);
    return NULL;
}

static int test_eintr_with_full_batch(void) {
    printf("\n=== Kqueue IO Test 21: a signal during a blocking drain with 64 changes ===\n");

    test_ctx ctx;
    ctx_init(&ctx);
    int failed = 0;
    enum { N = TV_IO_PENDING_BATCH };
    int pairs[N][2];
    tv_process* procs[N];
    for (int k = 0; k < N; k++) {
        int rc = socketpair(AF_UNIX, SOCK_STREAM, 0, pairs[k]);
        assert(rc == 0);
        procs[k] = ctx_create_proc(&ctx);
        rc = park_read(&ctx, procs[k], pairs[k][0]);
        assert(rc == 0);
    }
    if (ctx.worker.io.pending_nchanges != N) {
        printf("  FAILED: %d changes batched, want %d\n", ctx.worker.io.pending_nchanges, N);
        failed = 1;
    }

    struct sigaction sa;
    memset(&sa, 0, sizeof sa);
    sa.sa_handler = on_sigusr1;
    struct sigaction old;
    sigaction(SIGUSR1, &sa, &old);
    pthread_t self = pthread_self(), th;
    pthread_create(&th, NULL, send_signal, &self);
    struct timeval t0, t1;
    gettimeofday(&t0, NULL);
    tv_io_drain_blocking(&ctx.worker, 2000);
    gettimeofday(&t1, NULL);
    long waited_ms = (t1.tv_sec - t0.tv_sec) * 1000 + (t1.tv_usec - t0.tv_usec) / 1000;
    pthread_join(th, NULL);
    sigaction(SIGUSR1, &old, NULL);
    if (waited_ms >= 1500) {
        printf("  FAILED: the signal did not interrupt the wait (%ld ms)\n", waited_ms);
        failed = 1;
    }
    if (ctx.worker.io.pending_nchanges != 0) {
        printf("  FAILED: %d changes kept after EINTR, want 0 (macOS applied them)\n",
               ctx.worker.io.pending_nchanges);
        failed = 1;
    }

    for (int k = 0; k < N; k++) write(pairs[k][1], "x", 1);
    int woken = 0;
    for (int i = 0; i < 200 && woken < N; i++) {
        woken += tv_io_drain(&ctx.worker);
        if (woken < N) usleep(1000);
    }
    if (woken != N) {
        printf("  FAILED: %d of %d processes woke after the interrupted call\n", woken, N);
        failed = 1;
    }
    if (ctx.worker.io.pending_io_count != 0) {
        printf("  FAILED: pending_io_count %u, want 0\n", ctx.worker.io.pending_io_count);
        failed = 1;
    }

    for (int k = 0; k < N; k++) {
        close(pairs[k][0]);
        close(pairs[k][1]);
        tv_process_destroy(&ctx.rt, NULL, procs[k]);
    }
    ctx_destroy(&ctx);
    if (!failed) printf("  PASSED\n");
    return failed;
}


static int refused_calls;
/* A stream receive in miniature: a descriptor that is none ends with a marker in the result
 * register; any other descriptor asks to wait for it and to run again. */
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
    printf("\n=== Kqueue IO Test 28: a refused submission sets every result of the call ===\n");
    int failed = 0;

    /* the rule itself, for each kind of result */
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

    /* the interpreter: a full batch on a queue that is gone refuses the wait of a call that runs again */
    test_ctx ctx;
    ctx_init(&ctx);
    ctx.sched.num_workers = 0;
    ctx.sched.main_worker = &ctx.worker;
    free(ctx.prog->functions[0].memory);
    uint32_t code[] = { make_ad(FFI_CALL_D, 0, 0), make_ad(FS_RET, 0, 1) };
    build_function(&ctx.prog->functions[0], code, 2, 2);
    tv_ffi_entry recv_entry = { .fn = fake_stream_recv, .nargs = 1, .nrets = 1 };
    ctx.prog->ffi_table = &recv_entry;
    ctx.prog->ffi_table_count = 1;
    enum { N = TV_IO_PENDING_BATCH };
    int pairs[N + 1][2];
    tv_process* procs[N + 1];
    for (int k = 0; k <= N; k++) {
        int rc = socketpair(AF_UNIX, SOCK_STREAM, 0, pairs[k]);
        assert(rc == 0);
        procs[k] = ctx_create_proc(&ctx);
    }
    for (int k = 0; k < N; k++) { int rc = park_read(&ctx, procs[k], pairs[k][0]); assert(rc == 0); }
    int kq = ctx.worker.io.kq_fd;
    int saved = dup(kq);
    assert(saved >= 0);
    close(kq);
    tv_process* p = procs[N];
    p->core.base[0].i64 = pairs[N][0];
    refused_calls = 0;
    int rc = tv_core_run(&p->core);
    if (refused_calls != 2 || p->core.base[0].u64 != 0xE0 || rc == TV_BLOCKED) {
        printf("  FAILED: run gave %d after %d calls with result 0x%llx; want two calls and the marker of an empty result\n",
               rc, refused_calls, (unsigned long long)p->core.base[0].u64);
        failed = 1;
    }
    rc = dup2(saved, kq);
    assert(rc == kq);
    close(saved);
    for (int k = 0; k < N; k++) write(pairs[k][1], "x", 1);
    int woken = 0;
    for (int i = 0; i < 200 && woken < N; i++) { woken += tv_io_drain(&ctx.worker); if (woken < N) usleep(1000); }
    for (int k = 0; k <= N; k++) { close(pairs[k][0]); close(pairs[k][1]); tv_process_destroy(&ctx.rt, NULL, procs[k]); }
    ctx.prog->ffi_table = NULL; ctx.prog->ffi_table_count = 0;
    ctx_destroy(&ctx);
    if (!failed) printf("  PASSED\n");
    return failed;
}

static int test_refused_registration_errno(void) {
    printf("\n=== Kqueue IO Test 27: a refused registration ends a numeric re-run call with the kernel's errno ===\n");

    test_ctx ctx;
    ctx_init(&ctx);
    ctx.sched.num_workers = 0;
    ctx.sched.main_worker = &ctx.worker;
    int failed = 0;
    uint32_t code[2] = { make_ad(FFI_CALL_D, 0, 0), 0 };
    tv_ffi_entry three = { .nargs = 3, .nrets = 3 };
    ctx.prog->ffi_table = &three;
    ctx.prog->ffi_table_count = 1;

    int fd = open("/dev/null", O_RDWR);
    assert(fd >= 0);
    tv_io_fd_armed_reset(fd);
    tv_process* num = ctx_create_proc(&ctx);
    tv_process* strm = ctx_create_proc(&ctx);
    tv_process* procs[2] = { num, strm };
    for (int k = 0; k < 2; k++) {
        tv_io_request* req = &procs[k]->core.io_req;
        req->op = k == 0 ? TV_IO_OP_READ : TV_IO_OP_POLL_READ;
        req->fd = fd;
        req->fd_kind = TV_FD_SOCKET;
        req->result_type = k == 0 ? TV_IO_RES_I32 : TV_IO_RES_NONE;
        req->retry = 1;
        procs[k]->core.resume_pc = code;
        procs[k]->core.base[procs[k]->core.ffi_base].i64 = fd;
        procs[k]->core.base[procs[k]->core.ffi_base + 1].u64 = 77;
        procs[k]->core.base[procs[k]->core.ffi_base + 2].u64 = 77;
        if (tv_io_submit(&ctx.worker, procs[k], req) != 0) {
            printf("  FAILED: waiter %d was refused at submit\n", k);
            failed = 1;
        }
    }
    int woken = 0;
    for (int i = 0; i < 100 && woken < 2; i++) {
        woken += tv_io_drain(&ctx.worker);
        if (woken < 2) usleep(1000);
    }
    if (woken != 2) {
        printf("  FAILED: woken=%d, want 2\n", woken);
        failed = 1;
    }
    if (num->core.base[num->core.ffi_base].i64 != -EINVAL || num->core.resume_pc != code + 1) {
        printf("  FAILED: numeric call got %lld and resumes at +%td; want -EINVAL past the call\n",
               (long long)num->core.base[num->core.ffi_base].i64, num->core.resume_pc - code);
        failed = 1;
    }
    if (num->core.base[num->core.ffi_base + 1].u64 != 0
            || num->core.base[num->core.ffi_base + 2].u64 != 0) {
        printf("  FAILED: a skipped call's other results keep its arguments\n");
        failed = 1;
    }
    if (strm->core.base[strm->core.ffi_base + 1].u64 != 77) {
        printf("  FAILED: a call that runs again had its arguments cleared\n");
        failed = 1;
    }
    if (strm->core.base[strm->core.ffi_base].i64 != -EINVAL || strm->core.resume_pc != code) {
        printf("  FAILED: a call without a numeric result must run again with -EINVAL as its descriptor\n");
        failed = 1;
    }
    if (slot_count(&ctx, fd) != 0 || ctx.worker.io.pending_io_count != 0) {
        printf("  FAILED: slot %u, count %u; want 0 and 0\n",
               slot_count(&ctx, fd), ctx.worker.io.pending_io_count);
        failed = 1;
    }
    close(fd);
    tv_process_destroy(&ctx.rt, NULL, num);
    tv_process_destroy(&ctx.rt, NULL, strm);

    int sv[2];
    int rc = socketpair(AF_UNIX, SOCK_STREAM, 0, sv);
    assert(rc == 0);
    fcntl(sv[0], F_SETFL, fcntl(sv[0], F_GETFL) | O_NONBLOCK);
    tv_io_fd_armed_reset(sv[0]);
    tv_process* rd = ctx_create_proc(&ctx);
    rd->core.io_req.op = TV_IO_OP_READ;
    rd->core.io_req.fd = sv[0];
    rd->core.io_req.fd_kind = TV_FD_SOCKET;
    rd->core.io_req.result_type = TV_IO_RES_I32;
    rd->core.io_req.retry = 1;
    rd->core.resume_pc = code;
    if (tv_io_submit(&ctx.worker, rd, &rd->core.io_req) != 0) {
        printf("  FAILED: the socket read was refused at submit\n");
        failed = 1;
    }
    tv_io_drain(&ctx.worker);
    tv_io_fd_closed(&ctx.worker, sv[0]);
    if (ps_state(tv_ps_load(&rd->packed_state)) != TV_PROC_READY
            || rd->core.base[rd->core.ffi_base].i64 != -EBADF || rd->core.resume_pc != code + 1) {
        printf("  FAILED: a closed numeric re-run call must end with -EBADF past the call\n");
        failed = 1;
    }
    close(sv[0]);
    close(sv[1]);
    tv_process_destroy(&ctx.rt, NULL, rd);
    ctx.prog->ffi_table = NULL;
    ctx.prog->ffi_table_count = 0;
    ctx_destroy(&ctx);

    if (!failed) printf("  PASSED\n");
    return failed;
}


int main(void) {
    printf("============================================\n");
    printf("   Type-V Kqueue IO Backend Unit Tests (T29)\n");
    printf("============================================\n");

    int failures = 0;

    failures += test_init_destroy();
    failures += test_read_socketpair();
    failures += test_write_readiness();
    failures += test_accept_readiness();
    failures += test_gen_mismatch();
    failures += test_several_waiters_per_fd();
    failures += test_wake_signal();
    failures += test_empty_drain();
    failures += test_bad_fd();
    failures += test_fd_regs_grow();
    failures += test_cancel_ev_delete();
    failures += test_ev_error_wakes();
    failures += test_stale_slot_reclaimed();
    failures += test_pool_request_pins_pid();
    failures += test_dropped_open_closes_fd();
    failures += test_teardown_closes_undrained_open();
    failures += test_result_full_width();
    failures += test_linked_recv_send_parks();
    failures += test_ev_error_timer();
    failures += test_batch_survives_failure();
    failures += test_eintr_with_full_batch();
    failures += test_refused_full_flush();
    failures += test_stale_slot_other_filter();
    failures += test_reader_and_writer_per_fd();
    failures += test_close_wakes_every_waiter();
    failures += test_close_rerun_gets_no_descriptor();
    failures += test_refused_registration_errno();
    failures += test_refused_submission_results();

    printf("\n============================================\n");
    if (failures == 0) {
        printf("All kqueue IO tests PASSED! (28/28)\n");
    } else {
        printf("%d kqueue IO test(s) FAILED!\n", failures);
    }
    printf("============================================\n");

    return failures;
}

#endif
