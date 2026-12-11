/* SPDX-License-Identifier: Apache-2.0 */
/**
 * @file server.h
 * @brief MCP server engine (protocol revision 2026-07-28, with sessions of the
 *        2025-03-26 to 2025-11-25 revisions).
 *
 * The engine is sans-I/O: it never reads sockets, spawns threads or sleeps.
 * A transport hands it one inbound message at a time with
 * mcp_server_dispatch() and receives the outbound messages through an
 * ::mcp_sink. Built-in transports: stdio (mcp/stdio.h) and Streamable HTTP
 * (mcp/http.h).
 *
 * Lifecycle:
 *  1. mcp_server_create() with ::mcp_server_options.
 *  2. Register tools, resources, resource templates, prompts and an optional
 *     completion handler.
 *  3. mcp_server_start().
 *  4. mcp_server_dispatch() from any number of threads at once. Tools,
 *     resources, templates and prompts may still be added or removed; each
 *     change publishes a new snapshot of the lists, which requests already
 *     running keep seeing, and notifies `subscriptions/listen` streams.
 *  5. mcp_server_destroy() after every in-flight request has completed and
 *     every subscription has ended.
 *
 * Two eras share one set of handlers. A request of the stateless revision
 * (2026-07-28) carries everything in its `_meta` and is answered on its own.
 * A client of an earlier revision starts a ::mcp_session with `initialize`;
 * the engine then answers that session's requests with the capabilities it
 * negotiated, and turns #MCP_INPUT_REQUIRED into real `elicitation/create`,
 * `sampling/createMessage` and `roots/list` requests to the client, calling
 * the handler again with the responses.
 *
 * Handlers receive an ::mcp_call. Everything they read through it is borrowed
 * for the duration of the call; everything they build goes into the call's
 * JSON builder, so handlers never free anything.
 */
#ifndef MCP_SERVER_H
#define MCP_SERVER_H

#include "mcp/core.h"
#include "mcp/json.h"
#include "mcp/protocol.h"

MCP_BEGIN_DECLS

/** An MCP server engine: the registered tools, resources and prompts, and their handlers. */
typedef struct mcp_server mcp_server;
/** A connection: the scope of request ids for cancellation (see mcp_conn_create()). */
typedef struct mcp_conn mcp_conn;
/** A session of a session-based revision, started by `initialize`. */
typedef struct mcp_session mcp_session;
/** One request being handled: what the handler reads and where it builds the result. */
typedef struct mcp_call mcp_call;

/* ------------------------------------------------------------------------- */
/* Options                                                                   */
/* ------------------------------------------------------------------------- */

/** One key of the `requestState` key ring. */
typedef struct mcp_state_key {
    uint8_t id;      /**< Identifies the key inside sealed state; unique within the ring. */
    uint8_t key[32]; /**< XChaCha20-Poly1305 key. Keep secret; share across replicas. */
} mcp_state_key;

/**
 * Settings of the Tasks extension (`io.modelcontextprotocol/tasks`), see
 * mcp_call_create_task(). Tasks live in the server's memory: a client must
 * reach the same process to poll a task (over HTTP, route on the `Mcp-Name`
 * header, which carries the task id).
 *
 * A `subscriptions/listen` request whose filter names tasks (`taskIds`)
 * gets `notifications/tasks` for those that exist and belong to its caller:
 * each task's current state right after the acknowledgement, then every
 * change of status or status message. Each notification carries the task as
 * `tasks/get` would return it. A subscription on another process than the
 * task's is not acknowledged for it, and the client polls instead.
 */
typedef struct mcp_task_options {
    uint32_t struct_size; /**< sizeof(mcp_task_options); set by the INIT macro. */
    /**
     * How long a task stays retrievable after its creation, in milliseconds
     * (`ttlMs`). It is then forgotten: `tasks/get` answers `-32602`, and a
     * handler still working on it sees mcp_call_is_cancelled(). 0: one hour.
     * Negative: no limit (`ttlMs: null`); only mcp_server_cancel_tasks() and
     * the server's destruction end such tasks.
     */
    int64_t ttl_ms;
    uint32_t poll_interval_ms; /**< Suggested polling interval (`pollIntervalMs`). 0: 1000. */
    /**
     * Tasks kept at once, finished or not, across all clients. When full,
     * mcp_call_create_task() fails with #MCP_ERR_LIMIT_EXCEEDED, unless the
     * caller has a cancelled task whose handler has returned: the oldest of
     * these is then forgotten before its time. 0: 1024.
     */
    size_t max_tasks;
    /**
     * The same limit for the tasks of one principal, so that no caller uses
     * up @ref max_tasks alone. Callers without authorization count together,
     * as one. 0: no limit of its own.
     */
    size_t max_tasks_per_principal;
} mcp_task_options;

/** Initializes an ::mcp_task_options with its defaults. */
#define MCP_TASK_OPTIONS_INIT MCP_STRUCT_INIT(mcp_task_options)

