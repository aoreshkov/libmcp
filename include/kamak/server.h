/* SPDX-License-Identifier: Apache-2.0 */
/**
 * @file server.h
 * @brief MCP server engine (protocol revision 2026-07-28, with sessions of the
 *        2025-03-26 to 2025-11-25 revisions).
 *
 * The engine is sans-I/O: it never reads sockets, spawns threads or sleeps.
 * A transport hands it one inbound message at a time with
 * kamak_server_dispatch() and receives the outbound messages through an
 * ::kamak_sink. Built-in transports: stdio (kamak/stdio.h) and Streamable HTTP
 * (kamak/http.h).
 *
 * Lifecycle:
 *  1. kamak_server_create() with ::kamak_server_options.
 *  2. Register tools, resources, resource templates, prompts and an optional
 *     completion handler.
 *  3. kamak_server_start().
 *  4. kamak_server_dispatch() from any number of threads at once. Tools,
 *     resources, templates and prompts may still be added or removed; each
 *     change publishes a new snapshot of the lists, which requests already
 *     running keep seeing, and notifies `subscriptions/listen` streams.
 *  5. kamak_server_destroy() after every in-flight request has completed and
 *     every subscription has ended.
 *
 * Two eras share one set of handlers. A request of the stateless revision
 * (2026-07-28) carries everything in its `_meta` and is answered on its own.
 * A client of an earlier revision starts a ::kamak_session with `initialize`;
 * the engine then answers that session's requests with the capabilities it
 * negotiated, and turns #KAMAK_INPUT_REQUIRED into real `elicitation/create`,
 * `sampling/createMessage` and `roots/list` requests to the client, calling
 * the handler again with the responses.
 *
 * Handlers receive an ::kamak_call. Everything they read through it is borrowed
 * for the duration of the call; everything they build goes into the call's
 * JSON builder, so handlers never free anything.
 */
#ifndef KAMAK_SERVER_H
#define KAMAK_SERVER_H

#include "kamak/core.h"
#include "kamak/json.h"
#include "kamak/protocol.h"

KAMAK_BEGIN_DECLS

/** An MCP server engine: the registered tools, resources and prompts, and their handlers. */
typedef struct kamak_server kamak_server;
/** A connection: the scope of request ids for cancellation (see kamak_conn_create()). */
typedef struct kamak_conn kamak_conn;
/** A session of a session-based revision, started by `initialize`. */
typedef struct kamak_session kamak_session;
/** One request being handled: what the handler reads and where it builds the result. */
typedef struct kamak_call kamak_call;

/* ------------------------------------------------------------------------- */
/* Options                                                                   */
/* ------------------------------------------------------------------------- */

/** One key of the `requestState` key ring. */
typedef struct kamak_state_key {
    uint8_t id;      /**< Identifies the key inside sealed state; unique within the ring. */
    uint8_t key[32]; /**< XChaCha20-Poly1305 key. Keep secret; share across replicas. */
} kamak_state_key;

/**
 * Settings of the Tasks extension (`io.modelcontextprotocol/tasks`), see
 * kamak_call_create_task(). Tasks live in the server's memory: a client must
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
typedef struct kamak_task_options {
    uint32_t struct_size; /**< sizeof(kamak_task_options); set by the INIT macro. */
    /**
     * How long a task stays retrievable after its creation, in milliseconds
     * (`ttlMs`). It is then forgotten: `tasks/get` answers `-32602`, and a
     * handler still working on it sees kamak_call_is_cancelled(). 0: one hour.
     * Negative: no limit (`ttlMs: null`); only kamak_server_cancel_tasks() and
     * the server's destruction end such tasks.
     */
    int64_t ttl_ms;
    uint32_t poll_interval_ms; /**< Suggested polling interval (`pollIntervalMs`). 0: 1000. */
    /**
     * Tasks kept at once, finished or not, across all clients. When full,
     * kamak_call_create_task() fails with #KAMAK_ERR_LIMIT_EXCEEDED, unless the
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
} kamak_task_options;

/** Initializes an ::kamak_task_options with its defaults. */
#define KAMAK_TASK_OPTIONS_INIT KAMAK_STRUCT_INIT(kamak_task_options)

