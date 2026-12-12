/* SPDX-License-Identifier: Apache-2.0 */
/**
 * @file client.h
 * @brief MCP client engine (protocol revisions 2026-07-28 and 2025-11-25).
 *
 * The engine is sans-I/O: it builds outbound messages and hands them to an
 * ::kamak_client_transport, and the transport hands every inbound message back
 * with kamak_client_deliver(). Built-in transports: stdio (process spawn,
 * kamak/stdio.h), Streamable HTTP over libcurl (kamak/http_client.h) and an
 * in-memory transport wired to an ::kamak_server (below), for tests.
 *
 * Eras: a client configured with both stateless ("modern", 2026-07-28) and
 * session-based ("legacy", 2025-11-25 and earlier) versions, as by default,
 * probes the server before its first request: it sends `server/discover`
 * (or uses the application's own first `server/discover` as the probe). A
 * `DiscoverResult` or an UnsupportedProtocolVersion error with a mutually
 * supported version means a modern server; any other answer (another
 * JSON-RPC error, an HTTP 4xx, a malformed result, no answer within the
 * timeout) means a legacy one, and the engine falls back to the `initialize`
 * handshake. The outcome is kept for the client's lifetime. Requests started
 * meanwhile wait for it. A client with legacy versions only skips the probe.
 * If the server answers `initialize` with a version the client does not
 * support, the waiting requests and all later ones fail with
 * #KAMAK_ERR_UNSUPPORTED and are not sent: destroy the client to disconnect.
 *
 * For every request in the modern era the engine
 *  - adds the per-request `_meta` (protocol version, client capabilities,
 *    client info, optional log level and progress token);
 *  - on `-32022` (UnsupportedProtocolVersion) switches to a mutually
 *    supported version and retries once;
 *  - drives multi round-trip requests: for an `input_required` result it
 *    calls the application's elicitation, sampling or roots callback for each
 *    input request, then retries with a new id, the `inputResponses` and the
 *    exact `requestState`;
 *  - over Streamable HTTP, sends `MCP-Protocol-Version`, `Mcp-Method`,
 *    `Mcp-Name` and the `Mcp-Param-*` headers of the tool's `x-mcp-header`
 *    parameters, and excludes tools with invalid annotations from
 *    `tools/list` results;
 *  - over Streamable HTTP, on `-32020` (HeaderMismatch) for `tools/call`
 *    fetches `tools/list` again (following `nextCursor` until the tool is
 *    found), then retries the call once with the headers of the refreshed
 *    schema. If the refresh fails, the call fails with the original error.
 *    Cancelling, freeing or timing out the call stops the refresh;
 *  - serves cacheable results (`ttlMs`, `cacheScope`) from a small cache
 *    while they are fresh;
 *  - with kamak_client_options.tasks, follows a `tools/call` that the server
 *    answers with a task (Tasks extension) to its end: it polls `tasks/get`,
 *    answers the task's input requests through the same callbacks and
 *    `tasks/update`, and completes the request with the task's result or
 *    error. Cancelling, freeing or timing out the request, or a failing
 *    input callback, sends `tasks/cancel`.
 *
 * In the legacy era requests carry no client `_meta` (only a progress
 * token) and, over HTTP, only the `MCP-Protocol-Version` header; the
 * transport adds `Mcp-Session-Id`. The server's own requests
 * (`elicitation/create`, `sampling/createMessage`, `roots/list`) go to the
 * same input callbacks as multi round-trip input requests, and `ping` is
 * answered by the engine. A cancelled request sends `notifications/cancelled`
 * on every transport. The per-request log level is not sent: use
 * kamak_client_set_log_level().
 *
 * Threads: a client is not synchronised. Use it, its requests and its
 * transport from one thread at a time, like a libcurl easy handle.
 * Callbacks run on the thread that drives the client (kamak_client_poll(),
 * kamak_client_wait()), or inside the call that started a request when the
 * result comes from the cache.
 */
#ifndef KAMAK_CLIENT_H
#define KAMAK_CLIENT_H

#include "kamak/core.h"
#include "kamak/json.h"
#include "kamak/protocol.h"

KAMAK_BEGIN_DECLS

/** An MCP client: one connection to a server through a transport. */
typedef struct kamak_client kamak_client;
/** A request in flight, from its start function until kamak_client_request_free(). */
typedef struct kamak_client_request kamak_client_request;
/** An input request from the server (elicitation, sampling, roots) awaiting an answer. */
typedef struct kamak_client_input kamak_client_input;

/* ------------------------------------------------------------------------- */
/* Transport interface                                                       */
/* ------------------------------------------------------------------------- */