/** Options for mcp_server_create(). */
typedef struct mcp_server_options {
    uint32_t struct_size;           /**< sizeof(mcp_server_options); set by the INIT macro. */
    const mcp_allocator *allocator; /**< NULL: the C library. Must be thread-safe. */
    mcp_implementation info;        /**< Required: `name` and `version`. */
    mcp_str instructions;           /**< Optional guidance returned by `server/discover`. */
    /**
     * Supported protocol versions, preferred first (see
     * mcp_protocol_version_era()). The stateless ones answer `server/discover`;
     * the session-based ones are negotiated by `initialize`. An empty list of
     * either era turns that era off.
     */
    const mcp_str *versions;
    size_t version_count; /**< 0: 2026-07-28, 2025-11-25, 2025-06-18 and 2025-03-26. */
    /** Limits applied to every inbound message, copied by create. NULL: #MCP_JSON_LIMITS_INIT. */
    const mcp_json_limits *limits;
    size_t page_size;              /**< Items per list page. Default 100. */
    mcp_cache_hint discover_cache; /**< `ttlMs`/`cacheScope` of `server/discover`. */
    mcp_cache_hint list_cache;     /**< Default hint of list results and resource reads. */
    /** Declare the `logging` capability. Deprecated feature: log to stderr or use OpenTelemetry. */
    MCP_DEPRECATED_MEMBER(MCP__MSG_LOGGING)
    bool logging;
    bool omit_server_info;           /**< Do not add `serverInfo` to result `_meta`. */
    const mcp_state_key *state_keys; /**< Key ring; [0] seals. NULL: a random per-process key. */
    size_t state_key_count;          /**< Number of entries in @ref state_keys. */
    uint32_t state_ttl_ms;           /**< Lifetime of sealed `requestState`. Default 10 min. */
    uint32_t max_input_rounds;       /**< Multi round-trip retries per request. Default 8. */
    uint32_t max_input_requests;     /**< `inputRequests` per result. Default 16. */
    size_t max_state_bytes;          /**< Handler state per request. Default 16 KiB. */
    /** Fills @p buf with cryptographically secure random bytes. NULL: the OS CSPRNG. */
    mcp_status (*random_fn)(void *user, void *buf, size_t len);
    /** Wall-clock milliseconds since the Unix epoch. NULL: the OS clock. */
    uint64_t (*now_ms_fn)(void *user);
    void *platform_user; /**< Passed to @ref random_fn and @ref now_ms_fn. */
    /**
     * Lists whose changes are announced (::mcp_list bits): declares
     * `listChanged` for them, keeps their capability even while empty, and
     * enables `subscriptions/listen`.
     */
    unsigned list_changed;
    /** Declares `resources.subscribe`: clients may watch resources for updates. */
    bool resource_updates;
    /**
     * Decides whether the caller may watch @p uri, for `resources/subscribe`
     * and for each URI of a `subscriptions/listen` filter. @p principal and
     * @p scopes are those of the request (empty without authorization).
     * Return false to refuse: `resources/subscribe` gets the same error as
     * an unknown resource, and a listen filter leaves the URI out of what it
     * acknowledges. Refuse unknown and forbidden URIs alike, so a refusal
     * does not tell the client which resources exist. Called on the
     * dispatching thread; must not call back into the server. NULL: every
     * URI is accepted, including resources not added yet.
     */
    bool (*subscribe_check)(void *user, mcp_str uri, mcp_str principal, mcp_str scopes);
    void *subscribe_user; /**< Passed to @ref subscribe_check. */
    /**
     * Enables the Tasks extension with these settings, copied by create:
     * `server/discover` declares it, and `tasks/get`, `tasks/update` and
     * `tasks/cancel` are served. NULL: no tasks.
     */
    const mcp_task_options *tasks;
    /**
     * Reports the first use of each deprecated protocol feature: the
     * `logging` option (at create), and handlers that ask the client for
     * sampling or roots. NULL: not reported.
     */
    mcp_deprecation_fn on_deprecation;
    void *deprecation_user; /**< Passed to @ref on_deprecation. */
} mcp_server_options;

/** Initializes an ::mcp_server_options with its defaults. */
#ifdef __cplusplus
#  define MCP_SERVER_OPTIONS_INIT                                                                  \
      {(uint32_t)sizeof(mcp_server_options),                                                       \
       NULL,                                                                                       \
       {{NULL, 0}, {NULL, 0}, {NULL, 0}, {NULL, 0}, {NULL, 0}, {NULL, 0}},                         \
       {NULL, 0},                                                                                  \
       NULL,                                                                                       \
       0,                                                                                          \
       NULL,                                                                                       \
       100,                                                                                        \
       {0, MCP_CACHE_PRIVATE},                                                                     \
       {0, MCP_CACHE_PRIVATE},                                                                     \
       false,                                                                                      \
       false,                                                                                      \
       NULL,                                                                                       \
       0,                                                                                          \
       600000u,                                                                                    \
       8u,                                                                                         \
       16u,                                                                                        \
       (size_t)16 * 1024,                                                                          \
       NULL,                                                                                       \
       NULL,                                                                                       \
       NULL,                                                                                       \
       0u,                                                                                         \
       false,                                                                                      \
       NULL,                                                                                       \
       NULL,                                                                                       \
       NULL,                                                                                       \
       NULL,                                                                                       \
       NULL}
#else
/* Designated, so that the deprecated `logging` member is not named. */
#  define MCP_SERVER_OPTIONS_INIT                                                                  \
      {.struct_size = (uint32_t)sizeof(mcp_server_options),                                        \
       .page_size = 100,                                                                           \
       .state_ttl_ms = 600000u,                                                                    \
       .max_input_rounds = 8u,                                                                     \
       .max_input_requests = 16u,                                                                  \
       .max_state_bytes = (size_t)16 * 1024}
#endif

/**
 * Creates a server. Register its tools, resources and prompts, then call
 * mcp_server_start(). On success *out is owned by the caller: destroy it with
 * mcp_server_destroy().
 */
MCP_NODISCARD MCP_API mcp_status mcp_server_create(const mcp_server_options *options,
                                                   mcp_server **out);

/** Destroys the server. Every dispatched request must have completed. NULL is a no-op. */
MCP_API void mcp_server_destroy(mcp_server *srv);

