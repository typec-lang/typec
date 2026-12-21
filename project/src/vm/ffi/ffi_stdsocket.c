#define _GNU_SOURCE

#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif

#include "tvapi.h"
#include "tv_io_platform.h"
#include "vendor/sha1/sha1.h"
#include "tv_sock.h"
#include "tv_socket_span.h"
#include "tv_memmem.h"
#include <errno.h>
#ifdef __linux__
#include <sched.h>
#include <sys/sendfile.h>
#endif
#include <stdio.h>
#include <string.h>

#if defined(__linux__) || defined(__APPLE__) || defined(__FreeBSD__) || defined(__OpenBSD__) || defined(__ANDROID__)
    #define TV_HAS_UNIX_SOCKETS 1
    #include <sys/un.h>
#elif defined(_WIN32)
    #include <afunix.h>
    #define TV_HAS_UNIX_SOCKETS 1
#else
    #define TV_HAS_UNIX_SOCKETS 0
#endif

static int set_nonblocking(int fd) {
    return tv_sock_set_nonblocking((tv_fd_t)fd, 1);
}


static void ffi_socket_tcp(tv_core* core, tv_reg* args) {
    int fd = socket(AF_INET, SOCK_STREAM, 0);
    if (fd >= 0) {
        set_nonblocking(fd);
        tvffi_io_attach(fd);
#if TV_IO_HAS_EPOLL
        tvffi_host->io_fd_stream(fd);
#endif
        int opt = 1;
        if (tv_sock_setopt((tv_fd_t)fd, SOL_SOCKET, SO_REUSEADDR, &opt, sizeof(opt)) < 0) {
            fprintf(stderr, "ffi_socket_tcp: SO_REUSEADDR failed: %s\n",
                    strerror(tv_sock_errno()));
        }
#ifdef SO_REUSEPORT
        if (tv_sock_setopt((tv_fd_t)fd, SOL_SOCKET, SO_REUSEPORT, &opt, sizeof(opt)) < 0) {
            fprintf(stderr, "ffi_socket_tcp: SO_REUSEPORT failed: %s\n",
                    strerror(tv_sock_errno()));
        }
#endif
    }
    args[0].i64 = fd >= 0 ? (int64_t)fd : -(int64_t)tv_sock_errno();
}

static void ffi_socket_bind(tv_core* core, tv_reg* args) {
    int32_t  fd   = args[0].i32;
    uint32_t ip   = args[1].u32;
    uint16_t port = (uint16_t)args[2].u16;

    struct sockaddr_in addr;
    memset(&addr, 0, sizeof(addr));
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(ip);
    addr.sin_port = htons(port);

    int rc = bind(fd, (struct sockaddr*)&addr, sizeof(addr));
    args[0].i64 = rc < 0 ? -(int64_t)tv_sock_errno() : 0;
}

static void ffi_socket_listen(tv_core* core, tv_reg* args) {
    int32_t fd      = args[0].i32;
    int32_t backlog = args[1].i32;

    int rc = listen(fd, backlog);
    args[0].i64 = rc < 0 ? -(int64_t)tv_sock_errno() : 0;
}

static void ffi_socket_accept(tv_core* core, tv_reg* args) {
    int32_t fd = args[0].i32;

    struct sockaddr_in client_addr;
    socklen_t addr_len = sizeof(client_addr);
/* The old guard was TV_IO_COMPLETION_BASED alone, which is also true on IOCP,
 * where neither accept4 nor SOCK_NONBLOCK exists. Two separate questions were
 * riding on one macro: "does this backend want a non-blocking accepted socket"
 * (every completion backend does) and "can it be had in one call" (Linux only).
 * Split, so kqueue keeps its plain blocking accept exactly as before. */
#if defined(__linux__) && TV_IO_COMPLETION_BASED
    int client_fd = accept4(fd, (struct sockaddr*)&client_addr,
                            &addr_len, SOCK_NONBLOCK | SOCK_CLOEXEC);
#else
    int client_fd = accept(fd, (struct sockaddr*)&client_addr, &addr_len);
#  if !defined(_WIN32)
    if (client_fd >= 0) fcntl(client_fd, F_SETFD, FD_CLOEXEC);
#  endif
#  if TV_IO_COMPLETION_BASED
    if (client_fd >= 0) set_nonblocking(client_fd);
#  endif
#endif

    if (client_fd < 0 && (tv_sock_would_block(tv_sock_errno()))) {
        tvffi_io_submit_request(core, TV_IO_OP_ACCEPT, fd,
            NULL, 0, 0, TV_IO_RES_I32, TV_FD_SOCKET);
        return;
    }

    if (client_fd < 0 && (tv_sock_errno() == EMFILE || tv_sock_errno() == ENFILE
                       || tv_sock_errno() == ENOBUFS || tv_sock_errno() == ENOMEM
                       || tv_sock_errno() == ECONNABORTED)) {
        tvffi_io_submit_request(core, TV_IO_OP_ACCEPT, fd,
            NULL, 0, 0, TV_IO_RES_I32, TV_FD_SOCKET);
        return;
    }

    if (client_fd >= 0) {
#if !TV_IO_COMPLETION_BASED
        set_nonblocking(client_fd);
#endif
        tvffi_io_attach(client_fd);
#if TV_IO_HAS_EPOLL
        tvffi_host->io_fd_stream(client_fd);
#endif
        int opt = 1;
        tv_sock_setopt((tv_fd_t)client_fd, IPPROTO_TCP, TCP_NODELAY, &opt, sizeof(opt));
#ifdef TCP_QUICKACK
        tv_sock_setopt((tv_fd_t)client_fd, IPPROTO_TCP, TCP_QUICKACK, &opt, sizeof(opt));
#endif
    }
    args[0].i64 = (client_fd < 0) ? -(int64_t)tv_sock_errno() : (int64_t)client_fd;
}

