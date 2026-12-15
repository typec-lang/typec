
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

#if !defined(_WIN32)

#include <signal.h>
#include <unistd.h>
#include <fcntl.h>
#include <poll.h>
#include <pthread.h>

static int s_pipe_rd = -1;
static int s_pipe_wr = -1;
static pthread_once_t s_pipe_once = PTHREAD_ONCE_INIT;

static void pipe_init_once(void) {
    int fds[2];
    if (pipe(fds) != 0) return;
    fcntl(fds[1], F_SETFL, fcntl(fds[1], F_GETFL) | O_NONBLOCK);
    fcntl(fds[0], F_SETFL, fcntl(fds[0], F_GETFL) | O_NONBLOCK);
    s_pipe_rd = fds[0];
    s_pipe_wr = fds[1];
}

static int ensure_pipe(void) {
    pthread_once(&s_pipe_once, pipe_init_once);
    return (s_pipe_rd >= 0) ? 0 : -1;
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
    int tv_sig = posix_to_tv(sig);
    if (tv_sig < 0 || s_pipe_wr < 0) return;
    uint8_t b = (uint8_t)tv_sig;
    ssize_t r;
    do { r = write(s_pipe_wr, &b, 1); } while (r < 0 && errno == EINTR);
}

static int do_notify(int tv_sig) {
    int sig = tv_to_posix(tv_sig);
    if (sig < 0) return -ENOTSUP;
    if (ensure_pipe() != 0) return -errno;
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

static int do_poll(void) {
    if (ensure_pipe() != 0) return -ENOTSUP;
    for (;;) {
        struct pollfd pfd;
        pfd.fd = s_pipe_rd; pfd.events = POLLIN; pfd.revents = 0;
        int pr;
        do { pr = poll(&pfd, 1, -1); } while (pr < 0 && errno == EINTR);
        if (pr < 0) return -errno;
        uint8_t b;
        ssize_t r = read(s_pipe_rd, &b, 1);
        if (r == 1) return (int)b;
        if (r < 0 && (errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR)) continue;
        return (r == 0) ? -EIO : -errno;
    }
}

static int do_try_poll(void) {
    if (ensure_pipe() != 0) return -ENOTSUP;
    uint8_t b;
    ssize_t r = read(s_pipe_rd, &b, 1);
    if (r == 1) return (int)b;
    if (r < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) return 0;
    return (r == 0) ? -EIO : -errno;
}

static int do_raise(int tv_sig) {
    int sig = tv_to_posix(tv_sig);
    if (sig < 0) return -ENOTSUP;
    return raise(sig) == 0 ? 0 : -errno;
}

#else

#include <windows.h>
#include <signal.h>

#define SIG_RING_CAP 64
static volatile LONG s_ring_head = 0;
static volatile LONG s_ring_tail = 0;
static volatile uint8_t s_ring[SIG_RING_CAP];
static HANDLE s_event = NULL;
static CRITICAL_SECTION s_cs;
static INIT_ONCE s_init_once = INIT_ONCE_STATIC_INIT;

static BOOL CALLBACK win_init_once(PINIT_ONCE o, PVOID p, PVOID *ctx) {
    (void)o; (void)p; (void)ctx;
    InitializeCriticalSection(&s_cs);
    s_event = CreateEventW(NULL, FALSE, FALSE, NULL);
    return TRUE;
}

static void ensure_win_init(void) {
    InitOnceExecuteOnce(&s_init_once, win_init_once, NULL, NULL);
}

/* Which signals the guest asked to ignore, one bit per TV_SIG_*. Windows has no
   SIG_IGN for console events: the only way to suppress one is a handler that
   claims it and does nothing, so ignore and notify share a handler and differ
   by this mask. */
static volatile LONG s_ignored = 0;

static void win_enqueue(int tv_sig) {
    LONG head = InterlockedIncrement(&s_ring_head) - 1;
    s_ring[head % SIG_RING_CAP] = (uint8_t)tv_sig;
    SetEvent(s_event);
}

static BOOL WINAPI ctrl_handler(DWORD ctrl_type) {
    int tv_sig;
    switch (ctrl_type) {
        case CTRL_C_EVENT:
        case CTRL_CLOSE_EVENT:  tv_sig = TV_SIG_INT;  break;
        case CTRL_BREAK_EVENT:  tv_sig = TV_SIG_TERM; break;
        default:                return FALSE;
    }
    /* Claimed but not queued: the process keeps running and the guest never
       sees it, which is what ignoring means. */
    if (s_ignored & (1L << tv_sig)) return TRUE;
    win_enqueue(tv_sig);
    return TRUE;
}

static int do_notify(int tv_sig) {
    ensure_win_init();
    switch (tv_sig) {
        case TV_SIG_INT:
        case TV_SIG_TERM:
            InterlockedAnd(&s_ignored, ~(1L << tv_sig));
            SetConsoleCtrlHandler(ctrl_handler, TRUE);
            return 0;
        /* In-process only: nothing outside can deliver these, so they arrive
           through the ring and never through the console handler. */
        case TV_SIG_HUP:
        case TV_SIG_USR1:
        case TV_SIG_USR2:
            InterlockedAnd(&s_ignored, ~(1L << tv_sig));
            return 0;
        default:
            return -EINVAL;
    }
}

static int do_reset(int tv_sig) {
    ensure_win_init();
    if (tv_sig == TV_SIG_INT || tv_sig == TV_SIG_TERM)
        InterlockedAnd(&s_ignored, ~(1L << tv_sig));
    SetConsoleCtrlHandler(ctrl_handler, FALSE);
    return 0;
}

/* Was `return do_notify(tv_sig)`, which installed the handler that queues the
   signal -- the guest asked to ignore Ctrl-C and got it delivered. */
static int do_ignore(int tv_sig) {
    ensure_win_init();
    switch (tv_sig) {
        case TV_SIG_INT:
        case TV_SIG_TERM:
            InterlockedOr(&s_ignored, 1L << tv_sig);
            SetConsoleCtrlHandler(ctrl_handler, TRUE);
            return 0;
        case TV_SIG_HUP:
        case TV_SIG_USR1:
        case TV_SIG_USR2:
            InterlockedOr(&s_ignored, 1L << tv_sig);
            return 0;
        default:
            return -EINVAL;
    }
}

static int do_poll(void) {
    ensure_win_init();
    for (;;) {
        LONG tail = s_ring_tail;
        LONG head = s_ring_head;
        if (tail != head) {
            uint8_t sig = s_ring[tail % SIG_RING_CAP];
            InterlockedCompareExchange(&s_ring_tail, tail + 1, tail);
            return (int)sig;
        }
        WaitForSingleObject(s_event, INFINITE);
    }
}

static int do_try_poll(void) {
    ensure_win_init();
    LONG tail = s_ring_tail;
    LONG head = s_ring_head;
    if (tail == head) return 0;
    uint8_t sig = s_ring[tail % SIG_RING_CAP];
    InterlockedCompareExchange(&s_ring_tail, tail + 1, tail);
    return (int)sig;
}

static int do_raise(int tv_sig) {
    switch (tv_sig) {
        case TV_SIG_INT:  return raise(SIGINT)  == 0 ? 0 : -errno;
        case TV_SIG_TERM: return raise(SIGTERM) == 0 ? 0 : -errno;
        /* No OS signal to raise, so the ring is the whole delivery path. */
        case TV_SIG_HUP:
        case TV_SIG_USR1:
        case TV_SIG_USR2:
            ensure_win_init();
            if (!(s_ignored & (1L << tv_sig))) win_enqueue(tv_sig);
            return 0;
        default:          return -EINVAL;
    }
}

#endif


static void ffi_signal_notify(tv_core *core, tv_reg *args) {
    args[0].i64 = (int64_t)do_notify((int)args[0].i64);
}

static void ffi_signal_reset(tv_core *core, tv_reg *args) {
    args[0].i64 = (int64_t)do_reset((int)args[0].i64);
}

static void ffi_signal_ignore(tv_core *core, tv_reg *args) {
    args[0].i64 = (int64_t)do_ignore((int)args[0].i64);
}

static void ffi_signal_poll(tv_core *core, tv_reg *args) {
    args[0].i64 = (int64_t)do_poll();
}

static void ffi_signal_try_poll(tv_core *core, tv_reg *args) {
    args[0].i64 = (int64_t)do_try_poll();
}

static void ffi_signal_raise(tv_core *core, tv_reg *args) {
    args[0].i64 = (int64_t)do_raise((int)args[0].i64);
}


#define BLK TVFFI_SIG_FLAG_BLOCKING

static const tvffi_plugin_method_desc k_methods[] = {
    { 0, 0, { "signal_notify",   0,   1, 1 }, ffi_signal_notify   },
    { 1, 0, { "signal_reset",    0,   1, 1 }, ffi_signal_reset    },
    { 2, 0, { "signal_ignore",   0,   1, 1 }, ffi_signal_ignore   },
    { 3, 0, { "signal_poll",     BLK, 0, 1 }, ffi_signal_poll     },
    { 4, 0, { "signal_try_poll", 0,   0, 1 }, ffi_signal_try_poll },
    { 5, 0, { "signal_raise",    0,   1, 1 }, ffi_signal_raise    },
};

static const tvffi_plugin_library_desc k_lib = {
    .abi_version  = TVFFI_PLUGIN_ABI_VERSION,
    .library_name = "stdsignal",
    .num_methods  = 6,
    .reserved     = 0,
    .methods      = k_methods,
};

TVFFI_PLUGIN_HOST_STORAGE

DYNLIB_EXPORT const tvffi_plugin_library_desc* typev_ffi_open(const tvffi_host_api* host) {
    TVFFI_PLUGIN_BIND_HOST(host);

    return &k_lib;
}
