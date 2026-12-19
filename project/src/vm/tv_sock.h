
#ifndef TV_SOCK_H
#define TV_SOCK_H

/* Sockets, one API with a BSD arm and a Winsock arm.
 *
 * Most of the surface needs no help: socket, bind, listen, accept, connect,
 * send, recv, sendto, recvfrom, setsockopt, getsockopt, getsockname,
 * getpeername, shutdown, inet_pton and the byte-order four are spelled the same
 * on both. What differs is the four things below, and each of them fails
 * quietly rather than loudly if it is missed. */

#include "tv_fd.h"
#include <stdint.h>

#if defined(_WIN32)

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <winsock2.h>
#include <ws2tcpip.h>
#include <mswsock.h>
#include <string.h>
#include <errno.h>
#include "tv_thread.h"

/* 1. Winsock is not usable until the process starts it. Nothing in this tree
 *    did, so every socket call would have returned WSANOTINITIALISED — after
 *    compiling and linking perfectly. WSAStartup refcounts per process, so
 *    calling this from more than one translation unit is safe; there is no
 *    matching WSACleanup because the sockets live as long as the process. */
static inline void tv_sock_startup_body_(void) {
    WSADATA wsa;
    (void)WSAStartup(MAKEWORD(2, 2), &wsa);
}
static inline void tv_sock_startup(void) {
    /* Header-local on purpose: a plugin DLL cannot import this from the VM,
       which is the same constraint that makes the host vtable necessary. Each
       translation unit that needs sockets starts Winsock for itself, and the
       refcount makes that correct rather than merely harmless. */
    static tv_once_t once = TV_ONCE_INIT;
    tv_once(&once, tv_sock_startup_body_);
}

/* Winsock spells the shutdown directions differently. Same three meanings. */
#ifndef SHUT_RD
#define SHUT_RD   SD_RECEIVE
#define SHUT_WR   SD_SEND
#define SHUT_RDWR SD_BOTH
#endif

/* MSG_NOSIGNAL asks send() not to raise SIGPIPE on a closed peer. Windows has
 * no SIGPIPE to raise, so the flag has nothing to suppress and zero is the
 * accurate translation rather than a stub. */
#ifndef MSG_NOSIGNAL
#define MSG_NOSIGNAL 0
#endif

/* setsockopt/getsockopt take char* here where POSIX takes void*. The casts live
 * in these wrappers so the call sites stay one shape. */
static inline int tv_sock_setopt(tv_fd_t s, int level, int name,
                                 const void* val, int len) {
    return setsockopt((SOCKET)s, level, name, (const char*)val, len);
}
static inline int tv_sock_getopt(tv_fd_t s, int level, int name,
                                 void* val, int* len) {
    return getsockopt((SOCKET)s, level, name, (char*)val, len);
}

/* 2. A socket is closed with closesocket, not close. Passing a SOCKET to
 *    _close corrupts the CRT's descriptor table rather than failing. */
static inline int tv_sock_close(tv_fd_t s) {
    (void)CancelIoEx((HANDLE)s, NULL);
    return closesocket((SOCKET)s);
}

static inline long tv_sock_recv(tv_fd_t s, void* buf, int len) {
    return (long)recv((SOCKET)s, (char*)buf, len, 0);
}

/* send and recv, not write and read: the CRT versions take a file descriptor,
 * and handing them a SOCKET trips the invalid-parameter handler, which fast-fails
 * the process with 0xC0000409 rather than returning an error. */
static inline long tv_sock_send(tv_fd_t s, const void* buf, int len) {
    return (long)send((SOCKET)s, (const char*)buf, len, MSG_NOSIGNAL);
}

/* True when an error means "no data yet, try later" rather than a failure.
 * tv_sock_errno already normalises WSAEWOULDBLOCK to EAGAIN; this exists so a
 * caller can ask the question without knowing that, and so the EAGAIN /
 * EWOULDBLOCK pair is spelled once. */
static inline int tv_sock_would_block(int e) {
    return e == EAGAIN || e == EWOULDBLOCK;
}

