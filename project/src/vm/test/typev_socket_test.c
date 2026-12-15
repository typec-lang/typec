
#include "../typev.h"
#include "../tvbc.h"
#include "../tvloader.h"
#include "../tv_runtime.h"
#include "../tv_process.h"
#include "../tvobj.h"
#include "../tcffi/tvffi_plugin.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <assert.h>
#include "tv_compat.h"
#include <stdatomic.h>
#include "tv_thread.h"
#include "tv_sock.h"
#include <fcntl.h>
#include <errno.h>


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

static int create_server_socket(uint16_t* out_port) {
    int fd = socket(AF_INET, SOCK_STREAM, 0);
    assert(fd >= 0);

    int opt = 1;
    tv_sock_setopt((tv_fd_t)fd, SOL_SOCKET, SO_REUSEADDR, &opt, sizeof(opt));

    tv_sock_set_nonblocking((tv_fd_t)fd, 1);

    struct sockaddr_in addr;
    memset(&addr, 0, sizeof(addr));
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    addr.sin_port = 0;

    int rc = bind(fd, (struct sockaddr*)&addr, sizeof(addr));
    assert(rc == 0);

    socklen_t addr_len = sizeof(addr);
    getsockname(fd, (struct sockaddr*)&addr, &addr_len);
    *out_port = ntohs(addr.sin_port);

    rc = listen(fd, 8);
    assert(rc == 0);

    return fd;
}


static int test_socket_creation(void) {
    printf("\n=== Socket Test 1: non-blocking sockets do not block ===\n");

    /* Assert the behaviour, not the bookkeeping. This used to set O_NONBLOCK and
       then read the flag back with F_GETFL, which Windows cannot do at all --
       FIONBIO is write-only. What the test actually cares about is that the
       socket does not block, and that is directly checkable on both platforms
       with no platform arm: a recv on a freshly connected pair with nothing sent
       must fail with a would-block error rather than wait.

       Stronger than the read-back on both platforms, because it tests the
       property rather than the record of it. And the failure mode is right --
       if non-blocking silently did not take, the recv blocks, the harness kills
       the test at TV_TEST_TIMEOUT and reports TIMED OUT, rather than passing on
       a weaker claim.

       The checks below are explicit ifs rather than assert, because a Release
       build defines NDEBUG and assert expands to nothing -- including the call
       inside it, which would leave the socket blocking. */
    tv_fd_t pair[2];
    if (tv_socketpair(pair) != 0) {
        printf("  FAILED: socketpair\n");
        return 1;
    }
    if (tv_sock_set_nonblocking(pair[0], 1) != 0) {
        printf("  FAILED: could not set non-blocking\n");
        tv_sock_close(pair[0]);
        tv_sock_close(pair[1]);
        return 1;
    }

    char probe;
    long n = tv_sock_recv(pair[0], &probe, 1);
    if (n >= 0 || !tv_sock_would_block(tv_sock_errno())) {
        printf("  FAILED: recv on an empty non-blocking socket did not report would-block\n");
        tv_sock_close(pair[0]);
        tv_sock_close(pair[1]);
        return 1;
    }
    printf("  recv on an empty non-blocking socket reported would-block\n");

    tv_sock_close(pair[0]);
    tv_sock_close(pair[1]);
    printf("  PASSED\n");
    return 0;
}


static int test_accept_eagain(void) {
    printf("\n=== Socket Test 2: Non-blocking accept returns EAGAIN ===\n");

    uint16_t port;
    int server_fd = create_server_socket(&port);
    printf("  Server listening on port %u\n", port);

    struct sockaddr_in client_addr;
    socklen_t addr_len = sizeof(client_addr);
    int client_fd = accept(server_fd, (struct sockaddr*)&client_addr, &addr_len);
    /* Explicit ifs, not assert: NDEBUG is on in a Release build. And the error
       comes from tv_sock_errno, because Winsock does not set errno at all --
       reading errno here would have tested an untouched variable. */
    if (client_fd >= 0) {
        printf("  FAILED: accept on an empty listener returned a connection\n");
        tv_sock_close((tv_fd_t)client_fd);
        tv_sock_close((tv_fd_t)server_fd);
        return 1;
    }
    if (!tv_sock_would_block(tv_sock_errno())) {
        printf("  FAILED: accept failed with something other than would-block\n");
        tv_sock_close((tv_fd_t)server_fd);
        return 1;
    }
    printf("  accept() correctly returned EAGAIN\n");

    tv_sock_close((tv_fd_t)server_fd);
    printf("  PASSED\n");
    return 0;
}


