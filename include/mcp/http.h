/* SPDX-License-Identifier: Apache-2.0 */
/**
 * @file http.h
 * @brief Streamable HTTP transport for servers (protocol revision 2026-07-28,
 *        and sessions of the 2025-03-26 to 2025-11-25 revisions).
 *
 * Two layers:
 *
 *  - A framework-neutral **adapter**, mcp_http_handle(), that turns one HTTP
 *    request into an MCP exchange and answers through an
 *    ::mcp_http_responder. It implements the transport rules: POST only
 *    (`405` otherwise), Origin and Host validation (`403`), content-type
 *    negotiation (`415`, `406`), `202` for notifications, a JSON body or an
 *    SSE stream per response, `400` for rejected requests and `404` for
 *    unknown methods, `X-Accel-Buffering: no` and SSE keep-alives. Embed it in
 *    any HTTP server or event loop.
 *  - A **built-in HTTP/1.1 server**, mcp_http_serve(), for production use
 *    behind a reverse proxy (TLS and HTTP/2 belong to the proxy). It binds to
 *    127.0.0.1 by default, keeps connections alive, streams SSE with chunked
 *    encoding, runs handlers on a small thread pool and drains gracefully.
 *
 * Closing a response stream cancels its request (and ends a subscription).
 *
 * If the server supports a session-based revision, a POSTed `initialize`
 * starts a session: the response carries `Mcp-Session-Id`, which the client
 * sends with every later request. A GET with it opens the session's stream
 * for list_changed and `resources/updated` notifications, and a DELETE ends
 * the session. Requests naming an unknown or expired session get `404`.
 * A closed response stream cancels its request, as in the stateless
 * revision, unless stream resumption is on (`sse_replay_bytes`): then the
 * request goes on, and the client can resume the stream with a GET carrying
 * `Last-Event-ID` (2025-03-26 and later). The session's GET stream is
 * resumable the same way.
 */
#ifndef MCP_HTTP_H
#define MCP_HTTP_H

#include "mcp/auth.h"
#include "mcp/server.h"

MCP_BEGIN_DECLS

/* ------------------------------------------------------------------------- */
/* Adapter                                                                   */
/* ------------------------------------------------------------------------- */

/** Options for mcp_http_endpoint_create(). */
typedef struct mcp_http_options {
    uint32_t struct_size; /**< sizeof(mcp_http_options); set by the INIT macro. */
    /**
     * Accepted `Origin` values (scheme://host[:port], compared
     * case-insensitively). A request whose Origin is present and not listed is
     * refused with 403. NULL: loopback origins only (localhost, 127.0.0.1 and
     * [::1], any port). A single "*" accepts any origin.
     */
    const mcp_str *allowed_origins;
    size_t allowed_origin_count; /**< Number of entries in `allowed_origins`. */
    /**
     * Accepted `Host` values (host[:port]; a host without a port matches any
     * port). Others are refused with 403, which defeats DNS rebinding. NULL:
     * loopback names only. A single "*" accepts any host (for deployments
     * behind a proxy that validates it).
     */
    const mcp_str *allowed_hosts;
    size_t allowed_host_count; /**< Number of entries in `allowed_hosts`. */
    size_t max_body_bytes;     /**< Larger bodies get 413. 0: 4 MiB. */
    /**
     * Sessions of session-based revisions: at most this many at once. When
     * full, the least recently used idle session is ended to make room, one
     * of the same principal if it has any, else `initialize` gets 503. 0: 1024.
     */
    size_t max_sessions;
    /**
     * A session without requests in flight or an open stream for this long
     * is ended (checked by mcp_http_endpoint_keepalive()). 0: 30 minutes.
     */
    uint32_t session_idle_timeout_ms;
    /**
     * Authorization (see mcp/auth.h): every request must carry a Bearer token
     * that passes these checks, and its subject replaces
     * ::mcp_http_request.principal. NULL: none. Copied.
     */
    const mcp_auth_resource_options *auth;
    /**
     * Stream resumption in sessions: each event of an SSE response stream
     * carries an `id`, and the stream keeps its latest events, up to this
     * many bytes. When the client disconnects, the request is not cancelled;
     * a GET with the session's id and `Last-Event-ID` resumes the stream: the
     * events after that id are replayed, then the stream goes on until the
     * response. An id the stream no longer holds the events after gets 400,
     * and so does one of an unknown stream; resuming a stream that another
     * connection still carries ends that connection and takes the stream
     * over. 0: off (a closed stream cancels its request).
     * Responses that are a single JSON body are not resumable.
     *
     * The session's GET stream works the same way: while its client is away,
     * the session's notifications are kept for a resume, and the stream stays
     * the session's (a GET without `Last-Event-ID` replaces it). So each
     * session can hold up to this many bytes as well.
     */
    size_t sse_replay_bytes;
    /**
     * With `sse_replay_bytes`: how long a disconnected stream waits to be
     * resumed. Then its request is cancelled and its events are dropped (the
     * session's GET stream ends). 0: 60 seconds.
     */
    uint32_t sse_replay_timeout_ms;
} mcp_http_options;