/* 5. There is no socketpair at all. Windows does have AF_UNIX sockets now, but
 *    no call that returns a connected pair, so one is built over loopback: bind
 *    a listener to port 0, connect to whatever port it was given, accept.
 *
 *    The listener is bound to 127.0.0.1 rather than INADDR_ANY, so the window
 *    between listen and accept is not reachable from off the machine. A
 *    connection from elsewhere still cannot arrive, but an unrelated local
 *    process could in principle connect first; the peer address is checked
 *    against the connector's own to reject that rather than hand the caller a
 *    pair with a stranger on one end. Returns 0 on success, -1 on failure,
 *    like socketpair. */
static inline int tv_socketpair(tv_fd_t sv[2]) {
    tv_sock_startup();

    SOCKET listener = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    if (listener == INVALID_SOCKET) return -1;

    struct sockaddr_in addr;
    memset(&addr, 0, sizeof addr);
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    addr.sin_port = 0;

    SOCKET a = INVALID_SOCKET, b = INVALID_SOCKET;
    int len = (int)sizeof addr;

    if (bind(listener, (struct sockaddr*)&addr, len) != 0) goto fail;
    if (getsockname(listener, (struct sockaddr*)&addr, &len) != 0) goto fail;
    /* Backlog of 1. If an interloper takes the slot first the connect below can
       block rather than fail — the peer check still refuses the wrong pair, but
       only after that. Left bounded by the harness timeout rather than made
       complicated: this is not unbounded by oversight. */
    if (listen(listener, 1) != 0) goto fail;

    a = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    if (a == INVALID_SOCKET) goto fail;
    if (connect(a, (struct sockaddr*)&addr, (int)sizeof addr) != 0) goto fail;

    struct sockaddr_in peer;
    int peer_len = (int)sizeof peer;
    b = accept(listener, (struct sockaddr*)&peer, &peer_len);
    if (b == INVALID_SOCKET) goto fail;

    /* The accepted peer must be the socket we just connected. */
    struct sockaddr_in mine;
    int mine_len = (int)sizeof mine;
    if (getsockname(a, (struct sockaddr*)&mine, &mine_len) != 0) goto fail;
    if (peer.sin_port != mine.sin_port ||
        peer.sin_addr.s_addr != mine.sin_addr.s_addr) goto fail;

    /* A Unix socketpair has no Nagle; loopback TCP does. Without this a
       request-then-response over the pair can eat a delayed-ACK stall per round
       trip, which reads as a mysterious hang rather than a slow test — and
       ping-pong is exactly the shape the pipe tests would take if they are
       ported onto this. */
    {
        int one = 1;
        setsockopt(a, IPPROTO_TCP, TCP_NODELAY, (const char*)&one, sizeof one);
        setsockopt(b, IPPROTO_TCP, TCP_NODELAY, (const char*)&one, sizeof one);
    }

    closesocket(listener);
    sv[0] = (tv_fd_t)a;
    sv[1] = (tv_fd_t)b;
    return 0;

fail:
    if (a != INVALID_SOCKET) closesocket(a);
    if (b != INVALID_SOCKET) closesocket(b);
    closesocket(listener);
    return -1;
}

/* 3. Non-blocking mode is an ioctl, not a file-status flag; there is no
 *    fcntl at all. */
static inline int tv_sock_set_nonblocking(tv_fd_t s, int on) {
    u_long mode = on ? 1u : 0u;
    return ioctlsocket((SOCKET)s, FIONBIO, &mode);
}

static inline int tv_sock_poll(struct pollfd* fds, unsigned n, int timeout_ms) {
    return WSAPoll(fds, n, timeout_ms);
}

/* 4. errno is not set by Winsock, and its codes are a different numbering.
 *    The guest sees negated error codes, so returning raw WSA values would make
 *    the same failure a different number on Windows than on POSIX. Map the ones
 *    the callers actually test; anything unmapped comes back as EIO rather than
 *    as a number that means something else on the other platforms. */
