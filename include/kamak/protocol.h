/* SPDX-License-Identifier: Apache-2.0 */
/**
 * @file protocol.h
 * @brief Protocol constants: versions, method and `_meta` names, error codes,
 *        log levels and cache scopes of the Model Context Protocol.
 */
#ifndef KAMAK_PROTOCOL_H
#define KAMAK_PROTOCOL_H

#include "kamak/core.h"

KAMAK_BEGIN_DECLS

/* ---- Protocol versions ---------------------------------------------------- */

#define KAMAK_PROTOCOL_2026_07_28 "2026-07-28" /**< Stateless, per-request `_meta` ("modern"). */
#define KAMAK_PROTOCOL_2025_11_25 "2025-11-25" /**< `initialize` handshake ("legacy"). */
#define KAMAK_PROTOCOL_2025_06_18 "2025-06-18" /**< Legacy. */
#define KAMAK_PROTOCOL_2025_03_26 "2025-03-26" /**< Legacy; the first with Streamable HTTP. */
/** Legacy, client only: servers on stdio or the deprecated HTTP+SSE transport. */
#define KAMAK_PROTOCOL_2024_11_05 "2024-11-05"
/** The newest revision this library implements. */
#define KAMAK_PROTOCOL_LATEST KAMAK_PROTOCOL_2026_07_28
/** The newest revision that uses the `initialize` handshake and sessions. */
#define KAMAK_PROTOCOL_LATEST_LEGACY KAMAK_PROTOCOL_2025_11_25

/**
 * Era of a protocol version this library implements: 1 for a stateless
 * revision (2026-07-28), 0 for a session-based revision that starts with
 * `initialize` (2025-03-26, 2025-06-18, 2025-11-25), -1 for an unknown one.
 */
KAMAK_API int kamak_protocol_version_era(kamak_str version);

/* ---- JSON-RPC and MCP error codes ------------------------------------------ */

/** JSON-RPC: the message is not valid JSON. */
#define KAMAK_RPC_PARSE_ERROR (-32700)
/** JSON-RPC: not a valid request object. */
#define KAMAK_RPC_INVALID_REQUEST (-32600)
/** JSON-RPC: unknown method. */
#define KAMAK_RPC_METHOD_NOT_FOUND (-32601)
/** JSON-RPC: invalid method parameters. */
#define KAMAK_RPC_INVALID_PARAMS (-32602)
/** JSON-RPC: internal error. */
#define KAMAK_RPC_INTERNAL_ERROR (-32603)
/** An HTTP header disagrees with the request body (2026-07-28). */
#define KAMAK_RPC_HEADER_MISMATCH (-32020)
/** The request needs a client capability that was not declared. */
#define KAMAK_RPC_MISSING_CLIENT_CAPABILITY (-32021)
/** The server does not support the requested protocol version. */
#define KAMAK_RPC_UNSUPPORTED_PROTOCOL_VERSION (-32022)
/** URLElicitationRequiredError (session-based revisions only, 2025-11-25). */
#define KAMAK_RPC_URL_ELICITATION_REQUIRED (-32042)

/* ---- Methods --------------------------------------------------------------- */

/** Request: the server's info, capabilities and versions. */
#define KAMAK_METHOD_SERVER_DISCOVER "server/discover"
/** Request: open a stream of change notifications. */
#define KAMAK_METHOD_SUBSCRIPTIONS_LISTEN "subscriptions/listen"
/** Request: list tools. */
#define KAMAK_METHOD_TOOLS_LIST "tools/list"
/** Request: call a tool. */
#define KAMAK_METHOD_TOOLS_CALL "tools/call"
/** Request: list resources. */
#define KAMAK_METHOD_RESOURCES_LIST "resources/list"
/** Request: read a resource. */
#define KAMAK_METHOD_RESOURCES_READ "resources/read"
/** Request: list resource templates. */
#define KAMAK_METHOD_RESOURCES_TEMPLATES_LIST "resources/templates/list"
/** Request: list prompts. */
#define KAMAK_METHOD_PROMPTS_LIST "prompts/list"
/** Request: get a prompt. */
#define KAMAK_METHOD_PROMPTS_GET "prompts/get"
/** Request: complete an argument value. */
#define KAMAK_METHOD_COMPLETION_COMPLETE "completion/complete"
/* Session-based revisions only (2025-11-25 and earlier). */
/** Request: start a session (session-based revisions only). */
#define KAMAK_METHOD_INITIALIZE "initialize"
/** Request: liveness check (session-based revisions only). */
#define KAMAK_METHOD_PING "ping"
/** Request: set the session's log level (session-based revisions only). */
#define KAMAK_METHOD_LOGGING_SET_LEVEL "logging/setLevel"
/** Request: watch a resource (session-based revisions only). */
#define KAMAK_METHOD_RESOURCES_SUBSCRIBE "resources/subscribe"
/** Request: stop watching a resource (session-based revisions only). */
#define KAMAK_METHOD_RESOURCES_UNSUBSCRIBE "resources/unsubscribe"

