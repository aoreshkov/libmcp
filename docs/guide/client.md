# Clients

A client is one connection to one server. It sends requests through a
transport and matches the answers to them; the application decides when the
client does I/O, by waiting for a request or by polling.

## Creating a client

```c
static void on_warning(void *user, kamak_str message)
{
    (void)user;
    fprintf(stderr, "mcp: %.*s\n", (int)message.len, message.ptr);
}

static kamak_status create_client(kamak_client_transport *tr, kamak_client **out)
{
    kamak_client_options o = KAMAK_CLIENT_OPTIONS_INIT;
    o.info.name = KAMAK_STR("my-host");  /* required: sent as clientInfo */
    o.info.version = KAMAK_STR("3.2.0"); /* required */
    o.request_timeout_ms = 30000;      /* default timeout of every request; 0: none */
    o.on_warning = on_warning;         /* diagnostics, such as a tool left out of a list */
    return kamak_client_create(&o, tr, out);
}
```

The client owns the transport from `kamak_client_create()` on, also when
creation fails, and destroys it in `kamak_client_destroy()`. The transports
are described in [Transports](transports.md); the snippets here work with
any of them.

Callbacks that declare capabilities are options too: `on_elicit` (see
[Input requests](input-requests.md)) and `tasks` (see [Tasks](tasks.md)).

## Requests

Each kind of request has a starter function. It returns at once with an
`kamak_client_request`, which the application owns until it frees it:

| Starter | Method |
|---|---|
| `kamak_client_discover()` | `server/discover` |
| `kamak_client_list_tools()`, `kamak_client_call_tool()` | `tools/list`, `tools/call` |
| `kamak_client_list_resources()`, `kamak_client_list_resource_templates()`, `kamak_client_read_resource()` | `resources/list`, `resources/templates/list`, `resources/read` |
| `kamak_client_list_prompts()`, `kamak_client_get_prompt()` | `prompts/list`, `prompts/get` |
| `kamak_client_complete()` | `completion/complete` |
| `kamak_client_listen()` | `subscriptions/listen` (see [Subscriptions](subscriptions.md)) |
| `kamak_client_request_start()` | any method, with `params` as JSON text |

JSON arguments are passed as text; empty text means none. The engine adds
what the protocol needs (`_meta` with the protocol version, the client's
capabilities and info, a progress token) itself.

The simplest way to get the answer is to wait for it:

```c
static kamak_status call_and_print(kamak_client *c)
{
    kamak_client_request *rq = NULL;
    kamak_status st = kamak_client_call_tool(c, KAMAK_STR("forecast"),
                                         KAMAK_STR("{\"city\":\"Sofia\",\"days\":3}"), NULL, &rq);
    if (st != KAMAK_OK) {
        return st; /* not started: nothing to free */
    }
    st = kamak_client_wait(rq); /* drives the transport until the request is done */
    if (st == KAMAK_OK) {
        const kamak_json *result = kamak_client_request_result(rq); /* valid until the free */
        bool is_error = false;
        if (kamak_json_get_bool(kamak_json_obj_get(result, KAMAK_STR("isError")), &is_error) != KAMAK_OK) {
            is_error = false; /* absent: not an error */
        }
        char *text = NULL;
        size_t len = 0;
        if (kamak_json_write(kamak_json_obj_get(result, KAMAK_STR("content")), NULL, &text, &len) ==
            KAMAK_OK) {
            printf("%s%.*s\n", is_error ? "tool error: " : "", (int)len, text);
            kamak_free(NULL, text);
        }
    } else if (st == KAMAK_ERR_RPC) {
        printf("error %lld\n", (long long)kamak_client_request_error_code(rq));
    }
    kamak_client_request_free(rq);
    return st;
}
```

A tool result with `isError: true` is a successful request: the tool ran and
reports a failure for the model to read.

### When a request fails

`kamak_client_wait()` and `kamak_client_request_status()` report how a request
ended:

| Status | Meaning |
|---|---|
| `KAMAK_OK` | A result: `kamak_client_request_result()`. |
| `KAMAK_ERR_RPC` | The server answered with a JSON-RPC error: `kamak_client_request_error_code()` and `kamak_client_request_error()` (the whole error object, with `message` and `data`). |
| `KAMAK_ERR_TIMEOUT` | No answer in time; the request was cancelled. |
| `KAMAK_ERR_CANCELLED` | Cancelled by the application or the server. |
| `KAMAK_ERR_IO` | The connection broke. `kamak_client_request_http_status()` has the HTTP status, if there was one. |
| `KAMAK_ERR_UNAUTHORIZED` | The server refused, and authorization was not possible (see [Authorization](authorization.md)). |
| `KAMAK_ERR_PROTOCOL` | The server's answer was invalid. |
| `KAMAK_ERR_UNSUPPORTED` | The server asked for input the client cannot give, or the two share no protocol version. |