/** One outbound message. Everything it points to is borrowed for the call. */
typedef struct kamak_client_message {
    /**
     * Nonzero for a request: names the exchange. Pass it back with every
     * message that answers or relates to the request. 0 for notifications.
     */
    uint64_t exchange;
    kamak_str method; /**< The JSON-RPC method; empty for a response. */
    kamak_str body;   /**< One serialized JSON-RPC message, without a trailing newline. */
    /**
     * Streamable HTTP request metadata headers (`MCP-Protocol-Version`,
     * `Mcp-Method`, `Mcp-Name`, `Mcp-Param-*`). Empty unless the transport
     * declares #KAMAK_CLIENT_TRANSPORT_HTTP.
     */
    const kamak_header *headers;
    size_t header_count; /**< Number of entries in `headers`. */
} kamak_client_message;

/**
 * The transport speaks Streamable HTTP: the engine adds the request metadata
 * headers, validates `x-mcp-header` annotations, and cancels a request by
 * closing its exchange instead of sending `notifications/cancelled`.
 */
#define KAMAK_CLIENT_TRANSPORT_HTTP 1u

/** ::kamak_poll_fd events: wait until the descriptor is readable. */
#define KAMAK_POLL_IN 0x1u
/** ::kamak_poll_fd events: wait until the descriptor is writable. */
#define KAMAK_POLL_OUT 0x2u
/**
 * ::kamak_poll_fd events (Windows only): `fd` is a waitable `HANDLE` (an event
 * object), not a socket. Wait for it to be signalled, for example with
 * `WaitForMultipleObjects()`. Never combined with the other two.
 */
#define KAMAK_POLL_HANDLE 0x4u

/** A descriptor for an external event loop to watch (see kamak_client_poll_fds()). */
typedef struct kamak_poll_fd {
    /** POSIX: a file descriptor. Windows: a `SOCKET`, or a `HANDLE` with #KAMAK_POLL_HANDLE. */
    intptr_t fd;
    unsigned events; /**< #KAMAK_POLL_IN and/or #KAMAK_POLL_OUT, or #KAMAK_POLL_HANDLE. */
} kamak_poll_fd;

/** A client transport: how the engine sends messages and receives the answers. */
typedef struct kamak_client_transport {
    uint32_t struct_size; /**< sizeof(kamak_client_transport); set by the INIT macro. */
    /** Called once by kamak_client_create(), before any other call. Optional. */
    void (*attach)(void *ctx, kamak_client *client);
    /**
     * Starts sending one message. Must not call back into the client: queue
     * what arrives and deliver it from @ref poll.
     */
    kamak_status (*send)(void *ctx, const kamak_client_message *msg);
    /**
     * Abandons an exchange (HTTP: closes the response stream, which cancels
     * the request). The transport then makes no further calls for it.
     * Optional.
     */
    void (*cancel)(void *ctx, uint64_t exchange);
    /**
     * Waits up to @p timeout_ms (-1: no limit) for I/O and delivers what
     * arrived with kamak_client_deliver() and kamak_client_exchange_end().
     * Returns #KAMAK_OK, also when nothing arrived, or an error if the
     * transport failed for good.
     */
    kamak_status (*poll)(void *ctx, int timeout_ms);
    /** Frees the transport. Called once, by kamak_client_destroy(). */
    void (*destroy)(void *ctx);
    void *ctx;      /**< Passed to every callback. */
    unsigned flags; /**< #KAMAK_CLIENT_TRANSPORT_HTTP or 0. */
    /**
     * A legacy-era session was established with @p protocol_version (the
     * `initialize` handshake completed), or ended (empty). Streamable HTTP
     * uses it to open the GET stream for server messages, resume broken
     * response streams and end the session on destroy. Optional.
     */
    void (*session)(void *ctx, kamak_str protocol_version);
    /**
     * For kamak_client_poll_fds(): the descriptors @ref poll would wait on, and
     * the longest wait before @ref poll must run even if none is ready
     * (-1: no limit; 0 when it has work to do at once). Writes at most @p cap
     * entries to @p fds and sets @p count to the number it has, which may be
     * larger. Must not call back into the client. Optional: without it,
     * kamak_client_poll_fds() fails with #KAMAK_ERR_UNSUPPORTED.
     */
    kamak_status (*fds)(void *ctx, kamak_poll_fd *fds, size_t cap, size_t *count, int *timeout_ms);
} kamak_client_transport;

/**
 * Initializes a transport, either one the application fills in or the @p out
 * of a transport constructor (kamak_memory_transport_create(),
 * kamak_stdio_client_transport_create(), kamak_http_client_transport_create()).
 * A constructor writes only the struct_size bytes the caller set and refuses
 * a struct_size of 0 with #KAMAK_ERR_INVALID_ARGUMENT.
 */
