#if defined(__linux__) && !defined(_GNU_SOURCE)
#define _GNU_SOURCE 1
#endif

#include <stdio.h>

#if (defined(__APPLE__) && defined(__aarch64__)) || (defined(__linux__) && (defined(__x86_64__) || defined(__aarch64__)))
#include <errno.h>
#include <pthread.h>
#include <signal.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <sys/wait.h>
#include <unistd.h>
#include "tv_compat.h"
#include "tv_malloc.h"

#if defined(__SANITIZE_ADDRESS__) || TV_HAS_FEATURE(address_sanitizer)
const char* __asan_default_options(void) { return "use_sigaltstack=0"; }
#endif
#if defined(__SANITIZE_THREAD__) || TV_HAS_FEATURE(thread_sanitizer)
const char* __tsan_default_options(void) { return "use_sigaltstack=0"; }
#endif

#define CHECK(c) do { if (!(c)) { \
    fprintf(stderr, "null stack: %s:%d: %s\n", __FILE__, __LINE__, #c); \
    exit(1); \
} } while (0)

static _Atomic unsigned allocations, releases;
static _Atomic(void*) owned_mem;
static _Atomic size_t owned_size;
static _Thread_local int fail_query, fail_install, fail_disable, fail_set, fail_clear;
static _Thread_local int pretend_active, pretend_header_overlap;
static int fail_key, fail_exit;

static void* test_malloc(size_t n) {
    void* p = tv_xmalloc(n);
    CHECK(!owned_mem);
    owned_mem = p;
    owned_size = n;
    atomic_fetch_add(&allocations, 1);
    return p;
}

static void test_free(void* p) {
    CHECK(p == owned_mem);
    stack_t cur;
    CHECK(sigaltstack(NULL, &cur) == 0);
    if (!(cur.ss_flags & SS_DISABLE)) {
        uintptr_t base = (uintptr_t)p, current = (uintptr_t)cur.ss_sp;
        CHECK(base <= current ? current - base >= owned_size : base - current >= cur.ss_size);
    }
    owned_mem = NULL;
    atomic_fetch_add(&releases, 1);
    TV_FREE(p);
}

static int test_sigaltstack(const stack_t* ss, stack_t* old) {
    int* fail = !ss ? &fail_query : (ss->ss_flags & SS_DISABLE) ? &fail_disable : &fail_install;
    if (*fail) { --*fail; errno = EINVAL; return -1; }
    int rc = sigaltstack(ss, old);
    if (rc == 0 && old && pretend_active) old->ss_flags |= SS_ONSTACK;
    if (rc == 0 && old && pretend_header_overlap) {
        old->ss_size = (uintptr_t)old->ss_sp - (uintptr_t)owned_mem;
        old->ss_sp = owned_mem;
    }
    return rc;
}

static int test_key_create(pthread_key_t* key, void (*destroy)(void*)) {
    return fail_key ? EAGAIN : pthread_key_create(key, destroy);
}

static int test_setspecific(pthread_key_t key, const void* p) {
    int* fail = p ? &fail_set : &fail_clear;
    if (*fail) { --*fail; return ENOMEM; }
    return pthread_setspecific(key, p);
}

static int test_atexit(void (*fn)(void)) {
    return fail_exit ? -1 : atexit(fn);
}

/* Compile the real implementation with test-only operating-system failures. */
#undef TV_MALLOC
#undef TV_FREE
#define TV_MALLOC test_malloc
#define TV_FREE test_free
#define sigaltstack test_sigaltstack
#define pthread_key_create test_key_create
#define pthread_setspecific test_setspecific
#define atexit test_atexit
#include "../vm_asm.c"
#undef sigaltstack
#undef pthread_key_create
#undef pthread_setspecific
#undef atexit
#undef TV_MALLOC
#undef TV_FREE

static stack_t stack_now(void) {
    stack_t ss;
    CHECK(sigaltstack(NULL, &ss) == 0);
    return ss;
}

static void disable_stack(void) {
    stack_t ss = stack_now();
    ss.ss_flags = SS_DISABLE;
    CHECK(sigaltstack(&ss, NULL) == 0);
}

