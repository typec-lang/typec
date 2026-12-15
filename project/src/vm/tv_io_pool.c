#include "tv_file.h"

#include "tv_io_pool.h"
#include "tv_malloc.h"
#include "tv_io_platform.h"
#include "tv_process.h"
#include "tv_scheduler.h"
#include "tv_runtime.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <errno.h>
#include <time.h>
#if defined(_WIN32)
#  ifndef WIN32_LEAN_AND_MEAN
#  define WIN32_LEAN_AND_MEAN
#  endif
#  include <windows.h>
#else
#  include <unistd.h>
#  include <sys/stat.h>
#  include <fcntl.h>
#endif

#define IO_IDLE_TIMEOUT_SEC 10


static int32_t io_pool_execute_file_syscall(tv_io_pool_request* req) {
    switch (req->file.op) {
        case TV_IO_OP_READ: {
            ssize_t n = tv_pread(req->file.fd, req->file.buf,
                              req->file.len, req->file.offset);
            return (n < 0) ? -(int32_t)errno : (int32_t)n;
        }
        case TV_IO_OP_WRITE: {
            ssize_t n = tv_pwrite(req->file.fd, req->file.buf,
                               req->file.len, req->file.offset);
            return (n < 0) ? -(int32_t)errno : (int32_t)n;
        }
        case TV_IO_OP_FSYNC: {
            int rc = tv_fsync(req->file.fd);
            return (rc < 0) ? -(int32_t)errno : 0;
        }
        case TV_IO_OP_OPEN: {
            int fd = (int)tv_open((const char*)req->file.buf,
                                  (int)req->file.len, (int)req->file.offset);
            return (fd < 0) ? -(int32_t)errno : fd;
        }
        case TV_IO_OP_SLEEP: {
            uint64_t ms = (uint64_t)req->file.offset;
#if defined(_WIN32)
            Sleep((DWORD)ms);
#else
            struct timespec ts;
            ts.tv_sec  = (time_t)(ms / 1000);
            ts.tv_nsec = (long)((ms % 1000) * 1000000L);
            while (nanosleep(&ts, &ts) == -1 && errno == EINTR) {  }
#endif
            return 0;
        }
        default:
            return -(int32_t)ENOTSUP;
    }
}

static void io_pool_oom_kill(tv_io_pool_request* req) {
    tv_runtime* rt = req->file.rt;
    uint32_t tok_pid = req->file.pid;
    uint64_t submit_gen = req->file.io_gen_snapshot;
    tv_process* proc = tv_pid_lookup_exact_live(&rt->pid_table, tok_pid);
    if (proc) {
        tv_pid_entry* pe = &rt->pid_table.entries[tok_pid];
        if (!tv_ps_wake_on(&proc->packed_state, TV_PROC_WAITING_FD,
                           (uintptr_t)(uint32_t)submit_gen))
            return;
        tv_ps_or_kill_flags(&proc->packed_state, TV_KILL_FATAL);
        proc->error_code = TV_ERR_FFI_ERROR;
        atomic_fetch_add_explicit(&pe->io_gen, 1, memory_order_release);
        tv_scheduler_submit(proc->core.scheduler, proc);
    }
}

static void io_pool_push_file_completion(tv_io_pool_request* req, int32_t result) {
#if TV_IO_HAS_KQUEUE || TV_IO_HAS_IOCP || TV_IO_HAS_EPOLL
    tv_io_file_completion* fc = TV_MALLOC(sizeof(tv_io_file_completion));
    if (!fc) {
        fprintf(stderr, "io_pool_push_file_completion: OOM — killing process\n");
        if (req->file.op == TV_IO_OP_OPEN && result >= 0)
            tv_close((tv_fd_t)result);
        io_pool_oom_kill(req);
        return;
    }
    fc->io_token = req->file.io_token;
    fc->result = result;
    memset(&fc->req, 0, sizeof(fc->req));
    fc->req.op = req->file.op;
    fc->req.result_type = req->file.result_type;
    fc->req.status_type = req->file.status_type;

    struct tv_worker* target = req->file.target_worker;
    fc->owner = target;
    fc->rt = req->file.rt;
#if TV_IO_HAS_IOCP
    /* Any worker drains it; the record is complete before the post publishes it. */
    if (PostQueuedCompletionStatus(target->io.iocp, 0, TV_IO_IOCP_KEY_FILE,
                                   (LPOVERLAPPED)fc))
        return;
#endif
    tv_io_file_completion* old_head;
    do {
        old_head = atomic_load_explicit(&target->io.file_completions,
                                         memory_order_relaxed);
        atomic_store_explicit(&fc->next, old_head, memory_order_relaxed);
    } while (!atomic_compare_exchange_weak_explicit(
        &target->io.file_completions, &old_head, fc,
        memory_order_release, memory_order_relaxed));

    tv_worker_wake(target);
#else
    (void)req; (void)result;
#endif
}


