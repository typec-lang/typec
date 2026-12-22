
#ifndef TV_IO_POOL_H
#define TV_IO_POOL_H

#include "tcffi/tvffi.h"
#include <stddef.h>
#include <stdint.h>
#include <stdatomic.h>
#include "tv_thread.h"

struct tv_process;
struct tv_scheduler;
struct tv_worker;
struct tv_io_request;
struct tv_runtime;


#define TV_IO_POOL_REQ_FFI   0
#define TV_IO_POOL_REQ_FILE  1

typedef struct tv_io_pool_request {
    uint8_t                     type;
    struct tv_io_pool_request*  next;
    union {
        struct {
            struct tv_process*  process;
            tv_ffi_func         fn;
        } ffi;
        struct {
            uint64_t            io_token;
            struct tv_worker*   target_worker;
            uint8_t             op;
            uint8_t             result_type;
            uint8_t             status_type;
            int                 fd;
            void*               buf;
            uint32_t            len;
            uint64_t            offset;
            struct tv_runtime*  rt;
            uint32_t            pid;
            uint64_t            io_gen_snapshot;
        } file;
    };
} tv_io_pool_request;


typedef struct tv_io_pool {
    uint32_t                max_threads;
    _Atomic uint32_t        alive_threads;
    _Atomic uint32_t        busy_threads;
    _Atomic uint8_t         shutdown;
    size_t                  queued_requests;
    tv_io_pool_request*          queue_head;
    tv_io_pool_request*          queue_tail;
    tv_mutex_t         queue_mutex;
    tv_cond_t          queue_cond;
    tv_cond_t          drain_cond;
    struct tv_scheduler*    scheduler;
} tv_io_pool;


tv_io_pool* tv_io_pool_init(uint32_t max_threads, struct tv_scheduler* sched);

int tv_io_pool_submit(tv_io_pool* pool, struct tv_process* proc,
                       tv_ffi_func fn);

int tv_io_pool_submit_file(tv_io_pool* pool,
                            uint8_t op, uint8_t result_type, uint8_t status_type,
                            int fd, void* buf, uint32_t len, uint64_t offset,
                            uint64_t io_token, struct tv_worker* target_worker,
                            struct tv_runtime* rt, uint32_t pid,
                            uint64_t io_gen_snapshot);

void tv_io_pool_shutdown(tv_io_pool* pool);

#endif