#define KAMAK_CLIENT_TRANSPORT_INIT KAMAK_STRUCT_INIT(kamak_client_transport)

/**
 * Hands one inbound JSON-RPC message to the engine. @p exchange is the
 * exchange it arrived on, or 0 when the transport cannot tell (stdio): the
 * engine then correlates by JSON-RPC id, progress token and subscription id.
 * In a session of 2025-03-26, @p message may be a batch (an array of messages).
 * Malformed or unexpected messages are dropped (and reported through
 * `on_warning`); the return value only reports #KAMAK_ERR_NO_MEMORY or
 * #KAMAK_ERR_INVALID_ARGUMENT.
 */
KAMAK_NODISCARD KAMAK_API kamak_status kamak_client_deliver(kamak_client *client, uint64_t exchange,
                                                            kamak_str message);

/**
 * The exchange is over. If its request has had no response, it fails with
 * @p status (#KAMAK_ERR_IO if @p status is #KAMAK_OK). @p http_status: the HTTP
 * status of the response, or 0.
 */
KAMAK_API void kamak_client_exchange_end(kamak_client *client, uint64_t exchange,
                                         kamak_status status, int http_status);

/**
 * True while the exchange's request still waits for its response. A
 * transport that can resume a broken response stream (legacy Streamable
 * HTTP, `Last-Event-ID`) asks before giving up on an exchange.
 */
KAMAK_API bool kamak_client_exchange_pending(const kamak_client *client, uint64_t exchange);

/** The connection is gone (stdio: the server exited). Fails every request in flight. */
KAMAK_API void kamak_client_transport_closed(kamak_client *client, kamak_status status);

/* ------------------------------------------------------------------------- */
/* Client                                                                    */
/* ------------------------------------------------------------------------- */

/**
 * Answers one input request: of a multi round-trip request (modern era), or
 * a request from the server (legacy era). Respond with
 * kamak_client_input_respond(), now or later from the thread that drives the
 * client (then return #KAMAK_PENDING). Any other error fails the request
 * (legacy era: the server gets a JSON-RPC error).
 *
 * After returning #KAMAK_PENDING the application holds the handle: it stays
 * valid until kamak_client_input_respond() or kamak_client_input_fail() consumes
 * it, even if the request ends first (timeout, cancellation, a closed
 * transport, or kamak_client_request_free()), and at most until
 * kamak_client_destroy(). Otherwise the handle is valid only during the call.
 */
typedef kamak_status (*kamak_client_input_fn)(kamak_client_input *input, void *user);

/**
 * A notification from the server. @p request is the request it relates to,
 * or NULL. @p params may be NULL.
 */
typedef void (*kamak_client_notification_fn)(kamak_client *client, kamak_client_request *request,
                                             kamak_str method, const kamak_json *params,
                                             void *user);

/** A diagnostic for the application's log, such as an excluded tool. */
typedef void (*kamak_client_warning_fn)(void *user, kamak_str message);

