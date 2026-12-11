/* SPDX-License-Identifier: Apache-2.0 */
/**
 * @file http_client.h
 * @brief Streamable HTTP client transport on libcurl.
 *
 * Available when #MCP_HAS_HTTP_CLIENT is 1. Each request is its own POST;
 * the response is a JSON body or an SSE stream, read without blocking with
 * libcurl's multi interface and delivered from mcp_client_poll(). Cancelling
 * a request closes its stream. In a multi-threaded program call
 * `curl_global_init()` once at startup, before any thread creates a client.
 *
 * Servers on the deprecated HTTP+SSE transport (2024-11-05) are supported as
 * a fallback: when the `initialize` POST is refused with a 4xx (other than 401,
 * 403, 407 and 429), a GET of the URL is tried. If the server answers with an
 * event stream whose first event is `endpoint`, every message goes to that
 * endpoint and the answers come on the stream. The endpoint must have the
 * URL's scheme, host, port and credentials. The stream is the session: when it
 * ends, the requests awaiting an answer fail with #MCP_ERR_IO, and the next
 * request starts a new session. The client's `on_deprecation` hook reports
 * #MCP_DEPRECATION_HTTP_SSE.
 */
#ifndef MCP_HTTP_CLIENT_H
#define MCP_HTTP_CLIENT_H

#include "mcp/client.h"
#include "mcp/config.h"
#include "mcp/oauth.h"

MCP_BEGIN_DECLS

/** Options for mcp_http_client_transport_create(). */
typedef struct mcp_http_client_options {
    uint32_t struct_size; /**< sizeof(mcp_http_client_options); set by the INIT macro. */
    const char *url;      /**< Required: the MCP endpoint, `http://` or `https://` (see `oauth`). */
    const mcp_header *headers;   /**< Extra headers on every POST (e.g. `Authorization`). Copied. */
    size_t header_count;         /**< Number of entries in `headers`. */
    uint32_t connect_timeout_ms; /**< 0: 10 s. At most INT32_MAX (about 24.8 days). */
    size_t max_message_bytes;    /**< A JSON body or one SSE event. 0: 16 MiB. */
    const char *ca_file;         /**< CA bundle for HTTPS. NULL: libcurl's default. Copied. */
    /**
     * Called with each new `CURL *` easy handle before it starts, to set
     * further libcurl options (proxy, client certificate, ...). Optional.
     */
    void (*configure)(void *user, void *curl_easy);
    void *user; /**< Passed to @ref configure. */
    /**
     * Authorization (mcp/oauth.h): sends its token for this server and
     * authorizes when the server answers 401 or 403. Not owned: it must
     * outlive the transport. With it, `url` must be `https`, or `http` on a
     * loopback host (`localhost`, `127.x.y.z`, `[::1]`); otherwise creating the
     * transport fails with #MCP_ERR_INVALID_ARGUMENT. NULL: a 401 or 403 fails
     * the request with #MCP_ERR_UNAUTHORIZED.
     */
    mcp_oauth_client *oauth;
} mcp_http_client_options;

/** Initializes an ::mcp_http_client_options with its defaults. */
#define MCP_HTTP_CLIENT_OPTIONS_INIT MCP_STRUCT_INIT(mcp_http_client_options)

/**
 * Creates a transport for mcp_client_create(). Set @p out to
 * #MCP_CLIENT_TRANSPORT_INIT first. Fails with #MCP_ERR_UNSUPPORTED when
 * libmcp was built without libcurl.
 */
MCP_NODISCARD MCP_API mcp_status
mcp_http_client_transport_create(const mcp_http_client_options *options, mcp_client_transport *out);

MCP_END_DECLS

#endif /* MCP_HTTP_CLIENT_H */
