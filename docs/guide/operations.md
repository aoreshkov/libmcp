# Operating libkamak

This chapter collects what matters once a server or client runs for real:
threads, memory, limits, observability, deprecated protocol features and
versions. For HTTP servers in production, read
[Deploying a libkamak HTTP server](../DEPLOYMENT.md) too.

## Threads

libkamak starts no threads of its own, except the worker threads of the
built-in HTTP server, whose number you choose.

- **Server engine.** After `kamak_server_start()`, `kamak_server_dispatch()`
  and the registration, notification and removal functions may be called from
  any number of threads at once. Handlers run on the thread that dispatched
  the message (an HTTP worker, the stdio reader), possibly several at the same
  time, and a deferred call completes on whichever thread calls
  `kamak_call_complete()`. Handlers that share data protect it.
- **Client.** A client, its requests and its transport are used from one
  thread at a time, like a libcurl easy handle; its callbacks run on that
  thread. Different clients are independent.
- **OAuth client.** Not thread-safe; use it from the thread of the
  clients it serves. `kamak_oauth_loopback_cancel()` is the one call meant for
  another thread.
- **Signals.** `kamak_http_server_stop()` is safe in a signal handler.

## Memory

Every allocation goes through an `kamak_allocator`, set in the server, client
and JSON options (NULL is `malloc`). A server's allocator must be
thread-safe. An allocator can count, cap or pool memory, or route it to a
custom heap:

```c
/* Counts the bytes a client uses; a client runs on one thread, so no locking. */
typedef struct counting_heap {
    size_t used;
    size_t peak;
} counting_heap;

/* Each block starts with its size. 16 bytes keep the rest aligned as malloc aligns. */
#define CH_HEADER 16

static void *ch_alloc(void *ctx, size_t size)
{
    counting_heap *h = ctx;
    size_t *p = malloc(CH_HEADER + size);
    if (p == NULL) {
        return NULL;
    }
    *p = size;
    h->used += size;
    h->peak = h->used > h->peak ? h->used : h->peak;
    return (char *)p + CH_HEADER;
}

static void *ch_realloc(void *ctx, void *ptr, size_t old_size, size_t new_size)
{
    counting_heap *h = ctx;
    char *base = (char *)ptr - CH_HEADER;
    size_t *p = realloc(base, CH_HEADER + new_size);
    if (p == NULL) {
        return NULL;
    }
    *p = new_size;
    h->used = h->used - old_size + new_size;
    h->peak = h->used > h->peak ? h->used : h->peak;
    return (char *)p + CH_HEADER;
}

static void ch_free(void *ctx, void *ptr)
{
    counting_heap *h = ctx;
    size_t *p = (void *)((char *)ptr - CH_HEADER);
    h->used -= *p;
    free(p);
}

static kamak_status create_counted_client(counting_heap *heap, kamak_client_transport *tr,
                                        kamak_client **out)
{
    static kamak_allocator alloc; /* must outlive the client */
    alloc.alloc_fn = ch_alloc;
    alloc.realloc_fn = ch_realloc;
    alloc.free_fn = ch_free;
    alloc.ctx = heap;
    kamak_client_options o = KAMAK_CLIENT_OPTIONS_INIT;
    o.allocator = &alloc;
    o.info.name = KAMAK_STR("counted");
    o.info.version = KAMAK_STR("1.0.0");
    return kamak_client_create(&o, tr, out);
}
```

libkamak passes the old size to `realloc_fn`, never calls it with NULL or a new
size of 0, and never calls `free_fn` with NULL, so an allocator need not
track sizes itself (the one above does only to count frees). Memory that
libkamak returns to the application, such as the text of `kamak_json_write()`, is
freed with `kamak_free()` and the same allocator.

`kamak_arena` is a bump allocator for the application's own short-lived data.

## Limits

Everything that comes from a peer is bounded. The defaults suit an
untrusted peer; raise them only for a known one.