/** Options for kamak_client_create(). */
typedef struct kamak_client_options {
    uint32_t struct_size;             /**< sizeof(kamak_client_options); set by the INIT macro. */
    const kamak_allocator *allocator; /**< NULL: the C library. */
    kamak_implementation info;        /**< Required: `clientInfo` name and version. */
    bool omit_client_info;            /**< Do not send `clientInfo` (it SHOULD be sent). */
    /**
     * Supported protocol versions, preferred first within each era. With
     * versions of both eras the client probes the server (see above).
     */
    const kamak_str *versions;
    /** 0: #KAMAK_PROTOCOL_LATEST, then 2025-11-25, 2025-06-18, 2025-03-26 and 2024-11-05. */
    size_t version_count;
    /** Limits applied to every inbound message, copied by create. NULL: #KAMAK_JSON_LIMITS_INIT. */
    const kamak_json_limits *limits;
    /** Answers `elicitation/create`; declares the `elicitation` (form) capability. */
    kamak_client_input_fn on_elicit;
    bool elicit_url; /**< Also declare URL-mode elicitation. Requires @ref on_elicit. */
    /** Answers `sampling/createMessage`; declares `sampling`. Deprecated feature. */
    KAMAK_DEPRECATED_MEMBER(KAMAK__MSG_SAMPLING)
    kamak_client_input_fn on_sample;
    /** Answers `roots/list`; declares `roots`. Deprecated feature. */
    KAMAK_DEPRECATED_MEMBER(KAMAK__MSG_ROOTS)
    kamak_client_input_fn on_roots;
    /** JSON object merged into `clientCapabilities` (e.g. `extensions`). Empty: none. */
    kamak_str extra_capabilities;
    /** Notifications not handled by a request's own callback. Optional. */
    kamak_client_notification_fn on_notification;
    kamak_client_warning_fn on_warning; /**< Optional. */
    void *user;                         /**< Passed to the callbacks above. */
    uint32_t max_input_rounds;          /**< Multi round-trip retries per request. Default 8. */
    uint32_t request_timeout_ms;        /**< Default timeout of a request. 0: none. */
    size_t cache_entries;               /**< Cached results kept. Default 64. */
    bool cache_disabled;                /**< Never cache results. */
    /**
     * Declares the Tasks extension (`io.modelcontextprotocol/tasks`) and
     * follows tasks to their end (see above). The polls are timed by
     * kamak_client_poll() and kamak_client_wait(), at the interval the server
     * suggests. The client also subscribes to the task's
     * `notifications/tasks` (`subscriptions/listen`). While the server
     * agrees, a notification fetches the task at once, and the regular
     * polls slow down to one every 30 seconds as a fallback. A request's
     * timeout covers the whole task. Requests in flight when the client is
     * destroyed leave their tasks to expire on the server: cancel them
     * first. A client that declares the extension
     * through @ref extra_capabilities instead gets the `CreateTaskResult`
     * as the request's result, and drives the task itself (see
     * kamak_client_get_task()).
     */
    bool tasks;
    /**
     * Identifies the authorization context (for example a hash of the access
     * token): `private` cache entries are only served to the same context.
     */
    kamak_str auth_context;
    /** Monotonic milliseconds. NULL: the OS clock. */
    uint64_t (*now_ms_fn)(void *user);
    void *platform_user; /**< Passed to @ref now_ms_fn. */
    /**
     * Reports the first use of each deprecated protocol feature: @ref
     * on_sample and @ref on_roots (at create), and logging requested with
     * kamak_client_set_log_level() or a request's `log` option. NULL: not
     * reported.
     */
    kamak_deprecation_fn on_deprecation;
    void *deprecation_user; /**< Passed to @ref on_deprecation. */
    /**
     * Input requests answered in one round of a request; a round with more
     * fails the request with #KAMAK_ERR_LIMIT_EXCEEDED, before any callback.
     * Default 16, as on the server.
     */
    uint32_t max_input_requests;
} kamak_client_options;

/** Initializes an ::kamak_client_options with its defaults. */
#define KAMAK_CLIENT_OPTIONS_INIT KAMAK_STRUCT_INIT(kamak_client_options)

/**
 * Creates a client that owns @p transport (copied). The transport is
 * destroyed with the client, and also here if creation fails.
 */
KAMAK_NODISCARD KAMAK_API kamak_status kamak_client_create(const kamak_client_options *options,
                                                           const kamak_client_transport *transport,
                                                           kamak_client **out);

/**
 * Destroys the client and its transport. Requests still in flight are
 * cancelled; every request not yet freed is freed.
 *
 * A callback of the client or of its requests may call this too. No callback
 * runs after that, and the client, its requests and its input handles must
 * not be used again. The transport is destroyed when the outermost call into
 * the client returns: kamak_client_wait() then returns the request's status,
 * and a call that starts a request #KAMAK_ERR_CANCELLED.
 */
KAMAK_API void kamak_client_destroy(kamak_client *client);

/**
 * Drives the transport once: waits up to @p timeout_ms (-1: no limit) for
 * I/O, delivers it, and expires timed-out requests.
 */
KAMAK_NODISCARD KAMAK_API kamak_status kamak_client_poll(kamak_client *client, int timeout_ms);

/**
 * Drives the client from an external event loop (epoll, kqueue, libuv,
 * `WSAPoll()`, ...) instead of a blocking kamak_client_poll() or
 * kamak_client_wait(). Reports the descriptors the transport waits on and the
 * longest wait before the client must be driven again: request timeouts and
 * task polls count too.
 *
 * Wait until one of @p fds is ready for one of its events (an error or a
 * hang-up counts as ready), or until @p timeout_ms has passed (-1: no limit),
 * then call `kamak_client_poll(client, 0)`. Ask again after every call into the
 * client: the set changes as requests and streams start and end. The
 * descriptors belong to the transport: watch them, never read, write or close
 * them. Callbacks run inside kamak_client_poll() as usual, and an OAuth
 * authorization (kamak/oauth.h) still blocks it while it runs.
 *
 * Writes at most @p cap entries to @p fds (which may be NULL when @p cap is 0)
 * and sets @p count to the number the client has. If that is more than @p cap,
 * returns #KAMAK_ERR_BUFFER_TOO_SMALL: ask again with room for @p count.
 * The stdio transport reports one or two descriptors (on Windows, event
 * handles with #KAMAK_POLL_HANDLE); the HTTP transport one socket per open
 * connection. The in-memory transport has none and returns
 * #KAMAK_ERR_UNSUPPORTED, as does a custom transport without
 * kamak_client_transport.fds.
 */
