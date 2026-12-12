/* SPDX-License-Identifier: Apache-2.0 */
/*
 * Hosted sockets for the transports (internal): Winsock or BSD sockets,
 * non-blocking mode, and a wake-up pair for poll loops. Include after
 * defining _POSIX_C_SOURCE (POSIX), or after <winsock2.h> and <ws2tcpip.h>
 * (Windows).
 */
#ifndef KAMAK_TRANSPORT_SOCK_H
#define KAMAK_TRANSPORT_SOCK_H

#include "internal.h"

#include <limits.h>
#include <string.h>

#if defined(_WIN32)
typedef SOCKET kamak__sock;
typedef int kamak__socklen;
#  define KAMAK__BAD_SOCK INVALID_SOCKET
#  define kamak__poll WSAPoll
typedef WSAPOLLFD kamak__pollfd;
#else
#  include <errno.h>
#  include <fcntl.h>
#  include <netdb.h>
#  include <netinet/in.h>
#  include <netinet/tcp.h>
#  include <poll.h>
#  include <sys/socket.h>
#  include <unistd.h>
typedef int kamak__sock;
typedef socklen_t kamak__socklen;
#  define KAMAK__BAD_SOCK (-1)
#  define kamak__poll poll
typedef struct pollfd kamak__pollfd;
#endif

#if defined(MSG_NOSIGNAL)
#  define KAMAK__SEND_FLAGS MSG_NOSIGNAL
#else
#  define KAMAK__SEND_FLAGS 0
#endif

static inline void kamak__sock_close(kamak__sock s)
{
    if (s == KAMAK__BAD_SOCK) {
        return;
    }
#if defined(_WIN32)
    closesocket(s);
#else
    close(s);
#endif
}

#if defined(KAMAK_DECLARE_ACCEPT4)
/* hidden by _POSIX_C_SOURCE in glibc and the BSDs */
int accept4(int s, struct sockaddr *addr, socklen_t *len, int flags);
#endif

/*
 * socket() and accept() whose result child processes do not inherit. Where
 * the platform can (SOCK_CLOEXEC, accept4, WSA_FLAG_NO_HANDLE_INHERIT), the
 * descriptor is never inheritable, so a process spawned on another thread at
 * that moment cannot take it; elsewhere it is made so at once.
 */
static inline kamak__sock kamak__sock_open(int family, int type, int proto)
{
#if defined(_WIN32)
    return WSASocketW(family, type, proto, NULL, 0,
                      WSA_FLAG_OVERLAPPED | WSA_FLAG_NO_HANDLE_INHERIT);
#elif defined(SOCK_CLOEXEC)
    return socket(family, type | SOCK_CLOEXEC, proto);
#else
    kamak__sock s = socket(family, type, proto);
    if (s != KAMAK__BAD_SOCK) {
        (void)fcntl(s, F_SETFD, FD_CLOEXEC);
    }
    return s;
#endif
}

static inline kamak__sock kamak__sock_accept(kamak__sock l)
{
#if defined(KAMAK_HAVE_ACCEPT4) && defined(SOCK_CLOEXEC)
    return accept4(l, NULL, NULL, SOCK_CLOEXEC);
#else
    kamak__sock s = accept(l, NULL, NULL);
    if (s != KAMAK__BAD_SOCK) {
#  if defined(_WIN32)
        (void)SetHandleInformation((HANDLE)s, HANDLE_FLAG_INHERIT, 0);
#  else
        (void)fcntl(s, F_SETFD, FD_CLOEXEC);
#  endif
    }
    return s;
#endif
}

/* Non-blocking, and not inherited by child processes (FD_CLOEXEC on POSIX, no
 * HANDLE_FLAG_INHERIT on Windows) so a child cannot keep a port or peer open. */
static inline bool kamak__sock_nonblocking(kamak__sock s)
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

static inline bool kamak__sock_would_block(void)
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

/* After a failed bind() or listen(): the port is taken. */
static inline bool kamak__sock_addr_in_use(void)
{
#if defined(_WIN32)
    int e = WSAGetLastError();
    return e == WSAEADDRINUSE || e == WSAEACCES; /* EACCES: another's exclusive bind */
#else
    return errno == EADDRINUSE;
#endif
}

/*
 * After a failed accept(): true when trying again later can succeed without
 * help, because nothing was pending or the failure belonged to one connection
 * that is gone from the queue. False for a lasting failure such as running
 * out of descriptors or buffers: the connection stays queued, so the
 * listening socket stays readable and a loop that polls it again would spin.
 */
static inline bool kamak__sock_accept_retry(void)
{
    if (kamak__sock_would_block()) {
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

static inline long kamak__sock_recv(kamak__sock s, void *buf, size_t len)
{
#if defined(_WIN32)
    return recv(s, buf, len > INT_MAX ? INT_MAX : (int)len, 0);
#else
    return (long)recv(s, buf, len, 0);
#endif
}

static inline long kamak__sock_send(kamak__sock s, const void *buf, size_t len)
{
#if defined(_WIN32)
    return send(s, buf, len > INT_MAX ? INT_MAX : (int)len, 0);
#else
    return (long)send(s, buf, len, KAMAK__SEND_FLAGS);
#endif
}

/* A connected pair for waking the loop (pipe on POSIX, loopback TCP on Windows). */
static inline bool kamak__wake_pair(kamak__sock *r, kamak__sock *w)
{
#if defined(_WIN32)
    *r = *w = KAMAK__BAD_SOCK;
    kamak__sock l = kamak__sock_open(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    if (l == KAMAK__BAD_SOCK) {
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
        *w = kamak__sock_open(AF_INET, SOCK_STREAM, IPPROTO_TCP);
        ok = *w != KAMAK__BAD_SOCK && connect(*w, (struct sockaddr *)&a, alen) == 0;
    }
    if (ok) {
        *r = kamak__sock_accept(l);
        ok = *r != KAMAK__BAD_SOCK;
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
    kamak__sock_close(l);
    if (ok && kamak__sock_nonblocking(*r) && kamak__sock_nonblocking(*w)) {
        return true;
    }
    kamak__sock_close(*r);
    kamak__sock_close(*w);
    *r = *w = KAMAK__BAD_SOCK;
    return false;
#else
    int fds[2];
    if (pipe(fds) != 0) {
        return false;
    }
    if (!kamak__sock_nonblocking(fds[0]) || !kamak__sock_nonblocking(fds[1])) {
        close(fds[0]);
        close(fds[1]);
        *r = *w = KAMAK__BAD_SOCK;
        return false;
    }
    *r = fds[0];
    *w = fds[1];
    return true;
#endif
}

/* Wakes the loop polling the pair's read end; a full pipe is already awake.
   Leaves the error code alone: it may run in a signal handler. */
static inline void kamak__wake_send(kamak__sock w)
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
static inline void kamak__wake_drain(kamak__sock r)
{
    char buf[64];
#if defined(_WIN32)
    while (kamak__sock_recv(r, buf, sizeof buf) > 0) {
    }
#else
    /* A pipe: recv() would fail with ENOTSOCK and leave it readable. */
    while (read(r, buf, sizeof buf) > 0) {
    }
#endif
}

#endif /* KAMAK_TRANSPORT_SOCK_H */
