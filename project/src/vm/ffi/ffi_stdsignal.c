
#include "tvapi.h"
#include "../tv_ffi_raw.h"
#include "../tcffi/tvffi_desc.h"

#include <stdlib.h>
#include <string.h>
#include <errno.h>

#define TV_SIG_HUP   1
#define TV_SIG_INT   2
#define TV_SIG_TERM  15
#define TV_SIG_USR1  10
#define TV_SIG_USR2  12

#define TV_SIG_MASK ((1u << TV_SIG_HUP) | (1u << TV_SIG_INT) | (1u << TV_SIG_TERM) | \
                     (1u << TV_SIG_USR1) | (1u << TV_SIG_USR2))
#define TV_SIG_GENERATION (UINT64_C(1) << 16)

static uint64_t generation(uint64_t route) {
    return route & ~(TV_SIG_GENERATION - 1);
}

#if !defined(_WIN32)

#include <signal.h>
#include <unistd.h>
#include <fcntl.h>
#include <poll.h>
#include <pthread.h>
#include <stdatomic.h>

typedef struct {
    int rd, wr, error;
} signal_queue;

static signal_queue s_raw, s_subscription;
static pthread_once_t s_pipe_once = PTHREAD_ONCE_INIT;
static atomic_ullong s_route = 0;
_Static_assert(ATOMIC_LLONG_LOCK_FREE == 2, "signal routing must be lock-free");

static uint64_t get_route(void) {
    return atomic_load_explicit(&s_route, memory_order_acquire);
}

static void set_route(uint64_t route) {
    atomic_store_explicit(&s_route, route, memory_order_release);
}

static void queue_init(signal_queue *q) {
    int fds[2];
    if (pipe(fds) != 0) {
        q->error = -errno;
        return;
    }
    for (int i = 0; i < 2; i++) {
        int flags = fcntl(fds[i], F_GETFL);
        if (flags < 0 || fcntl(fds[i], F_SETFL, flags | O_NONBLOCK) < 0 ||
            fcntl(fds[i], F_SETFD, FD_CLOEXEC) < 0) {
            q->error = -errno;
            close(fds[0]);
            close(fds[1]);
            return;
        }
    }
    q->rd = fds[0];
    q->wr = fds[1];
}

static void pipe_init_once(void) {
    queue_init(&s_raw);
    queue_init(&s_subscription);
}

static int ensure_queue(signal_queue *q) {
    pthread_once(&s_pipe_once, pipe_init_once);
    return q->error;
}

static int reset_subscription_queue(void) {
    uint64_t entries[128];
    for (;;) {
        ssize_t n = read(s_subscription.rd, entries, sizeof(entries));
        if (n > 0 || (n < 0 && errno == EINTR)) continue;
        if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) return 0;
        return n == 0 ? -EIO : -errno;
    }
}

static int queue_push(signal_queue *q, uint64_t entry) {
    uint8_t id = (uint8_t)entry;
    const void *buf = q == &s_raw ? (const void *)&id : (const void *)&entry;
    size_t size = q == &s_raw ? sizeof(id) : sizeof(entry);
    ssize_t n;
    do { n = write(q->wr, buf, size); } while (n < 0 && errno == EINTR);
    return n == (ssize_t)size ? 0 : (n < 0 ? -errno : -EIO);
}

static int queue_take(signal_queue *q) {
    uint64_t entry;
    uint8_t id;
    void *buf = q == &s_raw ? (void *)&id : (void *)&entry;
    size_t size = q == &s_raw ? sizeof(id) : sizeof(entry);
    ssize_t n;
    do { n = read(q->rd, buf, size); } while (n < 0 && errno == EINTR);
    if (n < 0 && errno == EWOULDBLOCK) return -EAGAIN;
    if (n != (ssize_t)size) return n < 0 ? -errno : -EIO;
    if (q == &s_raw) return id;
    return generation(entry) == generation(get_route()) ? (uint8_t)entry : 0;
}

static int tv_to_posix(int tv_sig) {
    switch (tv_sig) {
        case TV_SIG_INT:  return SIGINT;
        case TV_SIG_TERM: return SIGTERM;
        case TV_SIG_HUP:  return SIGHUP;
        case TV_SIG_USR1: return SIGUSR1;
        case TV_SIG_USR2: return SIGUSR2;
        default:          return -1;
    }
}