| Limit | Where | Default |
|---|---|---|
| Size of one message | `kamak_json_limits.max_input_bytes` (`limits` in the server and client options) | 4 MiB |
| Nesting depth, string length, items per array or object | `kamak_json_limits` | 64, 1 MiB, 100,000 |
| stdio line | `kamak_stdio_options.max_line_bytes`, `kamak_stdio_client_options.max_line_bytes` | 4 MiB |
| HTTP request body, header section | `kamak_http_options.max_body_bytes`, `kamak_http_server_options.max_header_bytes` | 4 MiB, 16 KiB |
| HTTP connections, timeouts | `kamak_http_server_options` | 256 connections, 10 s to receive a request, 60 s idle |
| HTTP client message | `kamak_http_client_options.max_message_bytes` | 16 MiB |
| Sessions | `kamak_http_options.max_sessions`, `session_idle_timeout_ms` | 1024, 30 min |
| Input requests and rounds | `max_input_requests`, `max_input_rounds` (server and client) | 16, 8 |
| Sealed request state | `kamak_server_options.max_state_bytes`, `state_ttl_ms` | 16 KiB, 10 min |
| Tasks | `kamak_task_options.max_tasks`, `max_tasks_per_principal` | 1024, none |

All text is checked to be valid UTF-8 on the way in.

## Scaling out

A server of the 2026-07-28 revision keeps no state between requests, so
any number of instances can serve the same clients behind a load balancer.
Three features need care, each covered where it is described:

- the key ring for sealed request state, which all instances must share
  ([Input requests](input-requests.md#remembering-what-was-done-before));
- subscriptions, whose notifications every instance must send
  ([Subscriptions](subscriptions.md#several-instances));
- tasks, which live on one instance
  ([Tasks](tasks.md#several-instances)).

Sessions of the earlier revisions live on one instance too: route on the
`Mcp-Session-Id` header. See
[Deploying a libkamak HTTP server](../DEPLOYMENT.md#scaling-out).

## Observability

**Logs.** A stdio server writes its logs to standard error; any server can
use the logging library of its choice. libkamak itself logs nothing: it
reports diagnostics through callbacks (`on_warning` of the client, `log` of
the OAuth client) and status codes.

**Traces.** Requests may carry an OpenTelemetry trace context in `_meta`.
A handler continues the caller's trace with it:

```c
static kamak_status traced_tool(kamak_call *call, void *user)
{
    (void)user;
    kamak_trace_context tc;
    if (kamak_call_trace_context(call, &tc)) {
        /* Start a span whose parent is tc.traceparent, with tc.tracestate and tc.baggage,
           using the application's OpenTelemetry SDK. */
        fprintf(stderr, "traceparent %.*s\n", (int)tc.traceparent.len, tc.traceparent.ptr);
    }
    return kamak_call_add_text(call, KAMAK_STR("ok"));
}
```

Invalid values are left out rather than refused, as W3C Trace Context asks.
A client sends a trace context with the `trace` request option (see
[Clients](client.md#trace-context-and-extension-metadata)). libkamak does not
depend on OpenTelemetry.

**Counters.** `kamak_server_subscription_count()`,
`kamak_server_task_count()`, `kamak_http_endpoint_session_count()` and
`kamak_http_endpoint_open_count()` are cheap enough to export as metrics.

## Deprecated protocol features

The 2026-07-28 revision deprecates a few features: logging through the
protocol (`notifications/message`), sampling, roots, Dynamic Client
Registration in OAuth, and the HTTP+SSE transport of 2024-11-05. They keep
working, but new code should not adopt them:

- At compile time, the API for them is marked `KAMAK_DEPRECATED`, and the
  compiler warns where it is used. Define `KAMAK_NO_DEPRECATION_WARNINGS`
  before including libkamak headers to silence that, in code that must keep
  the feature for older peers.
- At run time, the `on_deprecation` hooks of the server, client and OAuth
  client options report the first use of each feature, so an application
  can find out which peers still depend on one:

```c
static void on_deprecation(void *user, kamak_deprecation feature, kamak_str detail)
{
    (void)user;
    fprintf(stderr, "deprecated MCP feature %s: %.*s\n", kamak_deprecation_name(feature),
            (int)detail.len, detail.ptr);
}
```

Each header and the `kamak_deprecation` enum in `kamak/protocol.h` say what to
use instead.

## Versions

- `kamak_version_string()` and `kamak_version_number()` give the version of the
  library at run time; `KAMAK_VERSION_STRING` and its parts in `kamak/config.h`
  the version of the headers.
- libkamak follows Semantic Versioning. Before 1.0 a minor release may change
  the API; from 1.0 only a major release does. See
  [Versioning and compatibility](../VERSIONING.md), which also explains how
  the `struct_size` of option structs keeps programs working across
  releases.
- `kamak_protocol_version_era()` classifies a protocol version, and
  `kamak_client_protocol_version()` and `kamak_call_protocol_version()` tell which
  one a connection or request uses.