static void ffi_socket_read(tv_core* core, tv_reg* args) {
    int32_t  fd  = args[0].i32;
    tv_array* arr = (tv_array*)args[1].ptr;
    uint32_t len = span_len(0, args[2].u64, arr->len);

#if TV_IO_COMPLETION_BASED
    tvffi_io_submit_request(core, TV_IO_OP_READ, fd,
        arr->data, len, 0, TV_IO_RES_I32, TV_FD_SOCKET);
#else
#if TV_IO_HAS_EPOLL
    int tracked = fd >= 0 && core->io_req.wait_first_fd == fd + 1;
    if (tracked && core->io_req.short_read == 2 && core->io_req.wait_first_left) {
        core->io_req.short_read = 0;
        core->io_req.wait_first_left--;
        tvffi_io_submit_request(core, TV_IO_OP_READ, fd,
            arr->data, len, 0, TV_IO_RES_I32, TV_FD_SOCKET);
        return;
    }
#endif
    ssize_t n = tv_sock_recv((tv_fd_t)fd, arr->data, (int)len);
    if (n >= 0) {
#if TV_IO_HAS_EPOLL
        if (n > 0 && (uint32_t)n < len && tvffi_host->io_fd_is_stream(fd)) {
            if (!tracked) {
                core->io_req.wait_first_fd = fd + 1;
                core->io_req.wait_first_left = 0;
            }
            core->io_req.short_read = 1;
        } else if (tracked) {
            core->io_req.short_read = 0;
        }
#endif
        args[0].i64 = (int64_t)n;
        return;
    }
    if (tv_sock_would_block(tv_sock_errno())) {
#if TV_IO_HAS_EPOLL
        if (tracked && core->io_req.short_read == 2)
            core->io_req.wait_first_left = TV_IO_WAIT_FIRST_RUNS;
        if (tracked) core->io_req.short_read = 0;
#endif
        tvffi_io_submit_request(core, TV_IO_OP_READ, fd,
            arr->data, len, 0, TV_IO_RES_I32, TV_FD_SOCKET);
        return;
    }
    args[0].i64 = -(int64_t)tv_sock_errno();
#endif
}

static void send_span(tv_core* core, tv_reg* args, int32_t fd, uint8_t* data, uint32_t len) {
#if TV_IO_COMPLETION_BASED
    (void)args;
    tvffi_io_submit_request(core, TV_IO_OP_WRITE, fd,
        data, len, 0, TV_IO_RES_I32, TV_FD_SOCKET);
#else
#if TV_IO_HAS_EPOLL
    if (core->io_req.short_read == 1 && fd >= 0 && core->io_req.wait_first_fd == fd + 1)
        core->io_req.short_read = 2;
#endif
    ssize_t n = tv_sock_send((tv_fd_t)fd, data, (int)len);
    if (n >= 0) {
        args[0].i64 = (int64_t)n;
        return;
    }
    if (tv_sock_would_block(tv_sock_errno())) {
        tvffi_io_submit_request(core, TV_IO_OP_WRITE, fd,
            data, len, 0, TV_IO_RES_I32, TV_FD_SOCKET);
        return;
    }
    args[0].i64 = -(int64_t)tv_sock_errno();
#endif
}

static void ffi_socket_write(tv_core* core, tv_reg* args) {
    tv_array* arr = (tv_array*)args[1].ptr;
    send_span(core, args, args[0].i32, arr->data, span_len(0, args[2].u64, arr->len));
}

static void ffi_socket_write_from(tv_core* core, tv_reg* args) {
    tv_array* arr = (tv_array*)args[1].ptr;
    uint64_t start = args[2].u64;
    uint32_t len = span_len(start, args[3].u64, arr->len);
    send_span(core, args, args[0].i32, len ? arr->data + start : arr->data, len);
}

static void ffi_socket_writev(tv_core* core, tv_reg* args) {
    int32_t fd = args[0].i32;
    tv_socket_spans pair = tv_socket_pair_spans(args, TV_IO_OP_WRITEV);

#if TV_IO_COMPLETION_BASED
    tvffi_io_submit_requestv(core, TV_IO_OP_WRITEV, fd,
        pair.buf, pair.len, pair.buf2, pair.len2, 0, TV_IO_RES_I32, TV_FD_SOCKET);
#else
    struct iovec iov[2];
    iov[0].iov_base = pair.buf;
    iov[0].iov_len  = pair.len;
    iov[1].iov_base = pair.buf2;
    iov[1].iov_len  = pair.len2;

    ssize_t n = writev(fd, iov, 2);
    if (n >= 0) {
        args[0].i64 = (int64_t)n;
        return;
    }
    if (tv_sock_would_block(tv_sock_errno())) {
        tvffi_io_submit_requestv(core, TV_IO_OP_WRITEV, fd,
            pair.buf, pair.len, pair.buf2, pair.len2, 0, TV_IO_RES_I32, TV_FD_SOCKET);
        return;
    }
    args[0].i64 = -(int64_t)tv_sock_errno();
#endif
}

static void ffi_socket_sendfile(tv_core* core, tv_reg* args) {
    (void)core;
    int sock      = args[0].i32;
    int filefd    = args[1].i32;
    if (args[2].u64 > (uint64_t)INT64_MAX || args[3].u64 > (uint64_t)INT64_MAX) {
        args[0].i64 = -EINVAL;
        return;
    }
    off_t offset  = (off_t)args[2].u64;
    off_t count   = (off_t)args[3].u64;
    off_t total   = 0;

    while (1) {
#if defined(__APPLE__)
        off_t len = (count > 0) ? (count - total) : 0;
        int r = sendfile(filefd, sock, offset + total, &len, NULL, 0);
        total += len;
        if (r == 0) { break; }
        int err = errno;
        if (count > 0 && total >= count) { break; }
        if (err == EINTR) { continue; }
        if (tv_sock_would_block(err)) {
            struct pollfd pfd; pfd.fd = sock; pfd.events = POLLOUT; pfd.revents = 0;
            tv_sock_poll(&pfd, 1, 5000);
            continue;
        }
        args[0].i64 = total > 0 ? (int64_t)total : -(int64_t)err; return;
#elif defined(__linux__)
        size_t want = (count > 0) ? (size_t)(count - total) : (size_t)(1 << 20);
        if (want > (size_t)0x7ffff000) want = (size_t)0x7ffff000;
        off_t off = offset + total;
        ssize_t n = sendfile(sock, filefd, &off, want);
        if (n > 0) { total += n; if (count > 0 && total >= count) break; continue; }
        if (n == 0) { break; }
        int err = errno;
        if (err == EINTR) { continue; }
        if (tv_sock_would_block(err)) {
            struct pollfd pfd; pfd.fd = sock; pfd.events = POLLOUT; pfd.revents = 0;
            tv_sock_poll(&pfd, 1, 5000);
            continue;
        }
        args[0].i64 = total > 0 ? (int64_t)total : -(int64_t)err; return;
#else
        (void)sock; (void)filefd; (void)offset; (void)count;
        args[0].i64 = -ENOTSUP; return;
#endif
    }
    args[0].i64 = (int64_t)total;
}