KAMAK_NODISCARD KAMAK_API kamak_status kamak_client_poll_fds(kamak_client *client,
                                                             kamak_poll_fd *fds, size_t cap,
                                                             size_t *count, int *timeout_ms);

/**
 * The protocol version the client currently sends. Before the era probe
 * completes, the preferred modern version. kamak_protocol_version_era() tells
 * the era.
 */
KAMAK_API kamak_str kamak_client_protocol_version(const kamak_client *client);

/**
 * The server's capabilities object, from the `initialize` result (legacy) or
 * the last `server/discover` result (modern), or NULL before either. Valid
 * until the next of those or kamak_client_destroy().
 */
KAMAK_API const kamak_json *kamak_client_server_capabilities(const kamak_client *client);

/** The server's `serverInfo` (Implementation) from the same source, or NULL. */
KAMAK_API const kamak_json *kamak_client_server_info(const kamak_client *client);

/** The server's `instructions` from the same source, or empty. */
KAMAK_API kamak_str kamak_client_server_instructions(const kamak_client *client);

/** Drops every cached result. */
KAMAK_API void kamak_client_cache_clear(kamak_client *client);

/** Switches the authorization context of `private` cache entries. */
KAMAK_NODISCARD KAMAK_API kamak_status kamak_client_set_auth_context(kamak_client *client,
                                                                     kamak_str context);

/* ------------------------------------------------------------------------- */
/* Requests                                                                  */
/* ------------------------------------------------------------------------- */

/**
 * The request completed, failed or was cancelled. Last call for the request;
 * it may be freed here.
 */
typedef void (*kamak_client_done_fn)(kamak_client_request *request, void *user);

/** Progress of a request. @p total is negative when unknown. */
typedef void (*kamak_client_progress_fn)(kamak_client_request *request, double progress,
                                         double total, kamak_str message, void *user);

/**
 * A task's status: called when the server turns the request into a task
 * and whenever a poll shows another status or status message. @p message
 * is the task's `statusMessage`, or empty. The request's own outcome follows
 * through `on_done` as usual.
 */
typedef void (*kamak_client_task_fn)(kamak_client_request *request, kamak_str task_id,
                                     kamak_task_status status, kamak_str message, void *user);

/** Options for one request. Initialize with #KAMAK_CLIENT_REQUEST_OPTIONS_INIT. */
typedef struct kamak_client_request_options {
    uint32_t struct_size; /**< sizeof(kamak_client_request_options); set by the INIT macro. */
    kamak_client_done_fn on_done;         /**< Optional. */
    kamak_client_progress_fn on_progress; /**< Set: ask for progress (adds a progress token). */
    /**
     * Notifications about this request: log messages, and for
     * `subscriptions/listen` the acknowledgement and every notification.
     * NULL: the client's `on_notification`.
     */
    kamak_client_notification_fn on_notification;
    void *user;          /**< Passed to the callbacks above. */
    uint32_t timeout_ms; /**< 0: the client's default. */
    /** Send @ref log_level as `_meta` logLevel. Deprecated feature. */
    KAMAK_DEPRECATED_MEMBER(KAMAK__MSG_LOGGING)
    bool log;
    KAMAK_DEPRECATED_MEMBER(KAMAK__MSG_LOGGING)
    kamak_log_level log_level; /**< Lowest level of log messages wanted. Deprecated feature. */
    bool bypass_cache;         /**< Ignore cached results (the response may still be cached). */
    /**
     * Extra members of the request's `_meta`, as JSON object text, for
     * extensions: sent in both eras and on every round of the request.
     * Members the engine sets (the `io.modelcontextprotocol/` request fields
     * and `progressToken`) and the trace context keys (use @ref trace) are
     * refused with #KAMAK_ERR_INVALID_ARGUMENT. Copied. Empty: none.
     */
    kamak_str meta;
    /**
     * OpenTelemetry trace context to propagate (`traceparent`, `tracestate`,
     * `baggage` in `_meta`), on every round of the request. Must pass
     * kamak_trace_context_valid(), else #KAMAK_ERR_INVALID_ARGUMENT. Copied; does
     * not take part in the result cache key.
     */
    kamak_trace_context trace;
    kamak_client_task_fn on_task; /**< Optional. Needs kamak_client_options.tasks. */
} kamak_client_request_options;

