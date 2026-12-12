/* SPDX-License-Identifier: Apache-2.0 */
/**
 * @file http.h
 * @brief Streamable HTTP transport for servers (protocol revision 2026-07-28,
 *        and sessions of the 2025-03-26 to 2025-11-25 revisions).
 *
 * Two layers:
 *
 *  - A framework-neutral **adapter**, kamak_http_handle(), that turns one HTTP
 *    request into an MCP exchange and answers through an
 *    ::kamak_http_responder. It implements the transport rules: POST only
 *    (`405` otherwise), Origin and Host validation (`403`), content-type
 *    negotiation (`415`, `406`), `202` for notifications, a JSON body or an
 *    SSE stream per response, `400` for rejected requests and `404` for
 *    unknown methods, `X-Accel-Buffering: no` and SSE keep-alives. Embed it in
 *    any HTTP server or event loop.
 *  - A **built-in HTTP/1.1 server**, kamak_http_serve(), for production use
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
#ifndef KAMAK_HTTP_H
#define KAMAK_HTTP_H

#include "kamak/auth.h"
#include "kamak/server.h"

KAMAK_BEGIN_DECLS

/* ------------------------------------------------------------------------- */
/* Adapter                                                                   */
/* ------------------------------------------------------------------------- */

/** Options for kamak_http_endpoint_create(). */
typedef struct kamak_http_options {
    uint32_t struct_size; /**< sizeof(kamak_http_options); set by the INIT macro. */
    /**
     * Accepted `Origin` values (scheme://host[:port], compared
     * case-insensitively). A request whose Origin is present and not listed is
     * refused with 403. NULL: loopback origins only (localhost, 127.0.0.1 and
     * [::1], any port). A single "*" accepts any origin.
     */
    const kamak_str *allowed_origins;
    size_t allowed_origin_count; /**< Number of entries in `allowed_origins`. */
    /**
     * Accepted `Host` values (host[:port]; a host without a port matches any
     * port). Others are refused with 403, which defeats DNS rebinding. NULL:
     * loopback names only. A single "*" accepts any host (for deployments
     * behind a proxy that validates it).
     */
    const kamak_str *allowed_hosts;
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
     * is ended (checked by kamak_http_endpoint_keepalive()). 0: 30 minutes.
     */
    uint32_t session_idle_timeout_ms;
    /**
     * Authorization (see kamak/auth.h): every request must carry a Bearer token
     * that passes these checks, and its subject replaces
     * ::kamak_http_request.principal. NULL: none. Copied.
     */
    const kamak_auth_resource_options *auth;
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
} kamak_http_options;

/** Initializes an ::kamak_http_options with its defaults. */
#define KAMAK_HTTP_OPTIONS_INIT KAMAK_STRUCT_INIT(kamak_http_options)

/** One HTTP request, as received. Everything is borrowed for the call. */
typedef struct kamak_http_request {
    uint32_t struct_size;        /**< sizeof(kamak_http_request); set by the INIT macro. */
    kamak_str method;            /**< "POST", ... */
    const kamak_header *headers; /**< Request header fields. */
    size_t header_count;         /**< Number of entries in `headers`. */
    kamak_str body;              /**< Request body. */
    /**
     * Authenticated caller, if the integrator authenticated it. Sessions are
     * bound to it: a request naming a session that another principal started
     * gets `404`. Ignored when ::kamak_http_options.auth is set.
     */
    kamak_str principal;
} kamak_http_request;

/** Initializes an ::kamak_http_request with its defaults. */
#define KAMAK_HTTP_REQUEST_INIT KAMAK_STRUCT_INIT(kamak_http_request)

/** Pass as @p body_len to ::kamak_http_responder.start for a streamed body. */
#define KAMAK_HTTP_STREAM SIZE_MAX

/**
 * How the adapter answers. Callbacks may run on any thread (a deferred
 * handler finishes on its own thread) but never concurrently for one
 * exchange, and never after kamak_http_exchange_close() has returned.
 */