/* Tasks extension (io.modelcontextprotocol/tasks). */
/** Request: a task's status and result (Tasks extension). */
#define KAMAK_METHOD_TASKS_GET "tasks/get"
/** Request: answer a task's input requests (Tasks extension). */
#define KAMAK_METHOD_TASKS_UPDATE "tasks/update"
/** Request: cancel a task (Tasks extension). */
#define KAMAK_METHOD_TASKS_CANCEL "tasks/cancel"
/* Input requests, carried inside InputRequiredResult.inputRequests. */
/** Input request: ask the user for input. */
#define KAMAK_METHOD_ELICITATION_CREATE "elicitation/create"
/** Input request: ask the client's LLM for a message (deprecated feature). */
#define KAMAK_METHOD_SAMPLING_CREATE_MESSAGE "sampling/createMessage"
/** Input request: the client's roots (deprecated feature). */
#define KAMAK_METHOD_ROOTS_LIST "roots/list"
/* Notifications. */
/** Notification: a request was cancelled. */
#define KAMAK_NOTIFICATION_CANCELLED "notifications/cancelled"
/** Notification: progress of a request. */
#define KAMAK_NOTIFICATION_PROGRESS "notifications/progress"
/** Notification: a log message (deprecated feature). */
#define KAMAK_NOTIFICATION_MESSAGE "notifications/message"
/** Notification: the tool list changed. */
#define KAMAK_NOTIFICATION_TOOLS_LIST_CHANGED "notifications/tools/list_changed"
/** Notification: the prompt list changed. */
#define KAMAK_NOTIFICATION_PROMPTS_LIST_CHANGED "notifications/prompts/list_changed"
/** Notification: the resource list changed. */
#define KAMAK_NOTIFICATION_RESOURCES_LIST_CHANGED "notifications/resources/list_changed"
/** Notification: a watched resource changed. */
#define KAMAK_NOTIFICATION_RESOURCES_UPDATED "notifications/resources/updated"
/** Notification: a `subscriptions/listen` stream is open. */
#define KAMAK_NOTIFICATION_SUBSCRIPTIONS_ACKNOWLEDGED "notifications/subscriptions/acknowledged"
#define KAMAK_NOTIFICATION_TASKS "notifications/tasks" /**< Tasks extension. */
/* Session-based revisions only. */
/** Notification: the client finished `initialize` (session-based revisions only). */
#define KAMAK_NOTIFICATION_INITIALIZED "notifications/initialized"
/** Notification: the client's roots changed (session-based revisions only). */
#define KAMAK_NOTIFICATION_ROOTS_LIST_CHANGED "notifications/roots/list_changed"
/** A URL-mode elicitation finished (2025-11-25). */
#define KAMAK_NOTIFICATION_ELICITATION_COMPLETE "notifications/elicitation/complete"

/* ---- `_meta` keys ------------------------------------------------------------ */

/** `_meta` key: the request's protocol version. */
#define KAMAK_META_PROTOCOL_VERSION "io.modelcontextprotocol/protocolVersion"
/** `_meta` key: the client's capabilities. */
#define KAMAK_META_CLIENT_CAPABILITIES "io.modelcontextprotocol/clientCapabilities"
/** `_meta` key: the client's ::kamak_implementation. */
#define KAMAK_META_CLIENT_INFO "io.modelcontextprotocol/clientInfo"
/** `_meta` key: the lowest log level the client wants. */
#define KAMAK_META_LOG_LEVEL "io.modelcontextprotocol/logLevel"
/** `_meta` key: the server's ::kamak_implementation. */
#define KAMAK_META_SERVER_INFO "io.modelcontextprotocol/serverInfo"
/** `_meta` key: the `subscriptions/listen` stream a notification belongs to. */
#define KAMAK_META_SUBSCRIPTION_ID "io.modelcontextprotocol/subscriptionId"
/** `_meta` key: the token that progress notifications refer to. */
#define KAMAK_META_PROGRESS_TOKEN "progressToken"
#define KAMAK_META_TRACEPARENT "traceparent" /**< W3C Trace Context (OpenTelemetry). */
#define KAMAK_META_TRACESTATE "tracestate"   /**< W3C Trace Context (OpenTelemetry). */
#define KAMAK_META_BAGGAGE "baggage"         /**< W3C Baggage (OpenTelemetry). */

