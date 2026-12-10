/* SPDX-License-Identifier: Apache-2.0 */
/*
 * Hosted sockets for the transports (internal): Winsock or BSD sockets,
 * non-blocking mode, and a wake-up pair for poll loops. Include after
 * defining _POSIX_C_SOURCE (POSIX), or after <winsock2.h> and <ws2tcpip.h>
 * (Windows).
 */
#ifndef MCP_TRANSPORT_SOCK_H
#define MCP_TRANSPORT_SOCK_H

#include "internal.h"

#include <limits.h>
#include <string.h>

#if defined(_WIN32)
typedef SOCKET mcp__sock;
typedef int mcp__socklen;
#  define MCP__BAD_SOCK INVALID_SOCKET
#  define mcp__poll WSAPoll
typedef WSAPOLLFD mcp__pollfd;
#else
#  include <errno.h>
#  include <fcntl.h>
#  include <netdb.h>
#  include <netinet/in.h>
#  include <netinet/tcp.h>
#  include <poll.h>
#  include <sys/socket.h>
#  include <unistd.h>
typedef int mcp__sock;
typedef socklen_t mcp__socklen;
#  define MCP__BAD_SOCK (-1)
#  define mcp__poll poll
typedef struct pollfd mcp__pollfd;
#endif

#if defined(MSG_NOSIGNAL)
#  define MCP__SEND_FLAGS MSG_NOSIGNAL
#else
#  define MCP__SEND_FLAGS 0
#endif

static inline void mcp__sock_close(mcp__sock s)
{
    if (s == MCP__BAD_SOCK) {
        return;
    }
#if defined(_WIN32)
    closesocket(s);
#else
    close(s);
#endif
}

/* Non-blocking, and not inherited by child processes (FD_CLOEXEC on POSIX, no
 * HANDLE_FLAG_INHERIT on Windows) so a child cannot keep a port or peer open. */
static inline bool mcp__sock_nonblocking(mcp__sock s)
{
#if defined(_WIN32)
    u_long on = 1;
    (void)SetHandleInformation((HANDLE)s, HANDLE_FLAG_INHERIT, 0);
    return ioctlsocket(s, (long)FIONBIO, &on) == 0; // FIONBIO is unsigned long, cmd is long
#else
    int fl = fcntl(s, F_GETFL, 0);
    if (fl < 0 || fcntl(s, F_SETFL, fl | O_NONBLOCK) != 0) {
        return false;
    }
    (void)fcntl(s, F_SETFD, FD_CLOEXEC);
#  if defined(SO_NOSIGPIPE)
    int one = 1;
    (void)setsockopt(s, SOL_SOCKET, SO_NOSIGPIPE, &one, sizeof one);
#  endif
    return true;
#endif
}

static inline bool mcp__sock_would_block(void)
{
#if defined(_WIN32)
    int e = WSAGetLastError();
    return e == WSAEWOULDBLOCK || e == WSAEINTR;
#else
#  if EAGAIN != EWOULDBLOCK
    if (errno == EWOULDBLOCK) {
        return true;
    }
#  endif
    return errno == EAGAIN || errno == EINTR;
#endif
}

/*
 * After a failed accept(): true when trying again later can succeed without
 * help, because nothing was pending or the failure belonged to one connection
 * that is gone from the queue. False for a lasting failure such as running
 * out of descriptors or buffers: the connection stays queued, so the
 * listening socket stays readable and a loop that polls it again would spin.
 */
static inline bool mcp__sock_accept_retry(void)
{
    if (mcp__sock_would_block()) {
        return true;
    }
#if defined(_WIN32)
    int e = WSAGetLastError();
    return e == WSAECONNRESET || e == WSAECONNABORTED;
#else
    switch (errno) {
    case ECONNABORTED:
    case EPROTO:
    case EPERM: /* Linux: refused by a firewall rule */
#  if defined(__linux__)
    /* Linux passes the new connection's pending network errors to accept. */
    case ENETDOWN:
    case ENOPROTOOPT:
    case EHOSTDOWN:
    case ENONET:
    case EHOSTUNREACH:
    case EOPNOTSUPP:
    case ENETUNREACH:
#  endif
        return true;
    default:
        return false;
    }
#endif
}

