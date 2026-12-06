/* SPDX-License-Identifier: Apache-2.0 */
/*
 * stdio client transport: launches the server with posix_spawn and exchanges
 * newline-delimited JSON-RPC messages over its stdin and stdout. Writes are
 * buffered and non-blocking so a chatty server can never deadlock the client.
 */
#if !defined(_WIN32) && !defined(_POSIX_C_SOURCE)
// NOLINTNEXTLINE(bugprone-reserved-identifier,cert-dcl37-c,cert-dcl51-cpp)
#  define _POSIX_C_SOURCE 200809L
#endif
#if !defined(_WIN32) && !defined(_DEFAULT_SOURCE)
// NOLINTNEXTLINE(bugprone-reserved-identifier,cert-dcl37-c,cert-dcl51-cpp)
#  define _DEFAULT_SOURCE 1 /* posix_spawn_file_actions_addchdir_np */
#endif
#if defined(__APPLE__) && !defined(_DARWIN_C_SOURCE)
// NOLINTNEXTLINE(bugprone-reserved-identifier,cert-dcl37-c,cert-dcl51-cpp)
#  define _DARWIN_C_SOURCE /* posix_spawn_file_actions_addchdir_np, hidden by _POSIX_C_SOURCE */
#endif

#include <string.h>

#include "buf.h"
#include "internal.h"
#include "mcp/stdio.h"

#if defined(_WIN32)

mcp_status mcp_stdio_client_transport_create(const mcp_stdio_client_options *options,
                                             mcp_client_transport *out)
{
    (void)options;
    (void)out;
    return MCP_ERR_UNSUPPORTED;
}

#else

#  include <errno.h>
#  include <fcntl.h>
#  include <poll.h>
#  include <pthread.h>
#  include <signal.h>
#  include <spawn.h>
#  include <sys/types.h>
#  include <sys/wait.h>
#  include <time.h>
#  include <unistd.h>

#  if defined(__APPLE__)
#    include <crt_externs.h>
#    define MCP__ENVIRON (*_NSGetEnviron())
#  else
extern char **environ;
#    define MCP__ENVIRON environ
#  endif

#  if (defined(__GLIBC__) && (__GLIBC__ > 2 || (__GLIBC__ == 2 && __GLIBC_MINOR__ >= 29))) ||      \
      defined(__APPLE__)
#    define MCP__HAVE_SPAWN_CHDIR 1
#  endif

typedef struct stdio_tr {
    const mcp_allocator *alloc;
    mcp_client *client;
    pid_t pid; /* 0: no child (descriptor mode) */
    int rfd;   /* the server's stdout */
    int wfd;   /* the server's stdin; -1 once closed */
    mcp__buf in;
    mcp__buf out;
    size_t max_line;
    bool skipping; /* dropping the rest of an overlong line */
    bool eof;
    uint32_t shutdown_ms;
} stdio_tr;

static uint64_t mono_ms(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000u + (uint64_t)ts.tv_nsec / 1000000u;
}

static bool set_flags(int fd, bool nonblock)
{
    int fl = fcntl(fd, F_GETFD);
    if (fl < 0 || fcntl(fd, F_SETFD, fl | FD_CLOEXEC) < 0) {
        return false;
    }
    if (nonblock) {
        fl = fcntl(fd, F_GETFL);
        if (fl < 0 || fcntl(fd, F_SETFL, fl | O_NONBLOCK) < 0) {
            return false;
        }
    }
    return true;
}

/*
 * Writes without letting SIGPIPE kill the process if the server is gone:
 * SIGPIPE is blocked for the write and a signal it raised is consumed.
 */
static ssize_t write_nosigpipe(int fd, const void *buf, size_t len)
{
    sigset_t pipe_set;
    sigset_t old;
    sigset_t pending;
    sigemptyset(&pipe_set);
    sigaddset(&pipe_set, SIGPIPE);
    sigpending(&pending);
    bool was_pending = sigismember(&pending, SIGPIPE) == 1;
    pthread_sigmask(SIG_BLOCK, &pipe_set, &old);
    ssize_t n = write(fd, buf, len);
    int saved = errno;
    if (n < 0 && saved == EPIPE && !was_pending) {
        sigpending(&pending);
        if (sigismember(&pending, SIGPIPE) == 1) {
            int sig = 0;
            sigwait(&pipe_set, &sig);
        }
    }
    pthread_sigmask(SIG_SETMASK, &old, NULL);
    errno = saved;
    return n;
}

