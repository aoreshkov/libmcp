/* SPDX-License-Identifier: Apache-2.0 */
/* Authorization internals: the resource server checks used by the HTTP adapter. */
#ifndef KAMAK_AUTH_INTERNAL_H
#define KAMAK_AUTH_INTERNAL_H

#include "kamak/auth.h"
#include "kamak/json.h"
#include "kamak/protocol.h"

#include "internal.h"

typedef struct kamak__auth_rs kamak__auth_rs;

/* Validates and copies the options. */
KAMAK__HIDDEN kamak_status kamak__auth_rs_create(const kamak_allocator *alloc,
                                                 const kamak_auth_resource_options *o,
                                                 kamak__auth_rs **out);
KAMAK__HIDDEN void kamak__auth_rs_destroy(kamak__auth_rs *rs);

/* The Protected Resource Metadata document (JSON). */
KAMAK__HIDDEN kamak_str kamak__auth_rs_metadata(const kamak__auth_rs *rs);
/* The path at which the document is served ("/.well-known/oauth-protected-resource/mcp"). */
KAMAK__HIDDEN kamak_str kamak__auth_rs_metadata_path(const kamak__auth_rs *rs);

/* The verdict on one request. */
typedef struct kamak__auth_outcome {
    int status;      /* 0: authorized; otherwise the HTTP status to answer with */
    char *challenge; /* the WWW-Authenticate value to send, or NULL */
    char *buf;       /* owns the views below */
    kamak_str principal;
    kamak_str scopes; /* granted, space-separated */
} kamak__auth_outcome;

/*
 * Checks a request: its Authorization header, the token (through verify),
 * then the scopes the operation in `body` (parsed with `limits`) needs. `now` is the wall clock in
 * seconds since the Unix epoch. Release the outcome with
 * kamak__auth_outcome_dispose().
 */
KAMAK__HIDDEN void kamak__auth_rs_check(const kamak__auth_rs *rs, const kamak_header *headers,
                                        size_t header_count, kamak_str body,
                                        const kamak_json_limits *limits, int64_t now,
                                        kamak__auth_outcome *out);
KAMAK__HIDDEN void kamak__auth_outcome_dispose(const kamak__auth_rs *rs, kamak__auth_outcome *o);

/* True if the space-separated list `list` contains `scope`. */
KAMAK__HIDDEN bool kamak__auth_scope_in(kamak_str list, kamak_str scope);

#endif /* KAMAK_AUTH_INTERNAL_H */