static void check_balanced(void) {
    CHECK(atomic_load(&allocations) == atomic_load(&releases));
    CHECK(!owned_mem);
}

static void release_owned(void) {
    tv_null_stack_at_exit();
    g_tls_null_armed = 0;
    CHECK(stack_now().ss_flags & SS_DISABLE);
    check_balanced();
}

static void test_repeated_init(void) {
    unsigned before = atomic_load(&allocations);
    tv_null_trap_thread_init();
    stack_t first = stack_now();
    CHECK(!(first.ss_flags & SS_DISABLE));
    CHECK(first.ss_sp == ((tv_null_stack*)owned_mem)->data);
    for (int i = 0; i < 20; ++i) tv_null_trap_thread_init();
    CHECK(stack_now().ss_sp == first.ss_sp);
    CHECK(atomic_load(&allocations) == before + 1);
    release_owned();
}

static void test_borrowed(void) {
    size_t size = (size_t)SIGSTKSZ;
    if (size < 65536) size = 65536;
    void* host = malloc(size);
    CHECK(host);
    stack_t ss = { .ss_sp = host, .ss_size = size };
    CHECK(sigaltstack(&ss, NULL) == 0);
    unsigned before = atomic_load(&allocations);
    tv_null_trap_thread_init();
    tv_null_stack_at_exit();
    g_tls_null_armed = 0;
    CHECK(stack_now().ss_sp == host);
    CHECK(atomic_load(&allocations) == before);
    disable_stack();
    free(host);
    g_tls_null_armed = 0;
    check_balanced();
}

static void test_replaced(void) {
    tv_null_trap_thread_init();
    stack_t own = stack_now();
    void* host = malloc(own.ss_size);
    CHECK(host);
    stack_t replacement = { .ss_sp = host, .ss_size = own.ss_size };
    CHECK(sigaltstack(&replacement, NULL) == 0);
    tv_null_stack_at_exit();
    g_tls_null_armed = 0;
    CHECK(stack_now().ss_sp == host);
    check_balanced();
    disable_stack();
    free(host);
}

static void test_failed_init(void) {
    unsigned before = atomic_load(&allocations);
    fail_query = 1;
    tv_null_trap_thread_init();
    CHECK(!g_tls_null_armed && !owned_mem);
    CHECK(atomic_load(&allocations) == before);
    fail_set = 1;
    tv_null_trap_thread_init();
    CHECK(!g_tls_null_armed && !pthread_getspecific(g_null_stack_key));
    check_balanced();
    before = atomic_load(&allocations);
    fail_install = 2;
    tv_null_trap_thread_init();
    void* pending = owned_mem;
    CHECK(pending && !g_tls_null_armed);
    CHECK(stack_now().ss_flags & SS_DISABLE);
    tv_null_trap_thread_init();
    CHECK(owned_mem == pending && !g_tls_null_armed);
    tv_null_trap_thread_init();
    CHECK(stack_now().ss_sp == ((tv_null_stack*)pending)->data && g_tls_null_armed);
    CHECK(atomic_load(&allocations) == before + 1);
    release_owned();
}

static void test_host_after_failure(void) {
    fail_install = 1;
    tv_null_trap_thread_init();
    CHECK(owned_mem && !g_tls_null_armed);
    void* host = malloc(((tv_null_stack*)owned_mem)->size);
    CHECK(host);
    stack_t ss = { .ss_sp = host, .ss_size = ((tv_null_stack*)owned_mem)->size };
    CHECK(sigaltstack(&ss, NULL) == 0);
    tv_null_trap_thread_init();
    CHECK(g_tls_null_armed && stack_now().ss_sp == host);
    tv_null_stack_at_exit();
    g_tls_null_armed = 0;
    CHECK(stack_now().ss_sp == host);
    check_balanced();
    disable_stack();
    free(host);
}

