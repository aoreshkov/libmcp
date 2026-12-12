/* SPDX-License-Identifier: Apache-2.0 */
/*
 * The stdio server loop: line framing, the line limit, and the end of input.
 * The first byte is the size of the chunks the input arrives in (mod 64, plus
 * one); the second selects the mode:
 *   'r'  reading fails after the last byte, instead of reaching the end;
 *   'w'  writing fails from the n-th write on, n being the third byte;
 *   else neither.
 * Invariants:
 *   - input in chunks gives the same status and output as input in one piece,
 *   - each line over the limit is refused exactly once,
 *   - the output is lines of valid JSON,
 *   - the loop ends, with KAMAK_ERR_IO only after a failed read or write.
 */
#include <stdlib.h>
#include <string.h>

#include "buf.h"
#include "kamak/kamak.h"

#define CHECK(x)                                                                                   \
    do {                                                                                           \
        if (!(x)) {                                                                                \
            abort();                                                                               \
        }                                                                                          \
    } while (0)

#define MAX_LINE 512

int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size);

typedef struct io {
    const char *in;
    size_t len;
    size_t off;
    size_t chunk;
    bool read_fails;
    bool write_fails;
    size_t writes_left; /* with write_fails */
    size_t failed;
    kamak__buf out;
} io;

static kamak_status io_read(void *user, void *buf, size_t cap, size_t *got)
{
    io *s = user;
    size_t n = s->len - s->off;
    if (n == 0 && s->read_fails) {
        s->failed++;
        return KAMAK_ERR_IO;
    }
    if (n > s->chunk) {
        n = s->chunk;
    }
    if (n > cap) {
        n = cap;
    }
    if (n != 0) {
        memcpy(buf, s->in + s->off, n);
    }
    s->off += n;
    *got = n;
    return KAMAK_OK;
}

static kamak_status io_write(void *user, const void *buf, size_t len)
{
    io *s = user;
    if (s->write_fails) {
        CHECK(s->failed == 0); /* nothing is written after a failure */
        if (s->writes_left == 0) {
            s->failed++;
            return KAMAK_ERR_IO;
        }
        s->writes_left--;
    }
    CHECK(kamak__buf_append(&s->out, buf, len) == KAMAK_OK);
    return KAMAK_OK;
}

static kamak_status h_echo(kamak_call *call, void *user)
{
    (void)user;
    return kamak_call_add_text(call, KAMAK_STR("ok"));
}

static kamak_status fixed_random(void *user, void *buf, size_t len)
{
    (void)user;
    memset(buf, 0x5a, len);
    return KAMAK_OK;
}

static uint64_t fixed_now(void *user)
{
    (void)user;
    return 1700000000000u;
}

static kamak_server *make_server(void)
{
    kamak_server_options o = KAMAK_SERVER_OPTIONS_INIT;
    o.info.name = KAMAK_STR("fuzz");
    o.info.version = KAMAK_STR("1");
    o.resource_updates = true;
    o.random_fn = fixed_random;
    o.now_ms_fn = fixed_now;
    kamak_server *srv = NULL;
    CHECK(kamak_server_create(&o, &srv) == KAMAK_OK);
    kamak_tool_def t = KAMAK_TOOL_DEF_INIT;
    t.name = KAMAK_STR("echo");
    t.fn = h_echo;
    CHECK(kamak_server_add_tool(srv, &t) == KAMAK_OK);
    CHECK(kamak_server_start(srv) == KAMAK_OK);
    return srv;
}

static kamak_server *g_srv;

static kamak_status serve(io *s)
{
    kamak__buf_init(&s->out, NULL, 0);
    kamak_stdio_options o = KAMAK_STDIO_OPTIONS_INIT;
    o.read_fn = io_read;
    o.write_fn = io_write;
    o.io_user = s;
    o.max_line_bytes = MAX_LINE;
    kamak_status st = kamak_stdio_serve(g_srv, &o);
    CHECK(st == (s->failed != 0 ? KAMAK_ERR_IO : KAMAK_OK));
    CHECK(kamak_server_subscription_count(g_srv) == 0);
    return st;
}

/* The lines of the input that are over the limit. */
static size_t long_lines(const char *p, size_t n)
{
    size_t count = 0;
    for (size_t off = 0; off < n;) {
        const char *nl = memchr(p + off, '\n', n - off);
        size_t end = nl != NULL ? (size_t)(nl - p) : n;
        count += end - off > MAX_LINE;
        off = end + 1;
    }
    return count;
}

/* Checks that the output is lines of JSON; returns how many refuse a long line. */
static size_t check_output(const kamak__buf *out)
{
    static const char refusal[] = "{\"jsonrpc\":\"2.0\",\"error\":{\"code\":-32600,"
                                  "\"message\":\"Invalid Request: message too large\"}}";
    size_t refusals = 0;
    for (size_t off = 0; off < out->len;) {
        const char *line = out->data + off;
        const char *nl = memchr(line, '\n', out->len - off);
        CHECK(nl != NULL);
        size_t len = (size_t)(nl - line);
        kamak_json_doc *doc = NULL;
        CHECK(kamak_json_parse(line, len, NULL, NULL, &doc, NULL) == KAMAK_OK);
        kamak_json_type type = kamak_json_type_of(kamak_json_doc_root(doc));
        CHECK(type == KAMAK_JSON_OBJECT || type == KAMAK_JSON_ARRAY); /* an answered batch */
        kamak_json_doc_free(doc);
        refusals += len == sizeof refusal - 1 && memcmp(line, refusal, len) == 0;
        off += len + 1;
    }
    return refusals;
}

int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size)
{
    if (g_srv == NULL) {
        g_srv = make_server();
    }
    if (size < 2) {
        return 0;
    }
    io whole;
    memset(&whole, 0, sizeof whole);
    size_t chunk = (size_t)data[0] % 64 + 1;
    whole.read_fails = data[1] == 'r';
    size_t head = 2;
    if (data[1] == 'w' && size > head) {
        whole.write_fails = true;
        whole.writes_left = data[head++];
    }
    whole.in = (const char *)data + head;
    whole.len = size - head;
    io parts = whole;
    whole.chunk = SIZE_MAX;
    parts.chunk = chunk;

    kamak_status a = serve(&whole);
    kamak_status b = serve(&parts);
    CHECK(a == b);
    CHECK(whole.out.len == parts.out.len);
    CHECK(whole.out.len == 0 || memcmp(whole.out.data, parts.out.data, whole.out.len) == 0);
    if (!whole.write_fails) {
        CHECK(check_output(&whole.out) == long_lines(whole.in, whole.len));
    }
    kamak__buf_dispose(&whole.out);
    kamak__buf_dispose(&parts.out);
    return 0;
}
