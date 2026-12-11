/* SPDX-License-Identifier: Apache-2.0 */
/*
 * Client engine. The input is a script, one action per line:
 *   m<json>  deliver <json> on the exchange of the last message sent
 *   0<json>  deliver <json> without an exchange (stdio style)
 *   e        end the last exchange (HTTP 400)
 *   n        end the last exchange (HTTP 404: an expired legacy session)
 *   c<k>     cancel request k (0-3)
 *   t        advance the clock by one second and poll
 *   s        start a tools/call with header parameters
 * The first byte selects HTTP (bit 0) or stdio behaviour, and a legacy-only
 * client (bit 1, straight to initialize) or the default dual-era one (which
 * probes with server/discover). Three requests start before the script runs:
 * tools/list, tools/call and subscriptions/listen.
 * Invariants: a finished request has a result exactly when it succeeded and
 * an error object exactly on MCP_ERR_RPC; nothing leaks (ASan).
 */
/* Fuzzing covers deprecated features too. */
#define MCP_NO_DEPRECATION_WARNINGS

#include <stdlib.h>
#include <string.h>

#include "mcp/client.h"

#define CHECK(x)                                                                                   \
    do {                                                                                           \
        if (!(x)) {                                                                                \
            abort();                                                                               \
        }                                                                                          \
    } while (0)

int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size);

typedef struct fz {
    mcp_client *client;
    uint64_t last;
    int sends;
} fz;

static uint64_t g_clock;

/* Statuses are free to be anything here; the invariants are checked at the end. */
static void ignore(mcp_status st)
{
    (void)st;
}

static uint64_t now(void *user)
{
    (void)user;
    return g_clock;
}

static void f_attach(void *ctx, mcp_client *c)
{
    ((fz *)ctx)->client = c;
}

static mcp_status f_send(void *ctx, const mcp_client_message *m)
{
    fz *f = ctx;
    CHECK(m->body.len != 0 && memchr(m->body.ptr, '\n', m->body.len) == NULL);
    for (size_t i = 0; i < m->header_count; i++) {
        mcp_str v = m->headers[i].value;
        for (size_t k = 0; k < v.len; k++) {
            unsigned char ch = (unsigned char)v.ptr[k];
            CHECK(ch >= 0x20 && ch < 0x7f); /* encoded header values are visible ASCII */
        }
    }
    if (m->exchange != 0) {
        f->last = m->exchange;
    }
    return ++f->sends > 200 ? MCP_ERR_IO : MCP_OK;
}

static mcp_status f_poll(void *ctx, int timeout_ms)
{
    (void)ctx;
    (void)timeout_ms;
    return MCP_OK;
}

static mcp_status answer(mcp_client_input *in, void *user)
{
    (void)user;
    return mcp_client_input_respond(in, MCP_STR("{\"action\":\"accept\",\"content\":{}}"));
}

static void check_request(const mcp_client_request *rq)
{
    if (rq == NULL || !mcp_client_request_done(rq)) {
        return;
    }
    mcp_status st = mcp_client_request_status(rq);
    CHECK((mcp_client_request_result(rq) != NULL) == (st == MCP_OK));
    CHECK((mcp_client_request_error(rq) != NULL) == (st == MCP_ERR_RPC));
}

int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size)
{
    if (size < 1) {
        return 0;
    }
    fz f = {0};
    g_clock = 1;
    mcp_client_transport tr = MCP_CLIENT_TRANSPORT_INIT;
    tr.attach = f_attach;
    tr.send = f_send;
    tr.poll = f_poll;
    tr.ctx = &f;
    tr.flags = (data[0] & 1) != 0 ? MCP_CLIENT_TRANSPORT_HTTP : 0;
    mcp_client_options o = MCP_CLIENT_OPTIONS_INIT;
    o.info.name = MCP_STR("fuzz");
    o.info.version = MCP_STR("1");
    o.on_elicit = answer;
    o.on_roots = answer;
    o.now_ms_fn = now;
    o.request_timeout_ms = 5000;
    static const mcp_json_limits limits = {.struct_size = (uint32_t)sizeof limits,
                                           .max_depth = 32,
                                           .max_input_bytes = (size_t)4 * 1024 * 1024,
                                           .max_string_bytes = (size_t)1024 * 1024,
                                           .max_container_items = 100000};
    o.limits = &limits;
    static const mcp_str legacy[] = {{"2025-11-25", 10}, {"2025-06-18", 10}, {"2025-03-26", 10}};
    if ((data[0] & 2) != 0) {
        o.versions = legacy;
        o.version_count = 3;
    }
    mcp_client *c = NULL;
    if (mcp_client_create(&o, &tr, &c) != MCP_OK) {
        return 0;
    }
    mcp_client_request *rq[4] = {NULL, NULL, NULL, NULL};
    mcp_listen_filter filter = MCP_LISTEN_FILTER_INIT;
    filter.tools_list_changed = true;
    ignore(mcp_client_list_tools(c, MCP_STR(""), NULL, &rq[0]));
    ignore(mcp_client_call_tool(c, MCP_STR("echo"), MCP_STR("{\"region\":\"x y\",\"n\":3}"), NULL,
                                &rq[1]));
    ignore(mcp_client_listen(c, &filter, NULL, &rq[2]));

    const char *p = (const char *)data + 1;
    size_t left = size - 1;
    while (left != 0) {
        const char *nl = memchr(p, '\n', left);
        size_t len = nl != NULL ? (size_t)(nl - p) : left;
        if (len != 0) {
            mcp_str rest = {p + 1, len - 1};
            switch (p[0]) {
            case 'm':
                ignore(mcp_client_deliver(c, f.last, rest));
                break;
            case '0':
                ignore(mcp_client_deliver(c, 0, rest));
                break;
            case 'e':
                mcp_client_exchange_end(c, f.last, MCP_OK, 400);
                break;
            case 'n':
                mcp_client_exchange_end(c, f.last, MCP_ERR_IO, 404);
                break;
            case 'c':
                if (len > 1) {
                    mcp_client_request_cancel(rq[(unsigned char)p[1] % 4]);
                }
                break;
            case 't':
                g_clock += 1000;
                ignore(mcp_client_poll(c, 0));
                break;
            case 's':
                if (rq[3] == NULL) {
                    ignore(mcp_client_call_tool(c, MCP_STR("echo"),
                                                MCP_STR("{\"region\":\"\\u00e9\",\"n\":-1}"), NULL,
                                                &rq[3]));
                }
                break;
            default:
                break;
            }
        }
        size_t step = nl != NULL ? len + 1 : len;
        p += step;
        left -= step;
    }
    for (size_t i = 0; i < 4; i++) {
        check_request(rq[i]);
        mcp_client_request_free(rq[i]);
    }
    mcp_client_destroy(c);
    return 0;
}
