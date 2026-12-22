/*
 * subprocess.c - implementation of the Node-like process API.
 *
 * Provenance: the spawn/pipe/reap sequences are derived from sheredom's
 * public-domain subprocess.h (https://github.com/sheredom/subprocess.h),
 * restructured into a raw-fd, opaque-handle library and extended with
 * arbitrary-signal control, structured exit status, flexible stdio, and an
 * optional exit-readiness fd. Public domain (Unlicense), like the original.
 *
 * Carries the fixes from two audit rounds of the original: O_CLOEXEC pipes,
 * EINTR-retried waitpid/read, child signal-mask/disposition reset, guarded
 * kill (never kill(0)), use-after-fclose elimination (no FILE* at all), and
 * best-effort reaping to avoid zombies.
 *
 * Platform support:
 *   - POSIX (macOS/Linux): complete and tested.
 *   - Windows: complete (CreateProcessW + inheritable anonymous pipes), built
 *     and run under MSVC by tv_subprocess_test. Windows limitations:
 *       * tv_subprocess_signal() only honours SIGTERM/SIGKILL (-> Terminate);
 *         other signals return TV_SP_ERR_UNSUPPORTED.
 *       * reads are blocking unless the caller drives them off-thread;
 *         tv_subprocess_set_nonblocking() is unsupported on anonymous pipes.
 *       * tv_subprocess_exit_fd() is unsupported; use
 *         tv_subprocess_native_handle() (the process HANDLE) with the reactor.
 *       * tv_subprocess_signal_group() maps to the new process group when
 *         detached (CtrlBreak) and is otherwise unsupported.
 */

/* pipe2(2) is a glibc extension exposed only under _GNU_SOURCE; modern gcc
 * (14+) treats the resulting implicit declaration as a hard error. */
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif

#include "subprocess.h"

#include <errno.h>
#include <limits.h>
#include <stdlib.h>
#include <string.h>

#if defined(_WIN32)
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <fcntl.h>  /* _O_RDONLY / _O_WRONLY for _open_osfhandle */
#include <io.h>     /* _open_osfhandle, _read, _write, _close */
#include <stdint.h> /* intptr_t */
#else
#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <spawn.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>
#if defined(__APPLE__)
#include <crt_externs.h> /* _NSGetEnviron */
#include <sys/event.h>   /* kqueue, EVFILT_PROC */
#include <sys/time.h>
#elif defined(__linux__)
#include <sys/syscall.h>
#endif
#if !defined(__linux__) && !(defined(__APPLE__) && defined(__MAC_27_0) &&      \
                            __MAC_OS_X_VERSION_MIN_REQUIRED >= __MAC_27_0)
#include <pthread.h>
#define TV_SP_PIPE_LOCK 1
#endif
#if !defined(__APPLE__)
extern char **environ;
#endif
#endif /* _WIN32 */

struct tv_subprocess {
  int in_fd;       /* parent write end of child stdin, or -1 */
  int out_fd;      /* parent read end of child stdout, or -1 */
  int err_fd;      /* parent read end of child stderr, or -1 */
  int reading_output;
  int detached;    /* started in its own session / process group */
  int reaped;      /* the child has been waited on */
  int exited;      /* cached: normal exit */
  int exit_code;   /* cached */
  int signaled;    /* cached: killed by signal */
  int term_signal; /* cached */
  int last_errno;  /* errno (POSIX) or GetLastError (Windows) at last failure */
#if defined(_WIN32)
  void *hProcess;            /* process HANDLE */
  unsigned long dwProcessId; /* pid */
#else
  pid_t pid;   /* 0 once reaped */
  pid_t pgid;  /* process group id (== pid when detached) */
  int exit_fd; /* kqueue/pidfd readiness fd, or -1 */
#endif
};

/* ---- shared helpers ---------------------------------------------------- */

static void subprocess_fill_cached(const tv_subprocess *p,
                                   tv_subprocess_status *out) {
  if (!out) {
    return;
  }
  out->running = 0;
  out->exited = p->exited;
  out->exit_code = p->exit_code;
  out->signaled = p->signaled;
  out->term_signal = p->term_signal;
}

const char *tv_subprocess_strerror(tv_subprocess_error err) {
  switch (err) {
  case TV_SP_OK:
    return "success";
  case TV_SP_ERR_INVALID:
    return "invalid argument";
  case TV_SP_ERR_NOMEM:
    return "out of memory";
  case TV_SP_ERR_PIPE:
    return "pipe setup failed";
  case TV_SP_ERR_SPAWN:
    return "spawn failed";
  case TV_SP_ERR_NOTFOUND:
    return "executable not found";
  case TV_SP_ERR_PERM:
    return "permission denied";
  case TV_SP_ERR_UNSUPPORTED:
    return "unsupported on this platform";
  case TV_SP_ERR_SYSTEM:
    return "system error";
  default:
    return "unknown error";
  }
}

int tv_subprocess_errno(const tv_subprocess *p) {
  return p ? p->last_errno : 0;
}

long tv_subprocess_pid(const tv_subprocess *p) {
  if (!p || p->reaped) {
    return 0;
  }
#if defined(_WIN32)
  return (long)p->dwProcessId;
#else
  return (long)p->pid;
#endif
}

int tv_subprocess_stdin_fd(const tv_subprocess *p) { return p ? p->in_fd : -1; }
int tv_subprocess_stdout_fd(const tv_subprocess *p) {
  return p ? p->out_fd : -1;
}
int tv_subprocess_stderr_fd(const tv_subprocess *p) {
  return p ? p->err_fd : -1;
}

void *tv_subprocess_native_handle(const tv_subprocess *p) {
#if defined(_WIN32)
  return p ? p->hProcess : NULL;
#else
  (void)p;
  return NULL;
#endif
}

static void subprocess_close_fd(int *fd) {
  if (*fd >= 0) {
#if defined(_WIN32)
    _close(*fd);
#else
    close(*fd);
#endif
    *fd = -1;
  }
}

/* =======================================================================
 *  WINDOWS BACKEND
 * ======================================================================= */
#if defined(_WIN32)

static wchar_t *subprocess_utf8_to_utf16(const char *s) {
  int n;
  wchar_t *w;
  if (!s) {
    return NULL;
  }
  n = MultiByteToWideChar(CP_UTF8, 0, s, -1, NULL, 0);
  if (n <= 0) {
    return NULL;
  }
  w = (wchar_t *)malloc((size_t)n * sizeof(wchar_t));
  if (!w) {
    return NULL;
  }
  if (MultiByteToWideChar(CP_UTF8, 0, s, -1, w, n) <= 0) {
    free(w);
    return NULL;
  }
  return w;
}

static tv_subprocess_error subprocess_win_spawn_error(DWORD e) {
  if (e == ERROR_FILE_NOT_FOUND || e == ERROR_PATH_NOT_FOUND) {
    return TV_SP_ERR_NOTFOUND;
  }
  return e == ERROR_ACCESS_DENIED ? TV_SP_ERR_PERM : TV_SP_ERR_SPAWN;
}

