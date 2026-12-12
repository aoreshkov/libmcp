# Transports

MCP defines two transports. **stdio**: the client launches the server as a
child process, and they exchange newline-delimited JSON-RPC messages over
its standard input and output. **Streamable HTTP**: the server is a web
service, and each request is an HTTP POST whose response is either a JSON
body or a stream of Server-Sent Events. libkamak implements both, on both
sides, plus an in-memory transport for tests.

## Servers over stdio

```c
static kamak_status serve_stdio(kamak_server *srv)
{
    /* Started already. Returns at the end of input, once requests in flight have completed. */
    return kamak_stdio_serve(srv, NULL);
}
```

- Standard output carries only protocol messages. Write logs to standard
  error.
- Messages are handled one at a time, on the thread that called
  `kamak_stdio_serve()`. A slow handler holds up the next message, including
  a cancellation of its own request: defer slow work
  ([Deferred handlers](server.md#deferred-handlers)).
- On POSIX systems, a client that closes its end of the pipe raises SIGPIPE
  in the server. Ignore it (`signal(SIGPIPE, SIG_IGN)`) to get an I/O error
  instead.
- `kamak_stdio_options` replaces standard input and output with other
  functions (a serial port, a test harness) and sets the longest line
  accepted (4 MiB by default).

A stdio server serves one client, and keeps one session for clients of the
earlier revisions.

## The built-in HTTP server

For a server that clients reach over the network, libkamak has an HTTP/1.1
server. It is meant to run behind a reverse proxy that terminates TLS (see
[Deploying a libkamak HTTP server](../DEPLOYMENT.md)).

```c
#include <signal.h>

static kamak_http_server *g_http;

static void on_signal(int sig)
{
    (void)sig;
    kamak_http_server_stop(g_http); /* async-signal-safe */
}

static kamak_status serve_http(kamak_server *srv)
{
    kamak_http_server_options ho = KAMAK_HTTP_SERVER_OPTIONS_INIT;
    ho.host = "127.0.0.1"; /* the default; the proxy connects here */
    ho.port = 3001;        /* 0: any free port, see kamak_http_server_port() */
    ho.path = "/mcp";      /* the default */
    ho.workers = 8;        /* threads that run handlers; default 4 */
    ho.healthz = true;     /* GET /healthz answers 200, for health checks */
    kamak_status st = kamak_http_server_create(srv, &ho, &g_http);
    if (st != KAMAK_OK) {
        return st;
    }
    signal(SIGINT, on_signal);
    signal(SIGTERM, on_signal);
    st = kamak_http_server_run(g_http); /* until stopped; then drains */
    signal(SIGINT, SIG_DFL);
    signal(SIGTERM, SIG_DFL);
    kamak_http_server_destroy(g_http);
    g_http = NULL;
    return st;
}
```

`kamak_http_server_stop()` may be called from any thread or signal handler.
The server then stops accepting, ends open subscription streams with their
final response, gives requests in flight `drain_timeout_ms` (10 seconds) to
finish, and returns from `kamak_http_server_run()`. `kamak_http_serve()` creates
and runs a server in one call, for programs that never stop it.

Handlers run on the worker threads, so several run at once. Streams and
subscriptions hold no thread while they wait.

### Host and Origin checks

By default the server accepts only loopback names in the `Host` and
`Origin` headers. This protects a local server from DNS rebinding, where a web
page makes the browser send requests to `127.0.0.1` under a name of the
attacker's. A public server lists the names clients use:

```c
static kamak_status serve_public(kamak_server *srv)
{
    static const kamak_str hosts[] = {KAMAK_STR_INIT("mcp.example.com")};
    static const kamak_str origins[] = {KAMAK_STR_INIT("https://app.example.com")};
    kamak_http_options http = KAMAK_HTTP_OPTIONS_INIT;
    http.allowed_hosts = hosts;
    http.allowed_host_count = 1;
    http.allowed_origins = origins; /* browsers send Origin; other clients usually do not */
    http.allowed_origin_count = 1;
    kamak_http_server_options ho = KAMAK_HTTP_SERVER_OPTIONS_INIT;
    ho.port = 3001;
    ho.http = &http; /* copied */
    return kamak_http_serve(srv, &ho);
}
```

`kamak_http_options` holds everything about the MCP endpoint itself: these
checks, the body size limit, sessions, stream resumption and
[authorization](authorization.md). It is the same struct for the built-in
server and for the adapter below.

## Embedding the HTTP adapter

An application that already has an HTTP server (or uses a framework, or an
event loop like libuv) keeps it, and hands requests on the MCP path to the
adapter. The adapter applies every rule of the transport: methods, headers,
status codes, JSON or SSE responses. The application provides an
`kamak_http_responder`, three callbacks that write the response:

```c
/* The application's own HTTP server (not part of libkamak). */
typedef struct app_response app_response;
int app_response_head(app_response *r, int status, const kamak_header *headers, size_t count,
                      bool streamed, size_t content_length);
int app_response_write(app_response *r, const void *data, size_t len); /* sends now */
void app_response_finish(app_response *r);

static kamak_status res_start(void *ctx, int status, const kamak_header *headers, size_t count,
                            size_t body_len)
{
    bool streamed = body_len == KAMAK_HTTP_STREAM; /* SSE: chunked, flushed as written */
    return app_response_head(ctx, status, headers, count, streamed, streamed ? 0 : body_len) == 0
               ? KAMAK_OK
               : KAMAK_ERR_IO;
}

static kamak_status res_write(void *ctx, const void *data, size_t len)
{
    return app_response_write(ctx, data, len) == 0 ? KAMAK_OK : KAMAK_ERR_IO;
}

static void res_end(void *ctx)
{
    app_response_finish(ctx);
}

/*
 * For each request on the MCP path. Returns the exchange to close later, or
 * NULL if the response is complete. The endpoint comes from
 * kamak_http_endpoint_create(srv, &http_options, &ep).
 */
static kamak_http_exchange *on_kamak_request(kamak_http_endpoint *ep, kamak_str method,
                                         const kamak_header *headers, size_t header_count,
                                         kamak_str body, app_response *res)
{
    kamak_http_request req = KAMAK_HTTP_REQUEST_INIT;
    req.method = method;
    req.headers = headers;
    req.header_count = header_count;
    req.body = body; /* the complete body */
    kamak_http_responder responder = {res_start, res_write, res_end, res};
    kamak_http_exchange *x = NULL;
    kamak_status st = kamak_http_handle(ep, &req, &responder, &x);
    if (st != KAMAK_OK && st != KAMAK_PENDING) {
        /* nothing was sent: answer 500 with the application's own means */
    }
    return x; /* non-NULL with KAMAK_PENDING: a stream or a deferred handler */
}
```

The rules of the exchange:

- With `KAMAK_PENDING`, the response goes on after `kamak_http_handle()`
  returns, possibly from another thread. The application calls
  `kamak_http_exchange_close()` exactly once: after `end` has run, or as soon
  as the client disconnects (which cancels the request or ends the
  subscription).
- Call `kamak_http_endpoint_keepalive()` every 15 to 30 seconds. It keeps
  open streams alive through proxies and ends idle sessions.
- For a graceful shutdown, `kamak_http_endpoint_end_subscriptions()`, then
  wait for open exchanges (`kamak_http_endpoint_open_count()`) to end, then
  `kamak_http_endpoint_destroy()`.
- With authorization, route `GET` requests for
  `kamak_http_endpoint_metadata_path()` to `kamak_http_endpoint_metadata()`.

The application authenticates however it likes and may pass the caller's
identity as `req.principal`, unless it lets libkamak check OAuth tokens (see
[Authorization](authorization.md)).

## Sessions of earlier revisions

Requests of the 2026-07-28 revision carry everything with them, so the
server keeps no state between them, and any instance can answer any request.
Clients of the revisions 2025-03-26 to 2025-11-25 instead start a session
with `initialize`. libkamak handles those sessions in both transports without
anything from the application:

- Over stdio, the connection is the session.
- Over HTTP, `initialize` creates a session whose id goes back in the
  `Mcp-Session-Id` header; the client sends it with every later request, may
  open a `GET` stream for the session's notifications, and ends the session
  with `DELETE`. Sessions are capped (`max_sessions`, 1024) and end after
  `session_idle_timeout_ms` (30 minutes) without activity. A session is
  bound to the principal that created it.
- Input requests become real server-to-client requests on the session (see
  [Input requests](input-requests.md)).

**Stream resumption.** In a session, a response stream normally ends its
request when the connection drops. With `sse_replay_bytes` set, every event
carries an id and the stream keeps its latest events; the request goes on,
and the client can reconnect with `Last-Event-ID` to receive what it missed
and the rest. The session's `GET` stream works the same way: the
notifications sent while its client is away are kept for it, and a `GET`
without `Last-Event-ID` replaces it with a new stream:

```c
static void enable_stream_resumption(kamak_http_options *http)
{
    http->sse_replay_bytes = 256 * 1024;  /* events kept per stream */
    http->sse_replay_timeout_ms = 120000; /* how long a dropped stream waits */
}
```

The libkamak HTTP client resumes such streams by itself. Each session's `GET`
stream can hold up to `sse_replay_bytes` too, so budget memory for
`max_sessions` of them besides the open response streams.

## Writing a server transport

The engine does no I/O: anything that can carry JSON-RPC messages can be a
transport, such as a WebSocket, a message queue or a test harness. For each
inbound message, call `kamak_server_dispatch()` with an `kamak_sink` that sends
what the engine answers:

```c
/* The application's channel (not part of libkamak). */
typedef struct app_channel app_channel;
int app_channel_send(app_channel *ch, const char *data, size_t len);

static kamak_status channel_send(void *ctx, kamak_str message, unsigned flags)
{
    (void)flags; /* KAMAK_SINK_FINAL marks the response that ends the exchange */
    return app_channel_send(ctx, message.ptr, message.len) == 0 ? KAMAK_OK : KAMAK_ERR_IO;
}

/* Called for each message received on the channel. */
static void channel_received(kamak_server *srv, kamak_conn *conn, kamak_session *session, app_channel *ch,
                             kamak_str message)
{
    kamak_inbound in = KAMAK_INBOUND_INIT;
    in.message = message;
    in.conn = conn;                           /* scope of request ids, for cancellation */
    in.session = session;                     /* NULL: no sessions; `initialize` is refused */
    kamak_sink sink = {channel_send, NULL, ch}; /* ch must outlive the exchange */
    kamak_status st = kamak_server_dispatch(srv, &in, &sink);
    if (st != KAMAK_OK && st != KAMAK_PENDING) {
        fprintf(stderr, "dispatch: %s\n", kamak_status_str(st));
    }
}
```

- `KAMAK_PENDING` from dispatch means a handler deferred, and the response will
  come from another thread later: the sink must be thread-safe if exchanges
  share it. The sink's `done` callback, if set, runs when the exchange is
  over.
- Create one `kamak_conn` per connection with `kamak_conn_create()`, and destroy
  it when the connection closes: that cancels its requests in flight and
  ends its subscriptions.
- To serve clients of the earlier revisions, create one `kamak_session` per
  connection with `kamak_session_create()`, pass it with every message, and
  give it a sink for notifications with `kamak_session_set_sink()`.

`kamak_inbound.principal` and `scopes` carry the caller's identity if the
transport authenticated it; `http` and `headers` are for HTTP transports.

## Clients over stdio

The stdio client launches the server and talks to it through pipes:

```c
static kamak_status launch_server(kamak_client_transport *tr)
{
    static const char *const argv[] = {"node", "build/server.js", "--verbose", NULL};
    kamak_stdio_client_options so = KAMAK_STDIO_CLIENT_OPTIONS_INIT;
    so.argv = argv;                /* argv[0] is looked up in PATH */
    so.cwd = "/srv/weather";       /* NULL: inherit */
    so.envp = NULL;                /* NULL: inherit the environment */
    so.discard_stderr = false;     /* the server's stderr goes to ours */
    so.shutdown_timeout_ms = 5000; /* on destroy: wait after closing stdin, and after SIGTERM */
    *tr = (kamak_client_transport)KAMAK_CLIENT_TRANSPORT_INIT;
    return kamak_stdio_client_transport_create(&so, tr);
}
```

Destroying the client closes the server's stdin, waits, then sends SIGTERM,
waits again, and kills it. On Windows the server runs in a Job Object, so
processes it started end with it; batch files (`.bat`, `.cmd`) are refused,
so launch `node` with the script instead of `npx.cmd`. On POSIX systems,
`argv = NULL` with `read_fd` and `write_fd` uses descriptors that are
already connected to a server, such as a socketpair.

## Clients over Streamable HTTP

```c
static kamak_status connect_http(kamak_client_transport *tr, const char *bearer_header)
{
    kamak_header headers[1];
    headers[0].name = KAMAK_STR("Authorization");
    headers[0].value = kamak_str_from_cstr(bearer_header); /* "Bearer ..." from elsewhere */
    kamak_http_client_options ho = KAMAK_HTTP_CLIENT_OPTIONS_INIT;
    ho.url = "https://mcp.example.com/mcp";
    ho.headers = headers; /* copied; on every request */
    ho.header_count = bearer_header != NULL ? 1 : 0;
    ho.connect_timeout_ms = 5000;
    *tr = (kamak_client_transport)KAMAK_CLIENT_TRANSPORT_INIT;
    return kamak_http_client_transport_create(&ho, tr); /* KAMAK_ERR_UNSUPPORTED without libcurl */
}
```

- The transport is built on libcurl. In a multi-threaded program, call
  `curl_global_init()` once at startup, before any thread creates a
  transport.
- `configure` is called with each libcurl easy handle, to set further options
  such as a proxy or a client certificate. `ca_file` sets the CA bundle.
- For OAuth, pass an `kamak_oauth_client` as `oauth` instead of a fixed
  header (see [Authorization](authorization.md)).
- Servers of the 2024-11-05 revision, which used the older HTTP+SSE
  transport, are supported as a fallback: the client detects them when
  `initialize` is refused and switches by itself. The client's
  `on_deprecation` hook reports it.
- Sessions of the earlier revisions are handled as on the server: the client
  keeps the session id, opens the session's `GET` stream for notifications,
  resumes broken response streams and the `GET` stream, and sends `DELETE`
  when it is destroyed.

## The in-memory transport

`kamak_memory_transport_create()` connects a client to a server in the same
process, without I/O. It is meant for tests, and for an application that
embeds a server it also uses:

```c
static kamak_status connect_in_process(kamak_server *srv, kamak_client **out)
{
    kamak_client_transport tr = KAMAK_CLIENT_TRANSPORT_INIT;
    kamak_status st = kamak_memory_transport_create(srv, true /* behave like HTTP */, &tr);
    if (st != KAMAK_OK) {
        return st;
    }
    kamak_client_options o = KAMAK_CLIENT_OPTIONS_INIT;
    o.info.name = KAMAK_STR("test");
    o.info.version = KAMAK_STR("0");
    return kamak_client_create(&o, &tr, out);
}
```

With `http` true, the server sees the request headers of Streamable HTTP and
checks them, and each request is its own exchange; with false it behaves
like stdio. The server must outlive the client.

## External event loops

`kamak_client_poll()` waits for I/O itself. An application that runs its own
event loop (`poll()`, epoll, kqueue, libuv, `WSAPoll()`) asks the client
what to wait for instead, waits together with everything else, and then
drives the client without blocking:

```c
#if !defined(_WIN32)
#  include <poll.h>

static kamak_status run_with_poll(kamak_client *c, const bool *quit)
{
    while (!*quit) {
        kamak_poll_fd fds[16];
        size_t count = 0;
        int timeout_ms = -1;
        kamak_status st = kamak_client_poll_fds(c, fds, 16, &count, &timeout_ms);
        if (st != KAMAK_OK) {
            return st; /* KAMAK_ERR_BUFFER_TOO_SMALL: ask again with room for `count` */
        }
        struct pollfd pfd[16 + 1]; /* + the application's own descriptors */
        for (size_t i = 0; i < count; i++) {
            pfd[i].fd = (int)fds[i].fd;
            pfd[i].events = (short)(((fds[i].events & KAMAK_POLL_IN) ? POLLIN : 0) |
                                    ((fds[i].events & KAMAK_POLL_OUT) ? POLLOUT : 0));
            pfd[i].revents = 0;
        }
        if (poll(pfd, (nfds_t)count, timeout_ms) < 0) {
            return KAMAK_ERR_IO;
        }
        st = kamak_client_poll(c, 0); /* deliver what arrived; never blocks */
        if (st != KAMAK_OK) {
            return st;
        }
    }
    return KAMAK_OK;
}
#endif
```

Ask again after every call into the client, since the descriptors change as
requests start and end. The descriptors belong to the transport: watch them,
never read, write or close them. The timeout counts too: it covers request
timeouts, reconnects and task polls. On Windows the stdio transport reports
event handles (`KAMAK_POLL_HANDLE`) for `WaitForMultipleObjects()`, and the
HTTP transport sockets.

## Writing a client transport

A client transport is an `kamak_client_transport`: a struct of callbacks
(`send`, `poll`, `destroy`, and optionally `cancel`, `session` and `fds`)
with a context pointer. `send` takes one outbound message; `poll` waits for
input and hands each inbound message to the engine with
`kamak_client_deliver()`, and reports the end of an exchange with
`kamak_client_exchange_end()`. The callbacks must not call back into the
client from `send`; queue what arrives and deliver it from `poll`. The
in-memory transport (`src/transport/memory.c`) is a small example.
