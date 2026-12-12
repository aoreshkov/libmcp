/* SPDX-License-Identifier: Apache-2.0 */
/*
 * Incremental parser for Server-Sent Events (WHATWG HTML, "Parsing an event
 * stream"): CRLF, LF or CR line endings, an optional leading BOM, comments,
 * multi-line data. Portable core: no OS dependencies.
 */
#ifndef KAMAK_SSE_H
#define KAMAK_SSE_H

#include "buf.h"
#include "internal.h"

/* One dispatched event. @p event is "message" unless an `event:` field set it. */
typedef kamak_status (*kamak__sse_event_fn)(void *user, kamak_str event, kamak_str data);

typedef struct kamak__sse {
    kamak__buf line;  /* the line being read, without its terminator */
    kamak__buf data;  /* data of the event being read */
    kamak__buf event; /* event type of the event being read */
    char id_buf[256]; /* the `id` field of the event being read */
    size_t id_buf_len;
    char last_id[256]; /* the last event ID: id_buf as of the last dispatch */
    size_t last_id_len;
    int64_t retry_ms; /* the last valid `retry` field; -1: none */
    size_t bom_len;   /* bytes of a leading BOM read so far */
    bool started;     /* past the optional BOM */
    bool after_cr;    /* the previous byte was CR: a following LF belongs to it */
    bool has_data;    /* a data field was seen */
    bool failed;
} kamak__sse;

/*
 * @p max_event bounds a line and an event's data (0: 4 MiB). `id` values
 * longer than 255 bytes are ignored.
 */
KAMAK__HIDDEN void kamak__sse_init(kamak__sse *p, const kamak_allocator *alloc, size_t max_event);
KAMAK__HIDDEN void kamak__sse_dispose(kamak__sse *p);

/*
 * Feeds bytes; dispatches each complete event to @p fn. Returns KAMAK_OK,
 * KAMAK_ERR_LIMIT_EXCEEDED, KAMAK_ERR_NO_MEMORY or the first error of @p fn;
 * after an error the parser refuses further input.
 */
KAMAK__HIDDEN kamak_status kamak__sse_feed(kamak__sse *p, const char *bytes, size_t len,
                                           kamak__sse_event_fn fn, void *user);

#endif /* KAMAK_SSE_H */