typedef struct kamak_http_responder {
    /**
     * Starts the response. @p body_len is the exact length of the body that
     * follows, or #KAMAK_HTTP_STREAM for a stream whose writes must be flushed
     * as they come (Server-Sent Events). @p headers excludes framing headers
     * (Content-Length, Transfer-Encoding, Connection).
     */
    kamak_status (*start)(void *ctx, int status, const kamak_header *headers, size_t header_count,
                          size_t body_len);
    /** Body bytes. */
    kamak_status (*write)(void *ctx, const void *data, size_t len);
    /** The response is complete. Called exactly once, last. */
    void (*end)(void *ctx);
    void *ctx; /**< Passed to the three callbacks. */
} kamak_http_responder;

/** Serves one ::kamak_server over Streamable HTTP; framework-neutral. */
typedef struct kamak_http_endpoint kamak_http_endpoint;
/** One HTTP request in progress on an endpoint, from kamak_http_handle() until it is closed. */
typedef struct kamak_http_exchange kamak_http_exchange;

/** Creates an endpoint serving @p srv (already started). @p options may be NULL. */
KAMAK_NODISCARD KAMAK_API kamak_status kamak_http_endpoint_create(kamak_server *srv,
                                                                  const kamak_http_options *options,
                                                                  kamak_http_endpoint **out);
/**
 * Destroys the endpoint. Every exchange must have been closed. If a deferred
 * handler still holds a cancelled request, waits until it calls
 * kamak_call_complete(). NULL is a no-op.
 */
KAMAK_API void kamak_http_endpoint_destroy(kamak_http_endpoint *ep);

/**
 * Handles one request on the MCP endpoint path. Returns #KAMAK_OK if the
 * response has ended (`end` ran; *out is NULL), or #KAMAK_PENDING if it
 * continues (a stream or a deferred handler): then *out receives an exchange
 * that the caller must close exactly once with kamak_http_exchange_close(),
 * after `end` ran or as soon as the client disconnects. Other statuses mean
 * the request could not be handled at all (nothing was sent).
 */
KAMAK_NODISCARD KAMAK_API kamak_status kamak_http_handle(kamak_http_endpoint *ep,
                                                         const kamak_http_request *req,
                                                         const kamak_http_responder *res,
                                                         kamak_http_exchange **out);

/**
 * Releases an exchange. If its response has not ended, the client is gone:
 * the request is cancelled (or the subscription ended) and the responder is
 * not called again.
 */
KAMAK_API void kamak_http_exchange_close(kamak_http_exchange *x);

/**
 * Writes an SSE comment to every open stream and ends idle sessions. Call
 * every 15-30 seconds.
 */
KAMAK_API void kamak_http_endpoint_keepalive(kamak_http_endpoint *ep);

/**
 * Ends every open subscription with its final response, and every session
 * stream (for graceful shutdown).
 */
KAMAK_API void kamak_http_endpoint_end_subscriptions(kamak_http_endpoint *ep);

/**
 * The path of the Protected Resource Metadata document
 * ("/.well-known/oauth-protected-resource/mcp"), or an empty string without
 * ::kamak_http_options.auth. Route GET requests for it to
 * kamak_http_endpoint_metadata().
 */
KAMAK_API kamak_str kamak_http_endpoint_metadata_path(const kamak_http_endpoint *ep);

/**
 * Answers a request for the Protected Resource Metadata document: `200` with
 * the JSON document for GET (any origin may read it), `204` for a CORS
 * preflight (OPTIONS), else `405`; `404` without ::kamak_http_options.auth. The
 * response always ends before this returns.
 */
KAMAK_NODISCARD KAMAK_API kamak_status kamak_http_endpoint_metadata(
    kamak_http_endpoint *ep, const kamak_http_request *req, const kamak_http_responder *res);

