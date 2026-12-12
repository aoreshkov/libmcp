/* SPDX-License-Identifier: Apache-2.0 */
/**
 * @file auth.h
 * @brief Authorization: the MCP server as an OAuth 2.1 resource server.
 *
 * Set ::kamak_http_options.auth to protect a Streamable HTTP endpoint. Every
 * request must then carry `Authorization: Bearer <token>`:
 *
 *  - no token: `401` with `WWW-Authenticate: Bearer resource_metadata="…"`
 *    (and `scope="…"` when ::kamak_auth_resource_options.required_scopes is set);
 *  - a malformed `Authorization` header: `400` with `error="invalid_request"`;
 *  - a token that ::kamak_auth_resource_options.verify rejects, that has
 *    expired, or whose audience does not name this resource: `401` with
 *    `error="invalid_token"`;
 *  - a valid token without every scope the operation needs: `403` with
 *    `error="insufficient_scope"` and `scope="…"` listing all of them.
 *
 * The Protected Resource Metadata document (RFC 9728) is served by the
 * built-in server at the well-known path derived from the resource
 * identifier, and by kamak_http_endpoint_metadata() for other HTTP servers.
 *
 * Tokens are checked before the request is processed. The token's subject
 * becomes the request's principal (kamak_call_principal()), which is bound into
 * `requestState` and into sessions; its scopes are available through
 * kamak_call_has_scope(). The token itself is never passed to handlers: a
 * server that calls upstream APIs must obtain its own tokens for them.
 *
 * Over stdio, the specification leaves credentials to the environment; this
 * module applies to HTTP only.
 */
#ifndef KAMAK_AUTH_H
#define KAMAK_AUTH_H

#include "kamak/core.h"

KAMAK_BEGIN_DECLS

/** What a verified token grants; filled in by ::kamak_auth_verify_fn. */
typedef struct kamak_auth_grant kamak_auth_grant;

/**
 * The token's subject: the request's principal, which sessions and
 * `requestState` are bound to. Copied. It must identify the caller uniquely
 * across every issuer that `verify` accepts: with tokens from several
 * authorization servers, include the issuer (for example `iss`, a space, then
 * `sub`). Without a subject the request has no principal, and sessions and
 * `requestState` are then shared by every such token. At most 64 KiB
 * (#KAMAK_ERR_LIMIT_EXCEEDED); a failed call leaves the grant unchanged.
 */
KAMAK_NODISCARD KAMAK_API kamak_status kamak_auth_grant_set_subject(kamak_auth_grant *grant,
                                                                    kamak_str subject);
/**
 * An audience the token was issued for (the `aud` claim, or the audience an
 * introspection response reports). Copied. A token is accepted only if one of
 * its audiences equals one of ::kamak_auth_resource_options.audiences.
 */
KAMAK_NODISCARD KAMAK_API kamak_status kamak_auth_grant_add_audience(kamak_auth_grant *grant,
                                                                     kamak_str audience);
/**
 * Granted scopes as a space-separated list (the `scope` claim). May be called
 * more than once. #KAMAK_ERR_INVALID_ARGUMENT if a scope has characters RFC 6749
 * does not allow, and #KAMAK_ERR_LIMIT_EXCEEDED past 64 KiB in all; a failed
 * call adds none. To model scope hierarchies, add the narrower scopes that a
 * granted broader scope implies.
 */
KAMAK_NODISCARD KAMAK_API kamak_status kamak_auth_grant_add_scopes(kamak_auth_grant *grant,
                                                                   kamak_str scopes);
/** Expiry as seconds since the Unix epoch (the `exp` claim). 0: none. */
KAMAK_API void kamak_auth_grant_set_expiry(kamak_auth_grant *grant, int64_t unix_seconds);

/**
 * Validates an access token (signature and issuer for a JWT, or token
 * introspection) and describes it through @p grant. Return #KAMAK_OK if the
 * token is valid; #KAMAK_ERR_IO, #KAMAK_ERR_TIMEOUT or #KAMAK_ERR_NO_MEMORY if it
 * cannot be checked now (`503`); any other status rejects it (`401`).
 *
 * The library then rejects the token unless one of its audiences names this
 * resource, and if its expiry has passed: report both facts as they are, do
 * not filter them. Runs on the thread that handles the request, and may run
 * concurrently with itself.
 */
typedef kamak_status (*kamak_auth_verify_fn)(void *user, kamak_str token, kamak_auth_grant *grant);

/**
 * The scopes an operation needs beyond
 * ::kamak_auth_resource_options.required_scopes. @p method is the JSON-RPC
 * method and @p name the tool or prompt name or the resource URI (empty for
 * other methods, for responses and for session streams). Called for each
 * message of a batch, which needs the scopes of all of them. Set @p *scopes to an
 * array that stays valid until the endpoint is destroyed (or to NULL), and
 * @p *count to its length. Any status other than #KAMAK_OK answers `500`.
 */
typedef kamak_status (*kamak_auth_scopes_fn)(void *user, kamak_str method, kamak_str name,
                                             const kamak_str **scopes, size_t *count);

/** The resource server's configuration. Everything is copied. */
typedef struct kamak_auth_resource_options {
    uint32_t struct_size; /**< sizeof(kamak_auth_resource_options); set by the INIT macro. */
    /**
     * The canonical URI of the MCP endpoint (RFC 8707), as clients reach it:
     * `https://mcp.example.com/mcp`. `http` is accepted for loopback hosts
     * (`localhost`, `127.x.y.z`, `[::1]`) only. Required.
     */
    kamak_str resource;
    /** Issuer identifiers of the authorization servers. At least one. */
    const kamak_str *authorization_servers;
    size_t authorization_server_count; /**< Number of entries in `authorization_servers`. */
    /** Advertised in the metadata document. Optional. */
    const kamak_str *scopes_supported;
    size_t scopes_supported_count; /**< Number of entries in `scopes_supported`. */
    /** Needed for every request; listed in the `401` challenge. Optional. */
    const kamak_str *required_scopes;
    size_t required_scope_count; /**< Number of entries in `required_scopes`. */
    /** Accepted token audiences. NULL: the resource URI only. */
    const kamak_str *audiences;
    size_t audience_count;            /**< Number of entries in `audiences`. */
    kamak_str resource_name;          /**< Human-readable name for the document. Optional. */
    kamak_str resource_documentation; /**< URL of developer documentation. Optional. */
    /**
     * Where the metadata document is served. Empty: the path-inserted
     * well-known URI, `https://mcp.example.com/.well-known/oauth-protected-resource/mcp`,
     * with any trailing slash of the resource path left out, as clients do.
     */
    kamak_str metadata_url;
    kamak_auth_verify_fn verify;           /**< Required. */
    kamak_auth_scopes_fn operation_scopes; /**< Optional. */
    void *user;                            /**< Passed to both callbacks. */
} kamak_auth_resource_options;

/** Initializes an ::kamak_auth_resource_options with its defaults. */
#define KAMAK_AUTH_RESOURCE_OPTIONS_INIT KAMAK_STRUCT_INIT(kamak_auth_resource_options)

KAMAK_END_DECLS

#endif /* KAMAK_AUTH_H */