/** Initializes an ::kamak_client_request_options with its defaults. */
#define KAMAK_CLIENT_REQUEST_OPTIONS_INIT KAMAK_STRUCT_INIT(kamak_client_request_options)

/**
 * Starts a request. @p params is a JSON object (text), or empty for `{}`;
 * the engine adds `_meta` members to it. @p options may be NULL. On success
 * *out is owned by the caller: free it with kamak_client_request_free(). The
 * request may already be done when this returns (served from the cache).
 */
KAMAK_NODISCARD KAMAK_API kamak_status
kamak_client_request_start(kamak_client *client, kamak_str method, kamak_str params,
                           const kamak_client_request_options *options, kamak_client_request **out);

/**
 * @name Typed starters
 * Each starts a request like kamak_client_request_start(). A @p cursor is the
 * `nextCursor` of the previous page, or empty for the first page. JSON
 * arguments are object text; empty means `{}` or none.
 * @{
 */
/** `server/discover`: the server's info, capabilities and protocol versions. */
KAMAK_NODISCARD KAMAK_API kamak_status kamak_client_discover(
    kamak_client *client, const kamak_client_request_options *options, kamak_client_request **out);
/** `tools/list`: one page of tools. */
KAMAK_NODISCARD KAMAK_API kamak_status
kamak_client_list_tools(kamak_client *client, kamak_str cursor,
                        const kamak_client_request_options *options, kamak_client_request **out);
/** `tools/call`: calls the tool @p name with @p arguments. */
KAMAK_NODISCARD KAMAK_API kamak_status
kamak_client_call_tool(kamak_client *client, kamak_str name, kamak_str arguments,
                       const kamak_client_request_options *options, kamak_client_request **out);
/** `resources/list`: one page of resources. */
KAMAK_NODISCARD KAMAK_API kamak_status kamak_client_list_resources(
    kamak_client *client, kamak_str cursor, const kamak_client_request_options *options,
    kamak_client_request **out);
/** `resources/templates/list`: one page of resource templates. */
KAMAK_NODISCARD KAMAK_API kamak_status kamak_client_list_resource_templates(
    kamak_client *client, kamak_str cursor, const kamak_client_request_options *options,
    kamak_client_request **out);
/** `resources/read`: reads the resource at @p uri. */
KAMAK_NODISCARD KAMAK_API kamak_status
kamak_client_read_resource(kamak_client *client, kamak_str uri,
                           const kamak_client_request_options *options, kamak_client_request **out);
/** `prompts/list`: one page of prompts. */
KAMAK_NODISCARD KAMAK_API kamak_status
kamak_client_list_prompts(kamak_client *client, kamak_str cursor,
                          const kamak_client_request_options *options, kamak_client_request **out);
/** `prompts/get`: the prompt @p name, filled in with @p arguments. */
KAMAK_NODISCARD KAMAK_API kamak_status
kamak_client_get_prompt(kamak_client *client, kamak_str name, kamak_str arguments,
                        const kamak_client_request_options *options, kamak_client_request **out);
/** @} */

/**
 * `completion/complete`: suggested values for the argument @p arg_name, typed
 * so far as @p arg_value, of a prompt (@p prompt true, @p ref its name) or of
 * a resource template (@p ref its URI template). @p context_arguments is a
 * JSON object of the arguments already chosen (`context.arguments`), or empty.
 */
KAMAK_NODISCARD KAMAK_API kamak_status
kamak_client_complete(kamak_client *client, bool prompt, kamak_str ref, kamak_str arg_name,
                      kamak_str arg_value, kamak_str context_arguments,
                      const kamak_client_request_options *options, kamak_client_request **out);

/* Legacy era only (2025-11-25 and earlier); a modern server answers -32601. */

/** `ping`. */
KAMAK_NODISCARD KAMAK_API kamak_status kamak_client_ping(
    kamak_client *client, const kamak_client_request_options *options, kamak_client_request **out);
/** `logging/setLevel`: the session's minimum level of `notifications/message`. Deprecated. */
KAMAK_DEPRECATED(KAMAK__MSG_LOGGING)
KAMAK_NODISCARD KAMAK_API kamak_status
kamak_client_set_log_level(kamak_client *client, kamak_log_level level,
                           const kamak_client_request_options *options, kamak_client_request **out);
/** `resources/subscribe`: `notifications/resources/updated` go to `on_notification`. */
KAMAK_NODISCARD KAMAK_API kamak_status kamak_client_subscribe_resource(
    kamak_client *client, kamak_str uri, const kamak_client_request_options *options,
    kamak_client_request **out);