/** Starts serving. Required before mcp_server_dispatch(). */
MCP_NODISCARD MCP_API mcp_status mcp_server_start(mcp_server *srv);

/* ------------------------------------------------------------------------- */
/* Registry                                                                  */
/* ------------------------------------------------------------------------- */

/**
 * A request handler. Return:
 *  - #MCP_OK: the result built through @p call is sent;
 *  - #MCP_INPUT_REQUIRED: an `InputRequiredResult` is sent with the input
 *    requests and state recorded through @p call (tools, resources, prompts).
 *    In a session the engine sends the input requests to the client instead
 *    and calls the handler again with the responses and the state;
 *  - #MCP_PENDING: the handler took ownership of @p call and will finish it
 *    with mcp_call_complete(), possibly from another thread;
 *  - anything else: an error is sent. It is the error recorded with
 *    mcp_call_fail() if any, a `-32021` error if a capability check failed,
 *    else `-32603` (Internal error).
 */
typedef mcp_status (*mcp_handler_fn)(mcp_call *call, void *user);

/** Tri-state hint; zero-initialised means "not set". */
typedef enum mcp_hint { MCP_HINT_UNSET = 0, MCP_HINT_FALSE = 1, MCP_HINT_TRUE = 2 } mcp_hint;

/** Hints about a tool's behavior (`ToolAnnotations`). Clients must not rely on them. */
typedef struct mcp_tool_annotations {
    mcp_str title;        /**< Display name. Optional. */
    mcp_hint read_only;   /**< `readOnlyHint`: does not modify its environment. */
    mcp_hint destructive; /**< `destructiveHint`: may delete or overwrite. */
    mcp_hint idempotent;  /**< `idempotentHint`: repeating a call has no further effect. */
    mcp_hint open_world;  /**< `openWorldHint`: reaches outside entities, such as the web. */
} mcp_tool_annotations;

/** Whether a tool may run as a task (see mcp_call_create_task()). */
typedef enum mcp_task_support {
    MCP_TASK_FORBIDDEN = 0, /**< Never: mcp_call_create_task() is refused. */
    MCP_TASK_OPTIONAL = 1,  /**< When the request allows it (mcp_call_tasks_available()). */
    /**
     * Only as a task: a request whose client did not declare the extension
     * is refused with `-32021` before the handler runs.
     */
    MCP_TASK_REQUIRED = 2
} mcp_task_support;

/**
 * A tool. JSON-valued fields are JSON text, validated and copied when the
 * tool is added. Names: 1-128 characters of `A-Z a-z 0-9 _ - .`, unique.
 */
typedef struct mcp_tool_def {
    uint32_t struct_size;  /**< sizeof(mcp_tool_def); set by the INIT macro. */
    mcp_str name;          /**< Required. */
    mcp_str title;         /**< Optional. */
    mcp_str description;   /**< Optional. */
    mcp_str input_schema;  /**< JSON Schema object with `"type":"object"`. Empty: no arguments. */
    mcp_str output_schema; /**< Optional JSON Schema object for `structuredContent`. */
    mcp_tool_annotations annotations; /**< Optional hints. */
    mcp_str icons;                    /**< Optional JSON array of `Icon`. */
    mcp_str meta;                     /**< Optional JSON object, sent as `_meta`. */
    mcp_handler_fn fn;                /**< Required: runs each `tools/call`. */
    void *user;                       /**< Passed to @ref fn. */
    mcp_task_support
        task_support; /**< Default #MCP_TASK_FORBIDDEN. Needs mcp_server_options.tasks. */
} mcp_tool_def;

/** Initializes an ::mcp_tool_def with its defaults. */
#define MCP_TOOL_DEF_INIT MCP_STRUCT_INIT(mcp_tool_def)

/** A static resource. */
typedef struct mcp_resource_def {
    uint32_t struct_size; /**< sizeof(mcp_resource_def); set by the INIT macro. */
    mcp_str uri;          /**< Required, unique. */
    mcp_str name;         /**< Required. */
    mcp_str title;        /**< Optional display name. */
    mcp_str description;  /**< Optional. */
    mcp_str mime_type;    /**< Optional. */
    int64_t size;         /**< Size in bytes, or -1 if unknown. */
    mcp_str annotations;  /**< Optional JSON object (`Annotations`). */
    mcp_str icons;        /**< Optional JSON array of `Icon`. */
    mcp_str meta;         /**< Optional JSON object. */
    mcp_cache_hint cache; /**< Hint for reads, if @ref has_cache. */
    bool has_cache;       /**< false: the server's `list_cache`. */
    mcp_handler_fn fn;    /**< Required: runs each `resources/read`. */
    void *user;           /**< Passed to @ref fn. */
} mcp_resource_def;

/** Initializes an ::mcp_resource_def with its defaults. */
#define MCP_RESOURCE_DEF_INIT MCP_STRUCT_INIT1(mcp_resource_def, size, -1)

/** A resource template (RFC 6570). Reads of matching URIs go to its handler. */
typedef struct mcp_resource_template_def {
    uint32_t struct_size; /**< sizeof(mcp_resource_template_def); set by the INIT macro. */
    mcp_str uri_template; /**< Required, unique. The explode modifier is not supported. */
    mcp_str name;         /**< Required. */
    mcp_str title;        /**< Optional display name. */
    mcp_str description;  /**< Optional. */
    mcp_str mime_type;    /**< Optional; the type of every matching resource. */
    mcp_str annotations;  /**< Optional JSON object (`Annotations`). */
    mcp_str icons;        /**< Optional JSON array of `Icon`. */
    mcp_str meta;         /**< Optional JSON object. */
    mcp_cache_hint cache; /**< Hint for reads, if @ref has_cache. */
    bool has_cache;       /**< false: the server's `list_cache`. */
    mcp_handler_fn fn;    /**< Required: runs each `resources/read` of a matching URI. */
    void *user;           /**< Passed to @ref fn. */
} mcp_resource_template_def;

