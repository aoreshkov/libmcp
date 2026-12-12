/* SPDX-License-Identifier: Apache-2.0 */
/* Authorization internals: the OAuth client as the HTTP client transport uses it. */
#ifndef KAMAK_OAUTH_INTERNAL_H
#define KAMAK_OAUTH_INTERNAL_H

#include "kamak/oauth.h"

#include "internal.h"

/*
 * The access token held for the server at @p server_url (NUL-terminated), or
 * NULL. *gen receives its generation (0: none), which identifies the token in
 * kamak__oauth_challenge(). Valid until the next call on @p oc.
 */
KAMAK__HIDDEN const char *kamak__oauth_token(kamak_oauth_client *oc, const char *server_url,
                                             uint64_t *gen);

/*
 * The server refused a request sent with token generation @p gen (0: none):
 * @p http_status 401 or 403, @p challenge its WWW-Authenticate values joined
 * by ", ". @p attempt counts the earlier refusals of the same request.
 * KAMAK_OK: a newer token is held; send the request again. Otherwise
 * KAMAK_ERR_UNAUTHORIZED or KAMAK_ERR_NO_MEMORY.
 */
KAMAK__HIDDEN kamak_status kamak__oauth_challenge(kamak_oauth_client *oc, const char *server_url,
                                                  int http_status, kamak_str challenge,
                                                  uint64_t gen, unsigned attempt);

/* The parameters of the first Bearer challenge in a WWW-Authenticate value. */
typedef struct kamak__bearer_challenge {
    bool found;
    kamak_str resource_metadata; /* views into the header; empty when absent */
    kamak_str scope;
    kamak_str error;
} kamak__bearer_challenge;

/*
 * Parses @p header (RFC 9110 §11.6.1: challenges with auth-params or token68,
 * separated by commas). A quoted value with a backslash escape is ignored:
 * none of the parameters read may contain `"` or `\`.
 */
KAMAK__HIDDEN void kamak__oauth_parse_challenge(kamak_str header, kamak__bearer_challenge *out);

/*
 * Whether the protected resource @p resource names the server at @p server_url:
 * the same origin, and a path that is a prefix of the server's on a segment
 * boundary.
 */
KAMAK__HIDDEN bool kamak__oauth_resource_covers(kamak_str resource, kamak_str server_url);

/*
 * For fuzzing: takes @p prm, then @p as, as the Protected Resource Metadata
 * and the authorization server metadata that discovery fetched for the server
 * at @p server_url, without sending a request. KAMAK_OK if both are accepted;
 * KAMAK_ERR_UNSUPPORTED without the HTTP client.
 */
KAMAK__HIDDEN kamak_status kamak__oauth_take_metadata(kamak_oauth_client *oc,
                                                      const char *server_url, kamak_str prm,
                                                      kamak_str as);

/* Whether bearer tokens may be sent to @p url: https, or http on a loopback host. */
KAMAK__HIDDEN bool kamak__oauth_url_secure(const char *url);

#endif /* KAMAK_OAUTH_INTERNAL_H */
