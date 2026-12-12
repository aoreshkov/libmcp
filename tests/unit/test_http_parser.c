/* SPDX-License-Identifier: Apache-2.0 */
/* Strict HTTP/1.1 request-head parser. */
#include <stdlib.h>
#include <string.h>

#include "http_parser.h"
#include "utest.h"

static const kamak__http_limits LIM = {8192, 100, 4096};

static kamak__http_parse parse(const char *s, kamak__http_request_head *h)
{
    return kamak__http_parse_head(s, strlen(s), &LIM, h);
}

static int status_of(const char *s)
{
    kamak__http_request_head h;
    return parse(s, &h) == KAMAK__HTTP_ERROR ? h.status : 0;
}

static bool str_is(kamak_str s, const char *c)
{
    return s.len == strlen(c) && memcmp(s.ptr, c, s.len) == 0;
}

UTEST(http_parser, parses_a_post)
{
    const char *req = "POST /mcp?x=1 HTTP/1.1\r\n"
                      "Host: localhost:3001\r\n"
                      "Content-Type:application/json \r\n"
                      "Content-Length: 12\r\n"
                      "X-Empty:\r\n"
                      "\r\n"
                      "{\"a\":\"body\"}";
    kamak__http_request_head h;
    ASSERT_EQ(KAMAK__HTTP_DONE, parse(req, &h));
    EXPECT_TRUE(str_is(h.method, "POST"));
    EXPECT_TRUE(str_is(h.target, "/mcp?x=1"));
    EXPECT_TRUE(str_is(h.path, "/mcp"));
    EXPECT_EQ(1, h.minor);
    ASSERT_EQ((size_t)4, h.header_count);
    EXPECT_TRUE(str_is(h.headers[1].value, "application/json")); /* OWS trimmed */
    EXPECT_TRUE(str_is(h.headers[3].value, ""));
    EXPECT_TRUE(h.has_content_length);
    EXPECT_EQ((uint64_t)12, h.content_length);
    EXPECT_TRUE(h.keep_alive);
    EXPECT_FALSE(h.expect_continue);
    EXPECT_EQ(strlen(req) - 12, h.head_len);
    EXPECT_TRUE(kamak__http_find(h.headers, h.header_count, KAMAK_STR("content-TYPE")) != NULL);
    EXPECT_TRUE(kamak__http_find(h.headers, h.header_count, KAMAK_STR("Accept")) == NULL);
}

UTEST(http_parser, every_prefix_needs_more)
{
    const char *req = "\r\nPUT /a HTTP/1.0\r\nHost: h\r\nConnection: keep-alive\r\n"
                      "Expect: 100-continue\r\n\r\n";
    size_t len = strlen(req);
    kamak__http_request_head h;
    for (size_t i = 0; i < len; i++) {
        /* A copy of exactly i bytes, so ASan catches reads past the end. */
        char *p = malloc(i + 1);
        ASSERT_TRUE(p != NULL);
        memcpy(p, req, i);
        EXPECT_EQ(KAMAK__HTTP_NEED_MORE, kamak__http_parse_head(p, i, &LIM, &h));
        free(p);
    }
    ASSERT_EQ(KAMAK__HTTP_DONE, parse(req, &h));
    EXPECT_EQ(0, h.minor);
    EXPECT_TRUE(h.keep_alive);
    EXPECT_FALSE(h.expect_continue); /* not for HTTP/1.0 */
    EXPECT_FALSE(h.has_content_length);
}

UTEST(http_parser, connection_semantics)
{
    kamak__http_request_head h;
    ASSERT_EQ(KAMAK__HTTP_DONE,
              parse("GET / HTTP/1.1\r\nHost: h\r\nConnection: x, Close\r\n\r\n", &h));
    EXPECT_FALSE(h.keep_alive);
    ASSERT_EQ(KAMAK__HTTP_DONE, parse("GET / HTTP/1.0\r\n\r\n", &h));
    EXPECT_FALSE(h.keep_alive);
    ASSERT_EQ(KAMAK__HTTP_DONE,
              parse("POST / HTTP/1.1\r\nHost: h\r\nExpect: 100-Continue\r\n\r\n", &h));
    EXPECT_TRUE(h.expect_continue);
}