static inline int tv_sock_errno(void) {
    int e = WSAGetLastError();
    switch (e) {
        case WSAEWOULDBLOCK:   return EAGAIN;
        case WSAEINPROGRESS:   return EINPROGRESS;
        case WSAEALREADY:      return EALREADY;
        case WSAEMFILE:        return EMFILE;
        case WSAENOBUFS:       return ENOBUFS;
        case WSAECONNABORTED:  return ECONNABORTED;
        case WSAECONNRESET:    return ECONNRESET;
        case WSAECONNREFUSED:  return ECONNREFUSED;
        case WSAENOTCONN:      return ENOTCONN;
        case WSAETIMEDOUT:     return ETIMEDOUT;
        case WSAEADDRINUSE:    return EADDRINUSE;
        case WSAEADDRNOTAVAIL: return EADDRNOTAVAIL;
        case WSAENETUNREACH:   return ENETUNREACH;
        case WSAEHOSTUNREACH:  return EHOSTUNREACH;
        case WSAEINTR:         return EINTR;
        case WSAEINVAL:        return EINVAL;
        case WSAEFAULT:        return EFAULT;
        case WSAEACCES:        return EACCES;
        case WSAEMSGSIZE:      return EMSGSIZE;
        case WSAEOPNOTSUPP:    return EOPNOTSUPP;
        case WSAEAFNOSUPPORT:  return EAFNOSUPPORT;
        case WSAEPROTONOSUPPORT: return EPROTONOSUPPORT;
        case WSAENOTSOCK:      return EBADF;
        case 0:                return 0;
        default:               return EIO;
    }
}

#else

#include <sys/socket.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <arpa/inet.h>
#include <unistd.h>
#include <fcntl.h>
#include <poll.h>
#include <sys/uio.h>   /* writev, used by the two-buffer send */
#include <errno.h>

/* Both Linux and the current macOS SDK define MSG_NOSIGNAL, so this fallback
 * fires on Windows only. Zero is safe there because Windows has no SIGPIPE, and
 * the flag's value cannot matter on either POSIX platform either: typev and
 * typec both ignore SIGPIPE process-wide at startup (main.c, cli.c), so the
 * protection is process-level rather than socket-level. */
#ifndef MSG_NOSIGNAL
#define MSG_NOSIGNAL 0
#endif

static inline void tv_sock_startup(void) { }

static inline int tv_sock_close(tv_fd_t s) {
    return close((int)s);
}

static inline long tv_sock_recv(tv_fd_t s, void* buf, int len) {
    return (long)recv((int)s, buf, (size_t)len, 0);
}

static inline long tv_sock_send(tv_fd_t s, const void* buf, int len) {
    return (long)send((int)s, buf, (size_t)len, MSG_NOSIGNAL);
}

static inline int tv_sock_set_nonblocking(tv_fd_t s, int on) {
    int fl = fcntl((int)s, F_GETFL, 0);
    if (fl < 0) return -1;
    fl = on ? (fl | O_NONBLOCK) : (fl & ~O_NONBLOCK);
    return fcntl((int)s, F_SETFL, fl);
}

static inline int tv_sock_poll(struct pollfd* fds, unsigned n, int timeout_ms) {
    return poll(fds, (nfds_t)n, timeout_ms);
}

static inline int tv_sock_errno(void) { return errno; }

static inline int tv_sock_would_block(int e) {
    return e == EAGAIN || e == EWOULDBLOCK;
}

static inline int tv_socketpair(tv_fd_t sv[2]) {
    int fds[2];
    if (socketpair(AF_UNIX, SOCK_STREAM, 0, fds) != 0) return -1;
    sv[0] = (tv_fd_t)fds[0];
    sv[1] = (tv_fd_t)fds[1];
    return 0;
}

static inline int tv_sock_setopt(tv_fd_t s, int level, int name,
                                 const void* val, int len) {
    return setsockopt((int)s, level, name, val, (socklen_t)len);
}
static inline int tv_sock_getopt(tv_fd_t s, int level, int name,
                                 void* val, int* len) {
    return getsockopt((int)s, level, name, val, (socklen_t*)len);
}

#endif /* _WIN32 */

#endif /* TV_SOCK_H */
