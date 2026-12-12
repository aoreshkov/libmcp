/* SPDX-License-Identifier: Apache-2.0 */
/* Result cache: serves cacheable results while their ttlMs lasts. */
#include <string.h>

#include "client_internal.h"
#include "kamak/protocol.h"

bool kamak__cache_method(kamak_str m)
{
    static const char *const methods[] = {KAMAK_METHOD_SERVER_DISCOVER,
                                          KAMAK_METHOD_TOOLS_LIST,
                                          KAMAK_METHOD_PROMPTS_LIST,
                                          KAMAK_METHOD_RESOURCES_LIST,
                                          KAMAK_METHOD_RESOURCES_TEMPLATES_LIST,
                                          KAMAK_METHOD_RESOURCES_READ};
    for (size_t i = 0; i < KAMAK__ARRAY_LEN(methods); i++) {
        if (kamak_str_eq(m, kamak_str_from_cstr(methods[i]))) {
            return true;
        }
    }
    return false;
}

static void unlink_entry(kamak_client *c, kamak__centry *e)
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

static void drop(kamak_client *c, kamak__centry *e)
{
    unlink_entry(c, e);
    kamak__free(c->alloc, e->key);
    kamak__free(c->alloc, e->body);
    kamak__free(c->alloc, e->auth);
    kamak__free(c->alloc, e->uri);
    kamak__free(c->alloc, e);
    c->cache_count--;
}

static void push_front(kamak_client *c, kamak__centry *e)
{
    e->prev = NULL;
    e->next = c->cache;
    if (c->cache != NULL) {
        c->cache->prev = e;
    }
    c->cache = e;
}

static bool same_context(const kamak_client *c, const kamak__centry *e)
{
    return e->auth == NULL ||
           kamak_str_eq((kamak_str){e->auth, e->auth_len}, (kamak_str){c->auth, c->auth_len});
}

const kamak__centry *kamak__cache_get(kamak_client *c, kamak_str key)
{
    uint64_t now = kamak__client_now(c);
    kamak__centry *e = c->cache;
    while (e != NULL) {
        kamak__centry *next = e->next;
        if (now >= e->expires) {
            drop(c, e);
        } else if (kamak_str_eq((kamak_str){e->key, e->key_len}, key) && same_context(c, e)) {
            unlink_entry(c, e);
            push_front(c, e);
            return e;
        }
        e = next;
    }
    return NULL;
}

static char *dup_bytes(const kamak_allocator *a, kamak_str s)
{
    char *p = kamak__malloc_str(a, s.len);
    if (p != NULL) {
        if (s.len != 0) {
            memcpy(p, s.ptr, s.len);
        }
        p[s.len] = '\0';
    }
    return p;
}

/* auth: the authorization context the request was sent under. */
void kamak__cache_put(kamak_client *c, kamak_str key, kamak_str uri, kamak_str auth,
                      const kamak_json *result)
{
    int64_t ttl = 0;
    const kamak_json *t = kamak_json_obj_get(result, KAMAK_STR("ttlMs"));
    if (t == NULL || !kamak_json_is_integer(t) || kamak_json_get_int64(t, &ttl) != KAMAK_OK ||
        ttl <= 0) {
        return; /* absent, zero or negative: immediately stale */
    }
    kamak_str scope = {NULL, 0};
    if (kamak_json_get_string(kamak_json_obj_get(result, KAMAK_STR("cacheScope")), &scope) !=
        KAMAK_OK) {
        scope = (kamak_str){NULL, 0};
    }
    bool pub = kamak_str_eq(scope, KAMAK_STR("public"));
    kamak__centry *e = kamak__calloc(c->alloc, 1, sizeof *e);
    if (e == NULL) {
        return;
    }
    if (kamak_json_write(result, c->alloc, &e->body, &e->body_len) != KAMAK_OK) {
        kamak__free(c->alloc, e);
        return;
    }
    e->key = dup_bytes(c->alloc, key);
    e->key_len = key.len;
    e->uri = uri.len != 0 ? dup_bytes(c->alloc, uri) : NULL;
    e->uri_len = uri.len;
    e->auth = pub ? NULL : dup_bytes(c->alloc, auth);
    e->auth_len = pub ? 0 : auth.len;
    uint64_t now = kamak__client_now(c);
    e->expires = (uint64_t)ttl > UINT64_MAX - now ? UINT64_MAX : now + (uint64_t)ttl;
    c->cache_count++;
    push_front(c, e);
    if (e->key == NULL || (uri.len != 0 && e->uri == NULL) || (!pub && e->auth == NULL)) {
        drop(c, e);
        return;
    }
    /* Replace an older entry for the same request and context. */
    for (kamak__centry *o = e->next; o != NULL; o = o->next) {
        if (kamak_str_eq((kamak_str){o->key, o->key_len}, key) &&
            kamak_str_eq((kamak_str){o->auth, o->auth_len}, (kamak_str){e->auth, e->auth_len})) {
            drop(c, o);
            break;
        }
    }
    while (c->cache != NULL && c->cache_count > c->o.cache_entries) {
        kamak__centry *last = c->cache;
        while (last->next != NULL) {
            last = last->next;
        }
        drop(c, last);
    }
}

void kamak__cache_invalidate(kamak_client *c, kamak_str method, kamak_str uri)
{
    kamak__centry *e = c->cache;
    while (e != NULL) {
        kamak__centry *next = e->next;
        bool match = e->key_len > method.len && e->key[method.len] == '\n' &&
                     memcmp(e->key, method.ptr, method.len) == 0;
        if (match && uri.len != 0) {
            match = kamak_str_eq((kamak_str){e->uri, e->uri_len}, uri);
        }
        if (match) {
            drop(c, e);
        }
        e = next;
    }
    /* A response to a request already sent may show the state before the change. */
    for (kamak_client_request *rq = c->live; rq != NULL; rq = rq->next) {
        if (rq->state == KAMAK__RQ_SENT && kamak_str_eq(rq->method, method) &&
            (uri.len == 0 || kamak_str_eq(rq->name, uri))) {
            rq->cacheable = false;
        }
    }
}

void kamak__cache_dispose(kamak_client *c)
{
    while (c->cache != NULL) {
        drop(c, c->cache);
    }
}

void kamak_client_cache_clear(kamak_client *c)
{
    if (c != NULL) {
        kamak__cache_dispose(c);
    }
}