/** Initializes an ::mcp_resource_template_def with its defaults. */
#define MCP_RESOURCE_TEMPLATE_DEF_INIT MCP_STRUCT_INIT(mcp_resource_template_def)

/** One argument of a prompt. */
typedef struct mcp_prompt_arg {
    mcp_str name;        /**< Required. */
    mcp_str title;       /**< Optional display name. */
    mcp_str description; /**< Optional. */
    bool required;       /**< The engine rejects a `prompts/get` that omits it (-32602). */
} mcp_prompt_arg;

/** A prompt template. */
typedef struct mcp_prompt_def {
    uint32_t struct_size;       /**< sizeof(mcp_prompt_def); set by the INIT macro. */
    mcp_str name;               /**< Required, unique. */
    mcp_str title;              /**< Optional display name. */
    mcp_str description;        /**< Optional. */
    const mcp_prompt_arg *args; /**< Its arguments. Copied. */
    size_t arg_count;           /**< Number of entries in `args`. */
    mcp_str icons;              /**< Optional JSON array of `Icon`. */
    mcp_str meta;               /**< Optional JSON object. */
    mcp_handler_fn fn;          /**< Required: runs each `prompts/get`. */
    void *user;                 /**< Passed to @ref fn. */
} mcp_prompt_def;

/** Initializes an ::mcp_prompt_def with its defaults. */
#define MCP_PROMPT_DEF_INIT MCP_STRUCT_INIT(mcp_prompt_def)

/**
 * @name Registration
 * Add a tool, resource, resource template or prompt. The definition is
 * validated and copied. #MCP_ERR_DUPLICATE_KEY if one with the same key
 * (name, URI or URI template) exists. May be called before or after
 * mcp_server_start(), from any thread.
 * @{
 */
/** Adds a tool. */
MCP_NODISCARD MCP_API mcp_status mcp_server_add_tool(mcp_server *srv, const mcp_tool_def *def);
/** Adds a static resource. */
MCP_NODISCARD MCP_API mcp_status mcp_server_add_resource(mcp_server *srv,
                                                         const mcp_resource_def *def);
/** Adds a resource template. */
MCP_NODISCARD MCP_API mcp_status
mcp_server_add_resource_template(mcp_server *srv, const mcp_resource_template_def *def);
/** Adds a prompt. */
MCP_NODISCARD MCP_API mcp_status mcp_server_add_prompt(mcp_server *srv, const mcp_prompt_def *def);
/** @} */
/** Handles `completion/complete` and declares the `completions` capability. */
MCP_NODISCARD MCP_API mcp_status mcp_server_set_completion(mcp_server *srv, mcp_handler_fn fn,
                                                           void *user);

/**
 * @name Removal
 * Remove a tool, resource, resource template or prompt by its key (name, URI
 * or URI template). #MCP_ERR_NOT_FOUND if there is none. Like the add
 * functions, they may be called before or after mcp_server_start(), from any
 * thread; requests already running finish with the entry they started with.
 * @{
 */
/** Removes the tool @p name. */
MCP_NODISCARD MCP_API mcp_status mcp_server_remove_tool(mcp_server *srv, mcp_str name);
/** Removes the resource at @p uri. */
MCP_NODISCARD MCP_API mcp_status mcp_server_remove_resource(mcp_server *srv, mcp_str uri);
/** Removes the resource template @p uri_template. */
MCP_NODISCARD MCP_API mcp_status mcp_server_remove_resource_template(mcp_server *srv,
                                                                     mcp_str uri_template);
/** Removes the prompt @p name. */
MCP_NODISCARD MCP_API mcp_status mcp_server_remove_prompt(mcp_server *srv, mcp_str name);
/** @} */

/* ------------------------------------------------------------------------- */
/* Dispatch                                                                  */
/* ------------------------------------------------------------------------- */

/** Set on the message that ends an exchange: the response to a request. */
#define MCP_SINK_FINAL 1u
/**
 * Set with #MCP_SINK_FINAL on an error response that rejects the request as
 * malformed or unsupported (`-32700`, `-32600`, `-32020`, `-32021`, `-32022`,
 * or `-32602` for invalid request metadata). HTTP transports answer
 * `400 Bad Request`.
 */
#define MCP_SINK_REJECTED 2u
/** Set with #MCP_SINK_FINAL on a `-32601` (Method not found) error. HTTP: `404 Not Found`. */
#define MCP_SINK_NOT_FOUND 4u

/**
 * Where the engine sends the messages of one exchange (one inbound message).
 * Copied by value at dispatch; @ref ctx must stay valid until @ref done runs.
 * For a request, zero or more notifications (progress, log) precede exactly
 * one response flagged #MCP_SINK_FINAL, unless the request was cancelled, in
 * which case nothing more is sent. Notifications and responses from the
 * client produce no messages. A batch is one exchange: its responses come
 * together, as one array flagged #MCP_SINK_FINAL. Deferred requests send
 * from the thread that calls mcp_call_complete(), so a sink shared across
 * exchanges must be thread-safe.
 */
