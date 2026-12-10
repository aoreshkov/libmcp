/* SPDX-License-Identifier: Apache-2.0 */
/* Authorization internals: the OAuth client as the HTTP client transport uses it. */
#ifndef MCP_OAUTH_INTERNAL_H
#define MCP_OAUTH_INTERNAL_H

#include "mcp/oauth.h"

#include "internal.h"

/*
 * The access token held for the server at @p server_url (NUL-terminated), or
 * NULL. *gen receives its generation (0: none), which identifies the token in
 * mcp__oauth_challenge(). Valid until the next call on @p oc.
 */
MCP__HIDDEN const char *mcp__oauth_token(mcp_oauth_client *oc, const char *server_url,
                                         uint64_t *gen);

/*
 * The server refused a request sent with token generation @p gen (0: none):
 * @p http_status 401 or 403, @p challenge its WWW-Authenticate values joined
 * by ", ". @p attempt counts the earlier refusals of the same request.
 * MCP_OK: a newer token is held; send the request again. Otherwise
 * MCP_ERR_UNAUTHORIZED or MCP_ERR_NO_MEMORY.
 */
MCP__HIDDEN mcp_status mcp__oauth_challenge(mcp_oauth_client *oc, const char *server_url,
                                            int http_status, mcp_str challenge, uint64_t gen,
                                            unsigned attempt);

/* The parameters of the first Bearer challenge in a WWW-Authenticate value. */
typedef struct mcp__bearer_challenge {
    bool found;
    mcp_str resource_metadata; /* views into the header; empty when absent */
    mcp_str scope;
    mcp_str error;
} mcp__bearer_challenge;

/*
 * Parses @p header (RFC 9110 §11.6.1: challenges with auth-params or token68,
 * separated by commas). A quoted value with a backslash escape is ignored:
 * none of the parameters read may contain `"` or `\`.
 */
MCP__HIDDEN void mcp__oauth_parse_challenge(mcp_str header, mcp__bearer_challenge *out);

/*
 * Whether the protected resource @p resource names the server at @p server_url:
 * the same origin, and a path that is a prefix of the server's on a segment
 * boundary.
 */
MCP__HIDDEN bool mcp__oauth_resource_covers(mcp_str resource, mcp_str server_url);

/*
 * For fuzzing: takes @p prm, then @p as, as the Protected Resource Metadata
 * and the authorization server metadata that discovery fetched for the server
 * at @p server_url, without sending a request. MCP_OK if both are accepted;
 * MCP_ERR_UNSUPPORTED without the HTTP client.
 */
MCP__HIDDEN mcp_status mcp__oauth_take_metadata(mcp_oauth_client *oc, const char *server_url,
                                                mcp_str prm, mcp_str as);

/* Whether bearer tokens may be sent to @p url: https, or http on a loopback host. */
MCP__HIDDEN bool mcp__oauth_url_secure(const char *url);

#endif /* MCP_OAUTH_INTERNAL_H */