/* CreateProcessW does not search PATH for an explicit application name. */
static tv_subprocess_error subprocess_win_application(
    const tv_subprocess_options *opts, wchar_t **application) {
  const char *name = opts->argv[0];
  *application = subprocess_utf8_to_utf16(name);
  if (!*application) {
    return TV_SP_ERR_NOMEM;
  }
  if (!opts->search_path || strpbrk(name, "\\/:")) {
    return TV_SP_OK;
  }

  DWORD cap = SearchPathW(NULL, *application, L".exe", 0, NULL, NULL);
  if (!cap) {
    return subprocess_win_spawn_error(GetLastError());
  }
  wchar_t *path = (wchar_t *)malloc((size_t)cap * sizeof(wchar_t));
  if (!path) {
    return TV_SP_ERR_NOMEM;
  }
  DWORD n = SearchPathW(NULL, *application, L".exe", cap, path, NULL);
  if (!n || n >= cap) {
    DWORD e = GetLastError();
    free(path);
    return n ? TV_SP_ERR_SPAWN : subprocess_win_spawn_error(e);
  }
  free(*application);
  *application = path;
  return TV_SP_OK;
}

/* Append one argument to a growing UTF-8 command line using the standard
 * CommandLineToArgvW quoting rules (Colascione's algorithm). */
static int subprocess_append_arg(char **buf, size_t *len, size_t *cap,
                                 const char *arg) {
  size_t need = strlen(arg) * 2 + 4 + (*len ? 1 : 0);
  if (*len + need + 1 > *cap) {
    size_t ncap = (*cap ? *cap : 64);
    char *nb;
    while (ncap < *len + need + 1) {
      ncap *= 2;
    }
    nb = (char *)realloc(*buf, ncap);
    if (!nb) {
      return -1;
    }
    *buf = nb;
    *cap = ncap;
  }
  if (*len) {
    (*buf)[(*len)++] = ' ';
  }
  if (*arg && !arg[strcspn(arg, " \t\n\v\"")]) {
    size_t l = strlen(arg);
    memcpy(*buf + *len, arg, l);
    *len += l;
  } else if (!*len) {
    /* The CRT reads backslashes literally inside a quoted argv[0]. */
    size_t l = strlen(arg);
    (*buf)[(*len)++] = '"';
    memcpy(*buf + *len, arg, l);
    *len += l;
    (*buf)[(*len)++] = '"';
  } else {
    (*buf)[(*len)++] = '"';
    for (const char *p = arg;; ++p) {
      unsigned nbs = 0;
      while (*p == '\\') {
        ++nbs;
        ++p;
      }
      if (*p == 0) {
        for (unsigned i = 0; i < nbs * 2; i++) {
          (*buf)[(*len)++] = '\\';
        }
        break;
      } else if (*p == '"') {
        for (unsigned i = 0; i < nbs * 2 + 1; i++) {
          (*buf)[(*len)++] = '\\';
        }
        (*buf)[(*len)++] = '"';
      } else {
        for (unsigned i = 0; i < nbs; i++) {
          (*buf)[(*len)++] = '\\';
        }
        (*buf)[(*len)++] = *p;
      }
    }
    (*buf)[(*len)++] = '"';
  }
  (*buf)[*len] = 0;
  return 0;
}

static wchar_t *subprocess_build_cmdline(const char *const *argv,
                                         const char *argv0) {
  char *u8 = NULL;
  size_t len = 0, cap = 0;
  wchar_t *w;
  size_t i;
  if (subprocess_append_arg(&u8, &len, &cap, argv0 ? argv0 : argv[0]) != 0) {
    free(u8);
    return NULL;
  }
  for (i = 1; argv[i]; i++) {
    if (subprocess_append_arg(&u8, &len, &cap, argv[i]) != 0) {
      free(u8);
      return NULL;
    }
  }
  w = subprocess_utf8_to_utf16(u8 ? u8 : "");
  free(u8);
  return w;
}

/* Build a double-NUL-terminated UTF-16 environment block from a UTF-8
 * "KEY=VALUE" vector. Returns NULL on allocation failure. */
static wchar_t *subprocess_build_env(const char *const *envp) {
  size_t total = 1; /* final terminating NUL */
  size_t off = 0;
  size_t i;
  wchar_t *block;
  for (i = 0; envp[i]; i++) {
    int n = MultiByteToWideChar(CP_UTF8, 0, envp[i], -1, NULL, 0);
    if (n <= 0) {
      return NULL;
    }
    total += (size_t)n; /* includes the per-entry NUL */
  }
  block = (wchar_t *)malloc(total * sizeof(wchar_t));
  if (!block) {
    return NULL;
  }
  for (i = 0; envp[i]; i++) {
    int n = MultiByteToWideChar(CP_UTF8, 0, envp[i], -1, block + off,
                                (int)(total - off));
    if (n <= 0) {
      free(block);
      return NULL;
    }
    off += (size_t)n;
  }
  block[off] = 0; /* second terminator */
  return block;
}

static int subprocess_win_pipe(HANDLE *child_end, HANDLE *parent_end,
                               int parent_is_read) {
  HANDLE rd, wr;
  if (!CreatePipe(&rd, &wr, NULL, 0)) return -1;
  *parent_end = parent_is_read ? rd : wr;
  *child_end = parent_is_read ? wr : rd;
  return 0;
}

/* Resolve the child-side HANDLE for one stream per its config. On PIPE, also
 * yields the parent HANDLE (else *parent stays NULL). Caller owns closing. */
static tv_subprocess_error
subprocess_win_stream(const tv_subprocess_stdio *cfg, DWORD std_id,
                      int parent_is_read, HANDLE *child_h, HANDLE *parent_h) {
  *child_h = NULL;
  *parent_h = NULL;
  switch (cfg->kind) {
  case TV_SP_STDIO_INHERIT:
    *child_h = GetStdHandle(std_id);
    return TV_SP_OK;
  case TV_SP_STDIO_IGNORE: {
    HANDLE h = CreateFileW(L"NUL", GENERIC_READ | GENERIC_WRITE,
                           FILE_SHARE_READ | FILE_SHARE_WRITE, NULL,
                           OPEN_EXISTING, 0, NULL);
    if (h == INVALID_HANDLE_VALUE) {
      return TV_SP_ERR_PIPE;
    }
    *child_h = h;
    return TV_SP_OK;
  }
  case TV_SP_STDIO_FD: {
    HANDLE h;
    if (cfg->fd < 0) {
      return TV_SP_ERR_INVALID;
    }
    h = (HANDLE)_get_osfhandle(cfg->fd);
    if (h == INVALID_HANDLE_VALUE) {
      return TV_SP_ERR_INVALID;
    }
    *child_h = h;
    return TV_SP_OK;
  }
  case TV_SP_STDIO_PIPE:
  default:
    if (subprocess_win_pipe(child_h, parent_h, parent_is_read) != 0) {
      return TV_SP_ERR_PIPE;
    }
    return TV_SP_OK;
  }
}

