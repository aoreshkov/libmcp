/* SPDX-License-Identifier: Apache-2.0 */
/**
 * @file client.h
 * @brief MCP client engine (protocol revisions 2026-07-28 and 2025-11-25).
 *
 * The engine is sans-I/O: it builds outbound messages and hands them to an
 * ::mcp_client_transport, and the transport hands every inbound message back
 * with mcp_client_deliver(). Built-in transports: stdio (process spawn,
 * mcp/stdio.h), Streamable HTTP over libcurl (mcp/http_client.h) and an
 * in-memory transport wired to an ::mcp_server (below), for tests.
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
 * #MCP_ERR_UNSUPPORTED and are not sent: destroy the client to disconnect.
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
 *  - with mcp_client_options.tasks, follows a `tools/call` that the server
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
 * mcp_client_set_log_level().
 *
 * Threads: a client is not synchronised. Use it, its requests and its
 * transport from one thread at a time, like a libcurl easy handle.
 * Callbacks run on the thread that drives the client (mcp_client_poll(),
 * mcp_client_wait()), or inside the call that started a request when the
 * result comes from the cache.
 */
#ifndef MCP_CLIENT_H
#define MCP_CLIENT_H

#include "mcp/core.h"
#include "mcp/json.h"
#include "mcp/protocol.h"

MCP_BEGIN_DECLS

/** An MCP client: one connection to a server through a transport. */
typedef struct mcp_client mcp_client;
/** A request in flight, from its start function until mcp_client_request_free(). */
typedef struct mcp_client_request mcp_client_request;
/** An input request from the server (elicitation, sampling, roots) awaiting an answer. */
typedef struct mcp_client_input mcp_client_input;

/* ------------------------------------------------------------------------- */
/* Transport interface                                                       */
/* ------------------------------------------------------------------------- */

/** One outbound message. Everything it points to is borrowed for the call. */
typedef struct mcp_client_message {
    /**
     * Nonzero for a request: names the exchange. Pass it back with every
     * message that answers or relates to the request. 0 for notifications.
     */
    uint64_t exchange;
    mcp_str method; /**< The JSON-RPC method; empty for a response. */
    mcp_str body;   /**< One serialized JSON-RPC message, without a trailing newline. */
    /**
     * Streamable HTTP request metadata headers (`MCP-Protocol-Version`,
     * `Mcp-Method`, `Mcp-Name`, `Mcp-Param-*`). Empty unless the transport
     * declares #MCP_CLIENT_TRANSPORT_HTTP.
     */
    const mcp_header *headers;
    size_t header_count; /**< Number of entries in `headers`. */
} mcp_client_message;

/**
 * The transport speaks Streamable HTTP: the engine adds the request metadata
 * headers, validates `x-mcp-header` annotations, and cancels a request by
 * closing its exchange instead of sending `notifications/cancelled`.
 */
#define MCP_CLIENT_TRANSPORT_HTTP 1u

/** ::mcp_poll_fd events: wait until the descriptor is readable. */
#define MCP_POLL_IN 0x1u
/** ::mcp_poll_fd events: wait until the descriptor is writable. */
#define MCP_POLL_OUT 0x2u
/**
 * ::mcp_poll_fd events (Windows only): `fd` is a waitable `HANDLE` (an event
 * object), not a socket. Wait for it to be signalled, for example with
 * `WaitForMultipleObjects()`. Never combined with the other two.
 */
#define MCP_POLL_HANDLE 0x4u

/** A descriptor for an external event loop to watch (see mcp_client_poll_fds()). */
typedef struct mcp_poll_fd {
    /** POSIX: a file descriptor. Windows: a `SOCKET`, or a `HANDLE` with #MCP_POLL_HANDLE. */
    intptr_t fd;
    unsigned events; /**< #MCP_POLL_IN and/or #MCP_POLL_OUT, or #MCP_POLL_HANDLE. */
} mcp_poll_fd;