#include "tcffi/tvffi_host.h"
extern const tvffi_plugin_library_desc* typev_ffi_open(const tvffi_host_api* host);

/* The plugin is linked into this test rather than dlopened, so the test plays
   the host and hands over the same vtable tvffi.c would. */
static const tvffi_host_api test_host = {
    TVFFI_HOST_ABI_VERSION, 0,
    tv_gc_alloc_nogc, tv_gc_calloc_nogc,
    tvgc_register_finalizer, tv_io_release_bufring_array,
    tv_io_attach, tv_ffi_fail, tv_ffi_struct_new, tv_gc_write_barrier_ptr_fn,
};

static int test_io_aware_ffi_accept(void) {
    printf("\n=== Socket Test 3: IO-aware FFI accept ===\n");

    const tvffi_plugin_library_desc* plugin = typev_ffi_open(&test_host);
    assert(plugin);
    assert(plugin->num_methods >= 4);
    tv_ffi_func ffi_accept = plugin->methods[3].fn;
    assert(ffi_accept);

    test_env env;
    test_env_init(&env);

    uint16_t port;
    int server_fd = create_server_socket(&port);
    printf("  Server fd=%d on port %u\n", server_fd, port);

    tv_process* proc = tv_process_create(&env.rt, NULL, 0);
    tv_core* core = &proc->core;
    core->scheduler = (struct tv_scheduler*)&env.rt.scheduler;

    core->base[0].u32 = (uint32_t)(int32_t)server_fd;

    ffi_accept(core, &core->base[0]);

    assert(core->io_request_pending == 1);
    assert(core->io_req.fd == server_fd);
    assert(core->io_req.op == TV_IO_OP_ACCEPT);
    assert(core->io_req.fd_kind == TV_FD_SOCKET);
    printf("  FFI accept correctly requested IO wait on EAGAIN\n");

    int32_t peeked_fd = core->base[0].i32;
    assert(peeked_fd == server_fd);
    printf("  Register preserved for retry (fd=%d)\n", peeked_fd);

    core->io_request_pending = 0;

    int client_sock = socket(AF_INET, SOCK_STREAM, 0);
    struct sockaddr_in addr;
    memset(&addr, 0, sizeof(addr));
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    addr.sin_port = htons(port);
    int rc = connect(client_sock, (struct sockaddr*)&addr, sizeof(addr));
    assert(rc == 0);

    tv_sleep_us(10000);

    core->base[0].u32 = (uint32_t)(int32_t)server_fd;
    ffi_accept(core, &core->base[0]);

    assert(core->io_request_pending == 0);
    printf("  FFI accept succeeded on retry (no IO wait)\n");

    int32_t accepted_fd = core->base[0].i32;
    printf("  Accepted client fd=%d\n", accepted_fd);
    assert(accepted_fd >= 0);
#if !defined(_WIN32)
    if (!(fcntl(accepted_fd, F_GETFD) & FD_CLOEXEC)) {
        printf("  FAILED: the accepted descriptor is not close-on-exec\n");
        return 1;
    }
#endif

    tv_sock_close((tv_fd_t)accepted_fd);
    tv_sock_close((tv_fd_t)client_sock);
    tv_sock_close((tv_fd_t)server_fd);
    test_env_destroy(&env);

    printf("  PASSED\n");
    return 0;
}


