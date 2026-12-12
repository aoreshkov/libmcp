/* SPDX-License-Identifier: Apache-2.0 */
#include <string.h>

#include "kamak/stdio.h"
#include "utest.h"

typedef struct io_script {
    const char *in;
    size_t in_len;
    size_t pos;
    size_t chunk; /* bytes returned per read */
    char out[8192];
    size_t out_len;
    bool fail_read;
    bool fail_write;
} io_script;

static kamak_status s_read(void *user, void *buf, size_t cap, size_t *got)
{
    io_script *s = user;
    if (s->fail_read && s->pos == s->in_len) {
        return KAMAK_ERR_IO;
    }
    size_t n = s->in_len - s->pos;
    if (n > s->chunk) {
        n = s->chunk;
    }
    if (n > cap) {
        n = cap;
    }
    memcpy(buf, s->in + s->pos, n);
    s->pos += n;
    *got = n;
    return KAMAK_OK;
}

static kamak_status s_write(void *user, const void *buf, size_t len)
{
    io_script *s = user;
    if (s->fail_write || s->out_len + len >= sizeof s->out) {
        return KAMAK_ERR_IO;
    }
    memcpy(s->out + s->out_len, buf, len);
    s->out_len += len;
    s->out[s->out_len] = '\0';
    return KAMAK_OK;
}

static size_t count_lines(const char *s)
{
    size_t n = 0;
    for (; *s != '\0'; s++) {
        n += *s == '\n';
    }
    return n;
}

static kamak_status run(io_script *s, size_t max_line)
{
    kamak_server_options o = KAMAK_SERVER_OPTIONS_INIT;
    o.info.name = KAMAK_STR("stdio-test");
    o.info.version = KAMAK_STR("1");
    kamak_server *srv = NULL;
    if (kamak_server_create(&o, &srv) != KAMAK_OK || kamak_server_start(srv) != KAMAK_OK) {
        kamak_server_destroy(srv);
        return KAMAK_ERR_INTERNAL;
    }
    kamak_stdio_options so = KAMAK_STDIO_OPTIONS_INIT;
    so.read_fn = s_read;
    so.write_fn = s_write;
    so.io_user = s;
    so.max_line_bytes = max_line;
    kamak_status st = kamak_stdio_serve(srv, &so);
    kamak_server_destroy(srv);
    return st;
}

#define DISCOVER(id)                                                                               \
    "{\"jsonrpc\":\"2.0\",\"id\":" #id ",\"method\":\"server/discover\",\"params\":{\"_meta\":{"   \
    "\"io.modelcontextprotocol/protocolVersion\":\"2026-07-28\","                                  \
    "\"io.modelcontextprotocol/clientCapabilities\":{}}}}"

UTEST(stdio, framing_in_small_chunks)
{
    static const char in[] =
        DISCOVER(1) "\r\n"
                    "\n   \r\n" DISCOVER(
                        2) "\n"
                           "{\"jsonrpc\":\"2.0\",\"method\":\"notifications/x\"}\n" DISCOVER(3);
    for (size_t chunk = 1; chunk <= 64; chunk *= 4) {
        io_script s = {0};
        s.in = in;
        s.in_len = sizeof in - 1;
        s.chunk = chunk;
        ASSERT_EQ(KAMAK_OK, run(&s, 0));
        ASSERT_EQ((size_t)3, count_lines(s.out)); /* final line without a newline counts */
        ASSERT_TRUE(strstr(s.out, "\"id\":1,") != NULL);
        ASSERT_TRUE(strstr(s.out, "\"id\":2,") != NULL);
        ASSERT_TRUE(strstr(s.out, "\"id\":3,") != NULL);
        ASSERT_TRUE(strstr(s.out, "\r") == NULL);
    }
}

UTEST(stdio, oversized_line_is_rejected_and_skipped)
{
    char in[1024];
    size_t n = 0;
    memset(in, 'x', 600);
    n = 600;
    in[n++] = '\n';
    static const char tail[] = DISCOVER(7) "\n";
    memcpy(in + n, tail, sizeof tail - 1);
    n += sizeof tail - 1;
    io_script s = {0};
    s.in = in;
    s.in_len = n;
    s.chunk = 100;
    ASSERT_EQ(KAMAK_OK, run(&s, 400));
    ASSERT_EQ((size_t)2, count_lines(s.out));
    ASSERT_TRUE(strncmp(s.out, "{\"jsonrpc\":\"2.0\",\"error\":{\"code\":-32600,", 40) == 0);
    ASSERT_TRUE(strstr(s.out, "\"id\":7,") != NULL);
}

UTEST(stdio, oversized_line_in_one_read_is_rejected)
{
    /* The whole line and the next arrive in one read: the limit still applies. */
    static const char in[] = DISCOVER(5) "\n" DISCOVER(6) "\n";
    io_script s = {0};
    s.in = in;
    s.in_len = sizeof in - 1;
    s.chunk = sizeof in;
    ASSERT_EQ(KAMAK_OK, run(&s, 100));
    ASSERT_EQ((size_t)2, count_lines(s.out));
    ASSERT_TRUE(strstr(s.out, "\"id\":5,") == NULL);
    ASSERT_TRUE(strstr(s.out, "\"id\":6,") == NULL);
    ASSERT_TRUE(strncmp(s.out, "{\"jsonrpc\":\"2.0\",\"error\":{\"code\":-32600,", 40) == 0);
    /* A line exactly at the limit is served. */
    s = (io_script){0};
    s.in = in;
    s.in_len = sizeof in - 1;
    s.chunk = sizeof in;
    ASSERT_EQ(KAMAK_OK, run(&s, sizeof DISCOVER(5) - 1));
    ASSERT_TRUE(strstr(s.out, "\"id\":5,") != NULL);
}

UTEST(stdio, io_errors)
{
    io_script s = {0};
    s.in = DISCOVER(1) "\n";
    s.in_len = strlen(s.in);
    s.chunk = 4096;
    s.fail_read = true;
    ASSERT_EQ(KAMAK_ERR_IO, run(&s, 0));
    io_script w = {0};
    w.in = DISCOVER(1) "\n";
    w.in_len = strlen(w.in);
    w.chunk = 4096;
    w.fail_write = true;
    ASSERT_EQ(KAMAK_ERR_IO, run(&w, 0));
    ASSERT_EQ(KAMAK_ERR_INVALID_ARGUMENT, kamak_stdio_serve(NULL, NULL));

    /* A struct from a newer libkamak is refused as such. */
    kamak_server_options o = KAMAK_SERVER_OPTIONS_INIT;
    o.info.name = KAMAK_STR("stdio-test");
    o.info.version = KAMAK_STR("1");
    kamak_server *srv = NULL;
    ASSERT_EQ(KAMAK_OK, kamak_server_create(&o, &srv));
    ASSERT_EQ(KAMAK_OK, kamak_server_start(srv));
    kamak_stdio_options so = KAMAK_STDIO_OPTIONS_INIT;
    so.struct_size = (uint32_t)(sizeof so + 8);
    EXPECT_EQ(KAMAK_ERR_UNSUPPORTED, kamak_stdio_serve(srv, &so));
    kamak_server_destroy(srv);
}