/** A client transport: how the engine sends messages and receives the answers. */
typedef struct mcp_client_transport {
    uint32_t struct_size; /**< sizeof(mcp_client_transport); set by the INIT macro. */
    /** Called once by mcp_client_create(), before any other call. Optional. */
    void (*attach)(void *ctx, mcp_client *client);
    /**
     * Starts sending one message. Must not call back into the client: queue
     * what arrives and deliver it from @ref poll.
     */
    mcp_status (*send)(void *ctx, const mcp_client_message *msg);
    /**
     * Abandons an exchange (HTTP: closes the response stream, which cancels
     * the request). The transport then makes no further calls for it.
     * Optional.
     */
    void (*cancel)(void *ctx, uint64_t exchange);
    /**
     * Waits up to @p timeout_ms (-1: no limit) for I/O and delivers what
     * arrived with mcp_client_deliver() and mcp_client_exchange_end().
     * Returns #MCP_OK, also when nothing arrived, or an error if the
     * transport failed for good.
     */
    mcp_status (*poll)(void *ctx, int timeout_ms);
    /** Frees the transport. Called once, by mcp_client_destroy(). */
    void (*destroy)(void *ctx);
    void *ctx;      /**< Passed to every callback. */
    unsigned flags; /**< #MCP_CLIENT_TRANSPORT_HTTP or 0. */
    /**
     * A legacy-era session was established with @p protocol_version (the
     * `initialize` handshake completed), or ended (empty). Streamable HTTP
     * uses it to open the GET stream for server messages, resume broken
     * response streams and end the session on destroy. Optional.
     */
    void (*session)(void *ctx, mcp_str protocol_version);
    /**
     * For mcp_client_poll_fds(): the descriptors @ref poll would wait on, and
     * the longest wait before @ref poll must run even if none is ready
     * (-1: no limit; 0 when it has work to do at once). Writes at most @p cap
     * entries to @p fds and sets @p count to the number it has, which may be
     * larger. Must not call back into the client. Optional: without it,
     * mcp_client_poll_fds() fails with #MCP_ERR_UNSUPPORTED.
     */
    mcp_status (*fds)(void *ctx, mcp_poll_fd *fds, size_t cap, size_t *count, int *timeout_ms);
} mcp_client_transport;

/**
 * Initializes a transport, either one the application fills in or the @p out
 * of a transport constructor (mcp_memory_transport_create(),
 * mcp_stdio_client_transport_create(), mcp_http_client_transport_create()).
 * A constructor writes only the struct_size bytes the caller set and refuses
 * a struct_size of 0 with #MCP_ERR_INVALID_ARGUMENT.
 */
#define MCP_CLIENT_TRANSPORT_INIT MCP_STRUCT_INIT(mcp_client_transport)

/**
 * Hands one inbound JSON-RPC message to the engine. @p exchange is the
 * exchange it arrived on, or 0 when the transport cannot tell (stdio): the
 * engine then correlates by JSON-RPC id, progress token and subscription id.
 * In a session of 2025-03-26, @p message may be a batch (an array of messages).
 * Malformed or unexpected messages are dropped (and reported through
 * `on_warning`); the return value only reports #MCP_ERR_NO_MEMORY or
 * #MCP_ERR_INVALID_ARGUMENT.
 */
MCP_NODISCARD MCP_API mcp_status mcp_client_deliver(mcp_client *client, uint64_t exchange,
                                                    mcp_str message);

/**
 * The exchange is over. If its request has had no response, it fails with
 * @p status (#MCP_ERR_IO if @p status is #MCP_OK). @p http_status: the HTTP
 * status of the response, or 0.
 */
MCP_API void mcp_client_exchange_end(mcp_client *client, uint64_t exchange, mcp_status status,
                                     int http_status);

/**
 * True while the exchange's request still waits for its response. A
 * transport that can resume a broken response stream (legacy Streamable
 * HTTP, `Last-Event-ID`) asks before giving up on an exchange.
 */
MCP_API bool mcp_client_exchange_pending(const mcp_client *client, uint64_t exchange);

/** The connection is gone (stdio: the server exited). Fails every request in flight. */
MCP_API void mcp_client_transport_closed(mcp_client *client, mcp_status status);

/* ------------------------------------------------------------------------- */
/* Client                                                                    */
/* ------------------------------------------------------------------------- */

