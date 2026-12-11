/* SPDX-License-Identifier: Apache-2.0 */
#include "sse.h"

#include <string.h>

void mcp__sse_init(mcp__sse *p, const mcp_allocator *alloc, size_t max_event)
{
    size_t max = max_event != 0 ? max_event : (size_t)4 << 20;
    memset(p, 0, sizeof *p);
    p->retry_ms = -1;
    mcp__buf_init(&p->line, alloc, max);
    mcp__buf_init(&p->data, alloc, max);
    mcp__buf_init(&p->event, alloc, 256);
}

void mcp__sse_dispose(mcp__sse *p)
{
    mcp__buf_dispose(&p->line);
    mcp__buf_dispose(&p->data);
    mcp__buf_dispose(&p->event);
}

static bool field_is(mcp_str f, const char *name)
{
    return mcp_str_eq(f, mcp_str_from_cstr(name));
}

static mcp_status dispatch(mcp__sse *p, mcp__sse_event_fn fn, void *user)
{
    mcp_status st = MCP_OK;
    /* The last event ID is updated even by an event without data (a priming event). */
    memcpy(p->last_id, p->id_buf, p->id_buf_len);
    p->last_id_len = p->id_buf_len;
    if (p->has_data) {
        size_t n = p->data.len;
        if (n != 0 && p->data.data[n - 1] == '\n') {
            n--; /* the LF appended after the last data line */
        }
        mcp_str event =
            p->event.len != 0 ? (mcp_str){p->event.data, p->event.len} : MCP_STR("message");
        st = fn(user, event, (mcp_str){p->data.data != NULL ? p->data.data : "", n});
    }
    mcp__buf_clear(&p->data);
    mcp__buf_clear(&p->event);
    p->has_data = false;
    return st;
}

static mcp_status process_line(mcp__sse *p, mcp__sse_event_fn fn, void *user)
{
    mcp_str line = {p->line.data != NULL ? p->line.data : "", p->line.len};
    if (line.len == 0) {
        return dispatch(p, fn, user);
    }
    if (line.ptr[0] == ':') {
        return MCP_OK; /* comment */
    }
    const char *colon = memchr(line.ptr, ':', line.len);
    mcp_str field = line;
    mcp_str value = {"", 0};
    if (colon != NULL) {
        field.len = (size_t)(colon - line.ptr);
        value.ptr = colon + 1;
        value.len = line.len - field.len - 1;
        if (value.len != 0 && value.ptr[0] == ' ') {
            value.ptr++;
            value.len--;
        }
    }
    if (field_is(field, "data")) {
        p->has_data = true;
        MCP__TRY(mcp__buf_append(&p->data, value.ptr, value.len));
        return mcp__buf_append_byte(&p->data, '\n');
    }
    if (field_is(field, "event")) {
        mcp__buf_clear(&p->event);
        return mcp__buf_append(&p->event, value.ptr, value.len);
    }
    if (field_is(field, "id")) {
        if (memchr(value.ptr, '\0', value.len) == NULL && value.len < sizeof p->id_buf) {
            memcpy(p->id_buf, value.ptr, value.len);
            p->id_buf_len = value.len;
        }
        return MCP_OK;
    }
    if (field_is(field, "retry")) {
        int64_t ms = 0;
        size_t i = 0;
        while (i < value.len && value.ptr[i] >= '0' && value.ptr[i] <= '9' && ms < 86400000) {
            ms = ms * 10 + (value.ptr[i++] - '0');
        }
        if (i == value.len && i != 0) {
            p->retry_ms = ms; /* only ASCII digits; capped at a day */
        }
        return MCP_OK;
    }
    return MCP_OK; /* unknown fields are ignored */
}

mcp_status mcp__sse_feed(mcp__sse *p, const char *bytes, size_t len, mcp__sse_event_fn fn,
                         void *user)
{
    if (p->failed) {
        return MCP_ERR_INVALID_ARGUMENT;
    }
    mcp_status st = MCP_OK;
    size_t i = 0;
    while (!p->started && i < len) {
        static const char bom[] = "\xEF\xBB\xBF";
        if (bytes[i] == bom[p->bom_len]) {
            i++;
            p->started = ++p->bom_len == 3;
        } else {
            p->started = true; /* not a BOM: what looked like one is data */
            st = mcp__buf_append(&p->line, bom, p->bom_len);
        }
    }
    while (st == MCP_OK && i < len) {
        char ch = bytes[i];
        if (p->after_cr) {
            p->after_cr = false;
            if (ch == '\n') {
                i++;
                continue;
            }
        }
        if (ch == '\r' || ch == '\n') {
            p->after_cr = ch == '\r';
            st = process_line(p, fn, user);
            mcp__buf_clear(&p->line);
            i++;
            continue;
        }
        /* Copy the run up to the next line terminator in one go. */
        size_t j = i;
        while (j < len && bytes[j] != '\r' && bytes[j] != '\n') {
            j++;
        }
        st = mcp__buf_append(&p->line, bytes + i, j - i);
        i = j;
    }
    if (st != MCP_OK) {
        p->failed = true;
    }
    return st;
}