static int posix_to_tv(int sig) {
    switch (sig) {
        case SIGINT:  return TV_SIG_INT;
        case SIGTERM: return TV_SIG_TERM;
        case SIGHUP:  return TV_SIG_HUP;
        case SIGUSR1: return TV_SIG_USR1;
        case SIGUSR2: return TV_SIG_USR2;
        default:      return -1;
    }
}

static void signal_handler(int sig) {
    int saved = errno;
    int id = posix_to_tv(sig);
    if (id > 0) {
        uint64_t route = get_route();
        if (route & (1u << id))
            queue_push(&s_subscription, generation(route) | (unsigned)id);
        else
            queue_push(&s_raw, (unsigned)id);
    }
    errno = saved;
}

static int do_notify(int tv_sig) {
    int sig = tv_to_posix(tv_sig);
    if (sig < 0) return -ENOTSUP;
    int rc = ensure_queue(&s_raw);
    if (rc) return rc;
    struct sigaction sa;
    memset(&sa, 0, sizeof(sa));
    sa.sa_handler = signal_handler;
    sigemptyset(&sa.sa_mask);
    sa.sa_flags = SA_RESTART;
    return sigaction(sig, &sa, NULL) == 0 ? 0 : -errno;
}

static int do_reset(int tv_sig) {
    int sig = tv_to_posix(tv_sig);
    if (sig < 0) return -ENOTSUP;
    struct sigaction sa;
    memset(&sa, 0, sizeof(sa));
    sa.sa_handler = SIG_DFL;
    sigemptyset(&sa.sa_mask);
    return sigaction(sig, &sa, NULL) == 0 ? 0 : -errno;
}

static int do_ignore(int tv_sig) {
    int sig = tv_to_posix(tv_sig);
    if (sig < 0) return -ENOTSUP;
    struct sigaction sa;
    memset(&sa, 0, sizeof(sa));
    sa.sa_handler = SIG_IGN;
    sigemptyset(&sa.sa_mask);
    return sigaction(sig, &sa, NULL) == 0 ? 0 : -errno;
}

static int do_poll(signal_queue *q) {
    int rc = ensure_queue(q);
    if (rc) return rc;
    for (;;) {
        struct pollfd pfd = {q->rd, POLLIN, 0};
        int pr;
        do { pr = poll(&pfd, 1, -1); } while (pr < 0 && errno == EINTR);
        if (pr < 0) return -errno;
        int id = queue_take(q);
        if (id != -EAGAIN) return id;
    }
}

static int do_raise(int tv_sig) {
    int sig = tv_to_posix(tv_sig);
    if (sig < 0) return -ENOTSUP;
    return raise(sig) == 0 ? 0 : -errno;
}

static atomic_int s_claimed = 0;

static int do_claim(int take) {
    if (!take) {
        set_route(generation(get_route()));
        atomic_store(&s_claimed, 0);
        return 0;
    }
    int expected = 0;
    return atomic_compare_exchange_strong(&s_claimed, &expected, 1) ? 0 : -EBUSY;
}

#else

#include <windows.h>
#include <signal.h>

#include "stdsignal_queue.h"

static signal_queue s_raw, s_subscription;
static INIT_ONCE s_init_once = INIT_ONCE_STATIC_INIT;
static volatile LONG64 s_route = 0;
static SRWLOCK s_disposition_lock = SRWLOCK_INIT;
static volatile LONG64 s_dispositions = 0;
enum win_disposition { WIN_SIG_DEFAULT, WIN_SIG_NOTIFY, WIN_SIG_IGNORE };

static int supported_id(int id) {
    return (unsigned)id < 16 && (TV_SIG_MASK & (1u << id));
}

static uint64_t dispositions(void) {
    return (uint64_t)InterlockedCompareExchange64(&s_dispositions, 0, 0);
}

static enum win_disposition disposition(int id) {
    return (enum win_disposition)((dispositions() >> (2 * id)) & 3);
}

static uint64_t get_route(void) {
    return (uint64_t)InterlockedCompareExchange64(&s_route, 0, 0);
}

static void set_route(uint64_t route) {
    InterlockedExchange64(&s_route, (LONG64)route);
}

static BOOL CALLBACK win_init_once(PINIT_ONCE o, PVOID p, PVOID *ctx) {
    (void)o; (void)p; (void)ctx;
    signal_queue_init(&s_raw);
    signal_queue_init(&s_subscription);
    return TRUE;
}

static void ensure_win_init(void) {
    InitOnceExecuteOnce(&s_init_once, win_init_once, NULL, NULL);
}