/**
 * Answers one input request: of a multi round-trip request (modern era), or
 * a request from the server (legacy era). Respond with
 * mcp_client_input_respond(), now or later from the thread that drives the
 * client (then return #MCP_PENDING). Any other error fails the request
 * (legacy era: the server gets a JSON-RPC error).
 *
 * After returning #MCP_PENDING the application holds the handle: it stays
 * valid until mcp_client_input_respond() or mcp_client_input_fail() consumes
 * it, even if the request ends first (timeout, cancellation, a closed
 * transport, or mcp_client_request_free()), and at most until
 * mcp_client_destroy(). Otherwise the handle is valid only during the call.
 */
typedef mcp_status (*mcp_client_input_fn)(mcp_client_input *input, void *user);

/**
 * A notification from the server. @p request is the request it relates to,
 * or NULL. @p params may be NULL.
 */
typedef void (*mcp_client_notification_fn)(mcp_client *client, mcp_client_request *request,
                                           mcp_str method, const mcp_json *params, void *user);

/** A diagnostic for the application's log, such as an excluded tool. */
typedef void (*mcp_client_warning_fn)(void *user, mcp_str message);

/** Options for mcp_client_create(). */
typedef struct mcp_client_options {
    uint32_t struct_size;           /**< sizeof(mcp_client_options); set by the INIT macro. */
    const mcp_allocator *allocator; /**< NULL: the C library. */
    mcp_implementation info;        /**< Required: `clientInfo` name and version. */
    bool omit_client_info;          /**< Do not send `clientInfo` (it SHOULD be sent). */
    /**
     * Supported protocol versions, preferred first within each era. With
     * versions of both eras the client probes the server (see above).
     */
    const mcp_str *versions;
    /** 0: #MCP_PROTOCOL_LATEST, then 2025-11-25, 2025-06-18, 2025-03-26 and 2024-11-05. */
    size_t version_count;
    /** Limits applied to every inbound message, copied by create. NULL: #MCP_JSON_LIMITS_INIT. */
    const mcp_json_limits *limits;
    /** Answers `elicitation/create`; declares the `elicitation` (form) capability. */
    mcp_client_input_fn on_elicit;
    bool elicit_url; /**< Also declare URL-mode elicitation. Requires @ref on_elicit. */
    /** Answers `sampling/createMessage`; declares `sampling`. Deprecated feature. */
    MCP_DEPRECATED_MEMBER(MCP__MSG_SAMPLING)
    mcp_client_input_fn on_sample;
    /** Answers `roots/list`; declares `roots`. Deprecated feature. */
    MCP_DEPRECATED_MEMBER(MCP__MSG_ROOTS)
    mcp_client_input_fn on_roots;
    /** JSON object merged into `clientCapabilities` (e.g. `extensions`). Empty: none. */
    mcp_str extra_capabilities;
    /** Notifications not handled by a request's own callback. Optional. */
    mcp_client_notification_fn on_notification;
    mcp_client_warning_fn on_warning; /**< Optional. */
    void *user;                       /**< Passed to the callbacks above. */
    uint32_t max_input_rounds;        /**< Multi round-trip retries per request. Default 8. */
    uint32_t request_timeout_ms;      /**< Default timeout of a request. 0: none. */
    size_t cache_entries;             /**< Cached results kept. Default 64. */
    bool cache_disabled;              /**< Never cache results. */
    /**
     * Declares the Tasks extension (`io.modelcontextprotocol/tasks`) and
     * follows tasks to their end (see above). The polls are timed by
     * mcp_client_poll() and mcp_client_wait(), at the interval the server
     * suggests. The client also subscribes to the task's
     * `notifications/tasks` (`subscriptions/listen`). While the server
     * agrees, a notification fetches the task at once, and the regular
     * polls slow down to one every 30 seconds as a fallback. A request's
     * timeout covers the whole task. Requests in flight when the client is
     * destroyed leave their tasks to expire on the server: cancel them
     * first. A client that declares the extension
     * through @ref extra_capabilities instead gets the `CreateTaskResult`
     * as the request's result, and drives the task itself (see
     * mcp_client_get_task()).
     */
    bool tasks;
    /**
     * Identifies the authorization context (for example a hash of the access
     * token): `private` cache entries are only served to the same context.
     */
    mcp_str auth_context;
    /** Monotonic milliseconds. NULL: the OS clock. */
    uint64_t (*now_ms_fn)(void *user);
    void *platform_user; /**< Passed to @ref now_ms_fn. */
    /**
     * Reports the first use of each deprecated protocol feature: @ref
     * on_sample and @ref on_roots (at create), and logging requested with
     * mcp_client_set_log_level() or a request's `log` option. NULL: not
     * reported.
     */
    mcp_deprecation_fn on_deprecation;
    void *deprecation_user; /**< Passed to @ref on_deprecation. */
    /**
     * Input requests answered in one round of a request; a round with more
     * fails the request with #MCP_ERR_LIMIT_EXCEEDED, before any callback.
     * Default 16, as on the server.
     */
    uint32_t max_input_requests;
} mcp_client_options;

