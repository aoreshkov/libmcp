/* SPDX-License-Identifier: Apache-2.0 */
/*
 * SSE parser. Invariants: feeding the input in chunks of any size dispatches
 * exactly the events of a one-shot feed; dispatched data never ends with the
 * LF that joins data lines; the parser never reads out of bounds.
 */
#include <stdlib.h>
#include <string.h>

#include "sse.h"

#define CHECK(x)                                                                                   \
    do {                                                                                           \
        if (!(x)) {                                                                                \
            abort();                                                                               \
        }                                                                                          \
    } while (0)

int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size);

typedef struct log {
    kamak__buf text;
    size_t events;
} log;

static kamak_status on_event(void *user, kamak_str event, kamak_str d)
{
    log *l = user;
    CHECK(event.len != 0);
    l->events++;
    kamak_status st = kamak__buf_append(&l->text, event.ptr, event.len);
    if (st == KAMAK_OK) {
        st = kamak__buf_append_byte(&l->text, 0);
    }
    if (st == KAMAK_OK) {
        st = kamak__buf_append(&l->text, d.ptr, d.len);
    }
    if (st == KAMAK_OK) {
        st = kamak__buf_append_byte(&l->text, 0);
    }
    return st;
}

static kamak_status run(const char *p, size_t n, size_t chunk, log *l)
{
    kamak__sse s;
    kamak__sse_init(&s, NULL, 1024);
    kamak__buf_init(&l->text, NULL, 0);
    l->events = 0;
    kamak_status st = KAMAK_OK;
    for (size_t i = 0; st == KAMAK_OK && i < n; i += chunk) {
        size_t len = n - i < chunk ? n - i : chunk;
        st = kamak__sse_feed(&s, p + i, len, on_event, l);
    }
    kamak__sse_dispose(&s);
    return st;
}

int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size)
{
    if (size < 1) {
        return 0;
    }
    size_t chunk = (size_t)data[0] % 16 + 1;
    size_t n = size - 1;
    char *p = malloc(n != 0 ? n : 1);
    if (p == NULL) {
        return 0;
    }
    if (n != 0) {
        memcpy(p, data + 1, n);
    }
    log whole;
    log parts;
    kamak_status a = run(p, n, n != 0 ? n : 1, &whole);
    kamak_status b = run(p, n, chunk, &parts);
    if (a == KAMAK_OK && b == KAMAK_OK) {
        CHECK(whole.events == parts.events);
        CHECK(whole.text.len == parts.text.len);
        CHECK(whole.text.len == 0 || memcmp(whole.text.data, parts.text.data, whole.text.len) == 0);
    }
    kamak__buf_dispose(&whole.text);
    kamak__buf_dispose(&parts.text);
    free(p);
    return 0;
}
