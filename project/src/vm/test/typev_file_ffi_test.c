
#include "../typev.h"
#include "../tvbc.h"
#include "../tvloader.h"
#include "../tvobj.h"
#include "../tv_runtime.h"
#include "../tv_process.h"
#include "../tv_io_platform.h"
#include "../tv_io_pool.h"
#include "../tcffi/tvffi_plugin.h"
#include "../tv_malloc.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <assert.h>
#include "tv_file.h"   /* tv_pwrite; and <io.h> for unlink */
#include "tv_compat.h"
#include <errno.h>
#include <fcntl.h>
#include <sys/stat.h>


#include "tcffi/tvffi_host.h"
extern const tvffi_plugin_library_desc* typev_ffi_open(const tvffi_host_api* host);

static void build_function(tv_loaded_function* fn,
                           const uint32_t* const_pool, uint16_t const_count,
                           const uint32_t* code, uint32_t code_count,
                           uint8_t num_params, uint8_t max_reg) {
    fn->name_index = 0xFFFF;
    fn->const_pool_slots = const_count;
    fn->code_size = code_count;
    fn->num_params = num_params;
    fn->num_returns = 1;
    fn->flags = 0;
    fn->max_reg = max_reg;

    uint32_t total = const_count + code_count;
    fn->memory = calloc(total, sizeof(uint32_t));
    assert(fn->memory);
    if (const_pool && const_count > 0)
        memcpy(fn->memory, const_pool, const_count * sizeof(uint32_t));
    memcpy(fn->memory + const_count, code, code_count * sizeof(uint32_t));
    fn->base = fn->memory + const_count;
}

static tv_loaded_program* create_program(uint16_t num_functions,
                                          uint16_t entry_func,
                                          uint16_t num_globals) {
    tv_loaded_program* prog = calloc(1, sizeof(tv_loaded_program));
    assert(prog);
    prog->version = TVBC_VERSION;
    prog->flags = 0;
    prog->num_strings = 0;
    prog->strings = NULL;
    prog->num_globals = num_globals;
    if (num_globals > 0) {
        prog->globals = calloc(num_globals, sizeof(tv_loaded_global));
        assert(prog->globals);
    }
    prog->num_structs = 0;
    prog->struct_shapes = NULL;
    prog->num_classes = 0;
    prog->class_shapes = NULL;
    prog->num_functions = num_functions;
    prog->functions = calloc(num_functions, sizeof(tv_loaded_function));
    assert(prog->functions);
    prog->entry_func_index = entry_func;
    prog->num_method_slots = 0;
    prog->num_method_names = 0;
    return prog;
}

static void free_program(tv_loaded_program* prog) {
    for (uint16_t i = 0; i < prog->num_functions; i++)
        free(prog->functions[i].memory);
    free(prog->functions);
    free(prog->globals);
    free(prog->strings);
    free(prog);
}

typedef struct test_env {
    tv_loaded_program* prog;
    tv_runtime         rt;
    tv_scheduler       sched;
} test_env;

static void test_env_init(test_env* env) {
    env->prog = create_program(1, 0, 0);
    uint32_t code[] = {
        make_ad(MOV_RI, 0, 0),
        make_ad(FS_RET, 0, 1),
    };
    build_function(&env->prog->functions[0], NULL, 0, code, 2, 0, 1);
    tv_runtime_init(&env->rt, env->prog, 256);
    memset(&env->sched, 0, sizeof(env->sched));
    env->sched.runtime = (struct tv_runtime*)&env->rt;
    tv_mutex_init(&env->sched.global_mutex);
    env->rt.scheduler = env->sched;
    tv_mutex_init(&env->rt.scheduler.global_mutex);   /* the copy gets its own lock, never a copied one */
}

static void test_env_destroy(test_env* env) {
    tv_process* p = env->rt.scheduler.global_head;
    while (p) {
        tv_process* next = p->sched_next;
        tv_process_destroy(&env->rt, NULL, p);
        p = next;
    }
    tv_mutex_destroy(&env->rt.scheduler.global_mutex);
    tv_mutex_destroy(&env->sched.global_mutex);
    tv_runtime_shutdown(&env->rt);
    free_program(env->prog);
}