static inline long mcp__sock_recv(mcp__sock s, void *buf, size_t len)
{
#if defined(_WIN32)
    return recv(s, buf, len > INT_MAX ? INT_MAX : (int)len, 0);
#else
    return (long)recv(s, buf, len, 0);
#endif
}

static inline long mcp__sock_send(mcp__sock s, const void *buf, size_t len)
{
#if defined(_WIN32)
    return send(s, buf, len > INT_MAX ? INT_MAX : (int)len, 0);
#else
    return (long)send(s, buf, len, MCP__SEND_FLAGS);
#endif
}

/* A connected pair for waking the loop (pipe on POSIX, loopback TCP on Windows). */
static inline bool mcp__wake_pair(mcp__sock *r, mcp__sock *w)
{
#if defined(_WIN32)
    *r = *w = MCP__BAD_SOCK;
    mcp__sock l = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    if (l == MCP__BAD_SOCK) {
        return false;
    }
    struct sockaddr_in a;
    memset(&a, 0, sizeof a);
    a.sin_family = AF_INET;
    a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    int alen = (int)sizeof a;
    bool ok = bind(l, (struct sockaddr *)&a, alen) == 0 && listen(l, 1) == 0 &&
              getsockname(l, (struct sockaddr *)&a, &alen) == 0;
    if (ok) {
        *w = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
        ok = *w != MCP__BAD_SOCK && connect(*w, (struct sockaddr *)&a, alen) == 0;
    }
    if (ok) {
        *r = accept(l, NULL, NULL);
        ok = *r != MCP__BAD_SOCK;
    }
    if (ok) {
        /* Another local process may have connected first: the peer must be our own end. */
        struct sockaddr_in peer, mine;
        int pl = (int)sizeof peer, ml = (int)sizeof mine;
        ok = getpeername(*r, (struct sockaddr *)&peer, &pl) == 0 &&
             getsockname(*w, (struct sockaddr *)&mine, &ml) == 0 && peer.sin_family == AF_INET &&
             mine.sin_family == AF_INET && peer.sin_port == mine.sin_port &&
             peer.sin_addr.s_addr == mine.sin_addr.s_addr;
    }
    mcp__sock_close(l);
    if (ok && mcp__sock_nonblocking(*r) && mcp__sock_nonblocking(*w)) {
        return true;
    }
    mcp__sock_close(*r);
    mcp__sock_close(*w);
    *r = *w = MCP__BAD_SOCK;
    return false;
#else
    int fds[2];
    if (pipe(fds) != 0) {
        return false;
    }
    if (!mcp__sock_nonblocking(fds[0]) || !mcp__sock_nonblocking(fds[1])) {
        close(fds[0]);
        close(fds[1]);
        *r = *w = MCP__BAD_SOCK;
        return false;
    }
    *r = fds[0];
    *w = fds[1];
    return true;
#endif
}

/* Wakes the loop polling the pair's read end; a full pipe is already awake.
   Leaves the error code alone: it may run in a signal handler. */
static inline void mcp__wake_send(mcp__sock w)
{
    char b = 1;
#if defined(_WIN32)
    int saved = WSAGetLastError();
    (void)send(w, &b, 1, 0);
    WSASetLastError(saved);
#else
    int saved = errno;
    ssize_t r = write(w, &b, 1); /* async-signal-safe */
    (void)r;
    errno = saved;
#endif
}

/* Empties the pair's read end. */
static inline void mcp__wake_drain(mcp__sock r)
{
    char buf[64];
#if defined(_WIN32)
    while (mcp__sock_recv(r, buf, sizeof buf) > 0) {
    }
#else
    /* A pipe: recv() would fail with ENOTSOCK and leave it readable. */
    while (read(r, buf, sizeof buf) > 0) {
    }
#endif
}

#endif /* MCP_TRANSPORT_SOCK_H */