/* Writes what the pipe takes now. */
static mcp_status flush_out(stdio_tr *t)
{
    while (t->out.len != 0) {
        if (t->wfd < 0) {
            return MCP_ERR_IO;
        }
        ssize_t n = write_nosigpipe(t->wfd, t->out.data, t->out.len);
        if (n < 0) {
            if (errno == EINTR) {
                continue;
            }
            if (errno == EAGAIN
#  if EAGAIN != EWOULDBLOCK
                || errno == EWOULDBLOCK
#  endif
            ) {
                return MCP_OK;
            }
            return MCP_ERR_IO;
        }
        mcp__buf_consume(&t->out, (size_t)n);
    }
    return MCP_OK;
}

static void t_attach(void *ctx, mcp_client *client)
{
    ((stdio_tr *)ctx)->client = client;
}

static mcp_status t_send(void *ctx, const mcp_client_message *msg)
{
    stdio_tr *t = ctx;
    if (t->wfd < 0 || t->eof) {
        return MCP_ERR_IO;
    }
    if (memchr(msg->body.ptr, '\n', msg->body.len) != NULL) {
        return MCP_ERR_INVALID_ARGUMENT; /* never happens: messages are compact */
    }
    MCP__TRY(mcp__buf_append(&t->out, msg->body.ptr, msg->body.len));
    MCP__TRY(mcp__buf_append_byte(&t->out, '\n'));
    return flush_out(t);
}

/* Delivers every complete line, removing each before it is delivered. */
static mcp_status deliver_lines(stdio_tr *t)
{
    for (;;) {
        char *nl = t->in.len != 0 ? memchr(t->in.data, '\n', t->in.len) : NULL;
        if (nl == NULL) {
            if (t->in.len > t->max_line) {
                mcp__buf_clear(&t->in); /* an overlong line: drop it */
                t->skipping = true;
            }
            return MCP_OK;
        }
        size_t len = (size_t)(nl - t->in.data);
        if (t->skipping) {
            mcp__buf_consume(&t->in, len + 1);
            t->skipping = false;
            continue;
        }
        size_t body = len;
        if (body != 0 && t->in.data[body - 1] == '\r') {
            body--;
        }
        char *line = NULL;
        if (body != 0 && body <= t->max_line) {
            line = mcp__malloc(t->alloc, body);
            if (line == NULL) {
                return MCP_ERR_NO_MEMORY;
            }
            memcpy(line, t->in.data, body);
        }
        mcp__buf_consume(&t->in, len + 1);
        if (line != NULL) {
            mcp_status st = mcp_client_deliver(t->client, 0, (mcp_str){line, body});
            mcp__free(t->alloc, line);
            MCP__TRY(st);
        }
    }
}

static mcp_status read_some(stdio_tr *t)
{
    char chunk[65536];
    for (;;) {
        ssize_t n = read(t->rfd, chunk, sizeof chunk);
        if (n > 0) {
            MCP__TRY(mcp__buf_append(&t->in, chunk, (size_t)n));
            MCP__TRY(deliver_lines(t));
            continue;
        }
        if (n == 0) {
            t->eof = true;
            return MCP_ERR_IO;
        }
        if (errno == EINTR) {
            continue;
        }
        if (errno == EAGAIN
#  if EAGAIN != EWOULDBLOCK
            || errno == EWOULDBLOCK
#  endif
        ) {
            return MCP_OK;
        }
        t->eof = true;
        return MCP_ERR_IO;
    }
}