static int ensure_queue(signal_queue *q) {
    (void)q;
    ensure_win_init();
    return 0;
}

static int reset_subscription_queue(void) {
    signal_queue_reset(&s_subscription);
    return 0;
}

static int queue_push(signal_queue *q, uint64_t entry) {
    return signal_queue_push(q, entry, 0);
}

static int queue_read(signal_queue *q, int wait) {
    uint64_t entry;
    int rc = signal_queue_take(q, &entry, wait);
    if (rc) return rc;
    if (q == &s_subscription && generation(entry) != generation(get_route())) return 0;
    return (uint8_t)entry;
}

static int queue_take(signal_queue *q) {
    return queue_read(q, 0);
}

static void win_deliver(int tv_sig, int console) {
    uint64_t route = get_route();
    if (route & (1u << tv_sig))
        signal_queue_push(&s_subscription, generation(route) | (unsigned)tv_sig, console);
    else
        signal_queue_push(&s_raw, (unsigned)tv_sig, console);
}

static void win_enqueue(int tv_sig) {
    win_deliver(tv_sig, 0);
}

static BOOL WINAPI ctrl_handler(DWORD ctrl_type) {
    int tv_sig;
    switch (ctrl_type) {
        case CTRL_C_EVENT:
        case CTRL_CLOSE_EVENT:  tv_sig = TV_SIG_INT;  break;
        case CTRL_BREAK_EVENT:  tv_sig = TV_SIG_TERM; break;
        default:                return FALSE;
    }
    enum win_disposition mode = disposition(tv_sig);
    if (mode == WIN_SIG_DEFAULT) return FALSE;
    if (mode == WIN_SIG_IGNORE) return TRUE;
    win_deliver(tv_sig, 1);
    return TRUE;
}

static int console_handler(uint64_t before, uint64_t after) {
    const uint64_t mask = (UINT64_C(3) << (2 * TV_SIG_INT)) |
                          (UINT64_C(3) << (2 * TV_SIG_TERM));
    int on = (after & mask) != 0;
    if (on == ((before & mask) != 0)) return 0;
    return SetConsoleCtrlHandler(ctrl_handler, on) ? 0 : -EIO;
}

static int set_disposition(int id, enum win_disposition mode) {
    if (!supported_id(id)) return -ENOTSUP;
    ensure_win_init();
    AcquireSRWLockExclusive(&s_disposition_lock);
    uint64_t before = dispositions();
    uint64_t after = (before & ~(UINT64_C(3) << (2 * id))) | ((uint64_t)mode << (2 * id));
    int rc = console_handler(before, after);
    if (!rc) InterlockedExchange64(&s_dispositions, (LONG64)after);
    ReleaseSRWLockExclusive(&s_disposition_lock);
    return rc;
}

static int do_notify(int tv_sig) {
    return set_disposition(tv_sig, WIN_SIG_NOTIFY);
}

static int do_reset(int tv_sig) {
    return set_disposition(tv_sig, WIN_SIG_DEFAULT);
}

static int do_ignore(int tv_sig) {
    return set_disposition(tv_sig, WIN_SIG_IGNORE);
}

static int do_poll(signal_queue *q) {
    ensure_win_init();
    return queue_read(q, 1);
}

static int do_raise(int tv_sig) {
    if (!supported_id(tv_sig)) return -ENOTSUP;
    enum win_disposition mode = disposition(tv_sig);
    if (mode == WIN_SIG_IGNORE) return 0;
    if (mode == WIN_SIG_NOTIFY) {
        win_enqueue(tv_sig);
        return 0;
    }
    if (tv_sig == TV_SIG_INT) return raise(SIGINT) == 0 ? 0 : -errno;
    if (tv_sig == TV_SIG_TERM) return raise(SIGTERM) == 0 ? 0 : -errno;
    return 0;
}

static volatile LONG s_claimed = 0;

static int do_claim(int take) {
    if (!take) {
        set_route(generation(get_route()));
        InterlockedExchange(&s_claimed, 0);
        return 0;
    }
    return InterlockedCompareExchange(&s_claimed, 1, 0) == 0 ? 0 : -EBUSY;
}

#endif

static int do_try_poll(void) {
    int rc = ensure_queue(&s_raw);
    if (rc) return rc;
    for (;;) {
        int id = queue_take(&s_raw);
        if (!id) continue;
        return id == -EAGAIN ? 0 : id;
    }
}