/** Initializes an ::mcp_client_options with its defaults. */
#define MCP_CLIENT_OPTIONS_INIT MCP_STRUCT_INIT(mcp_client_options)

/**
 * Creates a client that owns @p transport (copied). The transport is
 * destroyed with the client, and also here if creation fails.
 */
MCP_NODISCARD MCP_API mcp_status mcp_client_create(const mcp_client_options *options,
                                                   const mcp_client_transport *transport,
                                                   mcp_client **out);

/**
 * Destroys the client and its transport. Requests still in flight are
 * cancelled; every request not yet freed is freed.
 *
 * A callback of the client or of its requests may call this too. No callback
 * runs after that, and the client, its requests and its input handles must
 * not be used again. The transport is destroyed when the outermost call into
 * the client returns: mcp_client_wait() then returns the request's status,
 * and a call that starts a request #MCP_ERR_CANCELLED.
 */
MCP_API void mcp_client_destroy(mcp_client *client);

/**
 * Drives the transport once: waits up to @p timeout_ms (-1: no limit) for
 * I/O, delivers it, and expires timed-out requests.
 */
MCP_NODISCARD MCP_API mcp_status mcp_client_poll(mcp_client *client, int timeout_ms);

/**
 * Drives the client from an external event loop (epoll, kqueue, libuv,
 * `WSAPoll()`, ...) instead of a blocking mcp_client_poll() or
 * mcp_client_wait(). Reports the descriptors the transport waits on and the
 * longest wait before the client must be driven again: request timeouts and
 * task polls count too.
 *
 * Wait until one of @p fds is ready for one of its events (an error or a
 * hang-up counts as ready), or until @p timeout_ms has passed (-1: no limit),
 * then call `mcp_client_poll(client, 0)`. Ask again after every call into the
 * client: the set changes as requests and streams start and end. The
 * descriptors belong to the transport: watch them, never read, write or close
 * them. Callbacks run inside mcp_client_poll() as usual, and an OAuth
 * authorization (mcp/oauth.h) still blocks it while it runs.
 *
 * Writes at most @p cap entries to @p fds (which may be NULL when @p cap is 0)
 * and sets @p count to the number the client has. If that is more than @p cap,
 * returns #MCP_ERR_BUFFER_TOO_SMALL: ask again with room for @p count.
 * The stdio transport reports one or two descriptors (on Windows, event
 * handles with #MCP_POLL_HANDLE); the HTTP transport one socket per open
 * connection. The in-memory transport has none and returns
 * #MCP_ERR_UNSUPPORTED, as does a custom transport without
 * mcp_client_transport.fds.
 */
MCP_NODISCARD MCP_API mcp_status mcp_client_poll_fds(mcp_client *client, mcp_poll_fd *fds,
                                                     size_t cap, size_t *count, int *timeout_ms);

/**
 * The protocol version the client currently sends. Before the era probe
 * completes, the preferred modern version. mcp_protocol_version_era() tells
 * the era.
 */
MCP_API mcp_str mcp_client_protocol_version(const mcp_client *client);

/**
 * The server's capabilities object, from the `initialize` result (legacy) or
 * the last `server/discover` result (modern), or NULL before either. Valid
 * until the next of those or mcp_client_destroy().
 */
MCP_API const mcp_json *mcp_client_server_capabilities(const mcp_client *client);

/** The server's `serverInfo` (Implementation) from the same source, or NULL. */
MCP_API const mcp_json *mcp_client_server_info(const mcp_client *client);

/** The server's `instructions` from the same source, or empty. */
MCP_API mcp_str mcp_client_server_instructions(const mcp_client *client);