/* ---- Result types ------------------------------------------------------------ */

/** `resultType` of a final result. */
#define KAMAK_RESULT_TYPE_COMPLETE "complete"
/** `resultType` of an `InputRequiredResult`. */
#define KAMAK_RESULT_TYPE_INPUT_REQUIRED "input_required"
#define KAMAK_RESULT_TYPE_TASK "task" /**< `CreateTaskResult` (Tasks extension). */

/* ---- Extensions (keys of `capabilities.extensions`) --------------------------- */

/** The Tasks extension: durable task handles for long-running `tools/call` requests. */
#define KAMAK_EXTENSION_TASKS "io.modelcontextprotocol/tasks"

/** The status of a task (Tasks extension). */
typedef enum kamak_task_status {
    KAMAK_TASK_WORKING = 1,        /**< `working` */
    KAMAK_TASK_INPUT_REQUIRED = 2, /**< `input_required`: the client must answer `inputRequests`. */
    KAMAK_TASK_COMPLETED = 3,      /**< `completed`, with the result (terminal). */
    KAMAK_TASK_FAILED = 4,         /**< `failed`, with a JSON-RPC error (terminal). */
    KAMAK_TASK_CANCELLED = 5       /**< `cancelled` (terminal). */
} kamak_task_status;

/* ---- Log levels ------------------------------------------------------------------ */

/** Log message severity (RFC 5424), in ascending order. */
typedef enum kamak_log_level {
    KAMAK_LOG_DEBUG = 0,
    KAMAK_LOG_INFO = 1,
    KAMAK_LOG_NOTICE = 2,
    KAMAK_LOG_WARNING = 3,
    KAMAK_LOG_ERROR = 4,
    KAMAK_LOG_CRITICAL = 5,
    KAMAK_LOG_ALERT = 6,
    KAMAK_LOG_EMERGENCY = 7
} kamak_log_level;

/** Wire name of a level ("debug", ...), or NULL for an out-of-range value. */
KAMAK_API const char *kamak_log_level_name(kamak_log_level level);
/** Parses a wire name. Returns #KAMAK_ERR_NOT_FOUND for an unknown name. */
KAMAK_NODISCARD KAMAK_API kamak_status kamak_log_level_parse(kamak_str name, kamak_log_level *out);

/* ---- Caching (CacheableResult) ------------------------------------------------- */

/** Who may cache a result (`CacheableResult`). */
typedef enum kamak_cache_scope {
    KAMAK_CACHE_PRIVATE = 0, /**< Per authorization context. The safe default. */
    KAMAK_CACHE_PUBLIC = 1   /**< Contains no user-specific data; shared caches may store it. */
} kamak_cache_scope;

/** Freshness hint attached to a cacheable result. */
typedef struct kamak_cache_hint {
    int64_t ttl_ms;          /**< >= 0. 0 means immediately stale. */
    kamak_cache_scope scope; /**< See ::kamak_cache_scope. */
} kamak_cache_hint;

/* ---- Client capabilities (as declared in a request's `_meta`) ------------------ */

/** Client capabilities, as bits (see kamak_call_client_capabilities()). */
typedef enum kamak_client_cap {
    KAMAK_CLIENT_CAP_ELICITATION_FORM = 1u << 0,
    KAMAK_CLIENT_CAP_ELICITATION_URL = 1u << 1,
    KAMAK_CLIENT_CAP_SAMPLING = 1u << 2,       /**< Deprecated feature. */
    KAMAK_CLIENT_CAP_SAMPLING_TOOLS = 1u << 3, /**< Deprecated feature. */
    KAMAK_CLIENT_CAP_ROOTS = 1u << 4,          /**< Deprecated feature. */
    KAMAK_CLIENT_CAP_TASKS = 1u << 5 /**< `extensions["io.modelcontextprotocol/tasks"]`. */
} kamak_client_cap;