static DWORD subprocess_win_create(const wchar_t *application, wchar_t *cmdline,
                                   DWORD flags, wchar_t *env, wchar_t *cwd,
                                   const STARTUPINFOW *si, PROCESS_INFORMATION *pi) {
  STARTUPINFOEXW startup = {0};
  startup.StartupInfo = *si;
  HANDLE *streams[] = {&startup.StartupInfo.hStdInput,
                       &startup.StartupInfo.hStdOutput,
                       &startup.StartupInfo.hStdError};
  HANDLE process = GetCurrentProcess(), handles[3];
  DWORD count = 0, error = ERROR_SUCCESS;
  for (int i = 0; i < 3; i++) {
    HANDLE source = *streams[i];
    if (!source || source == INVALID_HANDLE_VALUE) {
      *streams[i] = NULL;
      continue;
    }
    if (!DuplicateHandle(process, source, process, &handles[count], 0, TRUE,
                         DUPLICATE_SAME_ACCESS)) {
      error = GetLastError();
      goto done;
    }
    *streams[i] = handles[count++];
  }
  if (count) {
    SIZE_T size = 0;
    InitializeProcThreadAttributeList(NULL, 1, 0, &size);
    startup.lpAttributeList = (LPPROC_THREAD_ATTRIBUTE_LIST)malloc(size);
    if (!startup.lpAttributeList) {
      error = ERROR_NOT_ENOUGH_MEMORY;
      goto done;
    }
    if (!InitializeProcThreadAttributeList(startup.lpAttributeList, 1, 0, &size)) {
      error = GetLastError();
      free(startup.lpAttributeList);
      startup.lpAttributeList = NULL;
      goto done;
    }
    if (!UpdateProcThreadAttribute(startup.lpAttributeList, 0,
                                   PROC_THREAD_ATTRIBUTE_HANDLE_LIST, handles,
                                   count * sizeof(HANDLE), NULL, NULL)) {
      error = GetLastError();
      goto done;
    }
    startup.StartupInfo.cb = sizeof(startup);
    flags |= EXTENDED_STARTUPINFO_PRESENT;
  }
  if (!CreateProcessW(application, cmdline, NULL, NULL, count != 0, flags, env,
                      cwd, &startup.StartupInfo, pi)) {
    error = GetLastError();
  }
done:
  if (startup.lpAttributeList) {
    DeleteProcThreadAttributeList(startup.lpAttributeList);
    free(startup.lpAttributeList);
  }
  while (count) CloseHandle(handles[--count]);
  return error;
}

tv_subprocess *tv_subprocess_spawn(const tv_subprocess_options *opts,
                                   tv_subprocess_error *err_out) {
  tv_subprocess *p = NULL;
  tv_subprocess_error err = TV_SP_OK;
  HANDLE in_child = NULL, out_child = NULL, err_child = NULL;
  HANDLE in_parent = NULL, out_parent = NULL, err_parent = NULL;
  wchar_t *application = NULL, *cmdline = NULL, *env_block = NULL, *cwd_w = NULL;
  STARTUPINFOW si;
  PROCESS_INFORMATION pi;
  DWORD e, flags = CREATE_UNICODE_ENVIRONMENT;

  if (!opts || !opts->argv || !opts->argv[0]) {
    if (err_out) {
      *err_out = TV_SP_ERR_INVALID;
    }
    return NULL;
  }
  if (opts->envp && opts->inherit_env) {
    if (err_out) {
      *err_out = TV_SP_ERR_INVALID;
    }
    return NULL;
  }

  p = (tv_subprocess *)calloc(1, sizeof(*p));
  if (!p) {
    if (err_out) {
      *err_out = TV_SP_ERR_NOMEM;
    }
    return NULL;
  }
  p->in_fd = p->out_fd = p->err_fd = -1;
  p->detached = opts->detached ? 1 : 0;

  /* stdin: child reads, so the PARENT keeps the WRITE end -> parent_read=0 */
  err = subprocess_win_stream(&opts->in, STD_INPUT_HANDLE, /*parent_read=*/0,
                              &in_child, &in_parent);
  if (err != TV_SP_OK) {
    goto cleanup;
  }
  /* stdout: child writes, so the PARENT keeps the READ end -> parent_read=1 */
  err = subprocess_win_stream(&opts->out, STD_OUTPUT_HANDLE, /*parent_read=*/1,
                              &out_child, &out_parent);
  if (err != TV_SP_OK) {
    goto cleanup;
  }
  /* stderr: child writes, parent reads -> parent_read=1 */
  if (opts->combine_stderr) {
    err_child = out_child;
  } else {
    err = subprocess_win_stream(&opts->err, STD_ERROR_HANDLE, /*parent_read=*/1,
                                &err_child, &err_parent);
    if (err != TV_SP_OK) {
      goto cleanup;
    }
  }

  if (!*opts->argv[0]) {
    err = TV_SP_ERR_NOTFOUND;
    goto cleanup;
  }
  if (strchr(opts->argv[0], '"') || (opts->argv0 && strchr(opts->argv0, '"'))) {
    err = TV_SP_ERR_INVALID;
    goto cleanup;
  }
  if (opts->argv0) {
    err = subprocess_win_application(opts, &application);
    if (err != TV_SP_OK) {
      goto cleanup;
    }
  }
  cmdline = subprocess_build_cmdline(opts->argv, opts->argv0);
  if (!cmdline) {
    err = TV_SP_ERR_NOMEM;
    goto cleanup;
  }
  if (opts->envp) {
    env_block = subprocess_build_env(opts->envp);
    if (!env_block) {
      err = TV_SP_ERR_NOMEM;
      goto cleanup;
    }
  } else if (!opts->inherit_env) {
    env_block = (wchar_t *)calloc(2, sizeof(wchar_t)); /* empty: L"\0\0" */
    if (!env_block) {
      err = TV_SP_ERR_NOMEM;
      goto cleanup;
    }
  } /* else inherit: leave env_block NULL */
  if (opts->cwd) {
    cwd_w = subprocess_utf8_to_utf16(opts->cwd);
    if (!cwd_w) {
      err = TV_SP_ERR_NOMEM;
      goto cleanup;
    }
  }
  if (opts->detached) {
    flags |= CREATE_NEW_PROCESS_GROUP;
  }

  memset(&si, 0, sizeof(si));
  si.cb = sizeof(si);
  si.dwFlags = STARTF_USESTDHANDLES;
  si.hStdInput = in_child ? in_child : GetStdHandle(STD_INPUT_HANDLE);
  si.hStdOutput = out_child ? out_child : GetStdHandle(STD_OUTPUT_HANDLE);
  si.hStdError = err_child ? err_child : GetStdHandle(STD_ERROR_HANDLE);
  memset(&pi, 0, sizeof(pi));

  e = subprocess_win_create(application, cmdline, flags, env_block, cwd_w, &si, &pi);
  if (e != ERROR_SUCCESS) {
    p->last_errno = (int)e;
    err = subprocess_win_spawn_error(e);
    goto cleanup;
  }

  CloseHandle(pi.hThread);
  p->hProcess = pi.hProcess;
  p->dwProcessId = pi.dwProcessId;

  /* Close only the child ends we created (PIPE/IGNORE handles are ours;
   * INHERIT std handles and FD handles are borrowed and must NOT be closed). */
#define SP_OWNED(kind)                                                          \
  ((kind) == TV_SP_STDIO_PIPE || (kind) == TV_SP_STDIO_IGNORE)
  if (in_child && SP_OWNED(opts->in.kind)) {
    CloseHandle(in_child);
  }
  if (out_child && SP_OWNED(opts->out.kind)) {
    CloseHandle(out_child);
  }
  if (!opts->combine_stderr && err_child && SP_OWNED(opts->err.kind)) {
    CloseHandle(err_child);
  }
#undef SP_OWNED
  in_child = out_child = err_child = NULL;

  if (in_parent) {
    p->in_fd = _open_osfhandle((intptr_t)in_parent, _O_WRONLY);
    if (p->in_fd < 0) {
      CloseHandle(in_parent);
    }
    in_parent = NULL;
  }
  if (out_parent) {
    p->out_fd = _open_osfhandle((intptr_t)out_parent, _O_RDONLY);
    if (p->out_fd < 0) {
      CloseHandle(out_parent);
    }
    out_parent = NULL;
  }
  if (err_parent) {
    p->err_fd = _open_osfhandle((intptr_t)err_parent, _O_RDONLY);
    if (p->err_fd < 0) {
      CloseHandle(err_parent);
    }
    err_parent = NULL;
  }

  free(application);
  free(cmdline);
  free(env_block);
  free(cwd_w);
  if (err_out) {
    *err_out = TV_SP_OK;
  }
  return p;

cleanup:
  if (in_parent) {
    CloseHandle(in_parent);
  }
  if (out_parent) {
    CloseHandle(out_parent);
  }
  if (err_parent) {
    CloseHandle(err_parent);
  }
  /* child ends: close pipe/NUL handles we created (not inherited std/fd ones) */
  if (in_child && opts->in.kind == TV_SP_STDIO_PIPE) {
    CloseHandle(in_child);
  }
  if (in_child && opts->in.kind == TV_SP_STDIO_IGNORE) {
    CloseHandle(in_child);
  }
  if (out_child && opts->out.kind == TV_SP_STDIO_PIPE) {
    CloseHandle(out_child);
  }
  if (out_child && opts->out.kind == TV_SP_STDIO_IGNORE) {
    CloseHandle(out_child);
  }
  if (!opts->combine_stderr && err_child &&
      (opts->err.kind == TV_SP_STDIO_PIPE ||
       opts->err.kind == TV_SP_STDIO_IGNORE)) {
    CloseHandle(err_child);
  }
  free(application);
  free(cmdline);
  free(env_block);
  free(cwd_w);
  if (p) {
    free(p);
  }
  if (err_out) {
    *err_out = err;
  }
  return NULL;
}