static void test_refused_cleanup(void) {
    tv_null_trap_thread_init();
    stack_t own = stack_now();
    unsigned before = atomic_load(&releases);
    fail_query = 1;
    tv_null_stack_destroy(owned_mem);
    CHECK(atomic_load(&releases) == before);
    fail_disable = 1;
    tv_null_stack_destroy(owned_mem);
    CHECK(atomic_load(&releases) == before);
    pretend_active = 1;
    tv_null_stack_destroy(owned_mem);
    pretend_active = 0;
    CHECK(atomic_load(&releases) == before);
    stack_t overlap = { .ss_sp = (char*)own.ss_sp + 16, .ss_size = own.ss_size - 16 };
    CHECK(sigaltstack(&overlap, NULL) == 0);
    tv_null_stack_destroy(owned_mem);
    CHECK(atomic_load(&releases) == before);
    CHECK(stack_now().ss_sp == overlap.ss_sp);
    CHECK(sigaltstack(&own, NULL) == 0);
    pretend_header_overlap = 1;
    tv_null_stack_destroy(owned_mem);
    pretend_header_overlap = 0;
    CHECK(atomic_load(&releases) == before);
    fail_clear = 1;
    tv_null_stack_at_exit();
    CHECK(pthread_getspecific(g_null_stack_key) == owned_mem);
    CHECK(atomic_load(&releases) == before);
    release_owned();
}

static void* worker(void* borrowed) {
    if (borrowed) {
        stack_t ss = { .ss_sp = borrowed, .ss_size = 262144 };
        CHECK(sigaltstack(&ss, NULL) == 0);
    }
    tv_null_trap_thread_init();
    if (borrowed) CHECK(stack_now().ss_sp == borrowed);
    else CHECK(stack_now().ss_sp == ((tv_null_stack*)owned_mem)->data);
    return NULL;
}

static void test_worker_exit(void) {
    pthread_t thread;
    unsigned before = atomic_load(&allocations);
    CHECK(pthread_create(&thread, NULL, worker, NULL) == 0);
    CHECK(pthread_join(thread, NULL) == 0);
    CHECK(atomic_load(&allocations) == before + 1);
    check_balanced();
    void* host = malloc(262144);
    CHECK(host);
    before = atomic_load(&allocations);
    CHECK(pthread_create(&thread, NULL, worker, host) == 0);
    CHECK(pthread_join(thread, NULL) == 0);
    CHECK(atomic_load(&allocations) == before);
    memset(host, 0xa5, 262144);
    free(host);
}

static void main_exit_check(void) {
    CHECK(stack_now().ss_flags & SS_DISABLE);
    check_balanced();
}

static int child_mode(const char* mode) {
    if (!strcmp(mode, "main-exit")) {
        CHECK(atexit(main_exit_check) == 0);
        tv_null_trap_thread_init();
        CHECK(owned_mem && g_tls_null_armed);
        return 0;
    }
    fail_key = !strcmp(mode, "key-failure");
    fail_exit = !strcmp(mode, "exit-failure");
    CHECK(fail_key || fail_exit);
    tv_null_trap_thread_init();
    tv_null_trap_thread_init();
    CHECK(!g_null_stack_key_ready && !g_tls_null_armed);
    CHECK(stack_now().ss_flags & SS_DISABLE);
    check_balanced();
    return 0;
}

static void subprocess(const char* executable, const char* mode) {
    pid_t pid = fork();
    CHECK(pid >= 0);
    if (!pid) {
        execlp(executable, executable, mode, (char*)NULL);
        _exit(127);
    }
    int status;
    pid_t waited;
    do { waited = waitpid(pid, &status, 0); } while (waited < 0 && errno == EINTR);
    CHECK(waited == pid);
    CHECK(WIFEXITED(status) && WEXITSTATUS(status) == 0);
}

int main(int argc, char** argv) {
    CHECK(stack_now().ss_flags & SS_DISABLE);
    if (argc == 2) return child_mode(argv[1]);
    subprocess(argv[0], "key-failure");
    subprocess(argv[0], "exit-failure");
    subprocess(argv[0], "main-exit");
    test_repeated_init();
    test_borrowed();
    test_replaced();
    test_failed_init();
    test_host_after_failure();
    test_refused_cleanup();
    test_worker_exit();
    check_balanced();
    puts("null stack ownership and failure tests passed");
    return 0;
}
#else
int main(void) {
    puts("SKIP: POSIX null-stack implementation is unavailable on this platform");
    return 0;
}
#endif