static void io_worker_exit(tv_io_pool* pool) {
    tv_mutex_lock(&pool->queue_mutex);
    uint32_t prev = atomic_fetch_sub_explicit(&pool->alive_threads, 1,
                                               memory_order_release);
    if (prev == 1)
        tv_cond_signal(&pool->drain_cond);
    tv_mutex_unlock(&pool->queue_mutex);
}

static void* io_worker_thread(void* arg) {
    tv_io_pool* pool = (tv_io_pool*)arg;

    while (!atomic_load_explicit(&pool->shutdown, memory_order_acquire)) {
        tv_mutex_lock(&pool->queue_mutex);

        int timed_out = 0;
        while (!pool->queue_head &&
               !atomic_load_explicit(&pool->shutdown, memory_order_acquire)) {
            /* tv_cond_timedwait_ms takes the interval directly and builds the
               absolute deadline itself on the arms that want one. */
            int rc = tv_cond_timedwait_ms(&pool->queue_cond, &pool->queue_mutex,
                                          (uint64_t)IO_IDLE_TIMEOUT_SEC * 1000u);
            if (rc == 1 && !pool->queue_head &&
                !atomic_load_explicit(&pool->shutdown, memory_order_acquire)) {
                timed_out = 1;
                break;
            }
        }

        if (timed_out) {
            tv_mutex_unlock(&pool->queue_mutex);
            io_worker_exit(pool);
            return NULL;
        }

        if (atomic_load_explicit(&pool->shutdown, memory_order_acquire) &&
            !pool->queue_head) {
            tv_mutex_unlock(&pool->queue_mutex);
            break;
        }

        tv_io_pool_request* req = pool->queue_head;
        pool->queue_head = req->next;
        if (!pool->queue_head) pool->queue_tail = NULL;
        tv_mutex_unlock(&pool->queue_mutex);

        atomic_fetch_add_explicit(&pool->busy_threads, 1, memory_order_relaxed);

        if (req->type == TV_IO_POOL_REQ_FFI) {
            tv_core* fc = &req->ffi.process->core;
            req->ffi.fn(fc, &fc->base[fc->ffi_base]);
            atomic_fetch_sub_explicit(&pool->busy_threads, 1, memory_order_relaxed);

            if (fc->io_request_pending == TV_FFI_FAILED) {
                fc->io_request_pending = 0;
                tv_ps_or_kill_flags(&req->ffi.process->packed_state, TV_KILL_FATAL);
            }

            tv_ps_unpark_self(&req->ffi.process->packed_state, TV_PROC_READY);
            tv_scheduler_submit(pool->scheduler, req->ffi.process);
        } else {
            int32_t result = io_pool_execute_file_syscall(req);
            atomic_fetch_sub_explicit(&pool->busy_threads, 1, memory_order_relaxed);
            io_pool_push_file_completion(req, result);
            tv_pid_ref_dec(req->file.rt, req->file.pid);
        }

        TV_FREE(req);
    }

    io_worker_exit(pool);
    return NULL;
}


static void io_pool_spawn_one(tv_io_pool* pool) {
    uint32_t alive = atomic_load_explicit(&pool->alive_threads,
                                           memory_order_relaxed);
    if (alive >= pool->max_threads) return;

    /* Detached: the pool never joins its workers, they exit on idle timeout. */
    int rc = tv_thread_create(NULL, io_worker_thread, pool, 1);
    if (rc != 0) {
        fprintf(stderr, "FATAL: io_pool_spawn_one: thread create failed (%d)\n", rc);
        abort();
    }
    atomic_fetch_add_explicit(&pool->alive_threads, 1, memory_order_release);
}

tv_io_pool* tv_io_pool_init(uint32_t max_threads, struct tv_scheduler* sched) {
    tv_io_pool* pool = TV_CALLOC(1, sizeof(tv_io_pool));
    if (!pool) {
        fprintf(stderr, "FATAL: tv_io_pool_init: calloc failed\n");
        abort();
    }

    pool->max_threads = max_threads;
    pool->scheduler = sched;
    pool->queue_head = NULL;
    pool->queue_tail = NULL;
    atomic_store_explicit(&pool->shutdown, 0, memory_order_relaxed);
    atomic_store_explicit(&pool->alive_threads, 0, memory_order_relaxed);
    atomic_store_explicit(&pool->busy_threads, 0, memory_order_relaxed);
    tv_mutex_init(&pool->queue_mutex);
    tv_cond_init(&pool->queue_cond);
    tv_cond_init(&pool->drain_cond);

    return pool;
}