static char temp_path[256];

/* /tmp does not exist on Windows, and getpid is spelled _getpid there. Both are
   scaffolding rather than anything under test, so they are local to this file. */
#if defined(_WIN32)
#include <process.h>
static const char* test_tmpdir(void) {
    static char dir[MAX_PATH];
    DWORD n = GetTempPathA((DWORD)sizeof dir, dir);
    if (n == 0 || n >= sizeof dir) return ".";
    if (n > 1 && dir[n - 1] == '\\') dir[n - 1] = '\0';
    return dir;
}
#define test_getpid() _getpid()
#else
static const char* test_tmpdir(void) { return "/tmp"; }
#define test_getpid() getpid()
#endif

static void make_temp_file(void) {
    snprintf(temp_path, sizeof(temp_path), "%s/typev_file_test_%d",
             test_tmpdir(), (int)test_getpid());
}


static int test_open_close(void) {
    printf("\n=== File FFI Test 1: Open + Close ===\n");

    const tvffi_plugin_library_desc* plugin = typev_ffi_open(tv_ffi_host_table());
    if (!plugin || plugin->num_methods < 9) {
        printf("  FAILED: missing file methods\n");
        return 1;
    }
    tv_ffi_func ffi_open  = plugin->methods[0].fn;
    tv_ffi_func ffi_close = plugin->methods[3].fn;

    test_env env;
    test_env_init(&env);
    tv_process* proc = tv_process_create(&env.rt, NULL, 0);
    tv_core* core = &proc->core;

    make_temp_file();

    tv_string* path_str = tv_string_new_copy(core, temp_path, strlen(temp_path));

    core->base[0].ptr = (uintptr_t)path_str;
    core->base[1].u32 = (uint32_t)(TV_FILE_CREATE | TV_FILE_WRONLY | TV_FILE_TRUNCATE);
    core->base[2].u32 = (uint32_t)0644;

    ffi_open(core, &core->base[0]);

#if TV_IO_COMPLETION_BASED
    assert(core->io_request_pending == 1);
    assert(core->io_req.op == TV_IO_OP_OPEN);
    assert(core->io_req.fd_kind == TV_FD_FILE);
#if defined(_WIN32)
    if (!(core->io_req.len & _O_NOINHERIT)) {
        printf("  FAILED: the open request lacks _O_NOINHERIT\n");
#else
    if (!(core->io_req.len & O_CLOEXEC)) {
        printf("  FAILED: the open request lacks O_CLOEXEC\n");
#endif
        return 1;
    }
    printf("  file_open correctly set io_request (async, Linux)\n");
    core->io_request_pending = 0;

    printf("  Skipping close test on completion-based platform\n");
#else
    assert(core->io_request_pending == 0);
    int32_t fd = core->base[0].i32;
    printf("  file_open returned fd=%d (sync)\n", fd);
    assert(fd >= 0);
#if !defined(_WIN32)
    if (!(fcntl(fd, F_GETFD) & FD_CLOEXEC)) {
        printf("  FAILED: the opened descriptor is not close-on-exec\n");
        return 1;
    }
#endif

    core->base[0].i64 = fd;
    ffi_close(core, &core->base[0]);
    int32_t close_rc = core->base[0].i32;
    printf("  file_close returned %d\n", close_rc);
    assert(close_rc == 0);
#endif

    unlink(temp_path);
    test_env_destroy(&env);
    printf("  PASSED\n");
    return 0;
}


static int test_stat(void) {
    printf("\n=== File FFI Test 2: file_stat ===\n");

    const tvffi_plugin_library_desc* plugin = typev_ffi_open(tv_ffi_host_table());
    tv_ffi_func ffi_stat = plugin->methods[5].fn;

    test_env env;
    test_env_init(&env);
    tv_process* proc = tv_process_create(&env.rt, NULL, 0);
    tv_core* core = &proc->core;

    make_temp_file();
    /* tv_open, not open: this suite exercises the file abstraction, and the raw
       call misses _O_BINARY and hands MSVC POSIX permission bits it does not use. */
    int fd = (int)tv_open(temp_path, O_CREAT | O_WRONLY | O_TRUNC, 0644);
    assert(fd >= 0);
    const char* data = "Hello, Type-V file IO!";
    ssize_t n = write(fd, data, strlen(data));
    assert(n == (ssize_t)strlen(data));
    tv_close((tv_fd_t)fd);

    fd = (int)tv_open(temp_path, O_RDONLY, 0);
    assert(fd >= 0);

    core->base[0].i64 = fd;
    ffi_stat(core, &core->base[0]);

    uint64_t size = core->base[0].u64;
    int64_t stat_rc = core->base[1].i64;
    printf("  file_stat returned size=%llu rc=%lld (expected %lu)\n",
           (unsigned long long)size, (long long)stat_rc, (unsigned long)strlen(data));
    assert(stat_rc == 0);
    assert(size == (uint64_t)strlen(data));

    tv_close((tv_fd_t)fd);
    unlink(temp_path);
    test_env_destroy(&env);
    printf("  PASSED\n");
    return 0;
}


static int test_write_io_request(void) {
    printf("\n=== File FFI Test 3: file_write io_request ===\n");

    const tvffi_plugin_library_desc* plugin = typev_ffi_open(tv_ffi_host_table());
    tv_ffi_func ffi_write = plugin->methods[2].fn;

    test_env env;
    test_env_init(&env);
    tv_process* proc = tv_process_create(&env.rt, NULL, 0);
    tv_core* core = &proc->core;

    uintptr_t arr_addr = tv_array_alloc(core, 0 );
    tv_array* arr = (tv_array*)arr_addr;
    arr->len = 16;
    arr->cap = 16;
    arr->esize = 1;
    arr->isptr = 0;
    arr->data = (uint8_t*)tv_arr_data_alloc(core->gc, 16);
    memcpy(arr->data, "test data 12345", 16);

    core->base[0].i64 = 42;
    core->base[1].ptr = arr_addr;
    core->base[2].u64 = 16;
    core->base[3].u64 = 100;

    ffi_write(core, &core->base[0]);

    int failed = 0;
    if (core->io_request_pending != 1) { printf("  FAILED: no request raised\n"); failed = 1; }
    if (core->io_req.op != TV_IO_OP_WRITE) { printf("  FAILED: op %u\n", core->io_req.op); failed = 1; }
    if (core->io_req.fd != 42) { printf("  FAILED: fd %d\n", core->io_req.fd); failed = 1; }
    if (core->io_req.buf != arr->data) { printf("  FAILED: buf mismatch\n"); failed = 1; }
    if (core->io_req.len != 16) { printf("  FAILED: len %u\n", core->io_req.len); failed = 1; }
    if (core->io_req.offset != 100) { printf("  FAILED: offset %llu\n",
        (unsigned long long)core->io_req.offset); failed = 1; }
    if (core->io_req.result_type != TV_IO_RES_I64) {
        printf("  FAILED: result_type %u, want I64 — the write result is a byte count\n",
               core->io_req.result_type);
        failed = 1;
    }
    if (core->io_req.fd_kind != TV_FD_FILE) { printf("  FAILED: fd_kind %u\n", core->io_req.fd_kind); failed = 1; }
    if (!failed) printf("  file_write correctly filled io_request\n");

    core->io_request_pending = 0;
    test_env_destroy(&env);
    if (!failed) printf("  PASSED\n");
    return failed;
}


static int test_read_io_request(void) {
    printf("\n=== File FFI Test 4: file_read io_request ===\n");

    const tvffi_plugin_library_desc* plugin = typev_ffi_open(tv_ffi_host_table());
    tv_ffi_func ffi_read = plugin->methods[1].fn;

    test_env env;
    test_env_init(&env);
    tv_process* proc = tv_process_create(&env.rt, NULL, 0);
    tv_core* core = &proc->core;

    uintptr_t arr_addr = tv_array_alloc(core, 0 );
    tv_array* arr = (tv_array*)arr_addr;
    arr->len = 32;
    arr->cap = 32;
    arr->esize = 1;
    arr->isptr = 0;
    arr->data = (uint8_t*)tv_arr_data_alloc(core->gc, 32);
    memset(arr->data, 0, 32);

    core->base[0].i64 = 7;
    core->base[1].ptr = arr_addr;
    core->base[2].u64 = 32;
    core->base[3].u64 = 0;

    ffi_read(core, &core->base[0]);

    int failed = 0;
    if (core->io_request_pending != 1) { printf("  FAILED: no request raised\n"); failed = 1; }
    if (core->io_req.op != TV_IO_OP_READ) { printf("  FAILED: op %u\n", core->io_req.op); failed = 1; }
    if (core->io_req.fd != 7) { printf("  FAILED: fd %d\n", core->io_req.fd); failed = 1; }
    if (core->io_req.buf != arr->data) { printf("  FAILED: buf mismatch\n"); failed = 1; }
    if (core->io_req.len != 32) { printf("  FAILED: len %u\n", core->io_req.len); failed = 1; }
    if (core->io_req.offset != 0) { printf("  FAILED: offset %llu\n",
        (unsigned long long)core->io_req.offset); failed = 1; }
    if (core->io_req.result_type != TV_IO_RES_I64) {
        printf("  FAILED: result_type %u, want I64 — the read result is a byte count\n",
               core->io_req.result_type);
        failed = 1;
    }
    if (core->io_req.fd_kind != TV_FD_FILE) { printf("  FAILED: fd_kind %u\n", core->io_req.fd_kind); failed = 1; }
    if (!failed) printf("  file_read correctly filled io_request\n");

    core->io_request_pending = 0;
    test_env_destroy(&env);
    if (!failed) printf("  PASSED\n");
    return failed;
}


static int test_fsync_io_request(void) {
    printf("\n=== File FFI Test 5: file_fsync io_request ===\n");

    const tvffi_plugin_library_desc* plugin = typev_ffi_open(tv_ffi_host_table());
    tv_ffi_func ffi_fsync = plugin->methods[4].fn;

    test_env env;
    test_env_init(&env);
    tv_process* proc = tv_process_create(&env.rt, NULL, 0);
    tv_core* core = &proc->core;

    core->base[0].i64 = 10;
    ffi_fsync(core, &core->base[0]);

    int failed = 0;
    if (core->io_request_pending != 1) { printf("  FAILED: no request raised\n"); failed = 1; }
    if (core->io_req.op != TV_IO_OP_FSYNC) { printf("  FAILED: op %u\n", core->io_req.op); failed = 1; }
    if (core->io_req.fd != 10) { printf("  FAILED: fd %d\n", core->io_req.fd); failed = 1; }
    if (core->io_req.fd_kind != TV_FD_FILE) { printf("  FAILED: fd_kind %u\n", core->io_req.fd_kind); failed = 1; }
    if (core->io_req.result_type != TV_IO_RES_I32) {
        printf("  FAILED: result_type %u, want I32\n", core->io_req.result_type);
        failed = 1;
    }
    if (!failed) printf("  file_fsync correctly filled io_request\n");

    core->io_request_pending = 0;
    test_env_destroy(&env);
    if (!failed) printf("  PASSED\n");
    return failed;
}


static int test_full_round_trip(void) {
    printf("\n=== File FFI Test 6: Full write+read round-trip via IO pool ===\n");

    make_temp_file();

    const char* test_data = "Type-V async file IO test data: 0123456789ABCDEF";
    size_t data_len = strlen(test_data);
    int fd = (int)tv_open(temp_path, O_CREAT | O_WRONLY | O_TRUNC, 0644);
    assert(fd >= 0);
    ssize_t nw = tv_pwrite((tv_fd_t)fd, test_data, data_len, 0);
    assert(nw == (ssize_t)data_len);
    tv_close((tv_fd_t)fd);

    tv_loaded_program* prog = create_program(1, 0, 0);
    uint32_t code[] = {
        make_ad(MOV_RI, 0, 0),
        make_ad(FS_RET, 0, 1),
    };
    build_function(&prog->functions[0], NULL, 0, code, 2, 0, 1);

    tv_runtime rt_storage;
    tv_runtime_init(&rt_storage, prog, 256);
    tv_runtime* rt = &rt_storage;

    tv_scheduler sched;
    memset(&sched, 0, sizeof(sched));
    sched.runtime = (struct tv_runtime*)rt;
    sched.num_workers = 1;
    tv_mutex_init(&sched.global_mutex);
    rt->scheduler = sched;

    tv_worker worker;
    memset(&worker, 0, sizeof(worker));
    worker.id = 0;
    worker.scheduler = &rt->scheduler;
    tv_deque_init(&worker.local_deque, 64);
    tv_io_backend_init(&worker.io, 0);
    rt->scheduler.workers = &worker;

    rt->io_pool = tv_io_pool_init(4, &rt->scheduler);

    tv_process* proc = tv_process_create(rt, NULL, 0);
    proc->current_worker_id = 0;

    fd = (int)tv_open(temp_path, O_RDONLY, 0);
    assert(fd >= 0);

    tv_core* core = &proc->core;
    uintptr_t arr_addr = tv_array_alloc(core, 0 );
    tv_array* arr = (tv_array*)arr_addr;
    arr->len = 64;
    arr->cap = 64;
    arr->esize = 1;
    arr->isptr = 0;
    arr->data = (uint8_t*)tv_arr_data_alloc(core->gc, 64);
    memset(arr->data, 0, 64);

    tv_io_request req = {0};
    req.op = TV_IO_OP_READ;
    req.fd = fd;
    req.buf = arr->data;
    req.len = (uint32_t)data_len;
    req.offset = 0;
    req.result_type = TV_IO_RES_I32;
    req.status_type = 0xFF;
    req.fd_kind = TV_FD_FILE;

    tv_ps_dispatch(&proc->packed_state);
    int rc = tv_io_submit(&worker, proc, &req);
    assert(rc == 0);
    printf("  Submitted file read to IO pool\n");

    tv_io_flush(&worker);

    int attempts = 0;
    while (attempts < 1000) {
        int woken = tv_io_drain(&worker);
        if (woken > 0) break;
        tv_sleep_us(1000);
        attempts++;
    }

    uint8_t state = ps_state(tv_ps_load(&proc->packed_state));
    if (state != TV_PROC_READY) {
        printf("  FAILED: process not READY after drain (state=%u, attempts=%d)\n",
               state, attempts);
        goto cleanup;
    }
    printf("  IO pool completed, process woken after %d ms\n", attempts);

    int32_t bytes_read = core->base[0].i32;
    printf("  Read %d bytes (expected %lu)\n", bytes_read, (unsigned long)data_len);

    if (bytes_read != (int32_t)data_len) {
        printf("  FAILED: bytes_read mismatch\n");
        goto cleanup;
    }

    if (memcmp(arr->data, test_data, data_len) != 0) {
        printf("  FAILED: data mismatch\n");
        arr->data[data_len] = '\0';
        printf("  Got: '%s'\n", (char*)arr->data);
        printf("  Expected: '%s'\n", test_data);
        goto cleanup;
    }
    printf("  Data verified: '%.*s'\n", (int)data_len, (char*)arr->data);

    tv_close((tv_fd_t)fd);
    tv_io_pool_shutdown(rt->io_pool);
    tv_io_backend_destroy(&worker.io);
    tv_deque_destroy(&worker.local_deque);
    tv_process_destroy(rt, NULL, proc);
    tv_mutex_destroy(&sched.global_mutex);
    tv_runtime_shutdown(rt);
    free_program(prog);
    unlink(temp_path);
    printf("  PASSED\n");
    return 0;

cleanup:
    tv_close((tv_fd_t)fd);
    tv_io_pool_shutdown(rt->io_pool);
    tv_io_backend_destroy(&worker.io);
    tv_deque_destroy(&worker.local_deque);
    tv_process_destroy(rt, NULL, proc);
    tv_mutex_destroy(&sched.global_mutex);
    tv_runtime_shutdown(rt);
    free_program(prog);
    unlink(temp_path);
    return 1;
}


static int test_sequential_requests(void) {
    printf("\n=== File FFI Test 7: Sequential requests and seek ===\n");
    const tvffi_plugin_library_desc* plugin = typev_ffi_open(tv_ffi_host_table());
    const char* names[] = { "file_read_next", "file_write_next", "file_seek" };
    const uint8_t arity[] = { 4, 5, 3 };
    for (unsigned i = 0; i < 3; i++) {
        const tvffi_plugin_method_desc* m = &plugin->methods[6 + i];
        if (m->ordinal != 6 + i || strcmp(m->signature.name, names[i]) ||
            m->signature.num_args != arity[i] || m->signature.num_rets != 1) {
            printf("  FAILED: signature for %s\n", names[i]);
            return 1;
        }
    }

    test_env env;
    test_env_init(&env);
    tv_process* proc = tv_process_create(&env.rt, NULL, 0);
    tv_core* core = &proc->core;
    int failed = 0;
    uint8_t bytes[7] = {0};
    tv_array arr = {0};
    arr.data = bytes;
    arr.len = arr.cap = sizeof(bytes);
    arr.esize = 1;
    tv_reg args[5] = {0};
    args[0].i64 = 42;
    args[1].ptr = (uintptr_t)&arr;
    args[2].u64 = 3;
    args[3].u64 = UINT64_MAX;
    args[4].u64 = 1;
    for (unsigned i = 0; i < 2; i++) {
        core->io_request_pending = 0;
        plugin->methods[6 + i].fn(core, args);
        const tv_io_request* req = &core->io_req;
        if (!core->io_request_pending || req->fd != 42 || req->fd_kind != TV_FD_FILE ||
            req->op != (i ? TV_IO_OP_WRITE_NEXT : TV_IO_OP_READ_NEXT) ||
            req->result_type != TV_IO_RES_I64 || req->buf != bytes + 3 || req->len != 4 ||
            req->offset != i) {
            printf("  FAILED: sequential buffer range for %s\n", names[i]);
            failed = 1;
        }
    }
    core->io_request_pending = 0;
    make_temp_file();
    int fd = (int)tv_open(temp_path, O_CREAT | O_RDWR | O_TRUNC, 0644);
    args[0].i64 = fd;
    args[1].i64 = 3;
    args[2].u64 = 0;
    plugin->methods[8].fn(core, args);
    if (fd < 0 || core->io_request_pending || args[0].i64 != 3 || tv_seek(fd, 0, SEEK_CUR) != 3) {
        printf("  FAILED: inline seek did not change the descriptor position\n");
        failed = 1;
    }
    if (fd >= 0) tv_close(fd);
    unlink(temp_path);
    test_env_destroy(&env);
    if (!failed) printf("  PASSED\n");
    return failed;
}

int main(void) {
    /* Unbuffered: this suite writes real files, and a fault before the first
       flush otherwise leaves nothing to say where it got to. */
    setvbuf(stdout, NULL, _IONBF, 0);
    printf("============================================\n");
    printf("   Type-V File FFI Integration Tests (T24)\n");
    printf("============================================\n");

    int failures = 0;
    if (test_open_close()) return 1;
    failures += test_stat();
    failures += test_write_io_request();
    failures += test_read_io_request();
    failures += test_fsync_io_request();
    failures += test_full_round_trip();
    failures += test_sequential_requests();

    printf("\n============================================\n");
    if (failures == 0) {
        printf("All file FFI tests PASSED!\n");
    } else {
        printf("SOME TESTS FAILED (%d failures)\n", failures);
    }
    printf("============================================\n");
    return failures;
}