/** Drops every cached result. */
MCP_API void mcp_client_cache_clear(mcp_client *client);

/** Switches the authorization context of `private` cache entries. */
MCP_NODISCARD MCP_API mcp_status mcp_client_set_auth_context(mcp_client *client, mcp_str context);

/* ------------------------------------------------------------------------- */
/* Requests                                                                  */
/* ------------------------------------------------------------------------- */

/**
 * The request completed, failed or was cancelled. Last call for the request;
 * it may be freed here.
 */
typedef void (*mcp_client_done_fn)(mcp_client_request *request, void *user);

/** Progress of a request. @p total is negative when unknown. */
typedef void (*mcp_client_progress_fn)(mcp_client_request *request, double progress, double total,
                                       mcp_str message, void *user);

/**
 * A task's status: called when the server turns the request into a task
 * and whenever a poll shows another status or status message. @p message
 * is the task's `statusMessage`, or empty. The request's own outcome follows
 * through `on_done` as usual.
 */
typedef void (*mcp_client_task_fn)(mcp_client_request *request, mcp_str task_id,
                                   mcp_task_status status, mcp_str message, void *user);

/** Options for one request. Initialize with #MCP_CLIENT_REQUEST_OPTIONS_INIT. */
typedef struct mcp_client_request_options {
    uint32_t struct_size;       /**< sizeof(mcp_client_request_options); set by the INIT macro. */
    mcp_client_done_fn on_done; /**< Optional. */
    mcp_client_progress_fn on_progress; /**< Set: ask for progress (adds a progress token). */
    /**
     * Notifications about this request: log messages, and for
     * `subscriptions/listen` the acknowledgement and every notification.
     * NULL: the client's `on_notification`.
     */
    mcp_client_notification_fn on_notification;
    void *user;          /**< Passed to the callbacks above. */
    uint32_t timeout_ms; /**< 0: the client's default. */
    /** Send @ref log_level as `_meta` logLevel. Deprecated feature. */
    MCP_DEPRECATED_MEMBER(MCP__MSG_LOGGING)
    bool log;
    MCP_DEPRECATED_MEMBER(MCP__MSG_LOGGING)
    mcp_log_level log_level; /**< Lowest level of log messages wanted. Deprecated feature. */
    bool bypass_cache;       /**< Ignore cached results (the response may still be cached). */
    /**
     * Extra members of the request's `_meta`, as JSON object text, for
     * extensions: sent in both eras and on every round of the request.
     * Members the engine sets (the `io.modelcontextprotocol/` request fields
     * and `progressToken`) and the trace context keys (use @ref trace) are
     * refused with #MCP_ERR_INVALID_ARGUMENT. Copied. Empty: none.
     */
    mcp_str meta;
    /**
     * OpenTelemetry trace context to propagate (`traceparent`, `tracestate`,
     * `baggage` in `_meta`), on every round of the request. Must pass
     * mcp_trace_context_valid(), else #MCP_ERR_INVALID_ARGUMENT. Copied; does
     * not take part in the result cache key.
     */
    mcp_trace_context trace;
    mcp_client_task_fn on_task; /**< Optional. Needs mcp_client_options.tasks. */
} mcp_client_request_options;

/** Initializes an ::mcp_client_request_options with its defaults. */
#define MCP_CLIENT_REQUEST_OPTIONS_INIT MCP_STRUCT_INIT(mcp_client_request_options)

/**
 * Starts a request. @p params is a JSON object (text), or empty for `{}`;
 * the engine adds `_meta` members to it. @p options may be NULL. On success
 * *out is owned by the caller: free it with mcp_client_request_free(). The
 * request may already be done when this returns (served from the cache).
 */
MCP_NODISCARD MCP_API mcp_status mcp_client_request_start(mcp_client *client, mcp_str method,
                                                          mcp_str params,
                                                          const mcp_client_request_options *options,
                                                          mcp_client_request **out);

/**
 * @name Typed starters
 * Each starts a request like mcp_client_request_start(). A @p cursor is the
 * `nextCursor` of the previous page, or empty for the first page. JSON
 * arguments are object text; empty means `{}` or none.
 * @{
 */