/** Role of a prompt or sampling message. */
typedef enum kamak_role { KAMAK_ROLE_USER = 0, KAMAK_ROLE_ASSISTANT = 1 } kamak_role;

/* ---- Shared types ----------------------------------------------------------- */

/**
 * Name and version of an implementation (`Implementation` in the schema).
 * Embedded in option structs, so its layout is frozen from 1.0 on.
 */
typedef struct kamak_implementation {
    kamak_str name;        /**< Required. */
    kamak_str version;     /**< Required. */
    kamak_str title;       /**< Optional display name. */
    kamak_str website_url; /**< Optional. */
    kamak_str description; /**< Optional. */
    kamak_str icons;       /**< Optional JSON array of `Icon`, each with a `src`. */
} kamak_implementation;

/**
 * OpenTelemetry trace context, carried in a request's `_meta` under
 * `traceparent`, `tracestate` and `baggage` (W3C Trace Context and W3C
 * Baggage). Each member is empty when absent.
 */
typedef struct kamak_trace_context {
    kamak_str traceparent; /**< `version-traceid-parentid-flags`, e.g. `00-<32 hex>-<16 hex>-01`. */
    kamak_str tracestate;  /**< Vendor entries; meaningless without a traceparent. */
    kamak_str baggage;     /**< `key=value` list. */
} kamak_trace_context;

/**
 * True if every member of @p trace that is set has the W3C syntax: a
 * traceparent of a known or future version whose trace-id and parent-id are
 * not all zeros, a tracestate of at most 32 entries (only with a
 * traceparent), and a baggage list of at most 64 entries and 8192 bytes.
 * An empty context is valid.
 */
KAMAK_API bool kamak_trace_context_valid(const kamak_trace_context *trace);

/* ---- Deprecated features ------------------------------------------------------ */

/**
 * Protocol features in the Deprecated state (2026-07-28 changelog). They keep
 * working during the deprecation window, but new applications should not
 * adopt them. The headers mark the matching API with KAMAK_DEPRECATED, and the
 * on_deprecation hooks of the server, client and OAuth client report them at
 * run time.
 */
typedef enum kamak_deprecation {
    /** Roots: pass directories or files via tool parameters, resource URIs or configuration. */
    KAMAK_DEPRECATION_ROOTS = 1,
    /** Sampling: integrate with the LLM provider's API directly. */
    KAMAK_DEPRECATION_SAMPLING = 2,
    /** Sampling `includeContext` "thisServer" or "allServers": omit it or use "none". */
    KAMAK_DEPRECATION_SAMPLING_INCLUDE_CONTEXT = 3,
    /** Logging: log to stderr (stdio) or use OpenTelemetry. */
    KAMAK_DEPRECATION_LOGGING = 4,
    /** OAuth Dynamic Client Registration: use a Client ID Metadata Document. */
    KAMAK_DEPRECATION_DYNAMIC_CLIENT_REGISTRATION = 5,
    /**
     * The HTTP+SSE transport of 2024-11-05, which the HTTP client fell back to:
     * the server should move to Streamable HTTP.
     */
    KAMAK_DEPRECATION_HTTP_SSE = 6
} kamak_deprecation;

/* Messages of the compile-time deprecation warnings. */
#define KAMAK__MSG_ROOTS                                                                           \
    "Roots is deprecated: pass directories via tool parameters or resource URIs"
#define KAMAK__MSG_SAMPLING "Sampling is deprecated: integrate with the LLM provider's API directly"
#define KAMAK__MSG_LOGGING "Logging is deprecated: log to stderr or use OpenTelemetry"

/** Short name of a feature ("roots", "sampling", ...), or NULL for an unknown value. */
KAMAK_API const char *kamak_deprecation_name(kamak_deprecation feature);

/**
 * Reports the first use of a deprecated feature by one server, client or
 * OAuth client: at most once per feature and object. @p detail says what used
 * it and how to migrate; it is valid during the call only. May run on any
 * thread that calls into the object, and during its create function; must not
 * call back into the object.
 */
typedef void (*kamak_deprecation_fn)(void *user, kamak_deprecation feature, kamak_str detail);

/** An HTTP header field: name (compared case-insensitively) and value. */
typedef struct kamak_header {
    kamak_str name;  /**< Field name. */
    kamak_str value; /**< Field value. */
} kamak_header;

KAMAK_END_DECLS

#endif /* KAMAK_PROTOCOL_H */
