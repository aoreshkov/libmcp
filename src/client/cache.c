/* SPDX-License-Identifier: Apache-2.0 */
/* Result cache: serves cacheable results while their ttlMs lasts. */
#include <string.h>

#include "client_internal.h"
#include "mcp/protocol.h"

bool mcp__cache_method(mcp_str m)
{
    static const char *const methods[] = {MCP_METHOD_SERVER_DISCOVER,
                                          MCP_METHOD_TOOLS_LIST,
                                          MCP_METHOD_PROMPTS_LIST,
                                          MCP_METHOD_RESOURCES_LIST,
                                          MCP_METHOD_RESOURCES_TEMPLATES_LIST,
                                          MCP_METHOD_RESOURCES_READ};
    for (size_t i = 0; i < MCP__ARRAY_LEN(methods); i++) {
        if (mcp_str_eq(m, mcp_str_from_cstr(methods[i]))) {
            return true;
        }
    }
    return false;
}

static void unlink_entry(mcp_client *c, mcp__centry *e)
{
    if (e->prev != NULL) {
        e->prev->next = e->next;
    } else {
        c->cache = e->next;
    }
    if (e->next != NULL) {
        e->next->prev = e->prev;
    }
    e->prev = NULL;
    e->next = NULL;
}

static void drop(mcp_client *c, mcp__centry *e)
{
    unlink_entry(c, e);
    mcp__free(c->alloc, e->key);
    mcp__free(c->alloc, e->body);
    mcp__free(c->alloc, e->auth);
    mcp__free(c->alloc, e->uri);
    mcp__free(c->alloc, e);
    c->cache_count--;
}

static void push_front(mcp_client *c, mcp__centry *e)
{
    e->prev = NULL;
    e->next = c->cache;
    if (c->cache != NULL) {
        c->cache->prev = e;
    }
    c->cache = e;
}

static bool same_context(const mcp_client *c, const mcp__centry *e)
{
    return e->auth == NULL ||
           mcp_str_eq((mcp_str){e->auth, e->auth_len}, (mcp_str){c->auth, c->auth_len});
}

const mcp__centry *mcp__cache_get(mcp_client *c, mcp_str key)
{
    uint64_t now = mcp__client_now(c);
    mcp__centry *e = c->cache;
    while (e != NULL) {
        mcp__centry *next = e->next;
        if (now >= e->expires) {
            drop(c, e);
        } else if (mcp_str_eq((mcp_str){e->key, e->key_len}, key) && same_context(c, e)) {
            unlink_entry(c, e);
            push_front(c, e);
            return e;
        }
        e = next;
    }
    return NULL;
}

static char *dup_bytes(const mcp_allocator *a, mcp_str s)
{
    char *p = mcp__malloc_str(a, s.len);
    if (p != NULL) {
        if (s.len != 0) {
            memcpy(p, s.ptr, s.len);
        }
        p[s.len] = '\0';
    }
    return p;
}

/* auth: the authorization context the request was sent under. */
void mcp__cache_put(mcp_client *c, mcp_str key, mcp_str uri, mcp_str auth, const mcp_json *result)
{
    int64_t ttl = 0;
    const mcp_json *t = mcp_json_obj_get(result, MCP_STR("ttlMs"));
    if (t == NULL || !mcp_json_is_integer(t) || mcp_json_get_int64(t, &ttl) != MCP_OK || ttl <= 0) {
        return; /* absent, zero or negative: immediately stale */
    }
    mcp_str scope = {NULL, 0};
    if (mcp_json_get_string(mcp_json_obj_get(result, MCP_STR("cacheScope")), &scope) != MCP_OK) {
        scope = (mcp_str){NULL, 0};
    }
    bool pub = mcp_str_eq(scope, MCP_STR("public"));
    mcp__centry *e = mcp__calloc(c->alloc, 1, sizeof *e);
    if (e == NULL) {
        return;
    }
    if (mcp_json_write(result, c->alloc, &e->body, &e->body_len) != MCP_OK) {
        mcp__free(c->alloc, e);
        return;
    }
    e->key = dup_bytes(c->alloc, key);
    e->key_len = key.len;
    e->uri = uri.len != 0 ? dup_bytes(c->alloc, uri) : NULL;
    e->uri_len = uri.len;
    e->auth = pub ? NULL : dup_bytes(c->alloc, auth);
    e->auth_len = pub ? 0 : auth.len;
    uint64_t now = mcp__client_now(c);
    e->expires = (uint64_t)ttl > UINT64_MAX - now ? UINT64_MAX : now + (uint64_t)ttl;
    c->cache_count++;
    push_front(c, e);
    if (e->key == NULL || (uri.len != 0 && e->uri == NULL) || (!pub && e->auth == NULL)) {
        drop(c, e);
        return;
    }
    /* Replace an older entry for the same request and context. */
    for (mcp__centry *o = e->next; o != NULL; o = o->next) {
        if (mcp_str_eq((mcp_str){o->key, o->key_len}, key) &&
            mcp_str_eq((mcp_str){o->auth, o->auth_len}, (mcp_str){e->auth, e->auth_len})) {
            drop(c, o);
            break;
        }
    }
    while (c->cache != NULL && c->cache_count > c->o.cache_entries) {
        mcp__centry *last = c->cache;
        while (last->next != NULL) {
            last = last->next;
        }
        drop(c, last);
    }
}

void mcp__cache_invalidate(mcp_client *c, mcp_str method, mcp_str uri)
{
    mcp__centry *e = c->cache;
    while (e != NULL) {
        mcp__centry *next = e->next;
        bool match = e->key_len > method.len && e->key[method.len] == '\n' &&
                     memcmp(e->key, method.ptr, method.len) == 0;
        if (match && uri.len != 0) {
            match = mcp_str_eq((mcp_str){e->uri, e->uri_len}, uri);
        }
        if (match) {
            drop(c, e);
        }
        e = next;
    }
    /* A response to a request already sent may show the state before the change. */
    for (mcp_client_request *rq = c->live; rq != NULL; rq = rq->next) {
        if (rq->state == MCP__RQ_SENT && mcp_str_eq(rq->method, method) &&
            (uri.len == 0 || mcp_str_eq(rq->name, uri))) {
            rq->cacheable = false;
        }
    }
}

void mcp__cache_dispose(mcp_client *c)
{
    while (c->cache != NULL) {
        drop(c, c->cache);
    }
}

void mcp_client_cache_clear(mcp_client *c)
{
    if (c != NULL) {
        mcp__cache_dispose(c);
    }
}
