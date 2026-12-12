/* SPDX-License-Identifier: Apache-2.0 */
/**
 * @file oauth.h
 * @brief Authorization: the MCP client as an OAuth 2.1 client.
 *
 * Available when #KAMAK_HAS_HTTP_CLIENT is 1. Pass an ::kamak_oauth_client in
 * ::kamak_http_client_options.oauth: the transport then sends its access token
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
 *    (::kamak_oauth_client_options.credentials), else a Client ID Metadata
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
 *  - Refresh tokens: after `401`, a refresh token is tried first. A token
 *    endpoint that cannot be reached fails the request without asking the user.
 *  - The user is asked at most once per request: a server that refuses the
 *    token just authorized fails the request with #KAMAK_ERR_UNAUTHORIZED.
 *  - Transport security: tokens go only to an `https` server URL, or `http` on
 *    a loopback host (`localhost`, `127.x.y.z`, `[::1]`). Metadata, issuers
 *    and endpoints must be `https`; `http` to a loopback host is accepted only
 *    when the MCP server itself is on a loopback host, so a remote server
 *    cannot aim the client at plain-http services of this machine. A server
 *    can still name any `https` URL for discovery; the client sends it no
 *    credential of another authorization server.
 *
 * The flow runs inside kamak_client_poll() and blocks it: discovery,
 * registration and token requests are synchronous, and so is
 * ::kamak_oauth_client_options.authorize, which must show the authorization URL
 * to the user and wait for the redirect. To authorize before connecting, for
 * example from a worker thread, call kamak_oauth_client_authorize().
 *
 * Tokens and registrations live in memory. To keep them across runs, save
 * what ::kamak_oauth_client_options.save_tokens and
 * ::kamak_oauth_client_options.save_registration report, and give it back with
 * kamak_oauth_client_set_tokens() and kamak_oauth_client_set_registration() after
 * creating the next client. libkamak writes nothing to disk itself: access
 * tokens, refresh tokens and client secrets are credentials, so keep them
 * where only the user can read them, such as the platform's keychain or a
 * file with owner-only permissions.
 *
 * An ::kamak_oauth_client is not thread-safe. It may serve several transports
 * of one thread; their servers are told apart by URL. Tokens and client
 * secrets are wiped from memory when they are freed.
 *
 * The callbacks (`authorize`, `save_tokens`, `save_registration`, `log`,
 * `configure`) run during a flow. From them, kamak_oauth_client_authorize(),
 * kamak_oauth_client_set_tokens() and kamak_oauth_client_set_registration() fail
 * with #KAMAK_ERR_INVALID_ARGUMENT, and kamak_oauth_client_destroy() frees the
 * client only when the flow returns. Do not destroy or poll a transport that
 * uses the client from them.
 *
 * For a native application, ::kamak_oauth_loopback provides the redirect URI
 * and the `authorize` callback: it listens at `127.0.0.1` (RFC 8252 §7.3),
 * opens the system browser and captures the redirect. It needs no libcurl.
 */
#ifndef KAMAK_OAUTH_H
#define KAMAK_OAUTH_H

#include "kamak/config.h"
#include "kamak/core.h"
#include "kamak/protocol.h"

KAMAK_BEGIN_DECLS

/** An OAuth 2.1 client: discovers authorization servers, authorizes, and keeps tokens. */
typedef struct kamak_oauth_client kamak_oauth_client;

/**
 * This client's identity at one authorization server: registered beforehand
 * (::kamak_oauth_client_options.credentials), or by Dynamic Client Registration
 * (::kamak_oauth_client_options.save_registration).
 */
typedef struct kamak_oauth_credentials {
    uint32_t struct_size;      /**< sizeof(kamak_oauth_credentials); set by the INIT macro. */
    const char *issuer;        /**< The authorization server's issuer identifier, exactly. */
    const char *client_id;     /**< Required. */
    const char *client_secret; /**< NULL: a public client. */
    /**
     * `none`, or with a secret `client_secret_basic` or `client_secret_post`.
     * NULL: chosen from the authorization server's
     * `token_endpoint_auth_methods_supported`.
     */
    const char *token_endpoint_auth_method;
} kamak_oauth_credentials;

/** Initializes an ::kamak_oauth_credentials with its defaults. */
#define KAMAK_OAUTH_CREDENTIALS_INIT KAMAK_STRUCT_INIT(kamak_oauth_credentials)