/** Initializes an ::mcp_http_options with its defaults. */
#define MCP_HTTP_OPTIONS_INIT MCP_STRUCT_INIT(mcp_http_options)

/** One HTTP request, as received. Everything is borrowed for the call. */
typedef struct mcp_http_request {
    uint32_t struct_size;      /**< sizeof(mcp_http_request); set by the INIT macro. */
    mcp_str method;            /**< "POST", ... */
    const mcp_header *headers; /**< Request header fields. */
    size_t header_count;       /**< Number of entries in `headers`. */
    mcp_str body;              /**< Request body. */
    /**
     * Authenticated caller, if the integrator authenticated it. Sessions are
     * bound to it: a request naming a session that another principal started
     * gets `404`. Ignored when ::mcp_http_options.auth is set.
     */
    mcp_str principal;
} mcp_http_request;

/** Initializes an ::mcp_http_request with its defaults. */
#define MCP_HTTP_REQUEST_INIT MCP_STRUCT_INIT(mcp_http_request)

/** Pass as @p body_len to ::mcp_http_responder.start for a streamed body. */
#define MCP_HTTP_STREAM SIZE_MAX

/**
 * How the adapter answers. Callbacks may run on any thread (a deferred
 * handler finishes on its own thread) but never concurrently for one
 * exchange, and never after mcp_http_exchange_close() has returned.
 */
typedef struct mcp_http_responder {
    /**
     * Starts the response. @p body_len is the exact length of the body that
     * follows, or #MCP_HTTP_STREAM for a stream whose writes must be flushed
     * as they come (Server-Sent Events). @p headers excludes framing headers
     * (Content-Length, Transfer-Encoding, Connection).
     */
    mcp_status (*start)(void *ctx, int status, const mcp_header *headers, size_t header_count,
                        size_t body_len);
    /** Body bytes. */
    mcp_status (*write)(void *ctx, const void *data, size_t len);
    /** The response is complete. Called exactly once, last. */
    void (*end)(void *ctx);
    void *ctx; /**< Passed to the three callbacks. */
} mcp_http_responder;

/** Serves one ::mcp_server over Streamable HTTP; framework-neutral. */
typedef struct mcp_http_endpoint mcp_http_endpoint;
/** One HTTP request in progress on an endpoint, from mcp_http_handle() until it is closed. */
typedef struct mcp_http_exchange mcp_http_exchange;

/** Creates an endpoint serving @p srv (already started). @p options may be NULL. */
MCP_NODISCARD MCP_API mcp_status mcp_http_endpoint_create(mcp_server *srv,
                                                          const mcp_http_options *options,
                                                          mcp_http_endpoint **out);
/**
 * Destroys the endpoint. Every exchange must have been closed. If a deferred
 * handler still holds a cancelled request, waits until it calls
 * mcp_call_complete(). NULL is a no-op.
 */
MCP_API void mcp_http_endpoint_destroy(mcp_http_endpoint *ep);

/**
 * Handles one request on the MCP endpoint path. Returns #MCP_OK if the
 * response has ended (`end` ran; *out is NULL), or #MCP_PENDING if it
 * continues (a stream or a deferred handler): then *out receives an exchange
 * that the caller must close exactly once with mcp_http_exchange_close(),
 * after `end` ran or as soon as the client disconnects. Other statuses mean
 * the request could not be handled at all (nothing was sent).
 */
MCP_NODISCARD MCP_API mcp_status mcp_http_handle(mcp_http_endpoint *ep, const mcp_http_request *req,
                                                 const mcp_http_responder *res,
                                                 mcp_http_exchange **out);

/**
 * Releases an exchange. If its response has not ended, the client is gone:
 * the request is cancelled (or the subscription ended) and the responder is
 * not called again.
 */
MCP_API void mcp_http_exchange_close(mcp_http_exchange *x);

/**
 * Writes an SSE comment to every open stream and ends idle sessions. Call
 * every 15-30 seconds.
 */
MCP_API void mcp_http_endpoint_keepalive(mcp_http_endpoint *ep);

/**
 * Ends every open subscription with its final response, and every session
 * stream (for graceful shutdown).
 */
MCP_API void mcp_http_endpoint_end_subscriptions(mcp_http_endpoint *ep);