typedef struct mcp_sink {
    /** One serialized JSON-RPC message or array of responses, without a trailing newline. */
    mcp_status (*send)(void *ctx, mcp_str message, unsigned flags);
    /** The exchange is over; no further calls for it. Optional. */
    void (*done)(void *ctx);
    void *ctx; /**< Passed to @ref send and @ref done. */
} mcp_sink;

/** One inbound message and the facts the transport knows about it. */
typedef struct mcp_inbound {
    uint32_t struct_size; /**< sizeof(mcp_inbound); set by the INIT macro. */
    /**
     * One complete JSON-RPC message. In a session of 2025-03-26, the only
     * revision with batches, it may be an array of 1 to 100 of them. Their
     * handlers start in order, and the responses wait for the last one.
     */
    mcp_str message;
    mcp_str principal; /**< Authenticated caller id, bound into `requestState`. Empty: none. */
    /**
     * Scope of request ids for `notifications/cancelled`, and of
     * subscriptions: destroying it cancels both. NULL: none.
     */
    mcp_conn *conn;
    /**
     * True if the message arrived as a Streamable HTTP POST. The engine then
     * enforces the request metadata rules on #headers: `MCP-Protocol-Version`,
     * `Mcp-Method`, `Mcp-Name` and the `Mcp-Param-*` headers of a tool's
     * `x-mcp-header` parameters must be present and match the body, else
     * `-32020` (HeaderMismatch).
     */
    bool http;
    const mcp_header *headers; /**< The request's header fields. */
    size_t header_count;       /**< Number of entries in `headers`. */
    /**
     * The session of a session-based revision the message belongs to, or one
     * that `initialize` may activate. NULL: the transport has no sessions, and
     * `initialize` is answered with -32601. Messages on a session that is not
     * active are handled as stateless requests.
     */
    mcp_session *session;
    /**
     * Scopes granted to the caller, space-separated (see mcp_call_has_scope()).
     * Set by the HTTP adapter when authorization is configured.
     */
    mcp_str scopes;
} mcp_inbound;

/** Initializes an ::mcp_inbound with its defaults. */
#define MCP_INBOUND_INIT MCP_STRUCT_INIT(mcp_inbound)

/**
 * Processes one inbound message. Returns #MCP_OK if the exchange finished
 * (`done` has run), #MCP_PENDING if a handler deferred (`done` runs later),
 * or an error (nothing sent, `done` not called): #MCP_ERR_INVALID_ARGUMENT,
 * or #MCP_ERR_NO_MEMORY if not even an error response could be allocated.
 * Protocol violations by the peer are answered on the wire, not returned.
 * Thread-safe after mcp_server_start().
 */
MCP_NODISCARD MCP_API mcp_status mcp_server_dispatch(mcp_server *srv, const mcp_inbound *in,
                                                     const mcp_sink *sink);

/**
 * A connection: the scope of request ids for `notifications/cancelled`.
 * Create one per stdio session or socket. Destroying it cancels its in-flight
 * requests; its memory is released when the last of them completes.
 */
MCP_NODISCARD MCP_API mcp_status mcp_conn_create(mcp_server *srv, mcp_conn **out);
/** Destroys the connection, cancelling its in-flight requests. NULL does nothing. */
MCP_API void mcp_conn_destroy(mcp_conn *conn);
/** Cancels every in-flight request of the connection and ends its subscriptions. */
MCP_API void mcp_conn_cancel_all(mcp_conn *conn);
/** Ends the connection's subscriptions with their final response (graceful shutdown). */
MCP_API void mcp_conn_end_subscriptions(mcp_conn *conn);
/** Number of requests dispatched on the connection that have not completed. */
MCP_API size_t mcp_conn_inflight(const mcp_conn *conn);

/* ------------------------------------------------------------------------- */
/* Sessions of session-based revisions (2025-11-25 and earlier)              */
/* ------------------------------------------------------------------------- */

/*
 * A transport creates one session per stdio connection, or per HTTP session
 * (`Mcp-Session-Id`), and passes it with every inbound message. `initialize`
 * activates it: from then on its requests use the negotiated version and
 * capabilities, `logging/setLevel` and `resources/subscribe` work, and
 * server-to-client requests of its calls are sent on the calls' sinks. Outside
 * HTTP, `ping` is answered before `initialize` too.
 * Responses from the client must be dispatched on the same session.
 */

/** Creates an inactive session. */
MCP_NODISCARD MCP_API mcp_status mcp_session_create(mcp_server *srv, mcp_session **out);
/**
 * Ends the session: cancels its calls (those waiting for client responses end
 * at once) and drops its subscriptions and its sink, as mcp_session_set_sink()
 * does. Its memory is released when the last of its calls completes. NULL is
 * a no-op.
 */
MCP_API void mcp_session_destroy(mcp_session *session);
/**
 * Sets the channel for messages that belong to no request: list_changed and
 * `resources/updated` notifications (stdio output, an HTTP GET stream). Only
 * `send` is used, with flags 0, possibly from several threads at once. NULL
 * clears it. Waits for calls of the previous sink in progress, without
 * sleeping; once this returns, it is not called again. Do not call this from
 * `send`.
 */
MCP_API void mcp_session_set_sink(mcp_session *session, const mcp_sink *sink);
/** True once `initialize` has activated the session. */
MCP_API bool mcp_session_is_active(const mcp_session *session);
/**
 * Random identifier (32 hex digits, chosen at creation): the HTTP
 * `Mcp-Session-Id`. Empty until the session is active.
 */
MCP_API mcp_str mcp_session_id(const mcp_session *session);
/** The negotiated protocol version; empty until active. */
MCP_API mcp_str mcp_session_protocol_version(const mcp_session *session);