static ssize_t subprocess_read_fd(int fd, void *buf, size_t len) {
  int n;
  if (fd < 0) {
    return 0;
  }
  n = _read(fd, buf, (unsigned)len);
  if (n < 0) {
    return -1;
  }
  return n;
}

ssize_t tv_subprocess_write_stdin(tv_subprocess *p, const void *buf,
                                  size_t len) {
  int n;
  if (!p || p->in_fd < 0) {
    return -1;
  }
  n = _write(p->in_fd, buf, (unsigned)len);
  return n;
}

int tv_subprocess_set_nonblocking(int fd, int enable) {
  (void)fd;
  (void)enable;
  return -1; /* anonymous pipes have no non-blocking mode on Windows */
}

static void subprocess_win_capture_exit(tv_subprocess *p) {
  DWORD code = 0;
  if (GetExitCodeProcess((HANDLE)p->hProcess, &code)) {
    p->exited = 1;
    p->exit_code = (int)code;
    p->signaled = 0;
    p->term_signal = 0;
  }
  p->reaped = 1;
}

tv_subprocess_error tv_subprocess_poll(tv_subprocess *p,
                                       tv_subprocess_status *status) {
  DWORD r;
  if (!p) {
    return TV_SP_ERR_INVALID;
  }
  if (p->reaped) {
    subprocess_fill_cached(p, status);
    return TV_SP_OK;
  }
  r = WaitForSingleObject((HANDLE)p->hProcess, 0);
  if (r == WAIT_TIMEOUT) {
    if (status) {
      status->running = 1;
      status->exited = status->signaled = 0;
      status->exit_code = status->term_signal = 0;
    }
    return TV_SP_OK;
  }
  subprocess_win_capture_exit(p);
  subprocess_fill_cached(p, status);
  return TV_SP_OK;
}

tv_subprocess_error tv_subprocess_wait(tv_subprocess *p,
                                       tv_subprocess_status *status) {
  if (!p) {
    return TV_SP_ERR_INVALID;
  }
  if (p->reaped) {
    subprocess_fill_cached(p, status);
    return TV_SP_OK;
  }
  WaitForSingleObject((HANDLE)p->hProcess, INFINITE);
  subprocess_win_capture_exit(p);
  subprocess_fill_cached(p, status);
  return TV_SP_OK;
}

tv_subprocess_error tv_subprocess_wait_timeout(tv_subprocess *p,
                                               tv_subprocess_status *status,
                                               int timeout_ms) {
  DWORD r;
  if (!p) {
    return TV_SP_ERR_INVALID;
  }
  if (p->reaped) {
    subprocess_fill_cached(p, status);
    return TV_SP_OK;
  }
  r = WaitForSingleObject((HANDLE)p->hProcess,
                          timeout_ms < 0 ? INFINITE : (DWORD)timeout_ms);
  if (r == WAIT_TIMEOUT) {
    if (status) {
      status->running = 1;
      status->exited = status->signaled = 0;
      status->exit_code = status->term_signal = 0;
    }
    return TV_SP_OK;
  }
  subprocess_win_capture_exit(p);
  subprocess_fill_cached(p, status);
  return TV_SP_OK;
}

int tv_subprocess_exit_fd(tv_subprocess *p, tv_subprocess_error *err) {
  (void)p;
  if (err) {
    *err = TV_SP_ERR_UNSUPPORTED; /* use tv_subprocess_native_handle() */
  }
  return -1;
}

tv_subprocess_error tv_subprocess_signal(tv_subprocess *p, int sig) {
  if (!p) {
    return TV_SP_ERR_INVALID;
  }
  if (p->reaped || !p->hProcess) {
    return TV_SP_OK;
  }
  /* Windows has no general signal delivery. Only the two that mean "stop"
   * map to a terminate; anything else would be a silent hard kill. */
  if (sig != 15 /*SIGTERM*/ && sig != 9 /*SIGKILL*/) {
    return TV_SP_ERR_UNSUPPORTED;
  }
  if (!TerminateProcess((HANDLE)p->hProcess, 1)) {
    p->last_errno = (int)GetLastError();
    return TV_SP_ERR_SYSTEM;
  }
  return TV_SP_OK;
}