int tv_io_pool_submit(tv_io_pool* pool, struct tv_process* proc,
                       tv_ffi_func fn) {
    if (atomic_load_explicit(&pool->shutdown, memory_order_acquire))
        return -1;

    tv_io_pool_request* req = TV_MALLOC(sizeof(tv_io_pool_request));
    if (!req) {
        fprintf(stderr, "FATAL: tv_io_pool_submit: malloc failed\n");
        abort();
    }
    req->type = TV_IO_POOL_REQ_FFI;
    req->ffi.process = proc;
    req->ffi.fn = fn;
    req->next = NULL;

    tv_mutex_lock(&pool->queue_mutex);
    if (pool->queue_tail) {
        pool->queue_tail->next = req;
    } else {
        pool->queue_head = req;
    }
    pool->queue_tail = req;

    uint32_t alive = atomic_load_explicit(&pool->alive_threads,
                                           memory_order_relaxed);
    uint32_t busy = atomic_load_explicit(&pool->busy_threads,
                                          memory_order_relaxed);
    if (alive == 0 || busy >= alive) {
        io_pool_spawn_one(pool);
    }

    tv_cond_signal(&pool->queue_cond);
    tv_mutex_unlock(&pool->queue_mutex);
    return 0;
}

int tv_io_pool_submit_file(tv_io_pool* pool,
                            uint8_t op, uint8_t result_type, uint8_t status_type,
                            int fd, void* buf, uint32_t len, uint64_t offset,
                            uint64_t io_token, struct tv_worker* target_worker,
                            struct tv_runtime* rt, uint32_t pid,
                            uint64_t io_gen_snapshot) {
    if (atomic_load_explicit(&pool->shutdown, memory_order_acquire))
        return -1;

    tv_io_pool_request* req = TV_MALLOC(sizeof(tv_io_pool_request));
    if (!req) {
        fprintf(stderr, "FATAL: tv_io_pool_submit_file: malloc failed\n");
        abort();
    }
    req->type = TV_IO_POOL_REQ_FILE;
    req->next = NULL;
    req->file.io_token = io_token;
    req->file.target_worker = target_worker;
    req->file.op = op;
    req->file.result_type = result_type;
    req->file.status_type = status_type;
    req->file.fd = fd;
    req->file.buf = buf;
    req->file.len = len;
    req->file.offset = offset;
    req->file.rt = rt;
    req->file.pid = pid;
    req->file.io_gen_snapshot = io_gen_snapshot;

    tv_mutex_lock(&pool->queue_mutex);
    if (pool->queue_tail) {
        pool->queue_tail->next = req;
    } else {
        pool->queue_head = req;
    }
    pool->queue_tail = req;

    uint32_t alive = atomic_load_explicit(&pool->alive_threads,
                                           memory_order_relaxed);
    uint32_t busy = atomic_load_explicit(&pool->busy_threads,
                                          memory_order_relaxed);
    if (alive == 0 || busy >= alive) {
        io_pool_spawn_one(pool);
    }

    tv_cond_signal(&pool->queue_cond);
    tv_mutex_unlock(&pool->queue_mutex);
    return 0;
}

void tv_io_pool_shutdown(tv_io_pool* pool) {
    if (!pool) return;

    atomic_store_explicit(&pool->shutdown, 1, memory_order_release);

    tv_mutex_lock(&pool->queue_mutex);
    tv_cond_broadcast(&pool->queue_cond);

    while (atomic_load_explicit(&pool->alive_threads,
                                 memory_order_acquire) > 0) {
        tv_cond_wait(&pool->drain_cond, &pool->queue_mutex);
    }

    tv_io_pool_request* req = pool->queue_head;
    while (req) {
        tv_io_pool_request* next = req->next;
        if (req->type == TV_IO_POOL_REQ_FILE)
            tv_pid_ref_dec(req->file.rt, req->file.pid);
        TV_FREE(req);
        req = next;
    }
    pool->queue_head = NULL;
    pool->queue_tail = NULL;
    tv_mutex_unlock(&pool->queue_mutex);

    tv_mutex_destroy(&pool->queue_mutex);
    tv_cond_destroy(&pool->queue_cond);
    tv_cond_destroy(&pool->drain_cond);
    TV_FREE(pool);
}