### Many requests at once

`kamak_client_wait()` waits for one request, but it drives the transport for
all of them, so other requests progress meanwhile. An application with its
own main loop instead starts requests with an `on_done` callback and calls
`kamak_client_poll()`:

```c
static int g_open_requests;
static char g_tools[] = "tools", g_resources[] = "resources", g_prompts[] = "prompts";

static void on_done(kamak_client_request *rq, void *user)
{
    const char *label = user;
    kamak_status st = kamak_client_request_status(rq);
    printf("%s: %s\n", label, kamak_status_str(st));
    kamak_client_request_free(rq); /* allowed here: this is the request's last callback */
    g_open_requests--;
}

static kamak_status list_everything(kamak_client *c)
{
    kamak_client_request_options ro = KAMAK_CLIENT_REQUEST_OPTIONS_INIT;
    ro.on_done = on_done;
    kamak_client_request *rq = NULL;

    ro.user = g_tools;
    kamak_status st = kamak_client_list_tools(c, KAMAK_STR(""), &ro, &rq);
    g_open_requests += st == KAMAK_OK;
    ro.user = g_resources;
    if (st == KAMAK_OK) {
        st = kamak_client_list_resources(c, KAMAK_STR(""), &ro, &rq);
        g_open_requests += st == KAMAK_OK;
    }
    ro.user = g_prompts;
    if (st == KAMAK_OK) {
        st = kamak_client_list_prompts(c, KAMAK_STR(""), &ro, &rq);
        g_open_requests += st == KAMAK_OK;
    }
    while (g_open_requests > 0) {
        kamak_status pst = kamak_client_poll(c, 100); /* wait at most 100 ms for I/O */
        if (pst != KAMAK_OK) {
            return pst; /* the transport failed for good */
        }
        /* ... the rest of the application's loop ... */
    }
    return st;
}
```