tv_subprocess_error tv_subprocess_terminate(tv_subprocess *p) {
  return tv_subprocess_signal(p, 15 /*SIGTERM*/);
}
tv_subprocess_error tv_subprocess_kill(tv_subprocess *p) {
  return tv_subprocess_signal(p, 9 /*SIGKILL*/);
}

tv_subprocess_error tv_subprocess_signal_group(tv_subprocess *p, int sig) {
  if (!p) {
    return TV_SP_ERR_INVALID;
  }
  if (!p->detached) {
    return TV_SP_ERR_INVALID;
  }
  if (p->reaped || !p->hProcess) {
    return TV_SP_OK;
  }
  (void)sig;
  /* Best-effort: signal the new process group via a console control event. */
  if (!GenerateConsoleCtrlEvent(CTRL_BREAK_EVENT, p->dwProcessId)) {
    /* Fall back to terminating the lead process. */
    if (!TerminateProcess((HANDLE)p->hProcess, 1)) {
      p->last_errno = (int)GetLastError();
      return TV_SP_ERR_SYSTEM;
    }
  }
  return TV_SP_OK;
}

void tv_subprocess_destroy(tv_subprocess *p) {
  if (!p) {
    return;
  }
  subprocess_close_fd(&p->in_fd);
  subprocess_close_fd(&p->out_fd);
  subprocess_close_fd(&p->err_fd);
  if (p->hProcess) {
    CloseHandle((HANDLE)p->hProcess);
    p->hProcess = NULL;
  }
  free(p);
}

#else /* ===================  POSIX BACKEND  =========================== */

static char **subprocess_environ(void) {
#if defined(__APPLE__)
  return *_NSGetEnviron();
#else
  return environ;
#endif
}

static tv_subprocess_error subprocess_err_from_errno(int e) {
  switch (e) {
  case ENOENT:
  case ENOTDIR:
    return TV_SP_ERR_NOTFOUND;
  case EACCES:
  case EPERM:
    return TV_SP_ERR_PERM;
  case ENOMEM:
  case EMFILE:
  case ENFILE:
    return TV_SP_ERR_NOMEM;
  default:
    return TV_SP_ERR_SYSTEM;
  }
}

#ifdef TV_SP_PIPE_LOCK
static pthread_mutex_t subprocess_pipe_lock = PTHREAD_MUTEX_INITIALIZER;
#endif

static int subprocess_cloexec_pipe(int fds[2]) {
#ifdef TV_SP_PIPE_LOCK
  pthread_mutex_lock(&subprocess_pipe_lock);
  int rc = pipe(fds);
  if (rc == 0 && (fcntl(fds[0], F_SETFD, FD_CLOEXEC) == -1 ||
                  fcntl(fds[1], F_SETFD, FD_CLOEXEC) == -1)) {
    int saved = errno;
    close(fds[0]);
    close(fds[1]);
    errno = saved;
    rc = -1;
  }
  pthread_mutex_unlock(&subprocess_pipe_lock);
  if (rc != 0) {
    return -1;
  }
#else
  if (pipe2(fds, O_CLOEXEC) != 0) {
    return -1;
  }
#endif
  for (int i = 0; i < 2; i++) {
    if (fds[i] <= STDERR_FILENO) {
      int high = fcntl(fds[i], F_DUPFD_CLOEXEC, STDERR_FILENO + 1);
      if (high == -1) {
        int saved = errno;
        close(fds[0]);
        close(fds[1]);
        errno = saved;
        return -1;
      }
      close(fds[i]);
      fds[i] = high;
    }
  }
  return 0;
}

/* Decode a waitpid status word into the public struct and cache it. */
static void subprocess_decode(tv_subprocess *p, int wstatus,
                              tv_subprocess_status *out) {
  p->reaped = 1;
  p->pid = 0;
  if (WIFEXITED(wstatus)) {
    p->exited = 1;
    p->exit_code = WEXITSTATUS(wstatus);
    p->signaled = 0;
    p->term_signal = 0;
  } else if (WIFSIGNALED(wstatus)) {
    p->exited = 0;
    p->exit_code = 0;
    p->signaled = 1;
    p->term_signal = WTERMSIG(wstatus);
  }
  if (out) {
    out->running = 0;
    out->exited = p->exited;
    out->exit_code = p->exit_code;
    out->signaled = p->signaled;
    out->term_signal = p->term_signal;
  }
}

/* Configure one child stream (target fd 0/1/2). For PIPE, creates a pipe and
 * records the parent-side fd in *parent_fd and the child-side fd to close in
 * *child_close_fd. Adds the appropriate file actions. `is_input` distinguishes
 * stdin (child reads) from stdout/stderr. */
static tv_subprocess_error
subprocess_setup_stream(posix_spawn_file_actions_t *actions,
                        const tv_subprocess_stdio *cfg, int target,
                        int is_input, int *parent_fd, int *child_close_fd) {
  *parent_fd = -1;
  *child_close_fd = -1;

  switch (cfg->kind) {
  case TV_SP_STDIO_INHERIT: {
#if defined(__APPLE__)
    int flags, rc;
#ifdef TV_SP_PIPE_LOCK
    pthread_mutex_lock(&subprocess_pipe_lock);
#endif
    do {
      flags = fcntl(target, F_GETFD);
    } while (flags == -1 && errno == EINTR);
#ifdef TV_SP_PIPE_LOCK
    pthread_mutex_unlock(&subprocess_pipe_lock);
#endif
    if (flags == -1) {
      return errno == EBADF ? TV_SP_OK : TV_SP_ERR_SPAWN;
    }
    if (flags & FD_CLOEXEC) {
      return TV_SP_OK;
    }
    rc = posix_spawn_file_actions_addinherit_np(actions, target);
    if (rc != 0) {
      errno = rc;
      return TV_SP_ERR_SPAWN;
    }
#endif
    return TV_SP_OK;
  }

  case TV_SP_STDIO_IGNORE:
    if (0 != posix_spawn_file_actions_addopen(actions, target, "/dev/null",
                                              O_RDWR, 0)) {
      return TV_SP_ERR_SPAWN;
    }
    return TV_SP_OK;

  case TV_SP_STDIO_FD:
    if (cfg->fd < 0) {
      return TV_SP_ERR_INVALID;
    }
    if (0 != posix_spawn_file_actions_adddup2(actions, cfg->fd, target)) {
      return TV_SP_ERR_SPAWN;
    }
    return TV_SP_OK;

  case TV_SP_STDIO_PIPE:
  default: {
    int fds[2] = {-1, -1};
    int child_end, parent_end;
    if (0 != subprocess_cloexec_pipe(fds)) {
      return TV_SP_ERR_PIPE;
    }
    child_end = is_input ? fds[0] : fds[1];
    parent_end = is_input ? fds[1] : fds[0];
    if (0 != posix_spawn_file_actions_adddup2(actions, child_end, target)) {
      close(fds[0]);
      close(fds[1]);
      return TV_SP_ERR_SPAWN;
    }
    *parent_fd = parent_end;
    *child_close_fd = child_end;
    return TV_SP_OK;
  }
  }
}