/**
 * The tokens held for one MCP server: reported by
 * ::kamak_oauth_client_options.save_tokens, given back with
 * kamak_oauth_client_set_tokens().
 */
typedef struct kamak_oauth_tokens {
    uint32_t struct_size; /**< sizeof(kamak_oauth_tokens); set by the INIT macro. */
    /** The MCP server's URL, exactly as the transport was given it. Required. */
    const char *server_url;
    const char *resource;      /**< Its protected resource identifier (RFC 8707). */
    const char *issuer;        /**< The authorization server that issued the tokens. */
    const char *scope;         /**< The scopes requested, space-separated. NULL: none. */
    const char *access_token;  /**< NULL: none. */
    const char *refresh_token; /**< NULL: none. */
    /** When the access token expires, in seconds since the Unix epoch. 0: not known. */
    int64_t expires_at;
} kamak_oauth_tokens;

/** Initializes an ::kamak_oauth_tokens with its defaults. */
#define KAMAK_OAUTH_TOKENS_INIT KAMAK_STRUCT_INIT(kamak_oauth_tokens)

/**
 * Shows @p url, the authorization request, to the user (typically by opening
 * a browser) and waits until the authorization server redirects to
 * @p redirect_uri. Writes the URL of that redirect, query included and
 * NUL-terminated, to @p out (@p cap bytes) and returns #KAMAK_OK. Any other
 * status abandons the authorization: the request fails with
 * #KAMAK_ERR_UNAUTHORIZED.
 */
typedef kamak_status (*kamak_oauth_authorize_fn)(void *user, const char *url,
                                                 const char *redirect_uri, char *out, size_t cap);

/** Options for kamak_oauth_client_create(). */
typedef struct kamak_oauth_client_options {
    uint32_t struct_size; /**< sizeof(kamak_oauth_client_options); set by the INIT macro. */
    /**
     * Required: where the authorization server sends the user back. For a
     * native application a loopback URI such as `http://127.0.0.1:8765/callback`.
     * An `https` URI, `http` to a loopback host, or a private-use scheme
     * (`com.example.app:/callback`); plain `http` to any other host is
     * #KAMAK_ERR_INVALID_ARGUMENT. No fragment.
     */
    const char *redirect_uri;
    kamak_oauth_authorize_fn authorize; /**< Required. */
    void *user;                         /**< Passed to the callbacks. */
    /**
     * Pre-registered clients, one per issuer: @ref credential_count pointers,
     * each to a struct initialized with #KAMAK_OAUTH_CREDENTIALS_INIT. Copied.
     */
    const kamak_oauth_credentials *const *credentials;
    size_t credential_count; /**< Number of entries in `credentials`. */
    /**
     * HTTPS URL of this client's Client ID Metadata Document, used as its
     * `client_id` with authorization servers that advertise
     * `client_id_metadata_document_supported`. NULL: none.
     */
    const char *client_metadata_url;
    /** `client_name` for Dynamic Client Registration. NULL: "libkamak". */
    const char *client_name;
    /**
     * Never register dynamically. Dynamic Client Registration is a deprecated
     * feature, kept for authorization servers without Client ID Metadata
     * Document support: prefer @ref client_metadata_url.
     */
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
    /**
     * Called whenever the tokens held for a server change: after an
     * authorization or a refresh, and when they are dropped (a refused
     * refresh, or a server that names another authorization server or
     * resource). @p tokens has `access_token` and `refresh_token` both NULL
     * when the server's tokens are to be forgotten. @p tokens and its strings
     * are valid only during the call. Optional.
     */
    void (*save_tokens)(void *user, const kamak_oauth_tokens *tokens);
    /**
     * Called after Dynamic Client Registration with the new registration,
     * which is valid only during the call. Without it saved and given back, a
     * new ::kamak_oauth_client registers again. Optional.
     */
    void (*save_registration)(void *user, const kamak_oauth_credentials *registration);
    /**
     * Reports the first Dynamic Client Registration this client makes (a
     * deprecated feature), with @ref user. NULL: not reported.
     */
    kamak_deprecation_fn on_deprecation;
    /**
     * Refuse authorization servers without RFC 9207 support, whose metadata
     * lacks `authorization_response_iss_parameter_supported`. Without `iss` in
     * the redirect, nothing tells the client which authorization server issued
     * the code: a malicious one that it was sent to can pass on a code the user
     * obtained from another, and receive it with its PKCE verifier (a mix-up
     * attack). Whatever this setting, `iss` is checked whenever it is sent, and
     * required whenever the server advertises it. Off by default because many
     * authorization servers do not support RFC 9207 yet.
     */
    bool require_iss;
} kamak_oauth_client_options;

