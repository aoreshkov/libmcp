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

#include "mcp/stdio.h"

#include "buf.h"
#include "internal.h"
#include "sys.h"

#if !defined(_WIN32)
#  include <errno.h>
#  include <unistd.h>
#endif

/* ---- Default I/O on the process's standard streams --------------------------- */

static mcp_status std_read(void *user, void *buf, size_t cap, size_t *got)
{
    (void)user;
#if defined(_WIN32)
    DWORD n = 0;
    DWORD want = cap > 0x40000000u ? 0x40000000u : (DWORD)cap;
    if (!ReadFile(GetStdHandle(STD_INPUT_HANDLE), buf, want, &n, NULL)) {
        DWORD e = GetLastError();
        if (e == ERROR_BROKEN_PIPE || e == ERROR_HANDLE_EOF) {
            *got = 0;
            return MCP_OK;
        }
        return MCP_ERR_IO;
    }
    *got = n;
    return MCP_OK;
#else
    for (;;) {
        ssize_t n = read(STDIN_FILENO, buf, cap);
        if (n >= 0) {
            *got = (size_t)n;
            return MCP_OK;
        }
        if (errno != EINTR) {
            return MCP_ERR_IO;
        }
    }
#endif
}

static mcp_status std_write(void *user, const void *buf, size_t len)
{
    (void)user;
    const char *p = buf;
    while (len > 0) {
#if defined(_WIN32)
        DWORD n = 0;
        DWORD want = len > 0x40000000u ? 0x40000000u : (DWORD)len;
        if (!WriteFile(GetStdHandle(STD_OUTPUT_HANDLE), p, want, &n, NULL) || n == 0) {
            return MCP_ERR_IO;
        }
#else
        ssize_t n = write(STDOUT_FILENO, p, len);
        if (n < 0) {
            if (errno == EINTR) {
                continue;
            }
            return MCP_ERR_IO;
        }
#endif
        p += (size_t)n;
        len -= (size_t)n;
    }
    return MCP_OK;
}

/* ---- Server loop ---------------------------------------------------------------- */

typedef struct stdio_state {
    mcp_stdio_options o;
    mcp__mutex out_mu; /* held while writing a message, which may block */
    bool write_failed; /* guarded by out_mu */
    mcp__mutex mu;     /* guards the rest; never held while writing */
    mcp__cond cv;
    size_t outstanding; /* exchanges whose done() has not run */
    size_t notifying;   /* session notifications being written */
    bool ending;        /* the input ended: no more session notifications */
} stdio_state;

static mcp_status sink_send(void *ctx, mcp_str message, unsigned flags)
{
    (void)flags;
    stdio_state *s = ctx;
    mcp_status st = MCP_OK;
    mcp__mutex_lock(&s->out_mu);
    if (s->write_failed) {
        st = MCP_ERR_IO;
    } else {
        st = s->o.write_fn(s->o.io_user, message.ptr, message.len);
        if (st == MCP_OK) {
            st = s->o.write_fn(s->o.io_user, "\n", 1);
        }
        if (st != MCP_OK) {
            s->write_failed = true;
        }
    }
    mcp__mutex_unlock(&s->out_mu);
    return st;
}

/*
 * The session's sink. Destroying the session waits, without sleeping, for a
 * call of it that is in progress; counting the calls lets mcp_stdio_serve()
 * sleep until they are over first.
 */
static mcp_status notify_send(void *ctx, mcp_str message, unsigned flags)
{
    stdio_state *s = ctx;
    mcp__mutex_lock(&s->mu);
    bool ending = s->ending;
    if (!ending) {
        s->notifying++;
    }
    mcp__mutex_unlock(&s->mu);
    if (ending) {
        return MCP_ERR_IO;
    }
    mcp_status st = sink_send(ctx, message, flags);
    mcp__mutex_lock(&s->mu);
    s->notifying--;
    mcp__cond_broadcast(&s->cv);
    mcp__mutex_unlock(&s->mu);
    return st;
}

static void sink_done(void *ctx)
{
    stdio_state *s = ctx;
    mcp__mutex_lock(&s->mu);
    s->outstanding--;
    mcp__cond_broadcast(&s->cv);
    mcp__mutex_unlock(&s->mu);
}

static bool blank(mcp_str line)
{
    for (size_t i = 0; i < line.len; i++) {
        char c = line.ptr[i];
        if (c != ' ' && c != '\t' && c != '\r') {
            return false;
        }
    }
    return true;
}