tv_subprocess *tv_subprocess_spawn(const tv_subprocess_options *opts,
                                   tv_subprocess_error *err_out) {
  tv_subprocess *p = NULL;
  tv_subprocess_error err = TV_SP_OK;
  int saved_errno = 0;
  int rc;

  posix_spawn_file_actions_t actions;
  posix_spawnattr_t attr;
  int actions_created = 0;
  int attr_created = 0;
  sigset_t empty_set, full_set;

  int in_parent = -1, out_parent = -1, err_parent = -1;
  int in_child = -1, out_child = -1, err_child = -1;
  char *const *child_env;
  char **argv_copy = NULL;
  pid_t child = 0;

#define SP_FAIL(code)                                                          \
  do {                                                                         \
    err = (code);                                                              \
    saved_errno = errno;                                                       \
    goto cleanup;                                                              \
  } while (0)

  if (!opts || !opts->argv || !opts->argv[0]) {
    if (err_out) {
      *err_out = TV_SP_ERR_INVALID;
    }
    return NULL;
  }
  if (opts->envp && opts->inherit_env) {
    if (err_out) {
      *err_out = TV_SP_ERR_INVALID;
    }
    return NULL;
  }

  p = (tv_subprocess *)calloc(1, sizeof(*p));
  if (!p) {
    if (err_out) {
      *err_out = TV_SP_ERR_NOMEM;
    }
    return NULL;
  }
  p->in_fd = p->out_fd = p->err_fd = -1;
  p->exit_fd = -1;
  p->detached = opts->detached ? 1 : 0;

  if (0 != posix_spawn_file_actions_init(&actions)) {
    SP_FAIL(TV_SP_ERR_SPAWN);
  }
  actions_created = 1;

  if (0 != posix_spawnattr_init(&attr)) {
    SP_FAIL(TV_SP_ERR_SPAWN);
  }
  attr_created = 1;

  /* Clean child signal state: empty mask, default dispositions, so the child
   * does not inherit the embedder's blocked/ignored signals. */
  {
    short flags = POSIX_SPAWN_SETSIGMASK | POSIX_SPAWN_SETSIGDEF;
#if defined(__APPLE__)
    flags |= POSIX_SPAWN_CLOEXEC_DEFAULT;
#endif
    sigemptyset(&empty_set);
    sigfillset(&full_set);
    if (0 != posix_spawnattr_setsigmask(&attr, &empty_set) ||
        0 != posix_spawnattr_setsigdefault(&attr, &full_set)) {
      SP_FAIL(TV_SP_ERR_SPAWN);
    }
#if defined(POSIX_SPAWN_SETSID)
    if (opts->detached) {
      flags |= POSIX_SPAWN_SETSID;
    }
#else
    if (opts->detached) {
      err = TV_SP_ERR_UNSUPPORTED;
      saved_errno = ENOSYS;
      goto cleanup;
    }
#endif
    if (0 != posix_spawnattr_setflags(&attr, flags)) {
      SP_FAIL(TV_SP_ERR_SPAWN);
    }
  }

  if (opts->cwd) {
#if (defined(__APPLE__)) ||                                                    \
    (defined(__GLIBC__) &&                                                     \
     (__GLIBC__ > 2 || (__GLIBC__ == 2 && __GLIBC_MINOR__ >= 29)))
#ifdef __clang__
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wdeprecated-declarations"
#endif
    if (0 != posix_spawn_file_actions_addchdir_np(&actions, opts->cwd)) {
      SP_FAIL(TV_SP_ERR_SPAWN);
    }
#ifdef __clang__
#pragma clang diagnostic pop
#endif
#else
    err = TV_SP_ERR_UNSUPPORTED;
    saved_errno = ENOSYS;
    goto cleanup;
#endif
  }

  err = subprocess_setup_stream(&actions, &opts->in, STDIN_FILENO, 1,
                                &in_parent, &in_child);
  if (err != TV_SP_OK) {
    saved_errno = errno;
    goto cleanup;
  }
  err = subprocess_setup_stream(&actions, &opts->out, STDOUT_FILENO, 0,
                                &out_parent, &out_child);
  if (err != TV_SP_OK) {
    saved_errno = errno;
    goto cleanup;
  }
  if (opts->combine_stderr) {
    if (0 != posix_spawn_file_actions_adddup2(&actions, STDOUT_FILENO,
                                              STDERR_FILENO)) {
      SP_FAIL(TV_SP_ERR_SPAWN);
    }
  } else {
    err = subprocess_setup_stream(&actions, &opts->err, STDERR_FILENO, 0,
                                  &err_parent, &err_child);
    if (err != TV_SP_OK) {
      saved_errno = errno;
      goto cleanup;
    }
  }

  if (opts->envp) {
    child_env = (char *const *)opts->envp;
  } else if (opts->inherit_env) {
    child_env = subprocess_environ();
  } else {
    static char *const empty_env[1] = {NULL};
    child_env = empty_env;
  }

  {
    char *const *child_argv = (char *const *)opts->argv;
    if (opts->argv0) {
      size_t n = 0;
      while (opts->argv[n]) {
        n++;
      }
      argv_copy = (char **)malloc((n + 1) * sizeof(char *));
      if (!argv_copy) {
        SP_FAIL(TV_SP_ERR_NOMEM);
      }
      argv_copy[0] = (char *)opts->argv0;
      for (size_t i = 1; i < n; i++) {
        argv_copy[i] = (char *)opts->argv[i];
      }
      argv_copy[n] = NULL;
      child_argv = argv_copy;
    }

#if defined(TV_SP_PIPE_LOCK) && !defined(__APPLE__)
    pthread_mutex_lock(&subprocess_pipe_lock);
#endif
    if (opts->search_path) {
      rc = posix_spawnp(&child, opts->argv[0], &actions, &attr, child_argv,
                        child_env);
    } else {
      rc = posix_spawn(&child, opts->argv[0], &actions, &attr, child_argv,
                       child_env);
    }
#if defined(TV_SP_PIPE_LOCK) && !defined(__APPLE__)
    pthread_mutex_unlock(&subprocess_pipe_lock);
#endif
  }
  if (0 != rc) {
    err = subprocess_err_from_errno(rc);
    if (err == TV_SP_ERR_SYSTEM) {
      err = TV_SP_ERR_SPAWN;
    }
    saved_errno = rc;
    goto cleanup;
  }

  subprocess_close_fd(&in_child);
  subprocess_close_fd(&out_child);
  subprocess_close_fd(&err_child);

  p->pid = child;
  p->pgid = child;
  p->in_fd = in_parent;
  p->out_fd = out_parent;
  p->err_fd = err_parent;

#if defined(__APPLE__) && defined(F_SETNOSIGPIPE)
  if (p->in_fd >= 0) {
    fcntl(p->in_fd, F_SETNOSIGPIPE, 1);
  }
#endif

  if (actions_created) {
    posix_spawn_file_actions_destroy(&actions);
  }
  if (attr_created) {
    posix_spawnattr_destroy(&attr);
  }
  free(argv_copy);

  if (err_out) {
    *err_out = TV_SP_OK;
  }
  return p;

cleanup:
  if (actions_created) {
    posix_spawn_file_actions_destroy(&actions);
  }
  if (attr_created) {
    posix_spawnattr_destroy(&attr);
  }
  free(argv_copy);
  subprocess_close_fd(&in_parent);
  subprocess_close_fd(&out_parent);
  subprocess_close_fd(&err_parent);
  subprocess_close_fd(&in_child);
  subprocess_close_fd(&out_child);
  subprocess_close_fd(&err_child);
  if (p) {
    p->last_errno = saved_errno;
    free(p);
  }
  if (err_out) {
    *err_out = err;
  }
  if (saved_errno) {
    errno = saved_errno;
  }
  return NULL;
#undef SP_FAIL
}