static int test_io_aware_ffi_read_send(void) {
    printf("\n=== Socket Test 4: IO-aware FFI fused read-send ===\n");

    const tvffi_plugin_library_desc* plugin = typev_ffi_open(&test_host);
    assert(plugin && plugin->num_methods >= 21);
    tv_ffi_func ffi_read_send = plugin->methods[20].fn;
    assert(ffi_read_send);

    test_env env;
    test_env_init(&env);
    int failed = 0;

    tv_fd_t sv[2];
    int rc = tv_socketpair(sv);
    assert(rc == 0);
    tv_sock_set_nonblocking(sv[0], 1);

    tv_process* proc = tv_process_create(&env.rt, NULL, 0);
    tv_core* core = &proc->core;
    core->scheduler = (struct tv_scheduler*)&env.rt.scheduler;

    uintptr_t rb_addr = tv_array_alloc(core, 0);
    tv_array* rb = (tv_array*)rb_addr;
    rb->len = 64; rb->cap = 64; rb->esize = 1; rb->isptr = 0;
    rb->data = (uint8_t*)tv_arr_data_alloc(core->gc, 64);
    memset(rb->data, 0, 64);

    uintptr_t sb_addr = tv_array_alloc(core, 0);
    tv_array* sb = (tv_array*)sb_addr;
    sb->len = 8; sb->cap = 8; sb->esize = 1; sb->isptr = 0;
    sb->data = (uint8_t*)tv_arr_data_alloc(core->gc, 8);
    memcpy(sb->data, "response", 8);

    core->base[0].u32 = (uint32_t)(int32_t)sv[0];
    core->base[1].ptr = rb_addr;
    core->base[2].u64 = 64;
    core->base[3].ptr = sb_addr;
    core->base[4].u64 = 8;

    ffi_read_send(core, &core->base[0]);

    if (core->io_request_pending != 1) {
        printf("  FAILED: an empty socket did not raise the IO wait\n");
        failed = 1;
    }
    if (!failed && core->io_req.op != TV_IO_OP_RECV_SEND_LINKED) {
        printf("  FAILED: op %u\n", core->io_req.op);
        failed = 1;
    }
    if (!failed && core->io_req.fd != sv[0]) {
        printf("  FAILED: fd %d\n", core->io_req.fd);
        failed = 1;
    }
    if (!failed && core->base[0].i32 != sv[0]) {
        printf("  FAILED: the fd register was not preserved for the retry\n");
        failed = 1;
    }
    if (!failed) printf("  Fused call requested IO wait on EAGAIN, registers preserved\n");

    core->io_request_pending = 0;

    tv_sock_send(sv[1], "ping", 4);
    tv_sleep_us(5000);

    core->base[0].u32 = (uint32_t)(int32_t)sv[0];
    core->base[1].ptr = rb_addr;
    core->base[2].u64 = 64;
    core->base[3].ptr = sb_addr;
    core->base[4].u64 = 8;
    ffi_read_send(core, &core->base[0]);

#if TV_IO_HAS_IOCP
    /* The completion port never reads inline: data waiting still raises the pair. */
    if (!failed && (core->io_request_pending != 1
                    || core->io_req.op != TV_IO_OP_RECV_SEND_LINKED)) {
        printf("  FAILED: with data waiting, the call did not raise the linked pair\n");
        failed = 1;
    }
    if (!failed) printf("  Completion port: data waiting still goes through the port\n");
    core->io_request_pending = 0;
    tv_sock_close(sv[0]);
    tv_sock_close(sv[1]);
    test_env_destroy(&env);
    if (!failed) printf("  PASSED\n");
    return failed;
#endif

    if (core->io_request_pending != 0) {
        printf("  FAILED: the retry raised another wait\n");
        failed = 1;
    }
    if (!failed && core->base[0].i64 != 4) {
        printf("  FAILED: the retry returned %lld, want the 4 bytes received\n",
               (long long)core->base[0].i64);
        failed = 1;
    }
    if (!failed && memcmp(rb->data, "ping", 4) != 0) {
        printf("  FAILED: the request bytes were not read\n");
        failed = 1;
    }

    char echo[16] = {0};
    /* recv, not read: the CRT read cannot take a SOCKET. */
    long got = tv_sock_recv(sv[1], echo, (int)sizeof(echo));
    if (!failed && (got != 8 || memcmp(echo, "response", 8) != 0)) {
        printf("  FAILED: the send half did not run (got %ld)\n", got);
        failed = 1;
    }
    if (!failed) printf("  Retry completed read-then-send: 4 bytes in, response out\n");

    tv_sock_close(sv[0]);
    tv_sock_close(sv[1]);
    test_env_destroy(&env);

    if (!failed) printf("  PASSED\n");
    return failed;
}


int main(void) {
    printf("=== Type-V Socket + IO Integration Tests ===\n");

    int failures = 0;
    failures += test_socket_creation();
    failures += test_accept_eagain();
    failures += test_io_aware_ffi_accept();
    failures += test_io_aware_ffi_read_send();

    printf("\n=== Socket Tests: %s (%d failures) ===\n",
           failures ? "SOME FAILED" : "ALL PASSED", failures);
    return failures;
}
