/*
 * subprocess.h - a small, Node-like process-spawning library (public API)
 *
 * A standalone C11 library for spawning and controlling OS child processes.
 * It has NO dependency on TypeV internals: the TypeV FFI glue (green-process
 * parking via the io_pool, channel-backed stdio, GC-managed handles) lives in
 * a separate translation unit that calls into this API.
 *
 * Design goals (parity with Node's child_process, plus a few things that are
 * only possible because the embedder has green threads):
 *   - arbitrary signals + graceful terminate vs. hard kill
 *   - structured exit status: exit code AND terminating signal, kept distinct
 *   - flexible per-stream stdio (pipe / inherit / ignore / redirect-to-fd)
 *   - non-blocking primitives (raw fds, poll, WNOHANG) so an event loop or a
 *     green-thread scheduler can drive it without stalling an OS thread
 *   - an optional "exit fd" that becomes readable on child exit (pidfd on
 *     Linux, kqueue/EVFILT_PROC on macOS) for true readiness-based waiting
 *
 * Provenance: the POSIX spawn/pipe/reap sequence is derived from sheredom's
 * public-domain subprocess.h (https://github.com/sheredom/subprocess.h),
 * restructured and extended here. This file and its implementation are
 * likewise released into the public domain.
 *
 * Threading: a single tv_subprocess handle is single-owner. Do not call two
 * mutating functions on the same handle concurrently. Distinct handles are
 * independent.
 */

#ifndef TV_SUBPROCESS_H
#define TV_SUBPROCESS_H

#include <stddef.h>

/* ssize_t is POSIX; MSVC does not provide it. Use SSIZE_T there. */
#if defined(_WIN32)
#include <basetsd.h>
#if !defined(_SSIZE_T_DEFINED) && !defined(ssize_t)
typedef SSIZE_T ssize_t;
#define _SSIZE_T_DEFINED
#endif
#else
#include <sys/types.h> /* ssize_t */
#endif