static ssize_t subprocess_read_fd(int fd, void *buf, size_t len) {
  ssize_t n;
  if (fd < 0) {
    return 0;
  }
  do {
    n = read(fd, buf, len);
  } while (n < 0 && errno == EINTR);
  if (n < 0) {
    if (errno == EAGAIN || errno == EWOULDBLOCK) {
      return 0;
    }
    return -1;
  }
  return n;
}

ssize_t tv_subprocess_write_stdin(tv_subprocess *p, const void *buf,
                                  size_t len) {
  ssize_t n;
  if (!p || p->in_fd < 0) {
    return -1;
  }
  do {
    n = write(p->in_fd, buf, len);
  } while (n < 0 && errno == EINTR);
  if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) {
    return 0;
  }
  return n;
}

int tv_subprocess_set_nonblocking(int fd, int enable) {
  int flags;
  if (fd < 0) {
    return -1;
  }
  flags = fcntl(fd, F_GETFL, 0);
  if (flags == -1) {
    return -1;
  }
  if (enable) {
    flags |= O_NONBLOCK;
  } else {
    flags &= ~O_NONBLOCK;
  }
  return fcntl(fd, F_SETFL, flags);
}

tv_subprocess_error tv_subprocess_poll(tv_subprocess *p,
                                       tv_subprocess_status *status) {
  pid_t r;
  int wstatus = 0;
  if (!p) {
    return TV_SP_ERR_INVALID;
  }
  if (p->reaped) {
    subprocess_fill_cached(p, status);
    return TV_SP_OK;
  }
  do {
    r = waitpid(p->pid, &wstatus, WNOHANG);
  } while (r == -1 && errno == EINTR);

  if (r == 0) {
    if (status) {
      status->running = 1;
      status->exited = status->signaled = 0;
      status->exit_code = status->term_signal = 0;
    }
    return TV_SP_OK;
  }
  if (r < 0) {
    p->reaped = 1;
    p->pid = 0;
    subprocess_fill_cached(p, status);
    return TV_SP_OK;
  }
  subprocess_decode(p, wstatus, status);
  return TV_SP_OK;
}

tv_subprocess_error tv_subprocess_wait(tv_subprocess *p,
                                       tv_subprocess_status *status) {
  pid_t r;
  int wstatus = 0;
  if (!p) {
    return TV_SP_ERR_INVALID;
  }
  if (p->reaped) {
    subprocess_fill_cached(p, status);
    return TV_SP_OK;
  }
  do {
    r = waitpid(p->pid, &wstatus, 0);
  } while (r == -1 && errno == EINTR);

  if (r < 0) {
    p->reaped = 1;
    p->pid = 0;
    p->last_errno = errno;
    subprocess_fill_cached(p, status);
    return TV_SP_OK;
  }
  subprocess_decode(p, wstatus, status);
  return TV_SP_OK;
}

tv_subprocess_error tv_subprocess_wait_timeout(tv_subprocess *p,
                                               tv_subprocess_status *status,
                                               int timeout_ms) {
  struct timespec deadline, now;
  if (!p) {
    return TV_SP_ERR_INVALID;
  }
  if (timeout_ms <= 0) {
    return tv_subprocess_poll(p, status);
  }
  clock_gettime(CLOCK_MONOTONIC, &deadline);
  deadline.tv_sec += timeout_ms / 1000;
  deadline.tv_nsec += (long)(timeout_ms % 1000) * 1000000L;
  if (deadline.tv_nsec >= 1000000000L) {
    deadline.tv_sec += 1;
    deadline.tv_nsec -= 1000000000L;
  }

  for (;;) {
    tv_subprocess_error e = tv_subprocess_poll(p, status);
    if (e != TV_SP_OK) {
      return e;
    }
    if (!status || !status->running) {
      return TV_SP_OK;
    }
    clock_gettime(CLOCK_MONOTONIC, &now);
    if (now.tv_sec > deadline.tv_sec ||
        (now.tv_sec == deadline.tv_sec && now.tv_nsec >= deadline.tv_nsec)) {
      return TV_SP_OK;
    }
    {
      struct timespec slp = {0, 2000000L};
      nanosleep(&slp, NULL);
    }
  }
}

int tv_subprocess_exit_fd(tv_subprocess *p, tv_subprocess_error *err) {
  if (!p) {
    if (err) {
      *err = TV_SP_ERR_INVALID;
    }
    return -1;
  }
  if (p->exit_fd >= 0) {
    if (err) {
      *err = TV_SP_OK;
    }
    return p->exit_fd;
  }
  if (p->reaped || p->pid <= 0) {
    if (err) {
      *err = TV_SP_ERR_INVALID;
    }
    return -1;
  }
#if defined(__APPLE__)
  {
    int kq = kqueue();
    struct kevent kev;
    if (kq < 0) {
      p->last_errno = errno;
      if (err) {
        *err = TV_SP_ERR_SYSTEM;
      }
      return -1;
    }
    EV_SET(&kev, p->pid, EVFILT_PROC, EV_ADD, NOTE_EXIT, 0, NULL);
    if (kevent(kq, &kev, 1, NULL, 0, NULL) < 0) {
      p->last_errno = errno;
      close(kq);
      if (err) {
        *err = TV_SP_ERR_SYSTEM;
      }
      return -1;
    }
    p->exit_fd = kq;
    if (err) {
      *err = TV_SP_OK;
    }
    return kq;
  }
#elif defined(__linux__) && defined(SYS_pidfd_open)
  {
    int fd = (int)syscall(SYS_pidfd_open, p->pid, 0);
    if (fd < 0) {
      p->last_errno = errno;
      if (err) {
        *err = TV_SP_ERR_UNSUPPORTED;
      }
      return -1;
    }
    p->exit_fd = fd;
    if (err) {
      *err = TV_SP_OK;
    }
    return fd;
  }
#else
  if (err) {
    *err = TV_SP_ERR_UNSUPPORTED;
  }
  return -1;
#endif
}