/** Number of sessions of session-based revisions. */
KAMAK_API size_t kamak_http_endpoint_session_count(kamak_http_endpoint *ep);

/** Number of exchanges whose response has not ended. */
KAMAK_API size_t kamak_http_endpoint_open_count(kamak_http_endpoint *ep);

/* ------------------------------------------------------------------------- */
/* Built-in HTTP/1.1 server                                                  */
/* ------------------------------------------------------------------------- */

/** The built-in HTTP/1.1 server. */
typedef struct kamak_http_server kamak_http_server;

/** Options for the built-in HTTP/1.1 server. */
typedef struct kamak_http_server_options {
    uint32_t struct_size; /**< sizeof(kamak_http_server_options); set by the INIT macro. */
    /**
     * Address to bind. NULL: "127.0.0.1". For a name, such as "localhost", every
     * address it resolves to that this machine has. "::" takes IPv4 connections
     * too, where the OS can.
     */
    const char *host;
    uint16_t port;                  /**< 0: an ephemeral port (see kamak_http_server_port()). */
    const char *path;               /**< MCP endpoint path. NULL: "/mcp". */
    const kamak_http_options *http; /**< Adapter options, copied by create. NULL: the defaults. */
    unsigned workers;               /**< Handler threads. 0: 4. */
    size_t max_connections;         /**< Further connections wait in the backlog. 0: 256. */
    size_t max_header_bytes;        /**< Request line and headers. 0: 16 KiB. */
    uint32_t header_timeout_ms;     /**< To receive a complete request, also the first. 0: 10 s. */
    uint32_t idle_timeout_ms;       /**< Keep-alive idle time between requests. 0: 60 s. */
    uint32_t sse_keepalive_ms;      /**< Comment interval on open streams. 0: 15 s. */
    uint32_t drain_timeout_ms;      /**< On stop, wait for in-flight responses. 0: 10 s. */
    bool healthz;                   /**< Answer `GET /healthz` with 200. */
} kamak_http_server_options;

/** Initializes an ::kamak_http_server_options with its defaults. */
#define KAMAK_HTTP_SERVER_OPTIONS_INIT KAMAK_STRUCT_INIT(kamak_http_server_options)

/** Binds and listens. @p options may be NULL. */
KAMAK_NODISCARD KAMAK_API kamak_status kamak_http_server_create(
    kamak_server *srv, const kamak_http_server_options *options, kamak_http_server **out);
/** The port the server listens on. */
KAMAK_API uint16_t kamak_http_server_port(const kamak_http_server *hs);
/**
 * Serves until kamak_http_server_stop(); then drains and returns #KAMAK_OK, or
 * #KAMAK_ERR_IO if waiting for socket events failed. A server runs once:
 * stopping closes its listener, and a later call returns
 * #KAMAK_ERR_INVALID_ARGUMENT, as does a call while it is running.
 */
KAMAK_NODISCARD KAMAK_API kamak_status kamak_http_server_run(kamak_http_server *hs);
/**
 * Asks a running server to stop: it stops accepting, ends subscriptions
 * gracefully and drains. Safe from any thread and from a signal handler.
 */
KAMAK_API void kamak_http_server_stop(kamak_http_server *hs);
/**
 * Destroys a server that is not running. Like kamak_http_endpoint_destroy(),
 * waits for deferred handlers of cancelled requests. NULL is a no-op.
 */
KAMAK_API void kamak_http_server_destroy(kamak_http_server *hs);

/**
 * Creates, runs and destroys a server: serves until an error. For a server
 * that can be stopped, use kamak_http_server_create(), kamak_http_server_run()
 * and kamak_http_server_stop().
 */
KAMAK_NODISCARD KAMAK_API kamak_status kamak_http_serve(kamak_server *srv,
                                                        const kamak_http_server_options *options);

KAMAK_END_DECLS

#endif /* KAMAK_HTTP_H */