/**
 * The path of the Protected Resource Metadata document
 * ("/.well-known/oauth-protected-resource/mcp"), or an empty string without
 * ::mcp_http_options.auth. Route GET requests for it to
 * mcp_http_endpoint_metadata().
 */
MCP_API mcp_str mcp_http_endpoint_metadata_path(const mcp_http_endpoint *ep);

/**
 * Answers a request for the Protected Resource Metadata document: `200` with
 * the JSON document for GET (any origin may read it), `204` for a CORS
 * preflight (OPTIONS), else `405`; `404` without ::mcp_http_options.auth. The
 * response always ends before this returns.
 */
MCP_NODISCARD MCP_API mcp_status mcp_http_endpoint_metadata(mcp_http_endpoint *ep,
                                                            const mcp_http_request *req,
                                                            const mcp_http_responder *res);

/** Number of sessions of session-based revisions. */
MCP_API size_t mcp_http_endpoint_session_count(mcp_http_endpoint *ep);

/** Number of exchanges whose response has not ended. */
MCP_API size_t mcp_http_endpoint_open_count(mcp_http_endpoint *ep);

/* ------------------------------------------------------------------------- */
/* Built-in HTTP/1.1 server                                                  */
/* ------------------------------------------------------------------------- */

/** The built-in HTTP/1.1 server. */
typedef struct mcp_http_server mcp_http_server;

/** Options for the built-in HTTP/1.1 server. */
typedef struct mcp_http_server_options {
    uint32_t struct_size; /**< sizeof(mcp_http_server_options); set by the INIT macro. */
    /**
     * Address to bind. NULL: "127.0.0.1". For a name, such as "localhost", every
     * address it resolves to that this machine has. "::" takes IPv4 connections
     * too, where the OS can.
     */
    const char *host;
    uint16_t port;                /**< 0: an ephemeral port (see mcp_http_server_port()). */
    const char *path;             /**< MCP endpoint path. NULL: "/mcp". */
    const mcp_http_options *http; /**< Adapter options, copied by create. NULL: the defaults. */
    unsigned workers;             /**< Handler threads. 0: 4. */
    size_t max_connections;       /**< Further connections wait in the backlog. 0: 256. */
    size_t max_header_bytes;      /**< Request line and headers. 0: 16 KiB. */
    uint32_t header_timeout_ms;   /**< To receive a complete request, also the first. 0: 10 s. */
    uint32_t idle_timeout_ms;     /**< Keep-alive idle time between requests. 0: 60 s. */
    uint32_t sse_keepalive_ms;    /**< Comment interval on open streams. 0: 15 s. */
    uint32_t drain_timeout_ms;    /**< On stop, wait for in-flight responses. 0: 10 s. */
    bool healthz;                 /**< Answer `GET /healthz` with 200. */
} mcp_http_server_options;

/** Initializes an ::mcp_http_server_options with its defaults. */
#define MCP_HTTP_SERVER_OPTIONS_INIT MCP_STRUCT_INIT(mcp_http_server_options)

/** Binds and listens. @p options may be NULL. */
MCP_NODISCARD MCP_API mcp_status mcp_http_server_create(mcp_server *srv,
                                                        const mcp_http_server_options *options,
                                                        mcp_http_server **out);
/** The port the server listens on. */
MCP_API uint16_t mcp_http_server_port(const mcp_http_server *hs);
/**
 * Serves until mcp_http_server_stop(); then drains and returns #MCP_OK, or
 * #MCP_ERR_IO if waiting for socket events failed. A server runs once:
 * stopping closes its listener, and a later call returns
 * #MCP_ERR_INVALID_ARGUMENT, as does a call while it is running.
 */
MCP_NODISCARD MCP_API mcp_status mcp_http_server_run(mcp_http_server *hs);
/**
 * Asks a running server to stop: it stops accepting, ends subscriptions
 * gracefully and drains. Safe from any thread and from a signal handler.
 */
MCP_API void mcp_http_server_stop(mcp_http_server *hs);
/**
 * Destroys a server that is not running. Like mcp_http_endpoint_destroy(),
 * waits for deferred handlers of cancelled requests. NULL is a no-op.
 */
MCP_API void mcp_http_server_destroy(mcp_http_server *hs);

/**
 * Creates, runs and destroys a server: serves until an error. For a server
 * that can be stopped, use mcp_http_server_create(), mcp_http_server_run()
 * and mcp_http_server_stop().
 */
MCP_NODISCARD MCP_API mcp_status mcp_http_serve(mcp_server *srv,
                                                const mcp_http_server_options *options);

MCP_END_DECLS

#endif /* MCP_HTTP_H */