/** `server/discover`: the server's info, capabilities and protocol versions. */
MCP_NODISCARD MCP_API mcp_status mcp_client_discover(mcp_client *client,
                                                     const mcp_client_request_options *options,
                                                     mcp_client_request **out);
/** `tools/list`: one page of tools. */
MCP_NODISCARD MCP_API mcp_status mcp_client_list_tools(mcp_client *client, mcp_str cursor,
                                                       const mcp_client_request_options *options,
                                                       mcp_client_request **out);
/** `tools/call`: calls the tool @p name with @p arguments. */
MCP_NODISCARD MCP_API mcp_status mcp_client_call_tool(mcp_client *client, mcp_str name,
                                                      mcp_str arguments,
                                                      const mcp_client_request_options *options,
                                                      mcp_client_request **out);
/** `resources/list`: one page of resources. */
MCP_NODISCARD MCP_API mcp_status
mcp_client_list_resources(mcp_client *client, mcp_str cursor,
                          const mcp_client_request_options *options, mcp_client_request **out);
/** `resources/templates/list`: one page of resource templates. */
MCP_NODISCARD MCP_API mcp_status mcp_client_list_resource_templates(
    mcp_client *client, mcp_str cursor, const mcp_client_request_options *options,
    mcp_client_request **out);
/** `resources/read`: reads the resource at @p uri. */
MCP_NODISCARD MCP_API mcp_status mcp_client_read_resource(mcp_client *client, mcp_str uri,
                                                          const mcp_client_request_options *options,
                                                          mcp_client_request **out);
/** `prompts/list`: one page of prompts. */
MCP_NODISCARD MCP_API mcp_status mcp_client_list_prompts(mcp_client *client, mcp_str cursor,
                                                         const mcp_client_request_options *options,
                                                         mcp_client_request **out);
/** `prompts/get`: the prompt @p name, filled in with @p arguments. */
MCP_NODISCARD MCP_API mcp_status mcp_client_get_prompt(mcp_client *client, mcp_str name,
                                                       mcp_str arguments,
                                                       const mcp_client_request_options *options,
                                                       mcp_client_request **out);
/** @} */

/**
 * `completion/complete`: suggested values for the argument @p arg_name, typed
 * so far as @p arg_value, of a prompt (@p prompt true, @p ref its name) or of
 * a resource template (@p ref its URI template). @p context_arguments is a
 * JSON object of the arguments already chosen (`context.arguments`), or empty.
 */
MCP_NODISCARD MCP_API mcp_status mcp_client_complete(mcp_client *client, bool prompt, mcp_str ref,
                                                     mcp_str arg_name, mcp_str arg_value,
                                                     mcp_str context_arguments,
                                                     const mcp_client_request_options *options,
                                                     mcp_client_request **out);

/* Legacy era only (2025-11-25 and earlier); a modern server answers -32601. */

/** `ping`. */
MCP_NODISCARD MCP_API mcp_status mcp_client_ping(mcp_client *client,
                                                 const mcp_client_request_options *options,
                                                 mcp_client_request **out);
/** `logging/setLevel`: the session's minimum level of `notifications/message`. Deprecated. */
MCP_DEPRECATED(MCP__MSG_LOGGING)
MCP_NODISCARD MCP_API mcp_status mcp_client_set_log_level(mcp_client *client, mcp_log_level level,
                                                          const mcp_client_request_options *options,
                                                          mcp_client_request **out);
/** `resources/subscribe`: `notifications/resources/updated` go to `on_notification`. */
MCP_NODISCARD MCP_API mcp_status
mcp_client_subscribe_resource(mcp_client *client, mcp_str uri,
                              const mcp_client_request_options *options, mcp_client_request **out);
/** `resources/unsubscribe`. */
MCP_NODISCARD MCP_API mcp_status mcp_client_unsubscribe_resource(
    mcp_client *client, mcp_str uri, const mcp_client_request_options *options,
    mcp_client_request **out);