A request may already be done when its starter returns, when its result
came from the cache; `on_done` has then already run. To plug the client
into an event loop such as epoll or libuv instead of polling, see
[External event loops](transports.md#external-event-loops).

## Pagination

List results come in pages. A page with a `nextCursor` has a successor,
which is fetched by passing that cursor:

```c
static kamak_status print_all_tools(kamak_client *c)
{
    char cursor[512] = "";
    do {
        kamak_client_request *rq = NULL;
        kamak_status st = kamak_client_list_tools(c, kamak_str_from_cstr(cursor), NULL, &rq);
        if (st == KAMAK_OK) {
            st = kamak_client_wait(rq);
        }
        const kamak_json *result = kamak_client_request_result(rq);
        kamak_json_iter it;
        if (st == KAMAK_OK &&
            kamak_json_arr_iter_init(kamak_json_obj_get(result, KAMAK_STR("tools")), &it)) {
            const kamak_json *tool;
            while ((tool = kamak_json_arr_iter_next(&it)) != NULL) {
                kamak_str name;
                if (kamak_json_get_string(kamak_json_obj_get(tool, KAMAK_STR("name")), &name) == KAMAK_OK) {
                    printf("%.*s\n", (int)name.len, name.ptr);
                }
            }
        }
        kamak_str next;
        cursor[0] = '\0';
        if (st == KAMAK_OK &&
            kamak_json_get_string(kamak_json_obj_get(result, KAMAK_STR("nextCursor")), &next) == KAMAK_OK &&
            next.len < sizeof cursor) {
            memcpy(cursor, next.ptr, next.len); /* copy: the result goes with the request */
            cursor[next.len] = '\0';
        }
        kamak_client_request_free(rq);
        if (st != KAMAK_OK) {
            return st;
        }
    } while (cursor[0] != '\0');
    return KAMAK_OK;
}
```

Over Streamable HTTP, the client checks each tool's `x-mcp-header`
annotations and leaves out tools whose annotations are invalid, reporting
each through `on_warning`.

## Progress, timeouts and cancellation

Per-request options control the rest:

```c
static void on_progress(kamak_client_request *rq, double progress, double total, kamak_str message,
                        void *user)
{
    (void)rq;
    (void)user;
    if (total > 0) {
        printf("%3.0f%% %.*s\n", 100.0 * progress / total, (int)message.len, message.ptr);
    } else {
        printf("%g %.*s\n", progress, (int)message.len, message.ptr);
    }
}

static kamak_status import_with_progress(kamak_client *c, kamak_client_request **out)
{
    kamak_client_request_options ro = KAMAK_CLIENT_REQUEST_OPTIONS_INIT;
    ro.on_progress = on_progress; /* asks the server for progress */
    ro.timeout_ms = 600000;       /* this request may take 10 minutes */
    return kamak_client_call_tool(c, KAMAK_STR("import_all"), KAMAK_STR(""), &ro, out);
}
```

`kamak_client_request_cancel()` cancels a request in flight (over HTTP by
closing its stream, over stdio with `notifications/cancelled`); it then ends
with `KAMAK_ERR_CANCELLED`. `kamak_client_request_free()` cancels too, if
needed, and no callback of the request runs after it.

## Notifications

Notifications that belong to a request (progress, and the messages of a
subscription) go to that request's callbacks. Everything else goes to the
client's `on_notification`:

```c
static void on_notification(kamak_client *c, kamak_client_request *rq, kamak_str method,
                            const kamak_json *params, void *user)
{
    (void)c;
    (void)rq;
    (void)params;
    (void)user;
    printf("notification: %.*s\n", (int)method.len, method.ptr);
}
```

Set it as `kamak_client_options.on_notification`.

## The result cache

Servers mark list results and resource reads with a freshness (`ttlMs`) and a
scope (`cacheScope`). The client keeps such results (64 by default,
`cache_entries`) and answers a repeated request from the cache while it is
fresh, without asking the server; `kamak_client_request_cached()` tells when
that happened. A list-changed or resource-updated notification drops the
entries it concerns.

- Results the server marks `private` are kept per authorization context.
  Set `kamak_client_options.auth_context` (for example a hash of the access
  token), and change it with `kamak_client_set_auth_context()` when the user
  changes, so that one user never sees another's cached results.
- `bypass_cache` in the request options skips the cache for one request;
  `kamak_client_cache_clear()` empties it; `cache_disabled` turns it off.

## The server, and protocol versions

The client finds out which protocol revision the server speaks before its
first request. By default it supports 2026-07-28 and the session-based
revisions back to 2024-11-05: it first sends `server/discover`, and if the
server does not understand it, falls back to the `initialize` handshake of
the earlier revisions. The outcome is kept for the client's lifetime.
Requests look the same to the application either way.

```c
static void print_server(kamak_client *c)
{
    kamak_client_request *rq = NULL;
    if (kamak_client_discover(c, NULL, &rq) == KAMAK_OK) {
        (void)kamak_client_wait(rq); /* an older server answers -32601: that is fine too */
    }
    kamak_client_request_free(rq);
    kamak_str version = kamak_client_protocol_version(c);
    printf("protocol %.*s (%s)\n", (int)version.len, version.ptr,
           kamak_protocol_version_era(version) == 1 ? "stateless" : "session");
    char *info = NULL;
    size_t len = 0;
    if (kamak_json_write(kamak_client_server_info(c), NULL, &info, &len) == KAMAK_OK) {
        printf("server: %.*s\n", (int)len, info);
        kamak_free(NULL, info);
    }
    kamak_str instructions = kamak_client_server_instructions(c);
    printf("instructions: %.*s\n", (int)instructions.len, instructions.ptr);
}
```

`kamak_client_server_capabilities()` returns what the server declared, to
check before using a feature. Set `versions` in the options to support fewer
revisions; a client with only session-based versions skips the probe and
starts with `initialize`.

With a server of an earlier revision, a few requests exist only there:
`kamak_client_ping()`, `kamak_client_subscribe_resource()` and
`kamak_client_unsubscribe_resource()` (and the deprecated
`kamak_client_set_log_level()`).

## Trace context and extension metadata

Two request options add to the request's `_meta`:

- `trace` propagates an OpenTelemetry trace context (`traceparent`,
  `tracestate`, `baggage`), so that the server's spans join the client's
  trace.
- `meta` adds members for an extension, as JSON object text.

```c
static kamak_status traced_call(kamak_client *c, kamak_str traceparent, kamak_client_request **out)
{
    kamak_client_request_options ro = KAMAK_CLIENT_REQUEST_OPTIONS_INIT;
    ro.trace.traceparent = traceparent; /* "00-<32 hex>-<16 hex>-01", from the caller's span */
    ro.meta = KAMAK_STR("{\"com.example/tenant\":\"acme\"}");
    return kamak_client_call_tool(c, KAMAK_STR("forecast"), KAMAK_STR("{\"city\":\"Oslo\"}"), &ro, out);
}
```

An invalid trace context, or a `meta` member that the engine owns, makes the
starter fail with `KAMAK_ERR_INVALID_ARGUMENT`.

## Threads and destruction

A client is not synchronized: use it, its requests and its transport from one
thread at a time. Its callbacks run on that thread, inside
`kamak_client_poll()` or `kamak_client_wait()`, or inside a starter when the
result comes from the cache. Run several clients on several threads if
needed.

`kamak_client_destroy()` cancels what is in flight, frees every request not
freed yet, and destroys the transport (a stdio server is asked to exit; an
HTTP session is ended). A callback may destroy the client; nothing of it may
be used afterwards.