tv_subprocess_error tv_subprocess_signal(tv_subprocess *p, int sig) {
  if (!p) {
    return TV_SP_ERR_INVALID;
  }
  if (p->reaped || p->pid <= 0) {
    return TV_SP_OK; /* already gone; never kill(0, ...) */
  }
  if (kill(p->pid, sig) != 0) {
    p->last_errno = errno;
    return subprocess_err_from_errno(errno);
  }
  return TV_SP_OK;
}

tv_subprocess_error tv_subprocess_terminate(tv_subprocess *p) {
  return tv_subprocess_signal(p, SIGTERM);
}

tv_subprocess_error tv_subprocess_kill(tv_subprocess *p) {
  return tv_subprocess_signal(p, SIGKILL);
}

tv_subprocess_error tv_subprocess_signal_group(tv_subprocess *p, int sig) {
  if (!p) {
    return TV_SP_ERR_INVALID;
  }
  if (!p->detached) {
    return TV_SP_ERR_INVALID;
  }
  if (p->reaped || p->pgid <= 0) {
    return TV_SP_OK;
  }
  if (kill(-p->pgid, sig) != 0) {
    p->last_errno = errno;
    return subprocess_err_from_errno(errno);
  }
  return TV_SP_OK;
}

void tv_subprocess_destroy(tv_subprocess *p) {
  if (!p) {
    return;
  }
  subprocess_close_fd(&p->in_fd);
  subprocess_close_fd(&p->out_fd);
  subprocess_close_fd(&p->err_fd);
  subprocess_close_fd(&p->exit_fd);

  if (!p->reaped && p->pid > 0) {
    pid_t r;
    int wstatus = 0;
    do {
      r = waitpid(p->pid, &wstatus, WNOHANG);
    } while (r == -1 && errno == EINTR);
    if (r == p->pid) {
      p->reaped = 1;
      p->pid = 0;
    }
  }
  free(p);
}

#endif /* _WIN32 / POSIX */

/* ---- shared read accessors (use the per-platform subprocess_read_fd) ---- */

ssize_t tv_subprocess_read_stdout(tv_subprocess *p, void *buf, size_t len) {
  return p ? subprocess_read_fd(p->out_fd, buf, len) : -1;
}
ssize_t tv_subprocess_read_stderr(tv_subprocess *p, void *buf, size_t len) {
  return p ? subprocess_read_fd(p->err_fd, buf, len) : -1;
}

#if defined(_WIN32)
static int subprocess_read_ready(int *fd, void *buf, size_t cap, size_t *n) {
  HANDLE h = (HANDLE)_get_osfhandle(*fd);
  DWORD available, received;
  if (PeekNamedPipe(h, NULL, 0, NULL, &available, NULL)) {
    if (!available) return 0;
    if (available > cap) available = (DWORD)cap;
    if (ReadFile(h, buf, available, &received, NULL)) {
      *n = received;
      if (!received) subprocess_close_fd(fd);
      return 0;
    }
  }
  DWORD error = GetLastError();
  if (error == ERROR_BROKEN_PIPE || error == ERROR_PIPE_NOT_CONNECTED) {
    subprocess_close_fd(fd);
    return 0;
  }
  return (int)error;
}
#endif

int tv_subprocess_read_output(tv_subprocess *p, void *out, size_t out_len,
                              void *err, size_t err_len, size_t *out_read,
                              size_t *err_read) {
  if (!p || !out || !err || out == err || !out_len || !err_len ||
      !out_read || !err_read || out_read == err_read) {
    errno = EINVAL;
    return -1;
  }
  if (!p->reading_output && (p->out_fd < 0 || p->err_fd < 0)) {
    errno = EBADF;
    return -1;
  }
  p->reading_output = 1;
  *out_read = *err_read = 0;
  int *fd[] = {&p->out_fd, &p->err_fd};
  void *buf[] = {out, err};
  size_t cap[] = {out_len > INT_MAX ? INT_MAX : out_len,
                  err_len > INT_MAX ? INT_MAX : err_len};
  size_t *count[] = {out_read, err_read};
#if defined(_WIN32)
  DWORD delay = 1;
#endif
  while (p->out_fd >= 0 || p->err_fd >= 0) {
#if defined(_WIN32)
    for (int i = 0; i < 2; i++) {
      if (*fd[i] < 0) continue;
      int e = subprocess_read_ready(fd[i], buf[i], cap[i], count[i]);
      if (e) {
        p->last_errno = e;
        goto failed;
      }
    }
    if (*out_read || *err_read) break;
    if (p->out_fd >= 0 || p->err_fd >= 0) {
      Sleep(delay);
      if (delay < 8) delay *= 2;
    }
#else
    struct pollfd pipes[] = {{p->out_fd, POLLIN, 0}, {p->err_fd, POLLIN, 0}};
    if (poll(pipes, 2, -1) < 0) {
      if (errno == EINTR) continue;
      p->last_errno = errno;
      goto failed;
    }
    for (int i = 0; i < 2; i++) {
      if (!pipes[i].revents) continue;
      if (!(pipes[i].revents & (POLLIN | POLLHUP))) {
        p->last_errno = (pipes[i].revents & POLLNVAL) ? EBADF : EIO;
        goto failed;
      }
      ssize_t n = read(*fd[i], buf[i], cap[i]);
      if (n < 0) {
        if (errno == EINTR || errno == EAGAIN || errno == EWOULDBLOCK) continue;
        p->last_errno = errno;
        goto failed;
      }
      if (!n) subprocess_close_fd(fd[i]);
      *count[i] = (size_t)n;
    }
    if (*out_read || *err_read) break;
#endif
  }
  return 0;

failed:
  subprocess_close_fd(&p->out_fd);
  subprocess_close_fd(&p->err_fd);
#if defined(_WIN32)
  errno = EIO;
#else
  errno = p->last_errno;
#endif
  return -1;
}

int tv_subprocess_close_stdin(tv_subprocess *p) {
  if (!p) {
    return -1;
  }
  if (p->in_fd >= 0) {
    int r;
#if defined(_WIN32)
    r = _close(p->in_fd);
#else
    r = close(p->in_fd);
#endif
    p->in_fd = -1;
    return r;
  }
  return 0;
}

tv_subprocess *tv_subprocess_spawnv(const char *const *argv,
                                    tv_subprocess_error *err) {
  tv_subprocess_options opts;
  memset(&opts, 0, sizeof(opts));
  opts.argv = argv;
  opts.inherit_env = 1;
  opts.search_path = 1;
  return tv_subprocess_spawn(&opts, err);
}