/* ------------------------------------------------------------------------- */
/* Subscriptions (`subscriptions/listen`)                                    */
/* ------------------------------------------------------------------------- */

/** Lists, as bits of mcp_server_options.list_changed. */
typedef enum mcp_list {
    MCP_LIST_TOOLS = 1u << 0,
    MCP_LIST_PROMPTS = 1u << 1,
    MCP_LIST_RESOURCES = 1u << 2 /**< Resources and resource templates. */
} mcp_list;

/*
 * A `subscriptions/listen` request is an exchange that stays open: its sink
 * receives the acknowledgement, then the notifications its filter selects,
 * until the subscription ends. It ends when its connection is destroyed or
 * cancels it (no further message), or when mcp_server_end_subscriptions()
 * closes it gracefully (a final response). Either way `done` runs last.
 * Notifications are sent synchronously from the thread that calls the
 * functions below, so the sink must be thread-safe: several threads may call
 * it at once. While one of them sends, ending the subscription does not wait
 * for it; that thread then sends the final response and calls `done`.
 */

/**
 * Sends `notifications/{tools,prompts,resources}/list_changed` for the
 * ::mcp_list bits in @p lists to every subscription that asked for them, and
 * to every session with a sink if the list's `listChanged` is declared.
 * Adding or removing entries after mcp_server_start() calls this itself.
 */
MCP_API mcp_status mcp_server_notify_list_changed(mcp_server *srv, unsigned lists);
/**
 * Sends `notifications/resources/updated` to every subscription watching
 * @p uri, and to every session that subscribed to it with `resources/subscribe`.
 */
MCP_NODISCARD MCP_API mcp_status mcp_server_notify_resource_updated(mcp_server *srv, mcp_str uri);
/** Ends every subscription with its final response (for shutdown). */
MCP_API void mcp_server_end_subscriptions(mcp_server *srv);
/** Number of subscriptions that have not ended. */
MCP_API size_t mcp_server_subscription_count(mcp_server *srv);

/* ------------------------------------------------------------------------- */
/* Tasks (`io.modelcontextprotocol/tasks`)                                    */
/* ------------------------------------------------------------------------- */

/*
 * A tool handler may answer a `tools/call` with a task instead of a result:
 * mcp_call_create_task() sends a `CreateTaskResult` at once, and the call
 * then runs on as the task. What the handler finally returns (directly or
 * through mcp_call_complete(), usually from a worker thread) settles it:
 *  - #MCP_OK: `completed`, with the result built through the call (a tool
 *    error, mcp_call_set_tool_error(), is a completed task too);
 *  - #MCP_INPUT_REQUIRED: `input_required`, with the input requests; the
 *    client answers them with `tasks/update`, and once all are answered the
 *    handler runs again with the responses and its state, as in a multi
 *    round-trip request (mcp_call_round() counts these rounds);
 *  - an error (mcp_call_fail(), or any other status): `failed`, with the
 *    JSON-RPC error the request would have been answered with.
 * The client polls with `tasks/get` and may send `tasks/cancel`, which ends
 * the task as `cancelled` at once; the handler sees mcp_call_is_cancelled()
 * and its result is dropped. Progress and log notifications of a task are
 * not sent. Each task is bound to the principal that created it.
 */

/**
 * Cancels every unfinished task (for shutdown): handlers still working see
 * mcp_call_is_cancelled(), and tasks waiting for input end at once. Wait for
 * the handlers to complete their calls before mcp_server_destroy().
 */
MCP_API void mcp_server_cancel_tasks(mcp_server *srv);
/** Number of tasks held (any status). */
MCP_API size_t mcp_server_task_count(mcp_server *srv);

/* ------------------------------------------------------------------------- */
/* Calls: reading the request                                                */
/* ------------------------------------------------------------------------- */

/** What a call answers. */
typedef enum mcp_call_kind {
    MCP_CALL_NONE = 0,      /**< Not a call (a NULL argument). */
    MCP_CALL_TOOL = 1,      /**< `tools/call` */
    MCP_CALL_RESOURCE = 2,  /**< `resources/read` */
    MCP_CALL_PROMPT = 3,    /**< `prompts/get` */
    MCP_CALL_COMPLETION = 4 /**< `completion/complete` */
} mcp_call_kind;

/** What @p call answers. */
MCP_API mcp_call_kind mcp_call_get_kind(const mcp_call *call);
/**
 * Tool or prompt name; resource URI. For a completion, the referenced prompt
 * name or resource template URI.
 */
MCP_API mcp_str mcp_call_name(const mcp_call *call);
/**
 * Tool `arguments`, prompt `arguments` (strings), or a completion's
 * `context.arguments`. NULL when absent.
 */
MCP_API const mcp_json *mcp_call_arguments(const mcp_call *call);
/** The raw request `params`. */
MCP_API const mcp_json *mcp_call_params(const mcp_call *call);
/** The protocol version of the request (or of its session). */
MCP_API mcp_str mcp_call_protocol_version(const mcp_call *call);
/** The capabilities the client declared, as JSON. NULL if absent. */
MCP_API const mcp_json *mcp_call_client_capabilities(const mcp_call *call);
/** `clientInfo` as sent (self-reported; never use it for security). NULL if absent. */
MCP_API const mcp_json *mcp_call_client_info(const mcp_call *call);
/** True if the client declared every capability in @p caps (::mcp_client_cap bits). */
MCP_API bool mcp_call_client_has(const mcp_call *call, unsigned caps);
/** The authenticated caller (::mcp_inbound.principal). Empty: none. */
MCP_API mcp_str mcp_call_principal(const mcp_call *call);
/** The scopes granted to the caller, space-separated. Empty without authorization. */
MCP_API mcp_str mcp_call_scopes(const mcp_call *call);
/** True if @p scope was granted to the caller (see mcp/auth.h). */
MCP_API bool mcp_call_has_scope(const mcp_call *call, mcp_str scope);
/**
 * The request's `_meta` object, NULL if absent: for extension keys. The
 * engine has already checked and applied the members it owns.
 */