/** `resources/unsubscribe`. */
KAMAK_NODISCARD KAMAK_API kamak_status kamak_client_unsubscribe_resource(
    kamak_client *client, kamak_str uri, const kamak_client_request_options *options,
    kamak_client_request **out);

/** What a `subscriptions/listen` request asks for. Initialize with #KAMAK_LISTEN_FILTER_INIT. */
typedef struct kamak_listen_filter {
    uint32_t struct_size;           /**< sizeof(kamak_listen_filter); set by the INIT macro. */
    bool tools_list_changed;        /**< `notifications/tools/list_changed`. */
    bool prompts_list_changed;      /**< `notifications/prompts/list_changed`. */
    bool resources_list_changed;    /**< `notifications/resources/list_changed`. */
    const kamak_str *resource_uris; /**< `resourceSubscriptions`. */
    size_t resource_uri_count;      /**< Number of entries in `resource_uris`. */
    /**
     * `taskIds` (Tasks extension): `notifications/tasks` for these tasks.
     * Needs the extension declared (kamak_client_options.tasks or
     * extra_capabilities). A client with kamak_client_options.tasks
     * subscribes to the tasks it follows itself.
     */
    const kamak_str *task_ids;
    size_t task_id_count; /**< Number of entries in `task_ids`. */
} kamak_listen_filter;

/** Initializes an ::kamak_listen_filter with its defaults. */
#define KAMAK_LISTEN_FILTER_INIT KAMAK_STRUCT_INIT(kamak_listen_filter)

/**
 * Opens a `subscriptions/listen` stream. Notifications, starting with the
 * acknowledgement, go to the request's `on_notification`. Stop it with
 * kamak_client_request_cancel(); the server may also end it, with a result or
 * with `notifications/cancelled` (then it fails with #KAMAK_ERR_CANCELLED).
 */
KAMAK_NODISCARD KAMAK_API kamak_status
kamak_client_listen(kamak_client *client, const kamak_listen_filter *filter,
                    const kamak_client_request_options *options, kamak_client_request **out);

/*
 * Tasks extension, by hand. A client with kamak_client_options.tasks needs
 * none of these for its own calls; they serve a task id kept from elsewhere
 * (for example across a restart). The results are the raw `Task` objects.
 */

/** `tasks/get`: the task's current state. */
KAMAK_NODISCARD KAMAK_API kamak_status
kamak_client_get_task(kamak_client *client, kamak_str task_id,
                      const kamak_client_request_options *options, kamak_client_request **out);
/**
 * `tasks/update`: answers some or all of an `input_required` task's input
 * requests. @p input_responses is a JSON object of responses keyed like
 * `inputRequests`.
 */
KAMAK_NODISCARD KAMAK_API kamak_status
kamak_client_update_task(kamak_client *client, kamak_str task_id, kamak_str input_responses,
                         const kamak_client_request_options *options, kamak_client_request **out);
/** `tasks/cancel`. */
KAMAK_NODISCARD KAMAK_API kamak_status
kamak_client_cancel_task(kamak_client *client, kamak_str task_id,
                         const kamak_client_request_options *options, kamak_client_request **out);

/** True once the request completed, failed or was cancelled. */
KAMAK_API bool kamak_client_request_done(const kamak_client_request *request);

/**
 * #KAMAK_PENDING while in flight; then #KAMAK_OK (a complete result),
 * #KAMAK_ERR_RPC (a JSON-RPC error), #KAMAK_ERR_CANCELLED, #KAMAK_ERR_TIMEOUT,
 * #KAMAK_ERR_IO (the exchange broke), #KAMAK_ERR_PROTOCOL (an invalid response),
 * #KAMAK_ERR_UNSUPPORTED (an input request the client cannot answer, or no
 * protocol version in common),
 * #KAMAK_ERR_LIMIT_EXCEEDED (too many rounds or input requests) or the error of a callback.
 * A request followed as a task ends like this too: a `completed` task with
 * #KAMAK_OK and its result, a `failed` one with #KAMAK_ERR_RPC and its error, a
 * `cancelled` one with #KAMAK_ERR_CANCELLED.
 */
KAMAK_API kamak_status kamak_client_request_status(const kamak_client_request *request);

/** The result object (#KAMAK_OK), or NULL. Valid until the request is freed. */
KAMAK_API const kamak_json *kamak_client_request_result(const kamak_client_request *request);

/** The JSON-RPC error object (#KAMAK_ERR_RPC), or NULL. */
KAMAK_API const kamak_json *kamak_client_request_error(const kamak_client_request *request);

/** The JSON-RPC error code (#KAMAK_ERR_RPC), or 0. */
KAMAK_API int64_t kamak_client_request_error_code(const kamak_client_request *request);