/** Initializes an ::kamak_oauth_client_options with its defaults. */
#define KAMAK_OAUTH_CLIENT_OPTIONS_INIT KAMAK_STRUCT_INIT(kamak_oauth_client_options)

/**
 * Creates an OAuth client. Fails with #KAMAK_ERR_UNSUPPORTED when libkamak was
 * built without libcurl, and with #KAMAK_ERR_INVALID_ARGUMENT when
 * `redirect_uri` or `authorize` is missing or a URL is malformed.
 */
KAMAK_NODISCARD KAMAK_API kamak_status
kamak_oauth_client_create(const kamak_oauth_client_options *options, kamak_oauth_client **out);

/** Frees the client and wipes its tokens and secrets. NULL is ignored. */
KAMAK_API void kamak_oauth_client_destroy(kamak_oauth_client *client);

/**
 * Authorizes for the MCP server at @p server_url now, without waiting for it
 * to refuse a request: discovers its metadata at the well-known URIs and runs
 * the flow. Returns #KAMAK_OK when a token is held, else
 * #KAMAK_ERR_UNAUTHORIZED (or #KAMAK_ERR_NO_MEMORY).
 */
KAMAK_NODISCARD KAMAK_API kamak_status kamak_oauth_client_authorize(kamak_oauth_client *client,
                                                                    const char *server_url);

/**
 * Gives the client tokens saved earlier for @p tokens->server_url, replacing
 * any it holds for that URL; with `access_token` and `refresh_token` both
 * NULL, forgets them. Copied. The tokens are used as they are: the first
 * request sends the access token, and a `401` tries the refresh token (after
 * fetching the issuer's metadata) before a new authorization. A server whose
 * protected resource metadata later names another issuer or resource makes
 * the client drop them.
 *
 * Fails with #KAMAK_ERR_INVALID_ARGUMENT when `server_url` is missing, or when a
 * token is given without `resource` and `issuer`, `server_url` is not an
 * https URL (http only for loopback hosts), `resource` does not name the
 * server (the same origin, and a path prefix of its URL), `issuer` is not an
 * https URL (http only when the server and the issuer are both on loopback
 * hosts), or a token or `scope` holds characters a token or scope cannot.
 * Also fails so when called from one of the client's callbacks.
 */
KAMAK_NODISCARD KAMAK_API kamak_status
kamak_oauth_client_set_tokens(kamak_oauth_client *client, const kamak_oauth_tokens *tokens);

/**
 * Gives the client a registration saved earlier, replacing any it holds for
 * @p registration->issuer (pre-registered credentials included). Copied.
 * Fails with #KAMAK_ERR_INVALID_ARGUMENT when `issuer` or `client_id` is missing
 * or empty, or `token_endpoint_auth_method` is not one of those listed for it
 * (a secret method without `client_secret` included).
 */
KAMAK_NODISCARD KAMAK_API kamak_status kamak_oauth_client_set_registration(
    kamak_oauth_client *client, const kamak_oauth_credentials *registration);

/* ---- Loopback redirect helper (RFC 8252) ------------------------------------------------- */

/**
 * Receives the authorization response of a native application at a loopback
 * redirect URI, `http://127.0.0.1:<port><path>`. Available in every build.
 *
 * @code
 * kamak_oauth_loopback *lb = NULL;
 * kamak_status st = kamak_oauth_loopback_create(NULL, &lb);    // a free port, "/callback"
 * kamak_oauth_client_options o = KAMAK_OAUTH_CLIENT_OPTIONS_INIT;
 * o.redirect_uri = kamak_oauth_loopback_redirect_uri(lb);
 * o.authorize = kamak_oauth_loopback_authorize;
 * o.user = lb;
 * @endcode
 *
 * It listens from kamak_oauth_loopback_create() until
 * kamak_oauth_loopback_destroy(), so the redirect URI stays the same for every
 * authorization of the OAuth client. Only kamak_oauth_loopback_cancel() may be
 * called from another thread.
 */
typedef struct kamak_oauth_loopback kamak_oauth_loopback;