static int do_subscribe(uint64_t mask) {
    if (!mask || (mask & ~(uint64_t)TV_SIG_MASK)) return -EINVAL;
    int rc = do_claim(1);
    if (rc) return rc;
    rc = ensure_queue(&s_subscription);
    if (!rc) rc = reset_subscription_queue();
    if (rc) {
        do_claim(0);
        return rc;
    }
    set_route((generation(get_route()) + TV_SIG_GENERATION) | mask);
    return 0;
}

static int do_wake(signal_queue *q) {
    int rc = ensure_queue(q);
    if (rc) return rc;
    if (q == &s_raw) return queue_push(q, 0);
    uint64_t route = get_route();
    if (!(route & TV_SIG_MASK)) return -EINVAL;
    return queue_push(q, generation(route));
}

static int apply_signal(int64_t id, int (*operation)(int)) {
    if (id < 0 || id >= 32 || !(TV_SIG_MASK & (1u << id))) return -ENOTSUP;
    return operation((int)id);
}

static void ffi_signal_notify(tv_core *core, tv_reg *args) {
    args[0].i64 = apply_signal(args[0].i64, do_notify);
}

static void ffi_signal_reset(tv_core *core, tv_reg *args) {
    args[0].i64 = apply_signal(args[0].i64, do_reset);
}

static void ffi_signal_ignore(tv_core *core, tv_reg *args) {
    args[0].i64 = apply_signal(args[0].i64, do_ignore);
}

static void ffi_signal_poll(tv_core *core, tv_reg *args) {
    args[0].i64 = (int64_t)do_poll(&s_raw);
}

static void ffi_signal_try_poll(tv_core *core, tv_reg *args) {
    args[0].i64 = (int64_t)do_try_poll();
}

static void ffi_signal_wake(tv_core *core, tv_reg *args) {
    (void)core;
    args[0].i64 = (int64_t)do_wake(&s_raw);
}

static void ffi_signal_claim(tv_core *core, tv_reg *args) {
    (void)core;
    args[0].i64 = (int64_t)do_claim(args[0].u64 != 0);
}

static void ffi_signal_raise(tv_core *core, tv_reg *args) {
    args[0].i64 = apply_signal(args[0].i64, do_raise);
}

static void ffi_signal_subscribe(tv_core *core, tv_reg *args) {
    (void)core;
    args[0].i64 = do_subscribe(args[0].u64);
}

static void ffi_signal_subscription_poll(tv_core *core, tv_reg *args) {
    (void)core;
    args[0].i64 = (get_route() & TV_SIG_MASK) ? do_poll(&s_subscription) : -EINVAL;
}

static void ffi_signal_subscription_wake(tv_core *core, tv_reg *args) {
    (void)core;
    args[0].i64 = do_wake(&s_subscription);
}

#define BLK TVFFI_SIG_FLAG_BLOCKING

static const tvffi_plugin_method_desc k_methods[] = {
    { 0, 0, { "signal_notify",   0,   1, 1 }, ffi_signal_notify   },
    { 1, 0, { "signal_reset",    0,   1, 1 }, ffi_signal_reset    },
    { 2, 0, { "signal_ignore",   0,   1, 1 }, ffi_signal_ignore   },
    { 3, 0, { "signal_poll",     BLK, 0, 1 }, ffi_signal_poll     },
    { 4, 0, { "signal_try_poll", 0,   0, 1 }, ffi_signal_try_poll },
    { 5, 0, { "signal_raise",    0,   1, 1 }, ffi_signal_raise    },
    { 6, 0, { "signal_wake",     0,   0, 1 }, ffi_signal_wake     },
    { 7, 0, { "signal_claim",    0,   1, 1 }, ffi_signal_claim    },
    { 8, 0, { "signal_subscribe",         0,   1, 1 }, ffi_signal_subscribe         },
    { 9, 0, { "signal_subscription_poll", BLK, 0, 1 }, ffi_signal_subscription_poll },
    {10, 0, { "signal_subscription_wake", 0,   0, 1 }, ffi_signal_subscription_wake },
};

static const tvffi_plugin_library_desc k_lib = {
    .abi_version  = TVFFI_PLUGIN_ABI_VERSION,
    .library_name = "stdsignal",
    .num_methods  = 11,
    .reserved     = 0,
    .methods      = k_methods,
};

TVFFI_PLUGIN_HOST_STORAGE

DYNLIB_EXPORT const tvffi_plugin_library_desc* typev_ffi_open(const tvffi_host_api* host) {
    TVFFI_PLUGIN_BIND_HOST(host);

    return &k_lib;
}