/** What a `subscriptions/listen` request asks for. Initialize with #MCP_LISTEN_FILTER_INIT. */
typedef struct mcp_listen_filter {
    uint32_t struct_size;         /**< sizeof(mcp_listen_filter); set by the INIT macro. */
    bool tools_list_changed;      /**< `notifications/tools/list_changed`. */
    bool prompts_list_changed;    /**< `notifications/prompts/list_changed`. */
    bool resources_list_changed;  /**< `notifications/resources/list_changed`. */
    const mcp_str *resource_uris; /**< `resourceSubscriptions`. */
    size_t resource_uri_count;    /**< Number of entries in `resource_uris`. */
    /**
     * `taskIds` (Tasks extension): `notifications/tasks` for these tasks.
     * Needs the extension declared (mcp_client_options.tasks or
     * extra_capabilities). A client with mcp_client_options.tasks
     * subscribes to the tasks it follows itself.
     */
    const mcp_str *task_ids;
    size_t task_id_count; /**< Number of entries in `task_ids`. */
} mcp_listen_filter;

/** Initializes an ::mcp_listen_filter with its defaults. */
#define MCP_LISTEN_FILTER_INIT MCP_STRUCT_INIT(mcp_listen_filter)

/**
 * Opens a `subscriptions/listen` stream. Notifications, starting with the
 * acknowledgement, go to the request's `on_notification`. Stop it with
 * mcp_client_request_cancel(); the server may also end it, with a result or
 * with `notifications/cancelled` (then it fails with #MCP_ERR_CANCELLED).
 */
MCP_NODISCARD MCP_API mcp_status mcp_client_listen(mcp_client *client,
                                                   const mcp_listen_filter *filter,
                                                   const mcp_client_request_options *options,
                                                   mcp_client_request **out);

/*
 * Tasks extension, by hand. A client with mcp_client_options.tasks needs
 * none of these for its own calls; they serve a task id kept from elsewhere
 * (for example across a restart). The results are the raw `Task` objects.
 */

/** `tasks/get`: the task's current state. */
MCP_NODISCARD MCP_API mcp_status mcp_client_get_task(mcp_client *client, mcp_str task_id,
                                                     const mcp_client_request_options *options,
                                                     mcp_client_request **out);
/**
 * `tasks/update`: answers some or all of an `input_required` task's input
 * requests. @p input_responses is a JSON object of responses keyed like
 * `inputRequests`.
 */
MCP_NODISCARD MCP_API mcp_status mcp_client_update_task(mcp_client *client, mcp_str task_id,
                                                        mcp_str input_responses,
                                                        const mcp_client_request_options *options,
                                                        mcp_client_request **out);
/** `tasks/cancel`. */
MCP_NODISCARD MCP_API mcp_status mcp_client_cancel_task(mcp_client *client, mcp_str task_id,
                                                        const mcp_client_request_options *options,
                                                        mcp_client_request **out);

/** True once the request completed, failed or was cancelled. */
MCP_API bool mcp_client_request_done(const mcp_client_request *request);

/**
 * #MCP_PENDING while in flight; then #MCP_OK (a complete result),
 * #MCP_ERR_RPC (a JSON-RPC error), #MCP_ERR_CANCELLED, #MCP_ERR_TIMEOUT,
 * #MCP_ERR_IO (the exchange broke), #MCP_ERR_PROTOCOL (an invalid response),
 * #MCP_ERR_UNSUPPORTED (an input request the client cannot answer, or no
 * protocol version in common),
 * #MCP_ERR_LIMIT_EXCEEDED (too many rounds or input requests) or the error of a callback.
 * A request followed as a task ends like this too: a `completed` task with
 * #MCP_OK and its result, a `failed` one with #MCP_ERR_RPC and its error, a
 * `cancelled` one with #MCP_ERR_CANCELLED.
 */
MCP_API mcp_status mcp_client_request_status(const mcp_client_request *request);

/** The result object (#MCP_OK), or NULL. Valid until the request is freed. */
MCP_API const mcp_json *mcp_client_request_result(const mcp_client_request *request);

/** The JSON-RPC error object (#MCP_ERR_RPC), or NULL. */
MCP_API const mcp_json *mcp_client_request_error(const mcp_client_request *request);

/** The JSON-RPC error code (#MCP_ERR_RPC), or 0. */
MCP_API int64_t mcp_client_request_error_code(const mcp_client_request *request);

/** The HTTP status of the last failed exchange, or 0. */
MCP_API int mcp_client_request_http_status(const mcp_client_request *request);