MCP_API const mcp_json *mcp_call_meta(const mcp_call *call);
/**
 * The OpenTelemetry trace context of the request, to continue the caller's
 * trace. Values that are not strings or not valid W3C syntax are left out
 * (a tracestate goes with its traceparent), as W3C Trace Context asks of a
 * receiver; the request itself is not refused. The strings point into the
 * request and live as long as @p call. Returns true if a traceparent was
 * found.
 */
MCP_API bool mcp_call_trace_context(const mcp_call *call, mcp_trace_context *out);
/**
 * Percent-decoded value of a URI template variable of a resource read.
 * #MCP_ERR_NOT_FOUND if the variable is unknown or was not in the URI.
 */
MCP_NODISCARD MCP_API mcp_status mcp_call_uri_var(mcp_call *call, mcp_str name, mcp_str *out);
/** For completions: true if the reference is a prompt, false for a resource template. */
MCP_API bool mcp_call_completion_is_prompt(const mcp_call *call);
/** For completions: the argument being completed. */
MCP_API void mcp_call_completion_argument(const mcp_call *call, mcp_str *name, mcp_str *value);
/** True once the client cancelled the request. Stop work; the response is dropped. */
MCP_API bool mcp_call_is_cancelled(const mcp_call *call);
/** The builder for values passed to the mcp_call_* functions. */
MCP_API mcp_json_builder *mcp_call_builder(mcp_call *call);

/* ------------------------------------------------------------------------- */
/* Calls: notifications during the request                                    */
/* ------------------------------------------------------------------------- */

/**
 * Sends `notifications/progress` if the request carried a progress token
 * (otherwise does nothing). @p progress must increase on every call.
 * @p total < 0 means unknown. @p message may be empty.
 */
MCP_NODISCARD MCP_API mcp_status mcp_call_progress(mcp_call *call, double progress, double total,
                                                   mcp_str message);

/* Logging is a deprecated feature; these keep working during the deprecation window. */
/** True if a message at @p level would be sent (logging on, level requested). */
MCP_DEPRECATED(MCP__MSG_LOGGING)
MCP_API bool mcp_call_log_enabled(const mcp_call *call, mcp_log_level level);
/** Sends `notifications/message` if enabled. @p logger may be empty. */
MCP_DEPRECATED(MCP__MSG_LOGGING)
MCP_NODISCARD MCP_API mcp_status mcp_call_log(mcp_call *call, mcp_log_level level, mcp_str logger,
                                              mcp_json_mut *data);
/** Like mcp_call_log(), with @p text as the data. */
MCP_DEPRECATED(MCP__MSG_LOGGING)
MCP_NODISCARD MCP_API mcp_status mcp_call_log_text(mcp_call *call, mcp_log_level level,
                                                   mcp_str logger, mcp_str text);

/* ------------------------------------------------------------------------- */
/* Calls: building the result                                                 */
/* ------------------------------------------------------------------------- */

/* Tools (`CallToolResult`). */
/** Appends a content block (a JSON object from mcp_call_builder()). Tools only. */
MCP_NODISCARD MCP_API mcp_status mcp_call_add_content(mcp_call *call, mcp_json_mut *block);
/** Appends a text content block. Tools only. */
MCP_NODISCARD MCP_API mcp_status mcp_call_add_text(mcp_call *call, mcp_str text);
/**
 * Sets `structuredContent`. If the result has no content blocks, the engine
 * adds its serialization as a text block, as the specification recommends.
 */
MCP_NODISCARD MCP_API mcp_status mcp_call_set_structured(mcp_call *call, mcp_json_mut *value);
/** Marks a tool execution error (`isError: true`), reported to the model. */
MCP_NODISCARD MCP_API mcp_status mcp_call_set_tool_error(mcp_call *call, bool is_error);

/* Resources (`ReadResourceResult`). */
/** Appends text contents for @p uri. @p mime_type may be empty. */
MCP_NODISCARD MCP_API mcp_status mcp_call_add_resource_text(mcp_call *call, mcp_str uri,
                                                            mcp_str mime_type, mcp_str text);
/** Appends binary contents for @p uri, sent base64-encoded. @p mime_type may be empty. */
MCP_NODISCARD MCP_API mcp_status mcp_call_add_resource_blob(mcp_call *call, mcp_str uri,
                                                            mcp_str mime_type, const void *data,
                                                            size_t len);
/** Overrides the cache hint of this read. */
MCP_NODISCARD MCP_API mcp_status mcp_call_set_cache(mcp_call *call, mcp_cache_hint hint);

/* Prompts (`GetPromptResult`). */
/** Sets the result's `description`. */
MCP_NODISCARD MCP_API mcp_status mcp_call_set_description(mcp_call *call, mcp_str description);
/** Appends a message with one content block (a JSON object from mcp_call_builder()). */
MCP_NODISCARD MCP_API mcp_status mcp_call_add_message(mcp_call *call, mcp_role role,
                                                      mcp_json_mut *content_block);
/** Appends a message with one text content block. */
MCP_NODISCARD MCP_API mcp_status mcp_call_add_message_text(mcp_call *call, mcp_role role,
                                                           mcp_str text);