/** Options for kamak_server_create(). */
typedef struct kamak_server_options {
    uint32_t struct_size;             /**< sizeof(kamak_server_options); set by the INIT macro. */
    const kamak_allocator *allocator; /**< NULL: the C library. Must be thread-safe. */
    kamak_implementation info;        /**< Required: `name` and `version`. */
    kamak_str instructions;           /**< Optional guidance returned by `server/discover`. */
    /**
     * Supported protocol versions, preferred first (see
     * kamak_protocol_version_era()). The stateless ones answer `server/discover`;
     * the session-based ones are negotiated by `initialize`. An empty list of
     * either era turns that era off.
     */
    const kamak_str *versions;
    size_t version_count; /**< 0: 2026-07-28, 2025-11-25, 2025-06-18 and 2025-03-26. */
    /** Limits applied to every inbound message, copied by create. NULL: #KAMAK_JSON_LIMITS_INIT. */
    const kamak_json_limits *limits;
    size_t page_size;                /**< Items per list page. Default 100. */
    kamak_cache_hint discover_cache; /**< `ttlMs`/`cacheScope` of `server/discover`. */
    kamak_cache_hint list_cache;     /**< Default hint of list results and resource reads. */
    /** Declare the `logging` capability. Deprecated feature: log to stderr or use OpenTelemetry. */
    KAMAK_DEPRECATED_MEMBER(KAMAK__MSG_LOGGING)
    bool logging;
    bool omit_server_info;             /**< Do not add `serverInfo` to result `_meta`. */
    const kamak_state_key *state_keys; /**< Key ring; [0] seals. NULL: a random per-process key. */
    size_t state_key_count;            /**< Number of entries in @ref state_keys. */
    uint32_t state_ttl_ms;             /**< Lifetime of sealed `requestState`. Default 10 min. */
    uint32_t max_input_rounds;         /**< Multi round-trip retries per request. Default 8. */
    uint32_t max_input_requests;       /**< `inputRequests` per result. Default 16. */
    size_t max_state_bytes;            /**< Handler state per request. Default 16 KiB. */
    /** Fills @p buf with cryptographically secure random bytes. NULL: the OS CSPRNG. */
    kamak_status (*random_fn)(void *user, void *buf, size_t len);
    /** Wall-clock milliseconds since the Unix epoch. NULL: the OS clock. */
    uint64_t (*now_ms_fn)(void *user);
    void *platform_user; /**< Passed to @ref random_fn and @ref now_ms_fn. */
    /**
     * Lists whose changes are announced (::kamak_list bits): declares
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
    bool (*subscribe_check)(void *user, kamak_str uri, kamak_str principal, kamak_str scopes);
    void *subscribe_user; /**< Passed to @ref subscribe_check. */
    /**
     * Enables the Tasks extension with these settings, copied by create:
     * `server/discover` declares it, and `tasks/get`, `tasks/update` and
     * `tasks/cancel` are served. NULL: no tasks.
     */
    const kamak_task_options *tasks;
    /**
     * Reports the first use of each deprecated protocol feature: the
     * `logging` option (at create), and handlers that ask the client for
     * sampling or roots. NULL: not reported.
     */
    kamak_deprecation_fn on_deprecation;
    void *deprecation_user; /**< Passed to @ref on_deprecation. */
} kamak_server_options;