static void ffi_socket_read_send(tv_core* core, tv_reg* args) {
    int32_t fd = args[0].i32;
    tv_socket_spans pair = tv_socket_pair_spans(args, TV_IO_OP_RECV_SEND_LINKED);

#if TV_IO_HAS_IOCP
    /* The inline read almost never finds data here; see the IO guide. */
    tvffi_io_submit_requestv(core, TV_IO_OP_RECV_SEND_LINKED, fd,
        pair.buf, pair.len, pair.buf2, pair.len2, 0,
        TV_IO_RES_I32, TV_FD_SOCKET);
    return;
#endif
    /* Try the read inline first; only EAGAIN goes to the backend as the pair. */
    ssize_t n = tv_sock_recv((tv_fd_t)fd, pair.buf, (int)pair.len);
    if (n > 0) {
        long s = tv_sock_send((tv_fd_t)fd, pair.buf2, (int)pair.len2);
        (void)s;
        args[0].i64 = (int64_t)n;
        return;
    }
    if (n == 0) {
        args[0].i64 = 0;
        return;
    }
    if (tv_sock_would_block(tv_sock_errno())) {
        tvffi_io_submit_requestv(core, TV_IO_OP_RECV_SEND_LINKED, fd,
            pair.buf, pair.len, pair.buf2, pair.len2, 0,
            TV_IO_RES_I32, TV_FD_SOCKET);
        return;
    }
    args[0].i64 = -(int64_t)tv_sock_errno();
}

static void ffi_socket_close(tv_core* core, tv_reg* args) {
    int32_t fd = args[0].i32;
#if TV_IO_HAS_EPOLL
    if (fd >= 0 && core->io_req.wait_first_fd == fd + 1) core->io_req.wait_first_fd = 0;
#endif
#if !defined(_WIN32)
    tvffi_host->io_fd_closed(core, fd);
#endif
    int rc = tv_sock_close((tv_fd_t)fd);
    args[0].i64 = rc < 0 ? -(int64_t)tv_sock_errno() : 0;
}

static void ffi_socket_setopt(tv_core* core, tv_reg* args) {
    int32_t fd  = args[0].i32;
    int32_t opt = args[1].i32;
    int32_t val = args[2].i32;

    int level = SOL_SOCKET;
    int optname;
    switch (opt) {
        case 0: optname = SO_REUSEADDR; break;
        case 1:
#ifdef SO_REUSEPORT
            optname = SO_REUSEPORT;
#else
            args[0].i64 = -ENOTSUP;
            return;
#endif
            break;
        case 2: optname = SO_KEEPALIVE; break;
        case 3:
            level = IPPROTO_TCP;
            optname = TCP_NODELAY;
            break;
        case 4:
#ifdef SO_INCOMING_CPU
            /* On a reuseport listener: connections arriving on this CPU's NIC
             * queue are steered to it. The value is a worker index; it maps
             * to the i-th CPU the process may run on. */
            {
                cpu_set_t allowed;
                CPU_ZERO(&allowed);
                if (sched_getaffinity(0, sizeof(allowed), &allowed) == 0) {
                    int n = CPU_COUNT(&allowed);
                    if (n > 0) {
                        int want = (int)(((unsigned)val) % (unsigned)n), seen = 0;
                        for (int c = 0; c < CPU_SETSIZE; c++)
                            if (CPU_ISSET(c, &allowed) && seen++ == want) { val = c; break; }
                    }
                }
            }
            optname = SO_INCOMING_CPU;
#else
            args[0].i64 = -ENOTSUP;
            return;
#endif
            break;
        case 5:
#ifdef TCP_DEFER_ACCEPT
            /* On a listener: the accept completes only once data has arrived,
             * with the value as the timeout in seconds, so the first read of
             * a new connection does not wait a poll round trip. */
            level = IPPROTO_TCP;
            optname = TCP_DEFER_ACCEPT;
#else
            args[0].i64 = -ENOTSUP;
            return;
#endif
            break;
        default:
            args[0].i64 = -ENOTSUP;
            return;
    }

    int rc = tv_sock_setopt((tv_fd_t)fd, level, optname, &val, sizeof(val));
    args[0].i64 = rc < 0 ? -(int64_t)tv_sock_errno() : 0;
}

static void ffi_socket_connect(tv_core* core, tv_reg* args) {
    int32_t  fd   = args[0].i32;
    uint32_t ip   = args[1].u32;
    uint16_t port = (uint16_t)args[2].u16;

#if TV_IO_COMPLETION_BASED
    tvffi_io_submit_connect(core, fd, ip, port, TV_FD_SOCKET);
#else
    struct sockaddr_in addr;
    memset(&addr, 0, sizeof(addr));
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(ip);
    addr.sin_port = htons(port);

    int rc = connect(fd, (struct sockaddr*)&addr, sizeof(addr));
    if (rc < 0) {
        int err = tv_sock_errno();
        if (err == EINPROGRESS || err == EAGAIN) {
            tvffi_io_submit_connect(core, fd, ip, port, TV_FD_SOCKET);
            return;
        }
        if (err == EISCONN) {
            rc = 0;
        }
    }

    if (rc < 0 && tv_sock_errno() == EISCONN) {
        rc = 0;
    } else if (rc < 0) {
        int so_err = 0;
        int so_len = (int)sizeof(so_err);
        if (tv_sock_getopt((tv_fd_t)fd, SOL_SOCKET, SO_ERROR, &so_err, &so_len) == 0) {
            rc = so_err == 0 ? 0 : -so_err;
        } else {
            rc = -tv_sock_errno();
        }
    }

    args[0].i64 = (int64_t)rc;
#endif
}