/* Completions (`CompleteResult`). At most 100 values are sent; more set `hasMore`. */
/** Appends a suggested value. */
MCP_NODISCARD MCP_API mcp_status mcp_call_add_completion(mcp_call *call, mcp_str value);
/** @p total < 0 omits `total`. */
MCP_NODISCARD MCP_API mcp_status mcp_call_set_completion_total(mcp_call *call, int64_t total,
                                                               bool has_more);

/**
 * Sets an extra member of the result object (for fields without a dedicated
 * setter). `resultType` and members the engine owns are refused. A `_meta`
 * object is merged with the engine's `serverInfo`.
 */
MCP_NODISCARD MCP_API mcp_status mcp_call_set_result_field(mcp_call *call, mcp_str key,
                                                           mcp_json_mut *value);

/**
 * Records a protocol error to send instead of a result. Returns
 * #MCP_ERR_PROTOCOL so a handler can `return mcp_call_fail(...)`.
 * Use tool errors (mcp_call_set_tool_error()) for failures the model can fix.
 */
MCP_API mcp_status mcp_call_fail(mcp_call *call, int64_t code, mcp_str message, mcp_json_mut *data);

/**
 * Checks that the client declared every capability in @p caps. If not,
 * records them for a `-32021` error (`-32602` on a 2025-11-25 or older
 * session) and returns #MCP_ERR_UNSUPPORTED.
 */
MCP_NODISCARD MCP_API mcp_status mcp_call_require(mcp_call *call, unsigned caps);

/* ------------------------------------------------------------------------- */
/* Calls: multi round-trip requests                                           */
/* ------------------------------------------------------------------------- */

/** The client's response to input request @p key on this retry, or NULL. */
MCP_API const mcp_json *mcp_call_input_response(const mcp_call *call, mcp_str key);

/**
 * Adds an input request (`elicitation/create`, `sampling/createMessage` or
 * `roots/list`) under @p key. Fails with #MCP_ERR_UNSUPPORTED, and records
 * the capability for a `-32021` error, if the client did not declare it.
 * Return #MCP_INPUT_REQUIRED from the handler to send the requests.
 */
MCP_NODISCARD MCP_API mcp_status mcp_call_request_input(mcp_call *call, mcp_str key, mcp_str method,
                                                        mcp_json_mut *params);
/** Form-mode elicitation: @p requested_schema is a flat object schema. */
MCP_NODISCARD MCP_API mcp_status mcp_call_request_elicitation(mcp_call *call, mcp_str key,
                                                              mcp_str message,
                                                              mcp_json_mut *requested_schema);

/**
 * Stores opaque bytes the handler gets back on the client's retry. The engine
 * seals them (XChaCha20-Poly1305) bound to the method, the request parameters,
 * the principal and an expiry; the client cannot read or alter them. A later
 * call replaces the bytes. ::MCP_ERR_LIMIT_EXCEEDED past
 * mcp_server_options.max_state_bytes leaves the earlier bytes in place.
 */
MCP_NODISCARD MCP_API mcp_status mcp_call_set_state(mcp_call *call, const void *data, size_t len);
/** The verified state from the previous round. False on the first round or if none was set. */
MCP_API bool mcp_call_state(const mcp_call *call, const void **data, size_t *len);
/** 0 for the first attempt, then 1, 2, ... for each retry that carried sealed state. */
MCP_API uint32_t mcp_call_round(const mcp_call *call);

/* ------------------------------------------------------------------------- */
/* Calls: tasks                                                               */
/* ------------------------------------------------------------------------- */

/**
 * True if this call may become a task: a `tools/call` of a stateless
 * revision, to a tool that allows tasks, on a server with
 * mcp_server_options.tasks, from a client that declared the extension in
 * this request's capabilities.
 */
MCP_API bool mcp_call_tasks_available(const mcp_call *call);

/**
 * Answers the request with a `CreateTaskResult` now and turns the call into
 * a task (see "Tasks" above). Call it from the handler, or later from any
 * thread while the handler's #MCP_PENDING call is still open; afterwards the
 * call is completed exactly as before, and its outcome settles the task.
 * Errors leave the call an ordinary request: #MCP_ERR_UNSUPPORTED if
 * mcp_call_tasks_available() is false, #MCP_ERR_LIMIT_EXCEEDED past
 * mcp_task_options.max_tasks or mcp_task_options.max_tasks_per_principal,
 * #MCP_ERR_CANCELLED if the request was cancelled, #MCP_ERR_INVALID_ARGUMENT
 * if the call is already a task.
 */
MCP_NODISCARD MCP_API mcp_status mcp_call_create_task(mcp_call *call);

/** The task's id, or empty if the call is not a task. */
MCP_API mcp_str mcp_call_task_id(const mcp_call *call);

/**
 * Sets the task's `statusMessage`, a description of its current state that
 * `tasks/get` returns (empty clears it). Callable from any thread until the
 * call completes. #MCP_ERR_INVALID_ARGUMENT if the call is not a task.
 */
MCP_NODISCARD MCP_API mcp_status mcp_call_set_task_message(mcp_call *call, mcp_str message);

/* ------------------------------------------------------------------------- */
/* Calls: asynchronous completion                                             */
/* ------------------------------------------------------------------------- */

/**
 * Finishes a call whose handler returned #MCP_PENDING, from any thread, with
 * the status the handler would have returned. The call is invalid afterwards.
 */
MCP_API void mcp_call_complete(mcp_call *call, mcp_status status);

MCP_END_DECLS

#endif /* MCP_SERVER_H */
