/* SPDX-License-Identifier: Apache-2.0 */
/*
 * Drives a client the way an external event loop would: kamak_client_poll_fds(),
 * a wait on the reported descriptors (poll(), WSAPoll() or
 * WaitForMultipleObjects()), then kamak_client_poll(client, 0).
 */
#ifndef KAMAK_TEST_EXT_LOOP_H
#define KAMAK_TEST_EXT_LOOP_H

#include "kamak/client.h"

#if defined(_WIN32)
#  ifndef WIN32_LEAN_AND_MEAN
#    define WIN32_LEAN_AND_MEAN
#  endif
#  include <windows.h>
#  include <winsock2.h>
#else
#  include <poll.h>
#  include <time.h>
#endif

enum { EXT_LOOP_MAX_FDS = 16 };

typedef struct ext_loop_stats {
    unsigned rounds;     /* waits */
    unsigned woken;      /* waits that ended with a ready descriptor */
    size_t max_fds;      /* most descriptors reported at once */
    bool saw_handles;    /* a Windows event handle was reported */
    kamak_status failed; /* the first unexpected status, or KAMAK_OK */
} ext_loop_stats;

static uint64_t ext_loop_now_ms(void)
{
#if defined(_WIN32)
    return (uint64_t)GetTickCount64();
#else
    struct timespec ts;
    (void)clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000u + (uint64_t)ts.tv_nsec / 1000000u;
#endif
}

/* One round. Returns false once something failed (see s->failed). */
static bool ext_loop_once(kamak_client *c, ext_loop_stats *s, int cap_ms)
{
    kamak_poll_fd fds[EXT_LOOP_MAX_FDS];
    size_t n = 0;
    int wait = 0;
    kamak_status st = kamak_client_poll_fds(c, fds, EXT_LOOP_MAX_FDS, &n, &wait);
    if (st != KAMAK_OK) {
        s->failed = st;
        return false;
    }
    s->max_fds = n > s->max_fds ? n : s->max_fds;
    if (wait < 0 || wait > cap_ms) {
        wait = cap_ms; /* a test must not hang on a lost wake-up */
    }
    s->rounds++;
    int ready = 0;
#if defined(_WIN32)
    if (n != 0 && (fds[0].events & KAMAK_POLL_HANDLE) != 0) {
        HANDLE h[EXT_LOOP_MAX_FDS];
        for (size_t i = 0; i < n; i++) {
            h[i] = (HANDLE)fds[i].fd;
        }
        s->saw_handles = true;
        DWORD r = WaitForMultipleObjects((DWORD)n, h, FALSE, (DWORD)wait);
        ready = r < WAIT_OBJECT_0 + n ? 1 : 0;
    } else if (n != 0) {
        WSAPOLLFD p[EXT_LOOP_MAX_FDS];
        for (size_t i = 0; i < n; i++) {
            p[i].fd = (SOCKET)fds[i].fd;
            p[i].events = (SHORT)(((fds[i].events & KAMAK_POLL_IN) != 0 ? POLLRDNORM : 0) |
                                  ((fds[i].events & KAMAK_POLL_OUT) != 0 ? POLLWRNORM : 0));
            p[i].revents = 0;
        }
        ready = WSAPoll(p, (ULONG)n, wait);
    } else {
        Sleep((DWORD)wait);
    }
#else
    struct pollfd p[EXT_LOOP_MAX_FDS];
    for (size_t i = 0; i < n; i++) {
        p[i].fd = (int)fds[i].fd;
        p[i].events = (short)(((fds[i].events & KAMAK_POLL_IN) != 0 ? POLLIN : 0) |
                              ((fds[i].events & KAMAK_POLL_OUT) != 0 ? POLLOUT : 0));
        p[i].revents = 0;
    }
    ready = poll(p, (nfds_t)n, wait);
#endif
    if (ready > 0) {
        s->woken++;
    }
    st = kamak_client_poll(c, 0);
    if (st != KAMAK_OK) {
        s->failed = st;
        return false;
    }
    return true;
}

/* Drives c until rq is done, for at most limit_ms, waiting at most 50 ms at a time. */
static kamak_status ext_loop_until_done(kamak_client *c, kamak_client_request *rq,
                                        ext_loop_stats *s, unsigned limit_ms)
{
    uint64_t end = ext_loop_now_ms() + limit_ms;
    while (!kamak_client_request_done(rq) && ext_loop_now_ms() < end) {
        if (!ext_loop_once(c, s, 50)) {
            return s->failed;
        }
    }
    return kamak_client_request_done(rq) ? kamak_client_request_status(rq) : KAMAK_ERR_TIMEOUT;
}

#endif /* KAMAK_TEST_EXT_LOOP_H */