static void ffi_parse_ipv4(tv_core* core, tv_reg* args) {
    tv_string* str = (tv_string*)args[0].ptr;

    uint32_t result = 0;
    const char* text = tvffi_cstr(core, str);
    if (text) {
        struct in_addr addr;
        if (inet_pton(AF_INET, text, &addr) == 1) {
            result = ntohl(addr.s_addr);
        }
    }
    args[0].u64 = (uint64_t)result;
}


static void ffi_socket_shutdown(tv_core* core, tv_reg* args) {
    int32_t fd  = args[0].i32;
    int32_t how = args[1].i32;

    int native_how;
    switch (how) {
        case 0: native_how = SHUT_RD; break;
        case 1: native_how = SHUT_WR; break;
        case 2: native_how = SHUT_RDWR; break;
        default:
            args[0].i64 = -EINVAL;
            return;
    }

    int rc = shutdown(fd, native_how);
    args[0].i64 = (int64_t)(int32_t)(rc < 0 ? -tv_sock_errno() : 0);
}

static void ffi_socket_getpeername(tv_core* core, tv_reg* args) {
    int32_t fd = args[0].i32;

    struct sockaddr_in addr;
    socklen_t addr_len = sizeof(addr);
    if (getpeername(fd, (struct sockaddr*)&addr, &addr_len) == 0 &&
        addr.sin_family == AF_INET) {
        args[0].u64 = (uint64_t)ntohl(addr.sin_addr.s_addr);
        args[1].u64 = (uint64_t)ntohs(addr.sin_port);
    } else {
        args[0].u64 = 0;
        args[1].u64 = 0;
    }
}

static void ffi_socket_getsockname(tv_core* core, tv_reg* args) {
    int32_t fd = args[0].i32;

    struct sockaddr_in addr;
    socklen_t addr_len = sizeof(addr);
    if (getsockname(fd, (struct sockaddr*)&addr, &addr_len) == 0 &&
        addr.sin_family == AF_INET) {
        args[0].u64 = (uint64_t)ntohl(addr.sin_addr.s_addr);
        args[1].u64 = (uint64_t)ntohs(addr.sin_port);
    } else {
        args[0].u64 = 0;
        args[1].u64 = 0;
    }
}


static void ffi_socket_udp(tv_core* core, tv_reg* args) {
    int fd = socket(AF_INET, SOCK_DGRAM, 0);
    if (fd >= 0) {
        set_nonblocking(fd);
        tvffi_io_attach(fd);
    }
    args[0].i64 = fd >= 0 ? (int64_t)fd : -(int64_t)tv_sock_errno();
}

static void ffi_socket_sendto(tv_core* core, tv_reg* args) {
    int32_t  fd   = args[0].i32;
    tv_array* arr = (tv_array*)args[1].ptr;
    uint32_t len  = span_len(0, args[2].u64, arr->len);
    uint32_t ip   = args[3].u32;
    uint16_t port = (uint16_t)args[4].u16;

    struct sockaddr_in addr;
    memset(&addr, 0, sizeof(addr));
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(ip);
    addr.sin_port = htons(port);

    ssize_t n = sendto(fd, arr->data, len, 0,
                       (struct sockaddr*)&addr, sizeof(addr));
    args[0].i64 = n < 0 ? -(int64_t)tv_sock_errno() : (int64_t)n;
}

static void ffi_socket_recvfrom(tv_core* core, tv_reg* args) {
    int32_t  fd  = args[0].i32;
    tv_array* arr = (tv_array*)args[1].ptr;
    uint32_t len = span_len(0, args[2].u64, arr->len);

#if TV_IO_COMPLETION_BASED
    struct sockaddr_in sender;
    socklen_t sender_len = sizeof(sender);
    ssize_t n = recvfrom(fd, arr->data, len, 0,
                         (struct sockaddr*)&sender, &sender_len);
    if ((n < 0 && tv_sock_would_block(tv_sock_errno())) || (n == 0 && sender_len == 0)) {
        args[0].i64 = -EINTR;
        args[1].u64 = 0;
        args[2].u64 = 0;
        tvffi_io_submit_request(core, TV_IO_OP_POLL_READ, fd,
            NULL, 0, 1, TV_IO_RES_NONE, TV_FD_SOCKET);
        return;
    }
    if (n < 0) {
        args[0].i64 = (int64_t)(-tv_sock_errno());
        args[1].u64 = 0;
        args[2].u64 = 0;
    } else {
        args[0].i64 = (int64_t)n;
        args[1].u64 = (uint64_t)ntohl(sender.sin_addr.s_addr);
        args[2].u64 = (uint64_t)ntohs(sender.sin_port);
    }
#else
    struct sockaddr_in sender;
    socklen_t sender_len = sizeof(sender);
    ssize_t n = recvfrom(fd, arr->data, len, 0,
                         (struct sockaddr*)&sender, &sender_len);

    if ((n < 0 && tv_sock_would_block(tv_sock_errno())) || (n == 0 && sender_len == 0)) {
        tvffi_io_submit_request(core, TV_IO_OP_READ, fd,
            arr->data, len, 0, TV_IO_RES_I32, TV_FD_SOCKET);
        return;
    }

    if (n < 0) {
        args[0].i64 = (int64_t)(-tv_sock_errno());
        args[1].u64 = 0;
        args[2].u64 = 0;
    } else {
        args[0].i64 = (int64_t)n;
        args[1].u64 = (uint64_t)ntohl(sender.sin_addr.s_addr);
        args[2].u64 = (uint64_t)ntohs(sender.sin_port);
    }
#endif
}


