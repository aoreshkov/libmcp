# Deploying a libkamak HTTP server

libkamak's built-in HTTP/1.1 server (`kamak_http_serve()`, `include/kamak/http.h`) is
meant to run **behind a reverse proxy**. The proxy terminates TLS, speaks HTTP/2
or HTTP/3 to clients, and enforces connection limits. libkamak handles the MCP
transport rules and holds its HTTP parser to a strict standard (see
[Security properties](#security-properties)).

```text
client ──TLS, h2──▶ proxy ──HTTP/1.1, loopback──▶ libkamak (127.0.0.1:3001/mcp)
```

## Server settings

```c
kamak_http_server_options o = KAMAK_HTTP_SERVER_OPTIONS_INIT;
o.host = "127.0.0.1";            /* default; never expose the built-in server directly */
o.port = 3001;
o.path = "/mcp";                 /* default */
o.healthz = true;                /* GET /healthz → 200, for the proxy's health checks */

/* The public names clients use, for DNS-rebinding protection (Host) and
   browser access (Origin). Without these, only loopback names are accepted. */
static const kamak_str hosts[]   = {KAMAK_STR_INIT("mcp.example.com")};
static const kamak_str origins[] = {KAMAK_STR_INIT("https://app.example.com")};
kamak_http_options http = KAMAK_HTTP_OPTIONS_INIT;  /* copied by kamak_http_server_create */
http.allowed_hosts = hosts;
http.allowed_host_count = 1;
http.allowed_origins = origins;
http.allowed_origin_count = 1;
o.http = &http;

kamak_http_server *hs;
if (kamak_http_server_create(srv, &o, &hs) == KAMAK_OK) {
    /* kamak_http_server_stop(hs) from a SIGTERM handler drains gracefully. */
    (void)kamak_http_server_run(hs);
    kamak_http_server_destroy(hs);
}
```

| Option | Default | Notes |
|---|---|---|
| `workers` | 4 | Threads that run handlers. A blocking tool holds one thread; defer slow work (`KAMAK_PENDING`) instead. Streams and subscriptions hold no thread. |
| `max_connections` | 256 | Further connections wait in the kernel backlog. Each open SSE stream holds one connection. |
| `max_header_bytes` | 16 KiB | Request line and header fields. Beyond this: `431` (or `414` for the line). |
| `http.max_body_bytes` | 4 MiB | Larger bodies get `413` before they are read. |
| `header_timeout_ms` | 10 s | Time allowed to receive a complete request (head and body). On expiry: `408`. |
| `idle_timeout_ms` | 60 s | Keep-alive idle time between requests. |
| `sse_keepalive_ms` | 15 s | Interval of SSE comment lines on open streams. Keep it below the proxy's read timeout. |
| `drain_timeout_ms` | 10 s | On stop, open subscriptions end with their final response and in-flight requests get this long to finish. After that they are cancelled. |
| `http.sse_replay_bytes` | 0 (off) | Sessions (2025-03-26 to 2025-11-25) only: SSE events carry ids, and each response stream and each session's GET stream keeps its latest events up to this many bytes. A client that loses the connection resumes the stream with `Last-Event-ID` instead of losing the request or the notifications sent meanwhile. Budget memory for up to `max_sessions` GET streams plus the open response streams. |
| `http.sse_replay_timeout_ms` | 60 s | How long a disconnected stream waits to be resumed before its request is cancelled (a GET stream just ends). |

Set `allowed_hosts` to `"*"` only if the proxy validates `Host` itself.

## What the proxy must do

1. **Stop buffering responses.** MCP answers a request either with
   `application/json` or with a `text/event-stream` stream that carries
   progress, log messages and, for `subscriptions/listen`, notifications for as
   long as the client listens. libkamak sends `X-Accel-Buffering: no` and
   `Cache-Control: no-cache` on streams, but turn buffering off explicitly as
   well.
2. **Keep long reads open.** A `subscriptions/listen` stream stays idle between
   notifications; libkamak writes a comment line every `sse_keepalive_ms`. Set
   the proxy's read timeout to well above that interval.
3. **Pass client disconnects through.** On Streamable HTTP, closing the
   response stream *is* the cancellation of the request (there is no
   `notifications/cancelled`). The proxy must close its upstream connection
   when the client goes away. All three proxies below do this by default.
   With `http.sse_replay_bytes` set, a session's request survives the
   disconnect for `http.sse_replay_timeout_ms`, so that the client can resume
   its stream.
4. **Forward `Host` and `Origin` unchanged**, or set `allowed_hosts` to the
   names the proxy sends.
5. **Not rewrite the MCP request headers** (`MCP-Protocol-Version`,
   `Mcp-Method`, `Mcp-Name`, `Mcp-Param-*`). The server rejects requests whose
   headers disagree with the body.
6. **Send request bodies with `Content-Length`.** The built-in server refuses
   `Transfer-Encoding` on requests (`411` for chunked); nginx, Caddy and Envoy
   buffer small request bodies and send a length.

Only `POST` is used on the MCP endpoint. Other methods get `405`.

### nginx

```nginx
upstream mcp {
    server 127.0.0.1:3001;
    keepalive 32;
}

server {
    listen 443 ssl;
    http2 on;
    server_name mcp.example.com;
    # ssl_certificate ...;

    location = /mcp {
        proxy_pass http://mcp;
        proxy_http_version 1.1;
        proxy_set_header Connection "";     # reuse upstream connections
        proxy_set_header Host $host;

        proxy_buffering off;                # stream SSE as it is written
        proxy_cache off;
        proxy_request_buffering on;         # upstream gets Content-Length
        proxy_read_timeout 1h;              # long-lived subscription streams
        proxy_send_timeout 1h;
        client_max_body_size 4m;            # match http.max_body_bytes
    }

    location = /healthz {
        proxy_pass http://mcp;
        access_log off;
    }
}
```

### Caddy

```caddyfile
mcp.example.com {
    reverse_proxy /mcp 127.0.0.1:3001 {
        flush_interval -1          # flush every write (SSE)
        request_buffers 4MB        # upstream gets Content-Length
        transport http {
            read_timeout 1h
        }
        health_uri /healthz
    }
    request_body {
        max_size 4MB
    }
}
```

Caddy already streams `text/event-stream` responses without buffering;
`flush_interval -1` also covers JSON responses.

### Envoy

```yaml
static_resources:
  listeners:
    - name: mcp
      address: { socket_address: { address: 0.0.0.0, port_value: 443 } }
      filter_chains:
        - filters:
            - name: envoy.filters.network.http_connection_manager
              typed_config:
                "@type": type.googleapis.com/envoy.extensions.filters.network.http_connection_manager.v3.HttpConnectionManager
                stat_prefix: mcp
                stream_idle_timeout: 3600s      # long-lived SSE streams
                request_timeout: 0s
                route_config:
                  virtual_hosts:
                    - name: mcp
                      domains: ["mcp.example.com"]
                      routes:
                        - match: { path: "/mcp" }
                          route: { cluster: mcp, timeout: 0s, idle_timeout: 3600s }
                http_filters:
                  - name: envoy.filters.http.buffer   # gives the upstream a Content-Length
                    typed_config:
                      "@type": type.googleapis.com/envoy.extensions.filters.http.buffer.v3.Buffer
                      max_request_bytes: 4194304
                  - name: envoy.filters.http.router
                    typed_config:
                      "@type": type.googleapis.com/envoy.extensions.filters.http.router.v3.Router
          # transport_socket: TLS ...
  clusters:
    - name: mcp
      type: STATIC
      connect_timeout: 1s
      typed_extension_protocol_options:
        envoy.extensions.upstreams.http.v3.HttpProtocolOptions:
          "@type": type.googleapis.com/envoy.extensions.upstreams.http.v3.HttpProtocolOptions
          explicit_http_config: { http_protocol_options: {} }   # HTTP/1.1 upstream
      load_assignment:
        cluster_name: mcp
        endpoints:
          - lb_endpoints:
              - endpoint: { address: { socket_address: { address: 127.0.0.1, port_value: 3001 } } }
      health_checks:
        - timeout: 1s
          interval: 10s
          unhealthy_threshold: 3
          healthy_threshold: 1
          http_health_check: { path: /healthz }
```

Envoy streams responses as they arrive; `timeout: 0s` disables the route's
total-response timeout, which would otherwise cut subscription streams.

## Scaling out

Protocol revision 2026-07-28 is stateless: every request carries its own
protocol version and client capabilities, and there are no sessions. Any
instance can serve any request, so round-robin load balancing works without
sticky sessions. Three things need care:

- **Multi round-trip state.** `requestState` is sealed with the server's key.
  Give every instance the same key ring (`kamak_server_options.state_keys`),
  otherwise a retry that reaches another instance fails with `-32602`. Rotate
  keys by prepending a new key and keeping the old one until
  `state_ttl_ms` has passed.
- **Subscriptions.** A `subscriptions/listen` stream lives on one instance.
  Call `kamak_server_notify_list_changed()` and
  `kamak_server_notify_resource_updated()` on every instance (for example from a
  shared message bus) so that every subscriber is notified.
- **Tasks.** The Tasks extension keeps its tasks in the memory of the instance
  that created them, and `tasks/get`, `tasks/update` and `tasks/cancel` for a
  task must reach that instance; elsewhere the task is unknown (`-32602`).
  Over HTTP these requests carry the task id in the `Mcp-Name` header (and
  the method in `Mcp-Method`), so a balancer that records which instance
  answered a `tools/call` with a task can route on it. Without such routing,
  serve task-capable tools from a single instance. On a server with more than
  one user, set `kamak_task_options.max_tasks_per_principal`: `max_tasks` (1024)
  is shared by all callers, and a finished task counts until its TTL passes.

## Embedding the adapter instead

If the application already has an HTTP server or event loop, use the adapter
(`kamak_http_endpoint_create()`, `kamak_http_handle()`) instead of the built-in
server. Pass each request on the MCP path with its method, headers and complete
body. Answer through an `kamak_http_responder` that flushes writes for streamed
responses. Call `kamak_http_exchange_close()` when the client disconnects. Every
transport rule above (status codes, `202` for notifications, JSON or SSE,
`Host`/`Origin` checks) is applied by the adapter.

## Security properties

The built-in server's request parser (`src/transport/http_parser.c`) is strict
to defeat request smuggling and desynchronisation behind proxies:

- It accepts CRLF line endings only. A bare CR or LF gets `400`.
- It refuses obsolete line folding, whitespace before the colon, non-token
  methods and field names, and control characters in field values.
- It accepts origin-form request targets only, with no fragment.
- A request must carry exactly one non-empty `Host` (HTTP/1.1).
- `Content-Length` must appear at most once and contain only digits.
  `Transfer-Encoding` is refused (`400` together with `Content-Length`,
  otherwise `411` or `501`).
- Header section, header count, target and body sizes are bounded, and
  requests are subject to timeouts.
- A malformed request is answered once with `Connection: close`, and the
  connection is closed.

The parser and the adapter are fuzzed (`fuzz/fuzz_http.c`) together with the
engine's header validation and the requests of a session (`Mcp-Session-Id`).
