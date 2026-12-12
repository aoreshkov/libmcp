/* SPDX-License-Identifier: Apache-2.0 */
#include <stdio.h>
#include <string.h>

#include "sse.h"
#include "utest.h"

typedef struct got {
    char text[1024];
    int count;
    int fail_at;
} got;

static kamak_status on_event(void *user, kamak_str event, kamak_str data)
{
    got *g = user;
    if (g->count++ == g->fail_at) {
        return KAMAK_ERR_IO;
    }
    size_t n = strlen(g->text);
    snprintf(g->text + n, sizeof g->text - n, "[%.*s|%.*s]", (int)event.len, event.ptr,
             (int)data.len, data.ptr);
    return KAMAK_OK;
}

static void parse_split(const char *in, size_t len, size_t split, got *g)
{
    kamak__sse p;
    kamak__sse_init(&p, NULL, 0);
    memset(g, 0, sizeof *g);
    g->fail_at = -1;
    if (kamak__sse_feed(&p, in, split, on_event, g) == KAMAK_OK) {
        (void)kamak__sse_feed(&p, in + split, len - split, on_event, g);
    }
    kamak__sse_dispose(&p);
}

UTEST(sse, events_at_every_split_point)
{
    static const char in[] = "\xEF\xBB\xBF: comment\r\n"
                             "event: message\r\n"
                             "data: {\"a\":1}\r\n"
                             "\r\n"
                             "data:x\rdata: y\r\r"
                             "id: 7\nretry: 10\nunknown\ndata\n\n"
                             "event:other\ndata: z\n\n"
                             ": keepalive\n\n"
                             "data: incomplete";
    const char *want = "[message|{\"a\":1}][message|x\ny][message|][other|z]";
    for (size_t split = 0; split <= sizeof in - 1; split++) {
        got g;
        parse_split(in, sizeof in - 1, split, &g);
        EXPECT_STREQ(want, g.text);
    }
}

UTEST(sse, a_bom_is_skipped_at_every_split_point)
{
    static const char in[] = "\xEF\xBB\xBF"
                             "data: first\n\n";
    for (size_t split = 0; split <= sizeof in - 1; split++) {
        got g;
        parse_split(in, sizeof in - 1, split, &g);
        EXPECT_STREQ("[message|first]", g.text);
    }
}

/* The start of a BOM that does not become one is data. */
UTEST(sse, half_a_bom_is_data)
{
    static const char in[] = "\xEF\xBB" /* part of the first field's name */
                             "data: lost\n"
                             "data: kept\n\n";
    for (size_t split = 0; split <= sizeof in - 1; split++) {
        got g;
        parse_split(in, sizeof in - 1, split, &g);
        EXPECT_STREQ("[message|kept]", g.text);
    }
}

UTEST(sse, limits_and_callback_errors)
{
    kamak__sse p;
    got g;
    memset(&g, 0, sizeof g);
    g.fail_at = -1;
    kamak__sse_init(&p, NULL, 8);
    EXPECT_EQ(KAMAK_ERR_LIMIT_EXCEEDED, kamak__sse_feed(&p, "data: 123456789\n", 16, on_event, &g));
    EXPECT_EQ(KAMAK_ERR_INVALID_ARGUMENT, kamak__sse_feed(&p, "\n", 1, on_event, &g));
    kamak__sse_dispose(&p);

    memset(&g, 0, sizeof g);
    g.fail_at = 0;
    kamak__sse_init(&p, NULL, 0);
    EXPECT_EQ(KAMAK_ERR_IO, kamak__sse_feed(&p, "data: a\n\ndata: b\n\n", 18, on_event, &g));
    EXPECT_EQ(1, g.count);
    kamak__sse_dispose(&p);
}

UTEST(sse, last_event_id_and_retry)
{
    kamak__sse p;
    kamak__sse_init(&p, NULL, 0);
    got g;
    memset(&g, 0, sizeof g);
    g.fail_at = -1;
    /* A priming event: id and retry, empty data (no dispatch, but the id counts). */
    static const char a[] = "id: event-1\nretry: 500\ndata: \n\n";
    ASSERT_EQ(KAMAK_OK, kamak__sse_feed(&p, a, sizeof a - 1, on_event, &g));
    EXPECT_EQ(500, p.retry_ms);
    EXPECT_EQ(7u, p.last_id_len);
    EXPECT_EQ(0, memcmp(p.last_id, "event-1", 7));
    /* An id persists until replaced; an invalid retry is ignored; NUL in an id is ignored. */
    static const char b[] = "retry: 12a\ndata: x\n\nid: e\0vil\ndata: y\n\nid: 2\ndata: z\n\n";
    ASSERT_EQ(KAMAK_OK, kamak__sse_feed(&p, b, sizeof b - 1, on_event, &g));
    EXPECT_EQ(500, p.retry_ms);
    EXPECT_EQ(1u, p.last_id_len);
    EXPECT_EQ('2', p.last_id[0]);
    /* An id field seen but not yet dispatched does not move the last event ID. */
    static const char c[] = "id: 3\ndata: w\n";
    ASSERT_EQ(KAMAK_OK, kamak__sse_feed(&p, c, sizeof c - 1, on_event, &g));
    EXPECT_EQ('2', p.last_id[0]);
    kamak__sse_dispose(&p);
}