static void ffi_socket_unix(tv_core* core, tv_reg* args) {
#if TV_HAS_UNIX_SOCKETS
    int fd = socket(AF_UNIX, SOCK_STREAM, 0);
    if (fd >= 0) {
        set_nonblocking(fd);
        tvffi_io_attach(fd);
#if TV_IO_HAS_EPOLL
        tvffi_host->io_fd_stream(fd);
#endif
    }
    args[0].i64 = fd >= 0 ? (int64_t)fd : -(int64_t)tv_sock_errno();
#else
    args[0].i64 = -1;
#endif
}

static void ffi_socket_unix_bind(tv_core* core, tv_reg* args) {
    int32_t fd          = args[0].i32;
    tv_string* path     = (tv_string*)args[1].ptr;

#if TV_HAS_UNIX_SOCKETS
    struct sockaddr_un addr;
    memset(&addr, 0, sizeof(addr));
    addr.sun_family = AF_UNIX;

    if (!tvffi_cstr(core, path)) {
        args[0].i64 = -1;
        return;
    }
    if (path->len >= sizeof(addr.sun_path)) {
        args[0].i64 = -ENAMETOOLONG;
        return;
    }
    memcpy(addr.sun_path, path->data, path->len);
    addr.sun_path[path->len] = '\0';

    int rc = bind(fd, (struct sockaddr*)&addr, sizeof(addr));
    args[0].i64 = (int64_t)(int32_t)(rc < 0 ? -tv_sock_errno() : 0);
#else
    (void)fd; (void)path;
    args[0].i64 = -1;
#endif
}

static void ffi_socket_unix_connect(tv_core* core, tv_reg* args) {
#if TV_HAS_UNIX_SOCKETS
    int32_t fd          = args[0].i32;
    tv_string* path     = (tv_string*)args[1].ptr;

#if TV_IO_COMPLETION_BASED
    struct sockaddr_un addr;
    memset(&addr, 0, sizeof(addr));
    addr.sun_family = AF_UNIX;
    if (!tvffi_cstr(core, path)) {
        args[0].i64 = -1;
        return;
    }
    if (path->len >= sizeof(addr.sun_path)) {
        args[0].i64 = -ENAMETOOLONG;
        return;
    }
    memcpy(addr.sun_path, path->data, path->len);

    int rc = connect(fd, (struct sockaddr*)&addr, sizeof(addr));
    args[0].i64 = (int64_t)(int32_t)(rc < 0 ? -tv_sock_errno() : 0);
#else
    struct sockaddr_un addr;
    memset(&addr, 0, sizeof(addr));
    addr.sun_family = AF_UNIX;
    if (!tvffi_cstr(core, path)) {
        args[0].i64 = -1;
        return;
    }
    if (path->len >= sizeof(addr.sun_path)) {
        args[0].i64 = -ENAMETOOLONG;
        return;
    }
    memcpy(addr.sun_path, path->data, path->len);

    int rc = connect(fd, (struct sockaddr*)&addr, sizeof(addr));
    if (rc < 0) {
        int err = tv_sock_errno();
        if (err == EINPROGRESS || err == EAGAIN) {
            tvffi_io_submit_request(core, TV_IO_OP_CONNECT, fd,
                NULL, 0, 0, TV_IO_RES_I32, TV_FD_SOCKET);
            return;
        }
    }

    args[0].i64 = (int64_t)(int32_t)(rc < 0 ? -tv_sock_errno() : 0);
#endif
#else
    (void)core;
    args[0].i64 = -1;
#endif
}

static void ffi_socket_has_unix(tv_core* core, tv_reg* args) {
#if TV_HAS_UNIX_SOCKETS
#if defined(_WIN32)
    int fd = socket(AF_UNIX, SOCK_STREAM, 0);
    if (fd >= 0) {
        tv_sock_close((tv_fd_t)fd);
        args[0].i64 = 1;
    } else {
        args[0].i64 = 0;
    }
#else
    args[0].i64 = 1;
#endif
#else
    args[0].i64 = 0;
#endif
}