/** Options for kamak_oauth_loopback_create(). */
typedef struct kamak_oauth_loopback_options {
    uint32_t struct_size; /**< sizeof(kamak_oauth_loopback_options); set by the INIT macro. */
    /**
     * The port to listen on. 0: one the system chooses. Authorization servers
     * must accept any port in a loopback redirect URI (RFC 8252 §7.3); give a
     * fixed one only for a server that does not.
     */
    uint16_t port;
    /** The redirect URI's path: `/`, then letters, digits, `-._~` and `/`. NULL: "/callback". */
    const char *path;
    /** How long kamak_oauth_loopback_authorize() waits for the redirect. 0: 5 minutes. */
    uint32_t timeout_ms;
    /**
     * Shows the authorization URL to the user, for example by opening a
     * browser or printing it. Returns #KAMAK_OK once it is shown; another status
     * ends the authorization with that status. NULL: kamak_oauth_open_browser().
     */
    kamak_status (*open_url)(void *user, const char *url);
    void *user; /**< Passed to open_url. */
} kamak_oauth_loopback_options;

/** Initializes an ::kamak_oauth_loopback_options with its defaults. */
#define KAMAK_OAUTH_LOOPBACK_OPTIONS_INIT KAMAK_STRUCT_INIT(kamak_oauth_loopback_options)

/**
 * Starts listening at `127.0.0.1`. @p options may be NULL for the defaults.
 * Fails with #KAMAK_ERR_INVALID_ARGUMENT for a malformed path, and with
 * #KAMAK_ERR_IO when the port cannot be bound (for example, a fixed port that
 * is in use).
 */
KAMAK_NODISCARD KAMAK_API kamak_status kamak_oauth_loopback_create(
    const kamak_oauth_loopback_options *options, kamak_oauth_loopback **out);

/** Stops listening and frees the helper. NULL is ignored. */
KAMAK_API void kamak_oauth_loopback_destroy(kamak_oauth_loopback *loopback);

/**
 * The redirect URI, `http://127.0.0.1:<port><path>`, for
 * ::kamak_oauth_client_options.redirect_uri. Valid until the helper is
 * destroyed.
 */
KAMAK_API const char *kamak_oauth_loopback_redirect_uri(const kamak_oauth_loopback *loopback);

/**
 * An ::kamak_oauth_authorize_fn, with the helper as its @p loopback (the
 * client's `user`). An application that needs `user` for its other callbacks
 * calls this from its own `authorize` callback instead.
 *
 * Shows @p url (see ::kamak_oauth_loopback_options.open_url), then waits for
 * the browser's request to the redirect URI that carries the `state` of
 * @p url. That request is answered with a page that sends the user back to
 * the application, and its URL is written to @p out. Other requests (another
 * path or `state`, another method, a `Host` other than the redirect URI's)
 * are refused, and the wait goes on.
 *
 * Returns #KAMAK_OK; #KAMAK_ERR_TIMEOUT or #KAMAK_ERR_CANCELLED; the status of
 * `open_url`; #KAMAK_ERR_BUFFER_TOO_SMALL when the redirect URL does not fit;
 * #KAMAK_ERR_INVALID_ARGUMENT when @p redirect_uri is not the helper's or
 * @p url has no `state`; or #KAMAK_ERR_IO. One wait at a time.
 */
KAMAK_NODISCARD KAMAK_API kamak_status kamak_oauth_loopback_authorize(void *loopback,
                                                                      const char *url,
                                                                      const char *redirect_uri,
                                                                      char *out, size_t cap);

/**
 * Ends the wait in progress with #KAMAK_ERR_CANCELLED, or the next one if none
 * is in progress, for example when the user gives up. Any thread may call it.
 */
KAMAK_API void kamak_oauth_loopback_cancel(kamak_oauth_loopback *loopback);

/**
 * Opens an `http` or `https` @p url in the user's default browser, without
 * waiting for it: `ShellExecuteW` on Windows, `open` on macOS, `xdg-open`
 * elsewhere. Fails with #KAMAK_ERR_INVALID_ARGUMENT for another scheme or a
 * character other than visible ASCII, with #KAMAK_ERR_UNSUPPORTED when there is
 * no `xdg-open`, and with #KAMAK_ERR_IO when the launcher fails.
 */
KAMAK_NODISCARD KAMAK_API kamak_status kamak_oauth_open_browser(const char *url);

KAMAK_END_DECLS

#endif /* KAMAK_OAUTH_H */