static mcp_status t_poll(void *ctx, int timeout_ms)
{
    stdio_tr *t = ctx;
    if (t->eof) {
        return MCP_ERR_IO;
    }
    struct pollfd p[2];
    nfds_t n = 0;
    p[n++] = (struct pollfd){t->rfd, POLLIN, 0};
    if (t->out.len != 0 && t->wfd >= 0) {
        p[n++] = (struct pollfd){t->wfd, POLLOUT, 0};
    }
    int r = poll(p, n, timeout_ms);
    if (r < 0) {
        return errno == EINTR ? MCP_OK : MCP_ERR_IO;
    }
    if (n == 2 && (p[1].revents & (POLLOUT | POLLERR | POLLHUP)) != 0) {
        MCP__TRY(flush_out(t));
    }
    if ((p[0].revents & (POLLIN | POLLERR | POLLHUP)) != 0) {
        return read_some(t);
    }
    return MCP_OK;
}

static bool wait_exit(pid_t pid, uint32_t ms)
{
    uint64_t end = mono_ms() + ms;
    for (;;) {
        int status = 0;
        pid_t r = waitpid(pid, &status, WNOHANG);
        if (r == pid || (r < 0 && errno != EINTR)) {
            return true;
        }
        if (mono_ms() >= end) {
            return false;
        }
        struct timespec ts = {0, 5 * 1000000L};
        nanosleep(&ts, NULL);
    }
}

static void t_destroy(void *ctx)
{
    stdio_tr *t = ctx;
    /* Give queued messages (such as cancellations) a brief chance to leave. */
    uint64_t end = mono_ms() + 100;
    while (t->out.len != 0 && t->wfd >= 0 && flush_out(t) == MCP_OK && mono_ms() < end) {
        struct pollfd p = {t->wfd, POLLOUT, 0};
        (void)poll(&p, 1, 10);
    }
    if (t->wfd >= 0) {
        close(t->wfd); /* EOF on the server's stdin: the polite request to exit */
    }
    if (t->pid > 0 && !wait_exit(t->pid, t->shutdown_ms)) {
        kill(t->pid, SIGTERM);
        if (!wait_exit(t->pid, t->shutdown_ms)) {
            kill(t->pid, SIGKILL);
            int status = 0;
            while (waitpid(t->pid, &status, 0) < 0 && errno == EINTR) {
            }
        }
    }
    close(t->rfd);
    mcp__buf_dispose(&t->in);
    mcp__buf_dispose(&t->out);
    mcp__free(t->alloc, t);
}