static void ffi_socket_stream_recv(tv_core* core, tv_reg* args) {
    int32_t fd = args[0].i32;

#if TV_IO_HAS_URING
    if (tvffi_host->io_has_bufring(core)) {
        tv_array* arr = (tv_array*)tvffi_host->gc_alloc(core, sizeof(tv_array), TV_OBJ_ARRAY);
        if (!arr) { args[0].ptr = 0; return; }
        arr->len = 0;
        arr->cap = 0;
        arr->isptr = 0;
        arr->esize = 1;
        /* The drain sets the buffer-ring flag when it attaches a buffer, so a
         * completion that never delivers leaves nothing for the hooks to return. */
        arr->ext_flags = 0;
        arr->nullbm = NULL;
        arr->bufring_buf_id = 0;
        arr->bufring_worker = 0;
        arr->data = NULL;
        if (!tvffi_host->gc_register_finalizer(core, arr)) {
            args[0].ptr = 0;
            return;
        }

        args[0].ptr = (uintptr_t)arr;

        core->io_request_pending = 1;
        core->io_req.op = TV_IO_OP_RECV_BUFRING;
        core->io_req.fd = fd;
        core->io_req.fd_kind = TV_FD_SOCKET;
        core->io_req.buf = NULL;
        core->io_req.len = 0;
        core->io_req.buf2 = (void*)arr;
        core->io_req.len2 = 0;
        core->io_req.offset = 0;
        core->io_req.result_type = TV_IO_RES_PTR;
        core->io_req.status_type = TV_IO_RES_NONE;
        return;
    }
#endif
#if TV_IO_COMPLETION_BASED
    {
        size_t buf_sz = 4096;
        size_t total = sizeof(tv_array) + buf_sz;
        tv_array* arr = (tv_array*)tvffi_host->gc_alloc(core, total, TV_OBJ_ARRAY);
        if (!arr) { args[0].ptr = 0; return; }
        arr->len = 0;
        arr->cap = (uint64_t)buf_sz;
        arr->isptr = 0;
        arr->esize = 1;
        arr->ext_flags = 0;
        arr->nullbm = NULL;
        arr->data = (uint8_t*)(arr + 1);

        args[0].ptr = (uintptr_t)arr;

        core->io_request_pending = 1;
        core->io_req.op          = TV_IO_OP_READ;
        core->io_req.fd          = fd;
        core->io_req.fd_kind     = TV_FD_SOCKET;
        core->io_req.buf         = arr->data;
        core->io_req.len         = (uint32_t)buf_sz;
        core->io_req.buf2        = (void*)arr;
        core->io_req.len2        = 0;
        core->io_req.offset      = 0;
        core->io_req.result_type = TV_IO_RES_PTR;
        core->io_req.status_type = TV_IO_RES_NONE;
    }
#elif TV_IO_HAS_EPOLL
    {
        /* A readiness retry owns nothing. Keep scratch local even if a parked
         * process is cancelled or the descriptor number is reused. */
        uint8_t scratch[4096];
        ssize_t n = tv_sock_recv((tv_fd_t)fd, scratch, (int)sizeof scratch);
        if (n < 0 && tv_sock_would_block(tv_sock_errno())) {
            tvffi_io_submit_request(core, TV_IO_OP_POLL_READ, fd,
                NULL, 0, 0, TV_IO_RES_NONE, TV_FD_SOCKET);
            return;
        }

        /* Preserve the empty-array result for EOF and permanent errors.
         * The caller may retain this array across later reads. */
        tv_array* arr = tvffi_bytes_new(core, scratch, n > 0 ? (size_t)n : 0);
        args[0].ptr = (uintptr_t)arr;
    }
#else
    {
        size_t buf_sz = 4096;
        size_t total = sizeof(tv_array) + buf_sz;
        tv_array* arr = (tv_array*)tvffi_host->gc_alloc(core, total, TV_OBJ_ARRAY);
        if (!arr) { args[0].ptr = 0; return; }
        arr->len = 0;
        arr->cap = (uint64_t)buf_sz;
        arr->isptr = 0;
        arr->esize = 1;
        arr->ext_flags = 0;
        arr->nullbm = NULL;
        arr->data = (uint8_t*)(arr + 1);

        ssize_t n = tv_sock_recv((tv_fd_t)fd, arr->data, (int)buf_sz);
        if (n >= 0) {
            arr->len = (uint64_t)n;
            args[0].ptr = (uintptr_t)arr;
            return;
        }
        if (tv_sock_would_block(tv_sock_errno())) {
            tvffi_io_submit_request(core, TV_IO_OP_POLL_READ, fd,
                NULL, 0, 0, TV_IO_RES_NONE, TV_FD_SOCKET);
            return;
        }
        arr->len = 0;
        args[0].ptr = (uintptr_t)arr;
    }
#endif
}

static void ffi_socket_stream_release(tv_core* core, tv_reg* args) {
    tv_array* arr = (tv_array*)args[0].ptr;
    if (!arr) return;
    tvffi_host->io_release_bufring_array(core, arr);
}

/* The head of one HTTP/1.1 request at buf[start, end): the request line and
 * the three headers a server needs, scanned in machine code, case-insensitive
 * field names. Returns the offset past the "\r\n\r\n", 0 when the head is
 * not complete yet, or ~0 when it is malformed, in which case out is only
 * partly written; a head is at least four bytes, so a request that ends with
 * its blank line is still told apart from a partial one. Writes into out[0..6):
 *   0 method length   1 target start   2 target end (the space)
 *   3 Content-Length value, or ~0 when absent
 *   4 flags: 1 Transfer-Encoding has chunked, 2 Connection has close,
 *            4 Accept-Encoding has br, 8 Accept-Encoding has gzip
 *   5 start of the first header line
 * The body, chunk framing, query and routing stay with the caller. */
