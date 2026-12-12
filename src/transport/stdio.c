/* SPDX-License-Identifier: Apache-2.0 */
/* stdio transport (hosted). */
#if !defined(_WIN32) && !defined(_POSIX_C_SOURCE)
// NOLINTNEXTLINE(bugprone-reserved-identifier,cert-dcl37-c,cert-dcl51-cpp)
#  define _POSIX_C_SOURCE 200809L
#endif
#if defined(__APPLE__) && !defined(_DARWIN_C_SOURCE)
// NOLINTNEXTLINE(bugprone-reserved-identifier,cert-dcl37-c,cert-dcl51-cpp)
#  define _DARWIN_C_SOURCE /* pthread_cond_timedwait_relative_np (sys.h) */
#endif

#include "kamak/stdio.h"

#include "buf.h"
#include "internal.h"
#include "sys.h"

#if !defined(_WIN32)
#  include <errno.h>
#  include <unistd.h>
#endif

/* ---- Default I/O on the process's standard streams --------------------------- */

static kamak_status std_read(void *user, void *buf, size_t cap, size_t *got)
{
    (void)user;
#if defined(_WIN32)
    DWORD n = 0;
    DWORD want = cap > 0x40000000u ? 0x40000000u : (DWORD)cap;
    if (!ReadFile(GetStdHandle(STD_INPUT_HANDLE), buf, want, &n, NULL)) {
        DWORD e = GetLastError();
        if (e == ERROR_BROKEN_PIPE || e == ERROR_HANDLE_EOF) {
            *got = 0;
            return KAMAK_OK;
        }
        return KAMAK_ERR_IO;
    }
    *got = n;
    return KAMAK_OK;
#else
    for (;;) {
        ssize_t n = read(STDIN_FILENO, buf, cap);
        if (n >= 0) {
            *got = (size_t)n;
            return KAMAK_OK;
        }
        if (errno != EINTR) {
            return KAMAK_ERR_IO;
        }
    }
#endif
}

static kamak_status std_write(void *user, const void *buf, size_t len)
{
    (void)user;
    const char *p = buf;
    while (len > 0) {
#if defined(_WIN32)
        DWORD n = 0;
        DWORD want = len > 0x40000000u ? 0x40000000u : (DWORD)len;
        if (!WriteFile(GetStdHandle(STD_OUTPUT_HANDLE), p, want, &n, NULL) || n == 0) {
            return KAMAK_ERR_IO;
        }
#else
        ssize_t n = write(STDOUT_FILENO, p, len);
        if (n < 0) {
            if (errno == EINTR) {
                continue;
            }
            return KAMAK_ERR_IO;
        }
#endif
        p += (size_t)n;
        len -= (size_t)n;
    }
    return KAMAK_OK;
}

/* ---- Server loop ---------------------------------------------------------------- */

typedef struct stdio_state {
    kamak_stdio_options o;
    kamak__mutex out_mu; /* held while writing a message, which may block */
    bool write_failed;   /* guarded by out_mu */
    kamak__mutex mu;     /* guards the rest; never held while writing */
    kamak__cond cv;
    size_t outstanding; /* exchanges whose done() has not run */
    size_t notifying;   /* session notifications being written */
    bool ending;        /* the input ended: no more session notifications */
} stdio_state;

static kamak_status sink_send(void *ctx, kamak_str message, unsigned flags)
{
    (void)flags;
    stdio_state *s = ctx;
    kamak_status st = KAMAK_OK;
    kamak__mutex_lock(&s->out_mu);
    if (s->write_failed) {
        st = KAMAK_ERR_IO;
    } else {
        st = s->o.write_fn(s->o.io_user, message.ptr, message.len);
        if (st == KAMAK_OK) {
            st = s->o.write_fn(s->o.io_user, "\n", 1);
        }
        if (st != KAMAK_OK) {
            s->write_failed = true;
        }
    }
    kamak__mutex_unlock(&s->out_mu);
    return st;
}

/*
 * The session's sink. Destroying the session waits, without sleeping, for a
 * call of it that is in progress; counting the calls lets kamak_stdio_serve()
 * sleep until they are over first.
 */
static kamak_status notify_send(void *ctx, kamak_str message, unsigned flags)
{
    stdio_state *s = ctx;
    kamak__mutex_lock(&s->mu);
    bool ending = s->ending;
    if (!ending) {
        s->notifying++;
    }
    kamak__mutex_unlock(&s->mu);
    if (ending) {
        return KAMAK_ERR_IO;
    }
    kamak_status st = sink_send(ctx, message, flags);
    kamak__mutex_lock(&s->mu);
    s->notifying--;
    kamak__cond_broadcast(&s->cv);
    kamak__mutex_unlock(&s->mu);
    return st;
}

static void sink_done(void *ctx)
{
    stdio_state *s = ctx;
    kamak__mutex_lock(&s->mu);
    s->outstanding--;
    kamak__cond_broadcast(&s->cv);
    kamak__mutex_unlock(&s->mu);
}

static bool blank(kamak_str line)
{
    for (size_t i = 0; i < line.len; i++) {
        char c = line.ptr[i];
        if (c != ' ' && c != '\t' && c != '\r') {
            return false;
        }
    }
    return true;
}