/** Initializes an ::kamak_server_options with its defaults. */
#ifdef __cplusplus
#  define KAMAK_SERVER_OPTIONS_INIT                                                                \
      {(uint32_t)sizeof(kamak_server_options),                                                     \
       NULL,                                                                                       \
       {{NULL, 0}, {NULL, 0}, {NULL, 0}, {NULL, 0}, {NULL, 0}, {NULL, 0}},                         \
       {NULL, 0},                                                                                  \
       NULL,                                                                                       \
       0,                                                                                          \
       NULL,                                                                                       \
       100,                                                                                        \
       {0, KAMAK_CACHE_PRIVATE},                                                                   \
       {0, KAMAK_CACHE_PRIVATE},                                                                   \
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
#  define KAMAK_SERVER_OPTIONS_INIT                                                                \
      {.struct_size = (uint32_t)sizeof(kamak_server_options),                                      \
       .page_size = 100,                                                                           \
       .state_ttl_ms = 600000u,                                                                    \
       .max_input_rounds = 8u,                                                                     \
       .max_input_requests = 16u,                                                                  \
       .max_state_bytes = (size_t)16 * 1024}
#endif

/**
 * Creates a server. Register its tools, resources and prompts, then call
 * kamak_server_start(). On success *out is owned by the caller: destroy it with
 * kamak_server_destroy().
 */
KAMAK_NODISCARD KAMAK_API kamak_status kamak_server_create(const kamak_server_options *options,
                                                           kamak_server **out);

/** Destroys the server. Every dispatched request must have completed. NULL is a no-op. */
KAMAK_API void kamak_server_destroy(kamak_server *srv);

/** Starts serving. Required before kamak_server_dispatch(). */
KAMAK_NODISCARD KAMAK_API kamak_status kamak_server_start(kamak_server *srv);

/* ------------------------------------------------------------------------- */
/* Registry                                                                  */
/* ------------------------------------------------------------------------- */

/**
 * A request handler. Return:
 *  - #KAMAK_OK: the result built through @p call is sent;
 *  - #KAMAK_INPUT_REQUIRED: an `InputRequiredResult` is sent with the input
 *    requests and state recorded through @p call (tools, resources, prompts).
 *    In a session the engine sends the input requests to the client instead
 *    and calls the handler again with the responses and the state;
 *  - #KAMAK_PENDING: the handler took ownership of @p call and will finish it
 *    with kamak_call_complete(), possibly from another thread;
 *  - anything else: an error is sent. It is the error recorded with
 *    kamak_call_fail() if any, a `-32021` error if a capability check failed,
 *    else `-32603` (Internal error).
 */
typedef kamak_status (*kamak_handler_fn)(kamak_call *call, void *user);

/** Tri-state hint; zero-initialised means "not set". */
typedef enum kamak_hint {
    KAMAK_HINT_UNSET = 0,
    KAMAK_HINT_FALSE = 1,
    KAMAK_HINT_TRUE = 2
} kamak_hint;

/** Hints about a tool's behavior (`ToolAnnotations`). Clients must not rely on them. */
typedef struct kamak_tool_annotations {
    kamak_str title;        /**< Display name. Optional. */
    kamak_hint read_only;   /**< `readOnlyHint`: does not modify its environment. */
    kamak_hint destructive; /**< `destructiveHint`: may delete or overwrite. */
    kamak_hint idempotent;  /**< `idempotentHint`: repeating a call has no further effect. */
    kamak_hint open_world;  /**< `openWorldHint`: reaches outside entities, such as the web. */
} kamak_tool_annotations;

/** Whether a tool may run as a task (see kamak_call_create_task()). */
typedef enum kamak_task_support {
    KAMAK_TASK_FORBIDDEN = 0, /**< Never: kamak_call_create_task() is refused. */
    KAMAK_TASK_OPTIONAL = 1,  /**< When the request allows it (kamak_call_tasks_available()). */
    /**
     * Only as a task: a request whose client did not declare the extension
     * is refused with `-32021` before the handler runs.
     */
    KAMAK_TASK_REQUIRED = 2
} kamak_task_support;

/**
 * A tool. JSON-valued fields are JSON text, validated and copied when the
 * tool is added. Names: 1-128 characters of `A-Z a-z 0-9 _ - .`, unique.
 */
typedef struct kamak_tool_def {
    uint32_t struct_size;    /**< sizeof(kamak_tool_def); set by the INIT macro. */
    kamak_str name;          /**< Required. */
    kamak_str title;         /**< Optional. */
    kamak_str description;   /**< Optional. */
    kamak_str input_schema;  /**< JSON Schema object with `"type":"object"`. Empty: no arguments. */
    kamak_str output_schema; /**< Optional JSON Schema object for `structuredContent`. */
    kamak_tool_annotations annotations; /**< Optional hints. */
    kamak_str icons;                    /**< Optional JSON array of `Icon`. */
    kamak_str meta;                     /**< Optional JSON object, sent as `_meta`. */
    kamak_handler_fn fn;                /**< Required: runs each `tools/call`. */
    void *user;                         /**< Passed to @ref fn. */
    kamak_task_support
        task_support; /**< Default #KAMAK_TASK_FORBIDDEN. Needs kamak_server_options.tasks. */
} kamak_tool_def;

/** Initializes an ::kamak_tool_def with its defaults. */
#define KAMAK_TOOL_DEF_INIT KAMAK_STRUCT_INIT(kamak_tool_def)

/** A static resource. */
typedef struct kamak_resource_def {
    uint32_t struct_size;   /**< sizeof(kamak_resource_def); set by the INIT macro. */
    kamak_str uri;          /**< Required, unique. */
    kamak_str name;         /**< Required. */
    kamak_str title;        /**< Optional display name. */
    kamak_str description;  /**< Optional. */
    kamak_str mime_type;    /**< Optional. */
    int64_t size;           /**< Size in bytes, or -1 if unknown. */
    kamak_str annotations;  /**< Optional JSON object (`Annotations`). */
    kamak_str icons;        /**< Optional JSON array of `Icon`. */
    kamak_str meta;         /**< Optional JSON object. */
    kamak_cache_hint cache; /**< Hint for reads, if @ref has_cache. */
    bool has_cache;         /**< false: the server's `list_cache`. */
    kamak_handler_fn fn;    /**< Required: runs each `resources/read`. */
    void *user;             /**< Passed to @ref fn. */
} kamak_resource_def;

/** Initializes an ::kamak_resource_def with its defaults. */
#define KAMAK_RESOURCE_DEF_INIT KAMAK_STRUCT_INIT1(kamak_resource_def, size, -1)

/** A resource template (RFC 6570). Reads of matching URIs go to its handler. */
typedef struct kamak_resource_template_def {
    uint32_t struct_size;   /**< sizeof(kamak_resource_template_def); set by the INIT macro. */
    kamak_str uri_template; /**< Required, unique. The explode modifier is not supported. */
    kamak_str name;         /**< Required. */
    kamak_str title;        /**< Optional display name. */
    kamak_str description;  /**< Optional. */
    kamak_str mime_type;    /**< Optional; the type of every matching resource. */
    kamak_str annotations;  /**< Optional JSON object (`Annotations`). */
    kamak_str icons;        /**< Optional JSON array of `Icon`. */
    kamak_str meta;         /**< Optional JSON object. */
    kamak_cache_hint cache; /**< Hint for reads, if @ref has_cache. */
    bool has_cache;         /**< false: the server's `list_cache`. */
    kamak_handler_fn fn;    /**< Required: runs each `resources/read` of a matching URI. */
    void *user;             /**< Passed to @ref fn. */
} kamak_resource_template_def;

/** Initializes an ::kamak_resource_template_def with its defaults. */
#define KAMAK_RESOURCE_TEMPLATE_DEF_INIT KAMAK_STRUCT_INIT(kamak_resource_template_def)

/** One argument of a prompt. */
typedef struct kamak_prompt_arg {
    kamak_str name;        /**< Required. */
    kamak_str title;       /**< Optional display name. */
    kamak_str description; /**< Optional. */
    bool required;         /**< The engine rejects a `prompts/get` that omits it (-32602). */
} kamak_prompt_arg;

/** A prompt template. */
typedef struct kamak_prompt_def {
    uint32_t struct_size;         /**< sizeof(kamak_prompt_def); set by the INIT macro. */
    kamak_str name;               /**< Required, unique. */
    kamak_str title;              /**< Optional display name. */
    kamak_str description;        /**< Optional. */
    const kamak_prompt_arg *args; /**< Its arguments. Copied. */
    size_t arg_count;             /**< Number of entries in `args`. */
    kamak_str icons;              /**< Optional JSON array of `Icon`. */
    kamak_str meta;               /**< Optional JSON object. */
    kamak_handler_fn fn;          /**< Required: runs each `prompts/get`. */
    void *user;                   /**< Passed to @ref fn. */
} kamak_prompt_def;

/** Initializes an ::kamak_prompt_def with its defaults. */
#define KAMAK_PROMPT_DEF_INIT KAMAK_STRUCT_INIT(kamak_prompt_def)

/**
 * @name Registration
 * Add a tool, resource, resource template or prompt. The definition is
 * validated and copied. #KAMAK_ERR_DUPLICATE_KEY if one with the same key
 * (name, URI or URI template) exists. May be called before or after
 * kamak_server_start(), from any thread.
 * @{
 */
/** Adds a tool. */
KAMAK_NODISCARD KAMAK_API kamak_status kamak_server_add_tool(kamak_server *srv,
                                                             const kamak_tool_def *def);
/** Adds a static resource. */
KAMAK_NODISCARD KAMAK_API kamak_status kamak_server_add_resource(kamak_server *srv,
                                                                 const kamak_resource_def *def);
/** Adds a resource template. */
KAMAK_NODISCARD KAMAK_API kamak_status
kamak_server_add_resource_template(kamak_server *srv, const kamak_resource_template_def *def);
/** Adds a prompt. */
KAMAK_NODISCARD KAMAK_API kamak_status kamak_server_add_prompt(kamak_server *srv,
                                                               const kamak_prompt_def *def);
/** @} */
/** Handles `completion/complete` and declares the `completions` capability. */
KAMAK_NODISCARD KAMAK_API kamak_status kamak_server_set_completion(kamak_server *srv,
                                                                   kamak_handler_fn fn, void *user);

/**
 * @name Removal
 * Remove a tool, resource, resource template or prompt by its key (name, URI
 * or URI template). #KAMAK_ERR_NOT_FOUND if there is none. Like the add
 * functions, they may be called before or after kamak_server_start(), from any
 * thread; requests already running finish with the entry they started with.
 * @{
 */
/** Removes the tool @p name. */
KAMAK_NODISCARD KAMAK_API kamak_status kamak_server_remove_tool(kamak_server *srv, kamak_str name);
/** Removes the resource at @p uri. */
KAMAK_NODISCARD KAMAK_API kamak_status kamak_server_remove_resource(kamak_server *srv,
                                                                    kamak_str uri);
/** Removes the resource template @p uri_template. */
KAMAK_NODISCARD KAMAK_API kamak_status
kamak_server_remove_resource_template(kamak_server *srv, kamak_str uri_template);
/** Removes the prompt @p name. */
KAMAK_NODISCARD KAMAK_API kamak_status kamak_server_remove_prompt(kamak_server *srv,
                                                                  kamak_str name);
/** @} */

/* ------------------------------------------------------------------------- */
/* Dispatch                                                                  */
/* ------------------------------------------------------------------------- */

/** Set on the message that ends an exchange: the response to a request. */
#define KAMAK_SINK_FINAL 1u
/**
 * Set with #KAMAK_SINK_FINAL on an error response that rejects the request as
 * malformed or unsupported (`-32700`, `-32600`, `-32020`, `-32021`, `-32022`,
 * or `-32602` for invalid request metadata). HTTP transports answer
 * `400 Bad Request`.
 */
#define KAMAK_SINK_REJECTED 2u
/** Set with #KAMAK_SINK_FINAL on a `-32601` (Method not found) error. HTTP: `404 Not Found`. */
#define KAMAK_SINK_NOT_FOUND 4u

/**
 * Where the engine sends the messages of one exchange (one inbound message).
 * Copied by value at dispatch; @ref ctx must stay valid until @ref done runs.
 * For a request, zero or more notifications (progress, log) precede exactly
 * one response flagged #KAMAK_SINK_FINAL, unless the request was cancelled, in
 * which case nothing more is sent. Notifications and responses from the
 * client produce no messages. A batch is one exchange: its responses come
 * together, as one array flagged #KAMAK_SINK_FINAL. Deferred requests send
 * from the thread that calls kamak_call_complete(), so a sink shared across
 * exchanges must be thread-safe.
 */
typedef struct kamak_sink {
    /** One serialized JSON-RPC message or array of responses, without a trailing newline. */
    kamak_status (*send)(void *ctx, kamak_str message, unsigned flags);
    /** The exchange is over; no further calls for it. Optional. */
    void (*done)(void *ctx);
    void *ctx; /**< Passed to @ref send and @ref done. */
} kamak_sink;

/** One inbound message and the facts the transport knows about it. */
typedef struct kamak_inbound {
    uint32_t struct_size; /**< sizeof(kamak_inbound); set by the INIT macro. */
    /**
     * One complete JSON-RPC message. In a session of 2025-03-26, the only
     * revision with batches, it may be an array of 1 to 100 of them. Their
     * handlers start in order, and the responses wait for the last one.
     */
    kamak_str message;
    kamak_str principal; /**< Authenticated caller id, bound into `requestState`. Empty: none. */
    /**
     * Scope of request ids for `notifications/cancelled`, and of
     * subscriptions: destroying it cancels both. NULL: none.
     */
    kamak_conn *conn;
    /**
     * True if the message arrived as a Streamable HTTP POST. The engine then
     * enforces the request metadata rules on #headers: `MCP-Protocol-Version`,
     * `Mcp-Method`, `Mcp-Name` and the `Mcp-Param-*` headers of a tool's
     * `x-mcp-header` parameters must be present and match the body, else
     * `-32020` (HeaderMismatch).
     */
    bool http;
    const kamak_header *headers; /**< The request's header fields. */
    size_t header_count;         /**< Number of entries in `headers`. */
    /**
     * The session of a session-based revision the message belongs to, or one
     * that `initialize` may activate. NULL: the transport has no sessions, and
     * `initialize` is answered with -32601. Messages on a session that is not
     * active are handled as stateless requests.
     */
    kamak_session *session;
    /**
     * Scopes granted to the caller, space-separated (see kamak_call_has_scope()).
     * Set by the HTTP adapter when authorization is configured.
     */
    kamak_str scopes;
} kamak_inbound;

/** Initializes an ::kamak_inbound with its defaults. */
#define KAMAK_INBOUND_INIT KAMAK_STRUCT_INIT(kamak_inbound)

/**
 * Processes one inbound message. Returns #KAMAK_OK if the exchange finished
 * (`done` has run), #KAMAK_PENDING if a handler deferred (`done` runs later),
 * or an error (nothing sent, `done` not called): #KAMAK_ERR_INVALID_ARGUMENT,
 * or #KAMAK_ERR_NO_MEMORY if not even an error response could be allocated.
 * Protocol violations by the peer are answered on the wire, not returned.
 * Thread-safe after kamak_server_start().
 */
KAMAK_NODISCARD KAMAK_API kamak_status kamak_server_dispatch(kamak_server *srv,
                                                             const kamak_inbound *in,
                                                             const kamak_sink *sink);

/**
 * A connection: the scope of request ids for `notifications/cancelled`.
 * Create one per stdio session or socket. Destroying it cancels its in-flight
 * requests; its memory is released when the last of them completes.
 */
KAMAK_NODISCARD KAMAK_API kamak_status kamak_conn_create(kamak_server *srv, kamak_conn **out);
/** Destroys the connection, cancelling its in-flight requests. NULL does nothing. */
KAMAK_API void kamak_conn_destroy(kamak_conn *conn);
/** Cancels every in-flight request of the connection and ends its subscriptions. */
KAMAK_API void kamak_conn_cancel_all(kamak_conn *conn);
/** Ends the connection's subscriptions with their final response (graceful shutdown). */
KAMAK_API void kamak_conn_end_subscriptions(kamak_conn *conn);
/** Number of requests dispatched on the connection that have not completed. */
KAMAK_API size_t kamak_conn_inflight(const kamak_conn *conn);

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
KAMAK_NODISCARD KAMAK_API kamak_status kamak_session_create(kamak_server *srv, kamak_session **out);
/**
 * Ends the session: cancels its calls (those waiting for client responses end
 * at once) and drops its subscriptions and its sink, as kamak_session_set_sink()
 * does. Its memory is released when the last of its calls completes. NULL is
 * a no-op.
 */
KAMAK_API void kamak_session_destroy(kamak_session *session);
/**
 * Sets the channel for messages that belong to no request: list_changed and
 * `resources/updated` notifications (stdio output, an HTTP GET stream). Only
 * `send` is used, with flags 0, possibly from several threads at once. NULL
 * clears it. Waits for calls of the previous sink in progress, without
 * sleeping; once this returns, it is not called again. Do not call this from
 * `send`.
 */
KAMAK_API void kamak_session_set_sink(kamak_session *session, const kamak_sink *sink);
/** True once `initialize` has activated the session. */
KAMAK_API bool kamak_session_is_active(const kamak_session *session);
/**
 * Random identifier (32 hex digits, chosen at creation): the HTTP
 * `Mcp-Session-Id`. Empty until the session is active.
 */
KAMAK_API kamak_str kamak_session_id(const kamak_session *session);
/** The negotiated protocol version; empty until active. */
KAMAK_API kamak_str kamak_session_protocol_version(const kamak_session *session);

/* ------------------------------------------------------------------------- */
/* Subscriptions (`subscriptions/listen`)                                    */
/* ------------------------------------------------------------------------- */

/** Lists, as bits of kamak_server_options.list_changed. */
typedef enum kamak_list {
    KAMAK_LIST_TOOLS = 1u << 0,
    KAMAK_LIST_PROMPTS = 1u << 1,
    KAMAK_LIST_RESOURCES = 1u << 2 /**< Resources and resource templates. */
} kamak_list;

/*
 * A `subscriptions/listen` request is an exchange that stays open: its sink
 * receives the acknowledgement, then the notifications its filter selects,
 * until the subscription ends. It ends when its connection is destroyed or
 * cancels it (no further message), or when kamak_server_end_subscriptions()
 * closes it gracefully (a final response). Either way `done` runs last.
 * Notifications are sent synchronously from the thread that calls the
 * functions below, so the sink must be thread-safe: several threads may call
 * it at once. While one of them sends, ending the subscription does not wait
 * for it; that thread then sends the final response and calls `done`.
 */

/**
 * Sends `notifications/{tools,prompts,resources}/list_changed` for the
 * ::kamak_list bits in @p lists to every subscription that asked for them, and
 * to every session with a sink if the list's `listChanged` is declared.
 * Adding or removing entries after kamak_server_start() calls this itself.
 */
KAMAK_API kamak_status kamak_server_notify_list_changed(kamak_server *srv, unsigned lists);
/**
 * Sends `notifications/resources/updated` to every subscription watching
 * @p uri, and to every session that subscribed to it with `resources/subscribe`.
 */
KAMAK_NODISCARD KAMAK_API kamak_status kamak_server_notify_resource_updated(kamak_server *srv,
                                                                            kamak_str uri);
/** Ends every subscription with its final response (for shutdown). */
KAMAK_API void kamak_server_end_subscriptions(kamak_server *srv);
/** Number of subscriptions that have not ended. */
KAMAK_API size_t kamak_server_subscription_count(kamak_server *srv);

/* ------------------------------------------------------------------------- */
/* Tasks (`io.modelcontextprotocol/tasks`)                                    */
/* ------------------------------------------------------------------------- */

/*
 * A tool handler may answer a `tools/call` with a task instead of a result:
 * kamak_call_create_task() sends a `CreateTaskResult` at once, and the call
 * then runs on as the task. What the handler finally returns (directly or
 * through kamak_call_complete(), usually from a worker thread) settles it:
 *  - #KAMAK_OK: `completed`, with the result built through the call (a tool
 *    error, kamak_call_set_tool_error(), is a completed task too);
 *  - #KAMAK_INPUT_REQUIRED: `input_required`, with the input requests; the
 *    client answers them with `tasks/update`, and once all are answered the
 *    handler runs again with the responses and its state, as in a multi
 *    round-trip request (kamak_call_round() counts these rounds);
 *  - an error (kamak_call_fail(), or any other status): `failed`, with the
 *    JSON-RPC error the request would have been answered with.
 * The client polls with `tasks/get` and may send `tasks/cancel`, which ends
 * the task as `cancelled` at once; the handler sees kamak_call_is_cancelled()
 * and its result is dropped. Progress and log notifications of a task are
 * not sent. Each task is bound to the principal that created it.
 */

/**
 * Cancels every unfinished task (for shutdown): handlers still working see
 * kamak_call_is_cancelled(), and tasks waiting for input end at once. Wait for
 * the handlers to complete their calls before kamak_server_destroy().
 */
KAMAK_API void kamak_server_cancel_tasks(kamak_server *srv);
/** Number of tasks held (any status). */
KAMAK_API size_t kamak_server_task_count(kamak_server *srv);

/* ------------------------------------------------------------------------- */
/* Calls: reading the request                                                */
/* ------------------------------------------------------------------------- */

/** What a call answers. */
typedef enum kamak_call_kind {
    KAMAK_CALL_NONE = 0,      /**< Not a call (a NULL argument). */
    KAMAK_CALL_TOOL = 1,      /**< `tools/call` */
    KAMAK_CALL_RESOURCE = 2,  /**< `resources/read` */
    KAMAK_CALL_PROMPT = 3,    /**< `prompts/get` */
    KAMAK_CALL_COMPLETION = 4 /**< `completion/complete` */
} kamak_call_kind;

/** What @p call answers. */
KAMAK_API kamak_call_kind kamak_call_get_kind(const kamak_call *call);
/**
 * Tool or prompt name; resource URI. For a completion, the referenced prompt
 * name or resource template URI.
 */
KAMAK_API kamak_str kamak_call_name(const kamak_call *call);
/**
 * Tool `arguments`, prompt `arguments` (strings), or a completion's
 * `context.arguments`. NULL when absent.
 */
KAMAK_API const kamak_json *kamak_call_arguments(const kamak_call *call);
/** The raw request `params`. */
KAMAK_API const kamak_json *kamak_call_params(const kamak_call *call);
/** The protocol version of the request (or of its session). */
KAMAK_API kamak_str kamak_call_protocol_version(const kamak_call *call);
/** The capabilities the client declared, as JSON. NULL if absent. */
KAMAK_API const kamak_json *kamak_call_client_capabilities(const kamak_call *call);
/** `clientInfo` as sent (self-reported; never use it for security). NULL if absent. */
KAMAK_API const kamak_json *kamak_call_client_info(const kamak_call *call);
/** True if the client declared every capability in @p caps (::kamak_client_cap bits). */
KAMAK_API bool kamak_call_client_has(const kamak_call *call, unsigned caps);
/** The authenticated caller (::kamak_inbound.principal). Empty: none. */
KAMAK_API kamak_str kamak_call_principal(const kamak_call *call);
/** The scopes granted to the caller, space-separated. Empty without authorization. */
KAMAK_API kamak_str kamak_call_scopes(const kamak_call *call);
/** True if @p scope was granted to the caller (see kamak/auth.h). */
KAMAK_API bool kamak_call_has_scope(const kamak_call *call, kamak_str scope);
/**
 * The request's `_meta` object, NULL if absent: for extension keys. The
 * engine has already checked and applied the members it owns.
 */
KAMAK_API const kamak_json *kamak_call_meta(const kamak_call *call);
/**
 * The OpenTelemetry trace context of the request, to continue the caller's
 * trace. Values that are not strings or not valid W3C syntax are left out
 * (a tracestate goes with its traceparent), as W3C Trace Context asks of a
 * receiver; the request itself is not refused. The strings point into the
 * request and live as long as @p call. Returns true if a traceparent was
 * found.
 */
KAMAK_API bool kamak_call_trace_context(const kamak_call *call, kamak_trace_context *out);
/**
 * Percent-decoded value of a URI template variable of a resource read.
 * #KAMAK_ERR_NOT_FOUND if the variable is unknown or was not in the URI.
 */
KAMAK_NODISCARD KAMAK_API kamak_status kamak_call_uri_var(kamak_call *call, kamak_str name,
                                                          kamak_str *out);
/** For completions: true if the reference is a prompt, false for a resource template. */
KAMAK_API bool kamak_call_completion_is_prompt(const kamak_call *call);
/** For completions: the argument being completed. */
KAMAK_API void kamak_call_completion_argument(const kamak_call *call, kamak_str *name,
                                              kamak_str *value);
/** True once the client cancelled the request. Stop work; the response is dropped. */
KAMAK_API bool kamak_call_is_cancelled(const kamak_call *call);
/** The builder for values passed to the kamak_call_* functions. */
KAMAK_API kamak_json_builder *kamak_call_builder(kamak_call *call);

/* ------------------------------------------------------------------------- */
/* Calls: notifications during the request                                    */
/* ------------------------------------------------------------------------- */

/**
 * Sends `notifications/progress` if the request carried a progress token
 * (otherwise does nothing). @p progress must increase on every call.
 * @p total < 0 means unknown. @p message may be empty.
 */
KAMAK_NODISCARD KAMAK_API kamak_status kamak_call_progress(kamak_call *call, double progress,
                                                           double total, kamak_str message);

/* Logging is a deprecated feature; these keep working during the deprecation window. */
/** True if a message at @p level would be sent (logging on, level requested). */
KAMAK_DEPRECATED(KAMAK__MSG_LOGGING)
KAMAK_API bool kamak_call_log_enabled(const kamak_call *call, kamak_log_level level);
/** Sends `notifications/message` if enabled. @p logger may be empty. */
KAMAK_DEPRECATED(KAMAK__MSG_LOGGING)
KAMAK_NODISCARD KAMAK_API kamak_status kamak_call_log(kamak_call *call, kamak_log_level level,
                                                      kamak_str logger, kamak_json_mut *data);
/** Like kamak_call_log(), with @p text as the data. */
KAMAK_DEPRECATED(KAMAK__MSG_LOGGING)
KAMAK_NODISCARD KAMAK_API kamak_status kamak_call_log_text(kamak_call *call, kamak_log_level level,
                                                           kamak_str logger, kamak_str text);

/* ------------------------------------------------------------------------- */
/* Calls: building the result                                                 */
/* ------------------------------------------------------------------------- */

/* Tools (`CallToolResult`). */
/** Appends a content block (a JSON object from kamak_call_builder()). Tools only. */
KAMAK_NODISCARD KAMAK_API kamak_status kamak_call_add_content(kamak_call *call,
                                                              kamak_json_mut *block);
/** Appends a text content block. Tools only. */
KAMAK_NODISCARD KAMAK_API kamak_status kamak_call_add_text(kamak_call *call, kamak_str text);
/**
 * Sets `structuredContent`. If the result has no content blocks, the engine
 * adds its serialization as a text block, as the specification recommends.
 */
KAMAK_NODISCARD KAMAK_API kamak_status kamak_call_set_structured(kamak_call *call,
                                                                 kamak_json_mut *value);
/** Marks a tool execution error (`isError: true`), reported to the model. */
KAMAK_NODISCARD KAMAK_API kamak_status kamak_call_set_tool_error(kamak_call *call, bool is_error);

/* Resources (`ReadResourceResult`). */
/** Appends text contents for @p uri. @p mime_type may be empty. */
KAMAK_NODISCARD KAMAK_API kamak_status kamak_call_add_resource_text(kamak_call *call, kamak_str uri,
                                                                    kamak_str mime_type,
                                                                    kamak_str text);
/** Appends binary contents for @p uri, sent base64-encoded. @p mime_type may be empty. */
KAMAK_NODISCARD KAMAK_API kamak_status kamak_call_add_resource_blob(kamak_call *call, kamak_str uri,
                                                                    kamak_str mime_type,
                                                                    const void *data, size_t len);
/** Overrides the cache hint of this read. */
KAMAK_NODISCARD KAMAK_API kamak_status kamak_call_set_cache(kamak_call *call,
                                                            kamak_cache_hint hint);

/* Prompts (`GetPromptResult`). */
/** Sets the result's `description`. */
KAMAK_NODISCARD KAMAK_API kamak_status kamak_call_set_description(kamak_call *call,
                                                                  kamak_str description);
/** Appends a message with one content block (a JSON object from kamak_call_builder()). */
KAMAK_NODISCARD KAMAK_API kamak_status kamak_call_add_message(kamak_call *call, kamak_role role,
                                                              kamak_json_mut *content_block);
/** Appends a message with one text content block. */
KAMAK_NODISCARD KAMAK_API kamak_status kamak_call_add_message_text(kamak_call *call,
                                                                   kamak_role role, kamak_str text);

/* Completions (`CompleteResult`). At most 100 values are sent; more set `hasMore`. */
/** Appends a suggested value. */
KAMAK_NODISCARD KAMAK_API kamak_status kamak_call_add_completion(kamak_call *call, kamak_str value);
/** @p total < 0 omits `total`. */
KAMAK_NODISCARD KAMAK_API kamak_status kamak_call_set_completion_total(kamak_call *call,
                                                                       int64_t total,
                                                                       bool has_more);

/**
 * Sets an extra member of the result object (for fields without a dedicated
 * setter). `resultType` and members the engine owns are refused. A `_meta`
 * object is merged with the engine's `serverInfo`.
 */
KAMAK_NODISCARD KAMAK_API kamak_status kamak_call_set_result_field(kamak_call *call, kamak_str key,
                                                                   kamak_json_mut *value);

/**
 * Records a protocol error to send instead of a result. Returns
 * #KAMAK_ERR_PROTOCOL so a handler can `return kamak_call_fail(...)`.
 * Use tool errors (kamak_call_set_tool_error()) for failures the model can fix.
 */
KAMAK_API kamak_status kamak_call_fail(kamak_call *call, int64_t code, kamak_str message,
                                       kamak_json_mut *data);

/**
 * Checks that the client declared every capability in @p caps. If not,
 * records them for a `-32021` error (`-32602` on a 2025-11-25 or older
 * session) and returns #KAMAK_ERR_UNSUPPORTED.
 */
KAMAK_NODISCARD KAMAK_API kamak_status kamak_call_require(kamak_call *call, unsigned caps);

/* ------------------------------------------------------------------------- */
/* Calls: multi round-trip requests                                           */
/* ------------------------------------------------------------------------- */

/** The client's response to input request @p key on this retry, or NULL. */
KAMAK_API const kamak_json *kamak_call_input_response(const kamak_call *call, kamak_str key);

/**
 * Adds an input request (`elicitation/create`, `sampling/createMessage` or
 * `roots/list`) under @p key. Fails with #KAMAK_ERR_UNSUPPORTED, and records
 * the capability for a `-32021` error, if the client did not declare it.
 * Return #KAMAK_INPUT_REQUIRED from the handler to send the requests.
 */
KAMAK_NODISCARD KAMAK_API kamak_status kamak_call_request_input(kamak_call *call, kamak_str key,
                                                                kamak_str method,
                                                                kamak_json_mut *params);
/** Form-mode elicitation: @p requested_schema is a flat object schema. */
KAMAK_NODISCARD KAMAK_API kamak_status kamak_call_request_elicitation(
    kamak_call *call, kamak_str key, kamak_str message, kamak_json_mut *requested_schema);

/**
 * Stores opaque bytes the handler gets back on the client's retry. The engine
 * seals them (XChaCha20-Poly1305) bound to the method, the request parameters,
 * the principal and an expiry; the client cannot read or alter them. A later
 * call replaces the bytes. ::KAMAK_ERR_LIMIT_EXCEEDED past
 * kamak_server_options.max_state_bytes leaves the earlier bytes in place.
 */
KAMAK_NODISCARD KAMAK_API kamak_status kamak_call_set_state(kamak_call *call, const void *data,
                                                            size_t len);
/** The verified state from the previous round. False on the first round or if none was set. */
KAMAK_API bool kamak_call_state(const kamak_call *call, const void **data, size_t *len);
/** 0 for the first attempt, then 1, 2, ... for each retry that carried sealed state. */
KAMAK_API uint32_t kamak_call_round(const kamak_call *call);

/* ------------------------------------------------------------------------- */
/* Calls: tasks                                                               */
/* ------------------------------------------------------------------------- */

/**
 * True if this call may become a task: a `tools/call` of a stateless
 * revision, to a tool that allows tasks, on a server with
 * kamak_server_options.tasks, from a client that declared the extension in
 * this request's capabilities.
 */
KAMAK_API bool kamak_call_tasks_available(const kamak_call *call);

/**
 * Answers the request with a `CreateTaskResult` now and turns the call into
 * a task (see "Tasks" above). Call it from the handler, or later from any
 * thread while the handler's #KAMAK_PENDING call is still open; afterwards the
 * call is completed exactly as before, and its outcome settles the task.
 * Errors leave the call an ordinary request: #KAMAK_ERR_UNSUPPORTED if
 * kamak_call_tasks_available() is false, #KAMAK_ERR_LIMIT_EXCEEDED past
 * kamak_task_options.max_tasks or kamak_task_options.max_tasks_per_principal,
 * #KAMAK_ERR_CANCELLED if the request was cancelled, #KAMAK_ERR_INVALID_ARGUMENT
 * if the call is already a task.
 */
KAMAK_NODISCARD KAMAK_API kamak_status kamak_call_create_task(kamak_call *call);

/** The task's id, or empty if the call is not a task. */
KAMAK_API kamak_str kamak_call_task_id(const kamak_call *call);

/**
 * Sets the task's `statusMessage`, a description of its current state that
 * `tasks/get` returns (empty clears it). Callable from any thread until the
 * call completes. #KAMAK_ERR_INVALID_ARGUMENT if the call is not a task.
 */
KAMAK_NODISCARD KAMAK_API kamak_status kamak_call_set_task_message(kamak_call *call,
                                                                   kamak_str message);

/* ------------------------------------------------------------------------- */
/* Calls: asynchronous completion                                             */
/* ------------------------------------------------------------------------- */

/**
 * Finishes a call whose handler returned #KAMAK_PENDING, from any thread, with
 * the status the handler would have returned. The call is invalid afterwards.
 */
KAMAK_API void kamak_call_complete(kamak_call *call, kamak_status status);

KAMAK_END_DECLS

#endif /* KAMAK_SERVER_H */