UTEST(http_parser, rejects_smuggling_vectors)
{
    /* Framing ambiguity. */
    EXPECT_EQ(400, status_of("POST / HTTP/1.1\r\nHost: h\r\nContent-Length: 1\r\n"
                             "Transfer-Encoding: chunked\r\n\r\n"));
    EXPECT_EQ(400, status_of("POST / HTTP/1.1\r\nHost: h\r\nContent-Length: 1\r\n"
                             "Content-Length: 1\r\n\r\n"));
    EXPECT_EQ(400, status_of("POST / HTTP/1.1\r\nHost: h\r\nContent-Length: 1,1\r\n\r\n"));
    EXPECT_EQ(400, status_of("POST / HTTP/1.1\r\nHost: h\r\nContent-Length: +1\r\n\r\n"));
    EXPECT_EQ(400, status_of("POST / HTTP/1.1\r\nHost: h\r\nContent-Length: \r\n\r\n"));
    EXPECT_EQ(400, status_of("POST / HTTP/1.1\r\nHost: h\r\nContent-Length: "
                             "1234567890123456789\r\n\r\n"));
    EXPECT_EQ(411, status_of("POST / HTTP/1.1\r\nHost: h\r\nTransfer-Encoding: chunked\r\n\r\n"));
    EXPECT_EQ(501, status_of("POST / HTTP/1.1\r\nHost: h\r\nTransfer-Encoding: gzip\r\n\r\n"));
    /* Line structure. */
    EXPECT_EQ(400, status_of("GET / HTTP/1.1\nHost: h\r\n\r\n"));
    EXPECT_EQ(400, status_of("GET / HTTP/1.1\r\nHost: h\n\r\n"));
    EXPECT_EQ(400, status_of("GET / HTTP/1.1\r\nHost: h\rX: y\r\n\r\n"));
    EXPECT_EQ(400, status_of("GET / HTTP/1.1\r\nHost: h\r\n folded\r\n\r\n"));
    EXPECT_EQ(400, status_of("GET / HTTP/1.1\r\nHost : h\r\n\r\n"));
    EXPECT_EQ(400, status_of("GET / HTTP/1.1\r\nHo(st: h\r\n\r\n"));
    EXPECT_EQ(400, status_of("GET / HTTP/1.1\r\n: h\r\n\r\n"));
    EXPECT_EQ(400, status_of("GET / HTTP/1.1\r\nHost: h\x01\r\n\r\n"));
    EXPECT_EQ(400, status_of("GET / HTTP/1.1\r\nHost: h\x7f\r\n\r\n"));
    EXPECT_EQ(400, status_of("\rGET / HTTP/1.1\r\n\r\n"));
    /* Request line. */
    EXPECT_EQ(400, status_of("GET  / HTTP/1.1\r\nHost: h\r\n\r\n"));
    EXPECT_EQ(400, status_of("G@T / HTTP/1.1\r\nHost: h\r\n\r\n"));
    EXPECT_EQ(400, status_of("GET http://h/ HTTP/1.1\r\nHost: h\r\n\r\n"));
    EXPECT_EQ(400, status_of("GET * HTTP/1.1\r\nHost: h\r\n\r\n"));
    EXPECT_EQ(400, status_of("GET /a#b HTTP/1.1\r\nHost: h\r\n\r\n"));
    EXPECT_EQ(400, status_of("GET / HTTP/1.1 \r\nHost: h\r\n\r\n"));
    EXPECT_EQ(400, status_of("GET / http/1.1\r\nHost: h\r\n\r\n"));
    EXPECT_EQ(400, status_of("GET / HTTP/1.1x\r\nHost: h\r\n\r\n"));
    EXPECT_EQ(505, status_of("GET / HTTP/2.0\r\nHost: h\r\n\r\n"));
    EXPECT_EQ(505, status_of("GET / HTTP/1.2\r\nHost: h\r\n\r\n"));
    EXPECT_EQ(505, status_of("GET / HTTP/2"));    /* detected early */
    EXPECT_EQ(505, status_of("GET / HTTP/1.9"));  /* detected early */
    EXPECT_EQ(400, status_of("GET / HTTP/1.1x")); /* detected early */
    /* Host. */
    EXPECT_EQ(400, status_of("GET / HTTP/1.1\r\n\r\n"));
    EXPECT_EQ(400, status_of("GET / HTTP/1.1\r\nHost: a\r\nHost: b\r\n\r\n"));
    EXPECT_EQ(400, status_of("GET / HTTP/1.1\r\nHost:\r\n\r\n"));
    /* Expectations. */
    EXPECT_EQ(417, status_of("GET / HTTP/1.1\r\nHost: h\r\nExpect: something\r\n\r\n"));
}

UTEST(http_parser, enforces_limits)
{
    kamak__http_limits lim = {64, 2, 16};
    kamak__http_request_head h;
    const char *long_target = "GET /aaaaaaaaaaaaaaaaaaaaaaaa HTTP/1.1\r\n\r\n";
    ASSERT_EQ(KAMAK__HTTP_ERROR,
              kamak__http_parse_head(long_target, strlen(long_target), &lim, &h));
    EXPECT_EQ(414, h.status);
    const char *many = "GET / HTTP/1.1\r\nHost: h\r\nA: 1\r\nB: 2\r\n\r\n";
    ASSERT_EQ(KAMAK__HTTP_ERROR, kamak__http_parse_head(many, strlen(many), &lim, &h));
    EXPECT_EQ(431, h.status);
    const char *big =
        "GET / HTTP/1.1\r\nHost: hhhhhhhhhhhhhhhhhhhhhhhhhhhhhhhhhhhhhhhhhhhhhhhhhh\r\n";
    ASSERT_EQ(KAMAK__HTTP_ERROR, kamak__http_parse_head(big, strlen(big), &lim, &h));
    EXPECT_EQ(431, h.status);
    /* An endless request line without a target limit hit: 414 at the head limit. */
    kamak__http_limits lim2 = {32, 2, 1024};
    const char *endless = "GET /aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa";
    ASSERT_EQ(KAMAK__HTTP_ERROR, kamak__http_parse_head(endless, strlen(endless), &lim2, &h));
    EXPECT_EQ(414, h.status);
}

UTEST(http_parser, helpers)
{
    EXPECT_TRUE(kamak__http_list_has(KAMAK_STR("a, b ,\tC"), KAMAK_STR("c")));
    EXPECT_TRUE(kamak__http_list_has(KAMAK_STR("close"), KAMAK_STR("close")));
    EXPECT_FALSE(kamak__http_list_has(KAMAK_STR("closed"), KAMAK_STR("close")));
    EXPECT_FALSE(kamak__http_list_has(KAMAK_STR(""), KAMAK_STR("close")));
    EXPECT_STREQ("OK", kamak__http_reason(200));
    EXPECT_STREQ("Content Too Large", kamak__http_reason(413));
    EXPECT_STREQ("Unknown", kamak__http_reason(299));
}