/** The HTTP status of the last failed exchange, or 0. */
KAMAK_API int kamak_client_request_http_status(const kamak_client_request *request);

/** True if the result came from the cache. */
KAMAK_API bool kamak_client_request_cached(const kamak_client_request *request);

/** The request's method. */
KAMAK_API kamak_str kamak_client_request_method(const kamak_client_request *request);

/** The id of the task the server turned the request into, or empty. */
KAMAK_API kamak_str kamak_client_request_task_id(const kamak_client_request *request);

/**
 * Cancels the request if it is still in flight (HTTP: closes the stream;
 * stdio: sends `notifications/cancelled`). It completes with
 * #KAMAK_ERR_CANCELLED.
 */
KAMAK_API void kamak_client_request_cancel(kamak_client_request *request);

/**
 * Cancels the request if needed and frees it. None of its callbacks runs
 * after that. NULL is a no-op.
 */
KAMAK_API void kamak_client_request_free(kamak_client_request *request);

/**
 * Drives the transport until the request is done or its timeout expires
 * (then it is cancelled and fails with #KAMAK_ERR_TIMEOUT). Returns the
 * request's final status.
 *
 * Returns #KAMAK_PENDING, with the request still in flight, if it can only go
 * on once the application answers an input request of the round: an
 * ::kamak_client_input_fn returned #KAMAK_PENDING and the application holds the
 * handle, or kamak_client_wait() was called from such a callback. Answer it
 * with kamak_client_input_respond() or kamak_client_input_fail(), then wait
 * again; to drive other requests in between, use kamak_client_poll(). A held
 * request from the server (legacy era) does not end the wait: the server may
 * answer without it.
 */
KAMAK_API kamak_status kamak_client_wait(kamak_client_request *request);

/* ------------------------------------------------------------------------- */
/* Input requests (multi round-trip requests)                                */
/* ------------------------------------------------------------------------- */

/** `elicitation/create`, `sampling/createMessage` or `roots/list`. */
KAMAK_API kamak_str kamak_client_input_method(const kamak_client_input *input);

/** The input request's key in `inputRequests`; empty for a request from the server. */
KAMAK_API kamak_str kamak_client_input_key(const kamak_client_input *input);

/**
 * The input request's params, or NULL. Valid until it is answered or its
 * request ends. The method, key and params of a held handle whose request
 * ended are empty or NULL.
 */
KAMAK_API const kamak_json *kamak_client_input_params(const kamak_client_input *input);

/**
 * The request that asked for the input. For a request from the server: the
 * client request whose response stream carried it (HTTP), or NULL. NULL
 * once the request ended.
 */
KAMAK_API kamak_client_request *kamak_client_input_request(const kamak_client_input *input);

/**
 * Answers the input request with a result object (JSON text), such as
 * `{"action":"accept","content":{...}}` for an elicitation. Once every
 * input request of the round is answered, the request is retried.
 *
 * Consumes the handle, except on #KAMAK_ERR_INVALID_ARGUMENT for a result that
 * is not a JSON object: the caller may try again or call
 * kamak_client_input_fail(). Returns #KAMAK_ERR_CANCELLED if the request already
 * ended: the answer is dropped. Any other error fails the request.
 */
KAMAK_NODISCARD KAMAK_API kamak_status kamak_client_input_respond(kamak_client_input *input,
                                                                  kamak_str result);

/**
 * Gives up on the input request: the request fails with @p status (a request
 * from the server gets a JSON-RPC error: -32601 for #KAMAK_ERR_UNSUPPORTED,
 * else -32603). Consumes the handle. If the request already ended, only the
 * handle is freed.
 */
KAMAK_API void kamak_client_input_fail(kamak_client_input *input, kamak_status status);

/* ------------------------------------------------------------------------- */
/* In-memory transport                                                       */
/* ------------------------------------------------------------------------- */

/** An MCP server engine (kamak/server.h). */
typedef struct kamak_server kamak_server;

/**
 * A transport that dispatches to @p server in-process, for tests and
 * embedding. With @p http true it behaves like Streamable HTTP: the server
 * sees the request metadata headers and validates them, and each request is
 * its own cancellable exchange. Otherwise it behaves like stdio. The server
 * must outlive the client. Set @p out to #KAMAK_CLIENT_TRANSPORT_INIT first.
 */
KAMAK_NODISCARD KAMAK_API kamak_status kamak_memory_transport_create(kamak_server *server,
                                                                     bool http,
                                                                     kamak_client_transport *out);

KAMAK_END_DECLS

#endif /* KAMAK_CLIENT_H */