static mcp_status spawn(stdio_tr *t, const mcp_stdio_client_options *o)
{
    int in[2] = {-1, -1};
    int out[2] = {-1, -1};
    if (pipe(in) != 0) {
        return MCP_ERR_IO;
    }
    if (pipe(out) != 0) {
        close(in[0]);
        close(in[1]);
        return MCP_ERR_IO;
    }
    mcp_status st = MCP_OK;
    if (!set_flags(in[0], false) || !set_flags(in[1], true) || !set_flags(out[0], true) ||
        !set_flags(out[1], false)) {
        st = MCP_ERR_IO;
    }
    posix_spawn_file_actions_t fa;
    posix_spawnattr_t attr;
    bool fa_ok = st == MCP_OK && posix_spawn_file_actions_init(&fa) == 0;
    bool attr_ok = fa_ok && posix_spawnattr_init(&attr) == 0;
    if (!attr_ok) {
        st = st == MCP_OK ? MCP_ERR_NO_MEMORY : st;
    }
    if (st == MCP_OK) {
        int e = posix_spawn_file_actions_adddup2(&fa, in[0], 0);
        e = e != 0 ? e : posix_spawn_file_actions_adddup2(&fa, out[1], 1);
        if (e == 0 && o->discard_stderr) {
            e = posix_spawn_file_actions_addopen(&fa, 2, "/dev/null", O_WRONLY, 0);
        }
        if (e == 0 && o->cwd != NULL) {
#  if defined(MCP__HAVE_SPAWN_CHDIR)
            e = posix_spawn_file_actions_addchdir_np(&fa, o->cwd);
#  else
            st = MCP_ERR_UNSUPPORTED;
#  endif
        }
        /* The server starts with default SIGPIPE handling and no blocked signals. */
        sigset_t def;
        sigset_t none;
        sigemptyset(&def);
        sigaddset(&def, SIGPIPE);
        sigemptyset(&none);
        e = e != 0 ? e : posix_spawnattr_setsigdefault(&attr, &def);
        e = e != 0 ? e : posix_spawnattr_setsigmask(&attr, &none);
        e = e != 0
                ? e
                : posix_spawnattr_setflags(&attr, POSIX_SPAWN_SETSIGDEF | POSIX_SPAWN_SETSIGMASK);
        if (e != 0 && st == MCP_OK) {
            st = e == ENOMEM ? MCP_ERR_NO_MEMORY : MCP_ERR_IO;
        }
    }
    if (st == MCP_OK) {
        /* posix_spawn takes non-const vectors for historical reasons; it does not write them. */
        char *const *argv = NULL;
        char *const *envp = MCP__ENVIRON;
        memcpy((void *)&argv, (const void *)&o->argv, sizeof argv);
        if (o->envp != NULL) {
            memcpy((void *)&envp, (const void *)&o->envp, sizeof envp);
        }
        int e = posix_spawnp(&t->pid, o->argv[0], &fa, &attr, argv, envp);
        if (e != 0) {
            t->pid = 0;
            st = e == ENOENT ? MCP_ERR_NOT_FOUND : MCP_ERR_IO;
        }
    }
    if (attr_ok) {
        posix_spawnattr_destroy(&attr);
    }
    if (fa_ok) {
        posix_spawn_file_actions_destroy(&fa);
    }
    close(in[0]);
    close(out[1]);
    if (st != MCP_OK) {
        close(in[1]);
        close(out[0]);
        return st;
    }
    t->wfd = in[1];
    t->rfd = out[0];
    return MCP_OK;
}

mcp_status mcp_stdio_client_transport_create(const mcp_stdio_client_options *options,
                                             mcp_client_transport *out)
{
    if (out == NULL || !MCP__OPTS_VALID(options, mcp_stdio_client_options)) {
        return MCP_ERR_INVALID_ARGUMENT;
    }
    mcp_stdio_client_options o = MCP_STDIO_CLIENT_OPTIONS_INIT;
    memcpy(&o, options, options->struct_size);
    if (o.argv != NULL ? o.argv[0] == NULL : (o.read_fd < 0 || o.write_fd < 0)) {
        return MCP_ERR_INVALID_ARGUMENT;
    }
    const mcp_allocator *alloc = mcp_allocator_default();
    stdio_tr *t = mcp__calloc(alloc, 1, sizeof *t);
    if (t == NULL) {
        return MCP_ERR_NO_MEMORY;
    }
    t->alloc = alloc;
    t->rfd = -1;
    t->wfd = -1;
    t->max_line = o.max_line_bytes != 0 ? o.max_line_bytes : (size_t)4 << 20;
    t->shutdown_ms = o.shutdown_timeout_ms != 0 ? o.shutdown_timeout_ms : 2000;
    mcp__buf_init(&t->in, alloc, 0);
    mcp__buf_init(&t->out, alloc, 0);
    mcp_status st;
    if (o.argv != NULL) {
        st = spawn(t, &o);
    } else {
        t->rfd = o.read_fd;
        t->wfd = o.write_fd;
        st = set_flags(t->rfd, true) && set_flags(t->wfd, true) ? MCP_OK : MCP_ERR_IO;
        if (st != MCP_OK) {
            close(t->rfd);
            close(t->wfd);
        }
    }
    if (st != MCP_OK) {
        mcp__buf_dispose(&t->in);
        mcp__buf_dispose(&t->out);
        mcp__free(alloc, t);
        return st;
    }
    mcp_client_transport tr = MCP_CLIENT_TRANSPORT_INIT;
    tr.attach = t_attach;
    tr.send = t_send;
    tr.poll = t_poll;
    tr.destroy = t_destroy;
    tr.ctx = t;
    *out = tr;
    return MCP_OK;
}

#endif /* !_WIN32 */
