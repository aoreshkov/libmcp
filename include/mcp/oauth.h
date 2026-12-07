/* SPDX-License-Identifier: Apache-2.0 */
/**
 * @file oauth.h
 * @brief Authorization: the MCP client as an OAuth 2.1 client.
 *
 * Available when #MCP_HAS_HTTP_CLIENT is 1. Pass an ::mcp_oauth_client in
 * ::mcp_http_client_options.oauth: the transport then sends its access token
 * with every request and, when the server answers `401` or `403` with a Bearer
 * challenge, authorizes and sends the request again. Authorizing means:
 *
 *  - Protected Resource Metadata (RFC 9728): from the challenge's
 *    `resource_metadata`, else the path-inserted well-known URI, else the root
 *    one. Its `resource` must name the server (same origin, and a path prefix
 *    of the server's URL); it is sent verbatim as `resource` (RFC 8707).
 *  - Authorization server metadata of the first `authorization_servers` entry:
 *    RFC 8414, then OpenID Connect discovery. The document's `issuer` must
 *    equal that entry exactly, and `code_challenge_methods_supported` must
 *    include `S256`.
 *  - The client's identity at that issuer: pre-registered credentials
 *    (::mcp_oauth_client_options.credentials), else a Client ID Metadata
 *    Document URL where the server supports it, else Dynamic Client
 *    Registration (RFC 7591). Registrations are kept per issuer and never
 *    shown to another authorization server.
 *  - The authorization code grant with PKCE S256, `state`, and the RFC 9207
 *    `iss` check (exact string comparison; required when the server
 *    advertises it). The token endpoint client authentication follows the
 *    registration and the server's metadata (`client_secret_basic`,
 *    `client_secret_post` or `none`).
 *  - Scopes: the challenge's `scope`, else the metadata's `scopes_supported`,
 *    else none. After `403` with `error="insufficient_scope"`, the union of
 *    the scopes requested so far and the challenge's (step-up), and only if
 *    that adds a scope: a server that keeps refusing is not asked again.
 *  - Refresh tokens: after `401`, a refresh token is tried first.
 *
 * The flow runs inside mcp_client_poll() and blocks it: discovery,
 * registration and token requests are synchronous, and so is
 * ::mcp_oauth_client_options.authorize, which must show the authorization URL
 * to the user and wait for the redirect. To authorize before connecting, for
 * example from a worker thread, call mcp_oauth_client_authorize().
 *
 * An ::mcp_oauth_client is not thread-safe. It may serve several transports
 * of one thread; their servers are told apart by URL. Tokens and client
 * secrets are wiped from memory when they are freed.
 */
#ifndef MCP_OAUTH_H
#define MCP_OAUTH_H

#include "mcp/config.h"
#include "mcp/core.h"

MCP_BEGIN_DECLS

typedef struct mcp_oauth_client mcp_oauth_client;

/** A client registered with an authorization server beforehand. */
typedef struct mcp_oauth_credentials {
    const char *issuer;        /**< The authorization server's issuer identifier, exactly. */
    const char *client_id;     /**< Required. */
    const char *client_secret; /**< NULL: a public client. */
} mcp_oauth_credentials;

/**
 * Shows @p url, the authorization request, to the user (typically by opening
 * a browser) and waits until the authorization server redirects to
 * @p redirect_uri. Writes the URL of that redirect, query included and
 * NUL-terminated, to @p out (@p cap bytes) and returns #MCP_OK. Any other
 * status abandons the authorization: the request fails with
 * #MCP_ERR_UNAUTHORIZED.
 */
typedef mcp_status (*mcp_oauth_authorize_fn)(void *user, const char *url, const char *redirect_uri,
                                             char *out, size_t cap);

typedef struct mcp_oauth_client_options {
    uint32_t struct_size;
    /**
     * Required: where the authorization server sends the user back. For a
     * native application a loopback URI such as `http://127.0.0.1:8765/callback`.
     */
    const char *redirect_uri;
    mcp_oauth_authorize_fn authorize; /**< Required. */
    void *user;                       /**< Passed to the callbacks. */
    /** Pre-registered clients, one per issuer. Copied. */
    const mcp_oauth_credentials *credentials;
    size_t credential_count;
    /**
     * HTTPS URL of this client's Client ID Metadata Document, used as its
     * `client_id` with authorization servers that advertise
     * `client_id_metadata_document_supported`. NULL: none.
     */
    const char *client_metadata_url;
    /** `client_name` for Dynamic Client Registration. NULL: "libmcp". */
    const char *client_name;
    /** Never register dynamically. */
    bool no_dynamic_registration;
    /**
     * Ask for a refresh token: adds `offline_access` to the requested scopes
     * when the authorization server lists it in `scopes_supported`.
     */
    bool offline_access;
    uint32_t timeout_ms; /**< Each discovery, registration and token request. 0: 30 s. */
    const char *ca_file; /**< CA bundle for HTTPS. NULL: libcurl's default. */
    /** Called with each `CURL *` easy handle before it starts. Optional. */
    void (*configure)(void *user, void *curl_easy);
    /** Why an authorization failed, in English, for diagnostics. Optional. */
    void (*log)(void *user, const char *message);
} mcp_oauth_client_options;

#define MCP_OAUTH_CLIENT_OPTIONS_INIT {.struct_size = (uint32_t)sizeof(mcp_oauth_client_options)}

/**
 * Creates an OAuth client. Fails with #MCP_ERR_UNSUPPORTED when libmcp was
 * built without libcurl, and with #MCP_ERR_INVALID_ARGUMENT when
 * `redirect_uri` or `authorize` is missing or a URL is malformed.
 */
MCP_NODISCARD MCP_API mcp_status mcp_oauth_client_create(const mcp_oauth_client_options *options,
                                                         mcp_oauth_client **out);

/** Frees the client and wipes its tokens and secrets. NULL is ignored. */
MCP_API void mcp_oauth_client_destroy(mcp_oauth_client *client);

/**
 * Authorizes for the MCP server at @p server_url now, without waiting for it
 * to refuse a request: discovers its metadata at the well-known URIs and runs
 * the flow. Returns #MCP_OK when a token is held, else
 * #MCP_ERR_UNAUTHORIZED (or #MCP_ERR_NO_MEMORY).
 */
MCP_NODISCARD MCP_API mcp_status mcp_oauth_client_authorize(mcp_oauth_client *client,
                                                            const char *server_url);

MCP_END_DECLS

#endif /* MCP_OAUTH_H */