static void dispatch_line(mcp_server *srv, stdio_state *s, mcp_conn *conn, mcp_session *session,
                          mcp_str line)
{
    if (line.len != 0 && line.ptr[line.len - 1] == '\r') {
        line.len--; /* tolerate CRLF framing */
    }
    if (blank(line)) {
        return;
    }
    mcp__mutex_lock(&s->mu);
    s->outstanding++;
    mcp__mutex_unlock(&s->mu);
    mcp_inbound in = MCP_INBOUND_INIT;
    in.message = line;
    in.conn = conn;
    in.session = session;
    mcp_sink sink = {sink_send, sink_done, s};
    mcp_status st = mcp_server_dispatch(srv, &in, &sink);
    if (st != MCP_OK && st != MCP_PENDING) {
        sink_done(s); /* dispatch rejected its arguments: done() will not run */
    }
}

static void reject_oversized(stdio_state *s)
{
    static const char msg[] = "{\"jsonrpc\":\"2.0\",\"error\":{\"code\":-32600,"
                              "\"message\":\"Invalid Request: message too large\"}}";
    (void)sink_send(s, (mcp_str){msg, sizeof msg - 1}, MCP_SINK_FINAL);
}

mcp_status mcp_stdio_serve(mcp_server *srv, const mcp_stdio_options *options)
{
    if (srv == NULL || (options != NULL && !MCP__OPTS_VALID(options, mcp_stdio_options))) {
        return MCP__OPTS_ERROR(options, mcp_stdio_options);
    }
    stdio_state s;
    memset(&s, 0, sizeof s);
    s.o = (mcp_stdio_options)MCP_STDIO_OPTIONS_INIT;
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

    mcp_conn *conn = NULL;
    MCP__TRY(mcp_conn_create(srv, &conn));
    /* One session for the connection: a legacy client activates it with initialize. */
    mcp_session *session = NULL;
    if (mcp_session_create(srv, &session) != MCP_OK) {
        mcp_conn_destroy(conn);
        return MCP_ERR_NO_MEMORY;
    }
    mcp__mutex_init(&s.out_mu);
    mcp__mutex_init(&s.mu);
    mcp__cond_init(&s.cv);
    mcp_sink unsolicited = {notify_send, NULL, &s};
    mcp_session_set_sink(session, &unsolicited);

    enum { CHUNK = 64 * 1024 };
    mcp__buf buf;
    mcp__buf_init(&buf, NULL, 0);
    size_t scanned = 0; /* bytes of buf already known to hold no newline */
    bool skipping = false;
    mcp_status result = MCP_OK;
    for (;;) {
        if (mcp__buf_reserve(&buf, CHUNK) != MCP_OK) {
            result = MCP_ERR_NO_MEMORY;
            break;
        }
        size_t got = 0;
        if (s.o.read_fn(s.o.io_user, buf.data + buf.len, CHUNK, &got) != MCP_OK) {
            result = MCP_ERR_IO;
            break;
        }
        if (got == 0) {
            if (!skipping && buf.len != 0) {
                dispatch_line(srv, &s, conn, session, (mcp_str){buf.data, buf.len});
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
                dispatch_line(srv, &s, conn, session, (mcp_str){buf.data + start, i - start});
            }
            skipping = false;
            start = i + 1;
        }
        mcp__buf_consume(&buf, start);
        scanned = buf.len;
        if (buf.len > s.o.max_line_bytes) {
            if (!skipping) {
                reject_oversized(&s);
            }
            skipping = true;
            mcp__buf_clear(&buf);
            scanned = 0;
        }
    }
    mcp__buf_dispose(&buf);

    /* End of input: cancel what is still running and wait for it to finish. */
    mcp_conn_cancel_all(conn);
    mcp__mutex_lock(&s.mu);
    s.ending = true;
    while (s.notifying != 0) {
        mcp__cond_wait(&s.cv, &s.mu);
    }
    mcp__mutex_unlock(&s.mu);
    mcp_session_destroy(session);
    mcp__mutex_lock(&s.mu);
    while (s.outstanding != 0) {
        mcp__cond_wait(&s.cv, &s.mu);
    }
    mcp__mutex_unlock(&s.mu);
    mcp_conn_destroy(conn);
    mcp__cond_dispose(&s.cv);
    mcp__mutex_dispose(&s.mu);
    mcp__mutex_dispose(&s.out_mu);
    if (result == MCP_OK && s.write_failed) {
        result = MCP_ERR_IO;
    }
    return result;
}
