/* SPDX-License-Identifier: Apache-2.0 */
/*
 * Strict HTTP/1.1 request-head parser (internal), RFC 9110/9112.
 *
 * Pure: no allocation, no I/O; parses the head at the start of a buffer and
 * returns views into it. Hardened against request smuggling: CRLF only (bare
 * CR or LF is an error), no obs-fold, no whitespace before the colon, token
 * method and field names, no CTLs in values, origin-form targets only, a
 * single Host, a single Content-Length of digits, and Transfer-Encoding is
 * refused (with Content-Length: 400; alone: 411 or 501).
 */
#ifndef MCP_HTTP_PARSER_H
#define MCP_HTTP_PARSER_H

#include "internal.h"
#include "mcp/server.h"

#define MCP__HTTP_MAX_HEADERS 100

typedef enum mcp__http_parse {
    MCP__HTTP_NEED_MORE = 0, /* the head is incomplete */
    MCP__HTTP_DONE = 1,      /* the head was parsed; see head_len */
    MCP__HTTP_ERROR = 2      /* invalid; respond with `status` and close */
} mcp__http_parse;

typedef struct mcp__http_limits {
    size_t max_head_bytes;   /* request line + header fields; beyond: 431 (or 414 for the line) */
    size_t max_headers;      /* <= MCP__HTTP_MAX_HEADERS; beyond: 431 */
    size_t max_target_bytes; /* beyond: 414 */
} mcp__http_limits;

typedef struct mcp__http_request_head {
    mcp_str method;
    mcp_str target; /* origin-form: path and optional query */
    mcp_str path;   /* target without the query */
    int minor;      /* HTTP/1.minor: 0 or 1 */
    mcp_header headers[MCP__HTTP_MAX_HEADERS];
    size_t header_count;
    size_t head_len; /* bytes of the head, including the terminating empty line */
    uint64_t content_length;
    bool has_content_length;
    bool keep_alive;      /* after this exchange, per version and Connection */
    bool expect_continue; /* Expect: 100-continue */
    int status;           /* MCP__HTTP_ERROR: the status to answer with */
    const char *reason;   /* MCP__HTTP_ERROR: static English description */
} mcp__http_request_head;

/*
 * Parses the request head at the start of buf. Leading empty lines (CRLF) are
 * skipped, as RFC 9112 section 2.2 allows. Views in *out point into buf.
 */
MCP__HIDDEN mcp__http_parse mcp__http_parse_head(const char *buf, size_t len,
                                                 const mcp__http_limits *limits,
                                                 mcp__http_request_head *out);

/* Case-insensitive ASCII comparison. */
MCP__HIDDEN bool mcp__http_ieq(mcp_str a, mcp_str b);

/* A URL host that names loopback: localhost, [::1] or 127.x.y.z. */
MCP__HIDDEN bool mcp__http_host_is_loopback(mcp_str host);

/* First header named `name`, or NULL. */
MCP__HIDDEN const mcp_header *mcp__http_find(const mcp_header *headers, size_t count, mcp_str name);

/* True if the comma-separated list `value` contains `token` (case-insensitive, OWS-trimmed). */
MCP__HIDDEN bool mcp__http_list_has(mcp_str value, mcp_str token);

/* Standard reason phrase for a status code ("OK", ...); "Unknown" if none. */
MCP__HIDDEN const char *mcp__http_reason(int status);

#endif /* MCP_HTTP_PARSER_H */