static void dispatch_line(kamak_server *srv, stdio_state *s, kamak_conn *conn,
                          kamak_session *session, kamak_str line)
{
    if (line.len != 0 && line.ptr[line.len - 1] == '\r') {
        line.len--; /* tolerate CRLF framing */
    }
    if (blank(line)) {
        return;
    }
    kamak__mutex_lock(&s->mu);
    s->outstanding++;
    kamak__mutex_unlock(&s->mu);
    kamak_inbound in = KAMAK_INBOUND_INIT;
    in.message = line;
    in.conn = conn;
    in.session = session;
    kamak_sink sink = {sink_send, sink_done, s};
    kamak_status st = kamak_server_dispatch(srv, &in, &sink);
    if (st != KAMAK_OK && st != KAMAK_PENDING) {
        sink_done(s); /* dispatch rejected its arguments: done() will not run */
    }
}

static void reject_oversized(stdio_state *s)
{
    static const char msg[] = "{\"jsonrpc\":\"2.0\",\"error\":{\"code\":-32600,"
                              "\"message\":\"Invalid Request: message too large\"}}";
    (void)sink_send(s, (kamak_str){msg, sizeof msg - 1}, KAMAK_SINK_FINAL);
}

kamak_status kamak_stdio_serve(kamak_server *srv, const kamak_stdio_options *options)
{
    if (srv == NULL || (options != NULL && !KAMAK__OPTS_VALID(options, kamak_stdio_options))) {
        return KAMAK__OPTS_ERROR(options, kamak_stdio_options);
    }
    stdio_state s;
    memset(&s, 0, sizeof s);
    s.o = (kamak_stdio_options)KAMAK_STDIO_OPTIONS_INIT;
    if (options != NULL) {
        memcpy(&s.o, options, options->struct_size);
        s.o.struct_size = (uint32_t)sizeof s.o;
    }
    if (s.o.read_fn == NULL) {
        s.o.read_fn = std_read;
    }
    if (s.o.write_fn == NULL) {
        s.o.write_fn = std_write;
    }
    if (s.o.max_line_bytes == 0) {
        s.o.max_line_bytes = (size_t)4 * 1024 * 1024;
    }

    kamak_conn *conn = NULL;
    KAMAK__TRY(kamak_conn_create(srv, &conn));
    /* One session for the connection: a legacy client activates it with initialize. */
    kamak_session *session = NULL;
    if (kamak_session_create(srv, &session) != KAMAK_OK) {
        kamak_conn_destroy(conn);
        return KAMAK_ERR_NO_MEMORY;
    }
    kamak__mutex_init(&s.out_mu);
    kamak__mutex_init(&s.mu);
    kamak__cond_init(&s.cv);
    kamak_sink unsolicited = {notify_send, NULL, &s};
    kamak_session_set_sink(session, &unsolicited);

    enum { CHUNK = 64 * 1024 };
    kamak__buf buf;
    kamak__buf_init(&buf, NULL, 0);
    size_t scanned = 0; /* bytes of buf already known to hold no newline */
    bool skipping = false;
    kamak_status result = KAMAK_OK;
    for (;;) {
        if (kamak__buf_reserve(&buf, CHUNK) != KAMAK_OK) {
            result = KAMAK_ERR_NO_MEMORY;
            break;
        }
        size_t got = 0;
        if (s.o.read_fn(s.o.io_user, buf.data + buf.len, CHUNK, &got) != KAMAK_OK) {
            result = KAMAK_ERR_IO;
            break;
        }
        if (got == 0) {
            if (!skipping && buf.len != 0) {
                dispatch_line(srv, &s, conn, session, (kamak_str){buf.data, buf.len});
            }
            break;
        }
        buf.len += got;
        buf.data[buf.len] = '\0';

        size_t start = 0;
        for (size_t i = scanned; i < buf.len; i++) {
            if (buf.data[i] != '\n') {
                continue;
            }
            if (skipping) {
                /* the end of a line already rejected */
            } else if (i - start > s.o.max_line_bytes) {
                reject_oversized(&s); /* a whole overlong line arrived in one read */
            } else {
                dispatch_line(srv, &s, conn, session, (kamak_str){buf.data + start, i - start});
            }
            skipping = false;
            start = i + 1;
        }
        kamak__buf_consume(&buf, start);
        scanned = buf.len;
        if (buf.len > s.o.max_line_bytes) {
            if (!skipping) {
                reject_oversized(&s);
            }
            skipping = true;
            kamak__buf_clear(&buf);
            scanned = 0;
        }
    }
    kamak__buf_dispose(&buf);

    /* End of input: cancel what is still running and wait for it to finish. */
    kamak_conn_cancel_all(conn);
    kamak__mutex_lock(&s.mu);
    s.ending = true;
    while (s.notifying != 0) {
        kamak__cond_wait(&s.cv, &s.mu);
    }
    kamak__mutex_unlock(&s.mu);
    kamak_session_destroy(session);
    kamak__mutex_lock(&s.mu);
    while (s.outstanding != 0) {
        kamak__cond_wait(&s.cv, &s.mu);
    }
    kamak__mutex_unlock(&s.mu);
    kamak_conn_destroy(conn);
    kamak__cond_dispose(&s.cv);
    kamak__mutex_dispose(&s.mu);
    kamak__mutex_dispose(&s.out_mu);
    if (result == KAMAK_OK && s.write_failed) {
        result = KAMAK_ERR_IO;
    }
    return result;
}
