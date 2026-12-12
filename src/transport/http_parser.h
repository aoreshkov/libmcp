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
#ifndef KAMAK_HTTP_PARSER_H
#define KAMAK_HTTP_PARSER_H

#include "internal.h"
#include "kamak/server.h"

#define KAMAK__HTTP_MAX_HEADERS 100

typedef enum kamak__http_parse {
    KAMAK__HTTP_NEED_MORE = 0, /* the head is incomplete */
    KAMAK__HTTP_DONE = 1,      /* the head was parsed; see head_len */
    KAMAK__HTTP_ERROR = 2      /* invalid; respond with `status` and close */
} kamak__http_parse;

typedef struct kamak__http_limits {
    size_t max_head_bytes;   /* request line + header fields; beyond: 431 (or 414 for the line) */
    size_t max_headers;      /* <= KAMAK__HTTP_MAX_HEADERS; beyond: 431 */
    size_t max_target_bytes; /* beyond: 414 */
} kamak__http_limits;

typedef struct kamak__http_request_head {
    kamak_str method;
    kamak_str target; /* origin-form: path and optional query */
    kamak_str path;   /* target without the query */
    int minor;        /* HTTP/1.minor: 0 or 1 */
    kamak_header headers[KAMAK__HTTP_MAX_HEADERS];
    size_t header_count;
    size_t head_len; /* bytes of the head, including the terminating empty line */
    uint64_t content_length;
    bool has_content_length;
    bool keep_alive;      /* after this exchange, per version and Connection */
    bool expect_continue; /* Expect: 100-continue */
    int status;           /* KAMAK__HTTP_ERROR: the status to answer with */
    const char *reason;   /* KAMAK__HTTP_ERROR: static English description */
} kamak__http_request_head;

/*
 * Parses the request head at the start of buf. Leading empty lines (CRLF) are
 * skipped, as RFC 9112 section 2.2 allows. Views in *out point into buf.
 */
KAMAK__HIDDEN kamak__http_parse kamak__http_parse_head(const char *buf, size_t len,
                                                       const kamak__http_limits *limits,
                                                       kamak__http_request_head *out);

/* Case-insensitive ASCII comparison. */
KAMAK__HIDDEN bool kamak__http_ieq(kamak_str a, kamak_str b);

/* A URL host that names loopback: localhost, [::1] or 127.x.y.z. */
KAMAK__HIDDEN bool kamak__http_host_is_loopback(kamak_str host);

/* First header named `name`, or NULL. */
KAMAK__HIDDEN const kamak_header *kamak__http_find(const kamak_header *headers, size_t count,
                                                   kamak_str name);

/* True if the comma-separated list `value` contains `token` (case-insensitive, OWS-trimmed). */
KAMAK__HIDDEN bool kamak__http_list_has(kamak_str value, kamak_str token);

/* Standard reason phrase for a status code ("OK", ...); "Unknown" if none. */
KAMAK__HIDDEN const char *kamak__http_reason(int status);

#endif /* KAMAK_HTTP_PARSER_H */