static int hs_ieq(const unsigned char* p, const char* lit, size_t n) {
    for (size_t i = 0; i < n; i++) {
        unsigned char c = p[i];
        if (c >= 'A' && c <= 'Z') c += 32;
        if (c != (unsigned char)lit[i]) return 0;
    }
    return 1;
}
static const unsigned char* hs_trim_end(const unsigned char* s, const unsigned char* e) {
    while (e > s && (e[-1] == ' ' || e[-1] == '\t')) e--;
    return e;
}
static int hs_token_is(const unsigned char* s, const unsigned char* e, const char* lit) {
    size_t n = strlen(lit);
    return (size_t)(e - s) == n && hs_ieq(s, lit, n);
}
static int hs_has_token(const unsigned char* v, const unsigned char* ve, const char* lit, int* last) {
    int found = 0;
    *last = 0;
    while (v < ve) {
        const unsigned char* comma = memchr(v, ',', (size_t)(ve - v));
        const unsigned char* te = comma ? comma : ve;
        const unsigned char* ts = v;
        while (ts < te && (*ts == ' ' || *ts == '\t')) ts++;
        const unsigned char* semi = memchr(ts, ';', (size_t)(te - ts));
        const unsigned char* name_end = hs_trim_end(ts, semi ? semi : te);
        if (name_end > ts) {
            *last = hs_token_is(ts, name_end, lit);
            if (*last) found++;
        }
        if (!comma) break;
        v = comma + 1;
    }
    return found;
}
static void ffi_http_head_scan(tv_core* core, tv_reg* args) {
    (void)core;
    tv_array* buf = (tv_array*)args[0].ptr;
    uint64_t start = args[1].u64, end = args[2].u64;
    tv_array* out = (tv_array*)args[3].ptr;
    if (!buf || !buf->data || !out || !out->data || out->len < 6 || out->esize != 8
            || end > (uint64_t)buf->len || start >= end) {
        args[0].u64 = 0; return;
    }
    uint64_t* o = (uint64_t*)out->data;
    const unsigned char* b = (const unsigned char*)buf->data;
    const unsigned char* p = b + start;
    const unsigned char* e = b + end;
    const unsigned char* term = tv_memmem(p, (size_t)(e - p), "\r\n\r\n", 4);
    if (!term) { args[0].u64 = 0; return; }
    const unsigned char* cr = memchr(p, '\r', (size_t)(term - p));
    if (!cr) cr = term;
    const unsigned char* sp1 = memchr(p, ' ', (size_t)(cr - p));
    if (!sp1) { args[0].u64 = ~(uint64_t)0; return; }
    const unsigned char* sp2 = memchr(sp1 + 1, ' ', (size_t)(cr - sp1 - 1));
    if (!sp2) sp2 = cr;
    o[0] = (uint64_t)(sp1 - p);
    o[1] = (uint64_t)(sp1 + 1 - b);
    o[2] = (uint64_t)(sp2 - b);
    o[3] = ~(uint64_t)0;
    uint64_t flags = 0;
    int have_cl = 0, have_te = 0, last;
    const unsigned char* h = cr + 2;
    o[5] = (uint64_t)(h - b);
    while (h < term) {
        const unsigned char* le = memchr(h, '\r', (size_t)(term + 2 - h));
        if (!le) le = term;
        const unsigned char* colon = memchr(h, ':', (size_t)(le - h));
        if (colon) {
            size_t nl = (size_t)(colon - h);
            if (nl == 0 || colon[-1] == ' ' || colon[-1] == '\t') { args[0].u64 = ~(uint64_t)0; return; }
            const unsigned char* v = colon + 1;
            while (v < le && (*v == ' ' || *v == '\t')) v++;
            const unsigned char* ve = hs_trim_end(v, le);
            if (nl == 14 && hs_ieq(h, "content-length", 14)) {
                uint64_t n = 0;
                if (ve == v) { args[0].u64 = ~(uint64_t)0; return; }
                for (const unsigned char* d = v; d < ve; d++) {
                    if (*d < '0' || *d > '9') { args[0].u64 = ~(uint64_t)0; return; }
                    uint64_t dg = (uint64_t)(*d - '0');
                    if (n > (UINT64_MAX - dg) / 10) { args[0].u64 = ~(uint64_t)0; return; }
                    n = n * 10 + dg;
                }
                if (n == ~(uint64_t)0) { args[0].u64 = ~(uint64_t)0; return; }
                if (have_cl && o[3] != n) { args[0].u64 = ~(uint64_t)0; return; }
                have_cl = 1;
                o[3] = n;
            } else if (nl == 17 && hs_ieq(h, "transfer-encoding", 17)) {
                have_te = 1;
                if (hs_has_token(v, ve, "chunked", &last) == 1 && last) flags |= 1;
                else { args[0].u64 = ~(uint64_t)0; return; }
            } else if (nl == 10 && hs_ieq(h, "connection", 10)) {
                if (hs_has_token(v, ve, "close", &last)) flags |= 2;
            } else if (nl == 15 && hs_ieq(h, "accept-encoding", 15)) {
                if (hs_has_token(v, ve, "br", &last)) flags |= 4;
                if (hs_has_token(v, ve, "gzip", &last)) flags |= 8;
            }
        }
        h = le + 2;
    }
    if (have_cl && have_te) { args[0].u64 = ~(uint64_t)0; return; }
    o[4] = flags;
    args[0].u64 = (uint64_t)(term + 4 - b);
}

static void ffi_http_chunked_decode(tv_core* core, tv_reg* args) {
    (void)core;
    tv_array* buf = (tv_array*)args[0].ptr; uint64_t start = args[1].u64, end = args[2].u64;
    tv_array* dst = (tv_array*)args[3].ptr; tv_array* out = (tv_array*)args[4].ptr;
    if (!buf || !buf->data || !dst || (dst->len > 0 && !dst->data) || !out || !out->data
        || out->len < 1 || out->esize != 8 || end > (uint64_t)buf->len || start > end) {
        args[0].u64 = 0; return;
    }
    const uint8_t* p = buf->data; uint64_t i = start, w = 0, cap = (uint64_t)dst->len;
    for (;;) {
        uint64_t size = 0; int digits = 0;
        while (i < end) {
            uint8_t c = p[i]; int hv;
            if (c >= '0' && c <= '9') hv = c - '0';
            else if (c >= 'a' && c <= 'f') hv = c - 'a' + 10;
            else if (c >= 'A' && c <= 'F') hv = c - 'A' + 10;
            else break;
            if (++digits > 15) { args[0].u64 = 0; return; }
            size = size * 16 + (uint64_t)hv; i++;
        }
        if (!digits || i + 1 >= end) { args[0].u64 = 0; return; }
        if (p[i] != '\r' || p[i + 1] != '\n') { args[0].u64 = 0; return; }
        i += 2;
        if (size == 0) {
            if (i + 1 >= end) { args[0].u64 = 0; return; }
            if (p[i] != '\r' || p[i + 1] != '\n') { args[0].u64 = 0; return; }
            ((uint64_t*)out->data)[0] = w;
            args[0].u64 = i + 2;
            return;
        }
        if (size + 2 > end - i) { args[0].u64 = 0; return; }
        if (size > cap - w) { args[0].u64 = 0; return; }
        if (p[i + size] != '\r' || p[i + size + 1] != '\n') { args[0].u64 = 0; return; }
        memcpy(dst->data + w, p + i, (size_t)size);
        w += size; i += size + 2;
    }
}

static void ffi_count_http_terminators(tv_core* core, tv_reg* args) {
    (void)core;
    tv_array* arr = (tv_array*)args[0].ptr;
    uint64_t  n   = args[1].u64;
    if (!arr) { args[0].u64 = 0; return; }
    if (n > (uint64_t)arr->len) n = (uint64_t)arr->len;

    const unsigned char* p   = (const unsigned char*)arr->data;
    const unsigned char* end = p + n;
    uint64_t count = 0;
    while (p + 4 <= end) {
        const unsigned char* cr =
            (const unsigned char*)memchr(p, '\r', (size_t)(end - p));
        if (!cr || cr + 4 > end) break;
        if (cr[1] == '\n' && cr[2] == '\r' && cr[3] == '\n') {
            count++;
            p = cr + 4;
        } else {
            p = cr + 1;
        }
    }
    args[0].u64 = count;
}


static const char k_b64[] =
    "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
static const unsigned char k_ws_guid[] = "258EAFA5-E914-47DA-95CA-C5AB0DC85B11";