/** True if the result came from the cache. */
MCP_API bool mcp_client_request_cached(const mcp_client_request *request);

/** The request's method. */
MCP_API mcp_str mcp_client_request_method(const mcp_client_request *request);

/** The id of the task the server turned the request into, or empty. */
MCP_API mcp_str mcp_client_request_task_id(const mcp_client_request *request);

/**
 * Cancels the request if it is still in flight (HTTP: closes the stream;
 * stdio: sends `notifications/cancelled`). It completes with
 * #MCP_ERR_CANCELLED.
 */
MCP_API void mcp_client_request_cancel(mcp_client_request *request);

/**
 * Cancels the request if needed and frees it. None of its callbacks runs
 * after that. NULL is a no-op.
 */
MCP_API void mcp_client_request_free(mcp_client_request *request);

/**
 * Drives the transport until the request is done or its timeout expires
 * (then it is cancelled and fails with #MCP_ERR_TIMEOUT). Returns the
 * request's final status.
 *
 * Returns #MCP_PENDING, with the request still in flight, if it can only go
 * on once the application answers an input request of the round: an
 * ::mcp_client_input_fn returned #MCP_PENDING and the application holds the
 * handle, or mcp_client_wait() was called from such a callback. Answer it
 * with mcp_client_input_respond() or mcp_client_input_fail(), then wait
 * again; to drive other requests in between, use mcp_client_poll(). A held
 * request from the server (legacy era) does not end the wait: the server may
 * answer without it.
 */
MCP_API mcp_status mcp_client_wait(mcp_client_request *request);

/* ------------------------------------------------------------------------- */
/* Input requests (multi round-trip requests)                                */
/* ------------------------------------------------------------------------- */

/** `elicitation/create`, `sampling/createMessage` or `roots/list`. */
MCP_API mcp_str mcp_client_input_method(const mcp_client_input *input);

/** The input request's key in `inputRequests`; empty for a request from the server. */
MCP_API mcp_str mcp_client_input_key(const mcp_client_input *input);

/**
 * The input request's params, or NULL. Valid until it is answered or its
 * request ends. The method, key and params of a held handle whose request
 * ended are empty or NULL.
 */
MCP_API const mcp_json *mcp_client_input_params(const mcp_client_input *input);

/**
 * The request that asked for the input. For a request from the server: the
 * client request whose response stream carried it (HTTP), or NULL. NULL
 * once the request ended.
 */
MCP_API mcp_client_request *mcp_client_input_request(const mcp_client_input *input);

/**
 * Answers the input request with a result object (JSON text), such as
 * `{"action":"accept","content":{...}}` for an elicitation. Once every
 * input request of the round is answered, the request is retried.
 *
 * Consumes the handle, except on #MCP_ERR_INVALID_ARGUMENT for a result that
 * is not a JSON object: the caller may try again or call
 * mcp_client_input_fail(). Returns #MCP_ERR_CANCELLED if the request already
 * ended: the answer is dropped. Any other error fails the request.
 */
MCP_NODISCARD MCP_API mcp_status mcp_client_input_respond(mcp_client_input *input, mcp_str result);

/**
 * Gives up on the input request: the request fails with @p status (a request
 * from the server gets a JSON-RPC error: -32601 for #MCP_ERR_UNSUPPORTED,
 * else -32603). Consumes the handle. If the request already ended, only the
 * handle is freed.
 */
MCP_API void mcp_client_input_fail(mcp_client_input *input, mcp_status status);

/* ------------------------------------------------------------------------- */
/* In-memory transport                                                       */
/* ------------------------------------------------------------------------- */

/** An MCP server engine (mcp/server.h). */
typedef struct mcp_server mcp_server;

/**
 * A transport that dispatches to @p server in-process, for tests and
 * embedding. With @p http true it behaves like Streamable HTTP: the server
 * sees the request metadata headers and validates them, and each request is
 * its own cancellable exchange. Otherwise it behaves like stdio. The server
 * must outlive the client. Set @p out to #MCP_CLIENT_TRANSPORT_INIT first.
 */
MCP_NODISCARD MCP_API mcp_status mcp_memory_transport_create(mcp_server *server, bool http,
                                                             mcp_client_transport *out);

MCP_END_DECLS

#endif /* MCP_CLIENT_H */