#ifdef __cplusplus
extern "C" {
#endif

/* Opaque handle. Allocated by tv_subprocess_spawn, released by
 * tv_subprocess_destroy. */
typedef struct tv_subprocess tv_subprocess;

/* ---- Error codes ------------------------------------------------------- */
typedef enum tv_subprocess_error {
  TV_SP_OK = 0,
  TV_SP_ERR_INVALID = -1,     /* bad arguments / option combination */
  TV_SP_ERR_NOMEM = -2,       /* allocation failed */
  TV_SP_ERR_PIPE = -3,        /* pipe()/fd setup failed */
  TV_SP_ERR_SPAWN = -4,       /* posix_spawn failed (generic) */
  TV_SP_ERR_NOTFOUND = -5,    /* executable not found (ENOENT/ENOTDIR) */
  TV_SP_ERR_PERM = -6,        /* permission denied (EACCES/EPERM) */
  TV_SP_ERR_UNSUPPORTED = -7, /* feature not available on this platform */
  TV_SP_ERR_SYSTEM = -8       /* other OS error; consult tv_subprocess_errno */
} tv_subprocess_error;

/* Human-readable string for an error code (never NULL). */
const char *tv_subprocess_strerror(tv_subprocess_error err);

/* ---- Per-stream stdio configuration ------------------------------------ */
typedef enum tv_subprocess_stdio_kind {
  TV_SP_STDIO_PIPE = 0, /* create a pipe; parent gets a raw fd (default) */
  TV_SP_STDIO_INHERIT,  /* child shares the parent's corresponding fd */
  TV_SP_STDIO_IGNORE,   /* child's fd is redirected to /dev/null */
  TV_SP_STDIO_FD        /* child's fd is redirected to opts->...fd */
} tv_subprocess_stdio_kind;

typedef struct tv_subprocess_stdio {
  tv_subprocess_stdio_kind kind;
  int fd; /* used only when kind == TV_SP_STDIO_FD */
} tv_subprocess_stdio;

/* ---- Spawn options ----------------------------------------------------- */
typedef struct tv_subprocess_options {
  /* Required: NULL-terminated argument vector; argv[0] is the program. */
  const char *const *argv;

  /* Optional NULL-terminated environment ("KEY=VALUE"). Semantics:
   *   envp != NULL                 -> use exactly this environment
   *   envp == NULL && inherit_env  -> inherit the parent's environment
   *   envp == NULL && !inherit_env -> empty environment
   * It is an error to pass envp != NULL together with inherit_env. */
  const char *const *envp;
  int inherit_env;

  /* Optional working directory for the child (NULL => inherit parent's). */
  const char *cwd;

  /* Optional override for the argv[0] string handed to the program, without
   * changing which file is executed (NULL => use argv[0]). */
  const char *argv0;

  /* Per-stream configuration. Zero-initialised => TV_SP_STDIO_PIPE for all. */
  tv_subprocess_stdio in;
  tv_subprocess_stdio out;
  tv_subprocess_stdio err;

  /* If non-zero, the child's stderr is wired to its stdout (the `err` field is
   * ignored and tv_subprocess_stderr_fd() returns -1). */
  int combine_stderr;

  /* If non-zero, resolve argv[0] via PATH (posix_spawnp). Otherwise argv[0]
   * is treated as a path. */
  int search_path;

  /* If non-zero, start the child in a new session/process group (setsid),
   * detaching it from the parent's controlling terminal and enabling
   * whole-group signalling via tv_subprocess_signal_group(). */
  int detached;
} tv_subprocess_options;

/* ---- Exit status ------------------------------------------------------- */
typedef struct tv_subprocess_status {
  int running;     /* 1 if still running (only set by tv_subprocess_poll) */
  int exited;      /* 1 if the child terminated normally */
  int exit_code;   /* valid iff exited (0..255) */
  int signaled;    /* 1 if the child was killed by a signal */
  int term_signal; /* the signal number iff signaled */
} tv_subprocess_status;

/* ---- Lifecycle --------------------------------------------------------- */

/* Spawn a child per `opts`. On success returns a handle and sets *err to
 * TV_SP_OK; on failure returns NULL and sets *err (err may be NULL). */
tv_subprocess *tv_subprocess_spawn(const tv_subprocess_options *opts,
                                   tv_subprocess_error *err);

/* Convenience: spawn argv with all defaults (pipes for in/out/err, PATH
 * search on, inherit environment). */
tv_subprocess *tv_subprocess_spawnv(const char *const *argv,
                                    tv_subprocess_error *err);

/* Close all parent-side fds, best-effort non-blocking reap, and free the
 * handle. Does NOT kill a still-running child (it may outlive the parent);
 * signal it first if you need it gone. Safe to pass NULL. */
void tv_subprocess_destroy(tv_subprocess *p);

/* ---- Identity / stdio -------------------------------------------------- */

/* The child's process id (or 0 once reaped). */
long tv_subprocess_pid(const tv_subprocess *p);

/* Parent-side raw fds for the child's streams, or -1 if the stream was not a
 * pipe (or has been closed). stdin is writable; stdout/stderr are readable.
 * In combined mode tv_subprocess_stderr_fd() returns -1. */
int tv_subprocess_stdin_fd(const tv_subprocess *p);
int tv_subprocess_stdout_fd(const tv_subprocess *p);
int tv_subprocess_stderr_fd(const tv_subprocess *p);

/* Toggle O_NONBLOCK on a parent-side fd (0=blocking, 1=non-blocking). */
int tv_subprocess_set_nonblocking(int fd, int enable);

/* EINTR-safe I/O helpers. Return bytes transferred, 0 on EOF/EAGAIN, or -1 on
 * a hard error (errno set). */
ssize_t tv_subprocess_read_stdout(tv_subprocess *p, void *buf, size_t len);
ssize_t tv_subprocess_read_stderr(tv_subprocess *p, void *buf, size_t len);
ssize_t tv_subprocess_write_stdin(tv_subprocess *p, const void *buf, size_t len);

/* Exclusively drain two separate pipes into distinct nonempty buffers. A
 * successful call returns 0 and sets both byte counts. Both counts are zero
 * only at EOF on both pipes. Each pipe closes at EOF. A read failure closes
 * both and returns -1 with errno set. The caller still owns waiting. */
int tv_subprocess_read_output(tv_subprocess *p, void *out, size_t out_len,
                              void *err, size_t err_len, size_t *out_read,
                              size_t *err_read);

/* Close the parent's stdin write end, signalling EOF to the child. */
int tv_subprocess_close_stdin(tv_subprocess *p);

/* ---- Waiting ----------------------------------------------------------- */

/* Non-blocking status check. Reaps the child if it has exited and caches the
 * result. Returns TV_SP_OK and fills *status (status->running tells you which
 * case). */
tv_subprocess_error tv_subprocess_poll(tv_subprocess *p,
                                       tv_subprocess_status *status);

/* Block until the child exits (EINTR-safe), reap, and fill *status. */
tv_subprocess_error tv_subprocess_wait(tv_subprocess *p,
                                       tv_subprocess_status *status);

/* Wait up to timeout_ms (>=0). If the child is still running at the deadline,
 * returns TV_SP_OK with status->running == 1. timeout_ms == 0 behaves like
 * poll. */
tv_subprocess_error tv_subprocess_wait_timeout(tv_subprocess *p,
                                               tv_subprocess_status *status,
                                               int timeout_ms);

/* Return a fd that becomes readable when the child exits, for integration
 * with an event loop / reactor (pidfd on Linux, kqueue EVFILT_PROC on macOS).
 * Returns -1 and sets *err to TV_SP_ERR_UNSUPPORTED where unavailable; callers
 * should fall back to poll/wait_timeout. The fd is owned by the handle and
 * closed by tv_subprocess_destroy.
 *
 * On Windows there is no fd abstraction for this: the waitable object is the
 * process HANDLE itself. This function returns TV_SP_ERR_UNSUPPORTED there;
 * use tv_subprocess_native_handle() with WaitForSingleObject / IOCP instead. */
int tv_subprocess_exit_fd(tv_subprocess *p, tv_subprocess_error *err);

/* Platform-native waitable handle for event-loop integration. On Windows this
 * is the process HANDLE (cast to void*); on POSIX it returns NULL (use
 * tv_subprocess_exit_fd there). */
void *tv_subprocess_native_handle(const tv_subprocess *p);

/* ---- Control ----------------------------------------------------------- */

/* Send an arbitrary signal to the child. No-op returning TV_SP_OK if the child
 * has already been reaped (never sends to pid 0 / the process group by
 * accident). */
tv_subprocess_error tv_subprocess_signal(tv_subprocess *p, int sig);

/* Graceful stop (SIGTERM) and hard stop (SIGKILL) convenience wrappers. */
tv_subprocess_error tv_subprocess_terminate(tv_subprocess *p);
tv_subprocess_error tv_subprocess_kill(tv_subprocess *p);

/* Signal the child's entire process group. Requires opts.detached at spawn;
 * returns TV_SP_ERR_INVALID otherwise. */
tv_subprocess_error tv_subprocess_signal_group(tv_subprocess *p, int sig);

/* The errno captured at the point of the most recent failure on this handle
 * (or during spawn, retrievable from the handle before destroy). */
int tv_subprocess_errno(const tv_subprocess *p);

#ifdef __cplusplus
} /* extern "C" */
#endif

#endif /* TV_SUBPROCESS_H */