static void ffi_socket_ws_accept(tv_core* core, tv_reg* args) {
    (void)core;
    tv_array* keya  = (tv_array*)args[0].ptr;
    uint64_t  start = args[1].u64;
    uint64_t  len   = args[2].u64;
    tv_array* outa  = (tv_array*)args[3].ptr;
    if ((uint64_t)outa->len < 28) { args[0].i64 = -1; return; }

    const size_t guid_len = sizeof(k_ws_guid) - 1;
    uint64_t klen = (uint64_t)keya->len;
    if (start > klen)       start = klen;
    if (len > klen - start) len   = klen - start;

    unsigned char msg[160];
    if (len > sizeof(msg) - guid_len) len = sizeof(msg) - guid_len;
    memcpy(msg, (const unsigned char*)keya->data + start, len);
    memcpy(msg + len, k_ws_guid, guid_len);

    unsigned char digest[20];
    SHA1_CTX sctx;
    sha1_init(&sctx);
    sha1_update(&sctx, msg, (size_t)len + guid_len);
    sha1_final(&sctx, digest);

    unsigned char* o = (unsigned char*)outa->data;
    int di = 0;
    for (int si = 0; si + 3 <= 20; si += 3) {
        uint32_t x = ((uint32_t)digest[si]   << 16)
                   | ((uint32_t)digest[si+1] << 8)
                   |  (uint32_t)digest[si+2];
        o[di++] = (unsigned char)k_b64[(x >> 18) & 63];
        o[di++] = (unsigned char)k_b64[(x >> 12) & 63];
        o[di++] = (unsigned char)k_b64[(x >> 6)  & 63];
        o[di++] = (unsigned char)k_b64[ x        & 63];
    }
    {
        uint32_t x = ((uint32_t)digest[18] << 16) | ((uint32_t)digest[19] << 8);
        o[di++] = (unsigned char)k_b64[(x >> 18) & 63];
        o[di++] = (unsigned char)k_b64[(x >> 12) & 63];
        o[di++] = (unsigned char)k_b64[(x >> 6)  & 63];
        o[di++] = '=';
    }
    args[0].i64 = 0;
}



static const tvffi_plugin_method_desc k_methods[] = {
    {  0, 0, { "socket_tcp",          0, 0, 1 }, ffi_socket_tcp },
    {  1, 0, { "socket_bind",         0, 3, 1 }, ffi_socket_bind },
    {  2, 0, { "socket_listen",       0, 2, 1 }, ffi_socket_listen },
    {  3, 0, { "socket_accept",       0, 1, 1 }, ffi_socket_accept },
    {  4, 0, { "socket_read",         0, 3, 1 }, ffi_socket_read },
    {  5, 0, { "socket_write",        0, 3, 1 }, ffi_socket_write },
    {  6, 0, { "socket_close",        0, 1, 1 }, ffi_socket_close },
    {  7, 0, { "socket_setopt",       0, 3, 1 }, ffi_socket_setopt },
    {  8, 0, { "socket_connect",      0, 3, 1 }, ffi_socket_connect },
    {  9, 0, { "parse_ipv4",          0, 1, 1 }, ffi_parse_ipv4 },
    { 10, 0, { "socket_shutdown",     0, 2, 1 }, ffi_socket_shutdown },
    { 11, 0, { "socket_getpeername",  0, 1, 2 }, ffi_socket_getpeername },
    { 12, 0, { "socket_getsockname",  0, 1, 2 }, ffi_socket_getsockname },
    { 13, 0, { "socket_udp",          0, 0, 1 }, ffi_socket_udp },
    { 14, 0, { "socket_sendto",       0, 5, 1 }, ffi_socket_sendto },
    { 15, 0, { "socket_recvfrom",     0, 3, 3 }, ffi_socket_recvfrom },
    { 16, 0, { "socket_unix",         0, 0, 1 }, ffi_socket_unix },
    { 17, 0, { "socket_unix_bind",    0, 2, 1 }, ffi_socket_unix_bind },
    { 18, 0, { "socket_unix_connect", 0, 2, 1 }, ffi_socket_unix_connect },
    { 19, 0, { "socket_has_unix",     0, 0, 1 }, ffi_socket_has_unix },
    { 20, 0, { "socket_read_send",    0, 5, 1 }, ffi_socket_read_send },
    { 21, 0, { "tcp_stream_recv",     0, 1, 1 }, ffi_socket_stream_recv },
    { 22, 0, { "tcp_stream_release",  0, 1, 0 }, ffi_socket_stream_release },
    { 23, 0, { "count_http_terminators", 0, 2, 1 }, ffi_count_http_terminators },
    { 24, 0, { "socket_ws_accept",    0, 4, 1 }, ffi_socket_ws_accept },
    { 25, 0, { "socket_writev",       0, 5, 1 }, ffi_socket_writev },
    { 26, 0, { "socket_sendfile",     TVFFI_SIG_FLAG_BLOCKING, 4, 1 }, ffi_socket_sendfile },
    { 27, 0, { "http_head_scan",      0, 4, 1 }, ffi_http_head_scan },
    { 28, 0, { "http_chunked_decode", 0, 5, 1 }, ffi_http_chunked_decode },
    { 29, 0, { "socket_write_from",   0, 4, 1 }, ffi_socket_write_from },
};

static const tvffi_plugin_library_desc k_lib = {
    .abi_version = TVFFI_PLUGIN_ABI_VERSION,
    .library_name = "stdsocket",
    .num_methods = 30,
    .reserved = 0,
    .methods = k_methods
};

TVFFI_PLUGIN_HOST_STORAGE

DYNLIB_EXPORT const tvffi_plugin_library_desc* typev_ffi_open(const tvffi_host_api* host) {
#if TV_IO_HAS_EPOLL
    TVFFI_PLUGIN_BIND_HOST_IF(host, host->io_fd_stream && host->io_fd_is_stream);
#elif TV_IO_HAS_URING
    TVFFI_PLUGIN_BIND_HOST_IF(host, host->io_has_bufring);
#else
    TVFFI_PLUGIN_BIND_HOST(host);
#endif
    tv_sock_startup();

    return &k_lib;
}
