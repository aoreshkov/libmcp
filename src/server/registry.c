/* SPDX-License-Identifier: Apache-2.0 */
/* Server creation, the registry (catalog snapshots) and registration. */
#include "crypto.h"
#include "kamak/protocol.h"
#include "platform.h"
#include "server_internal.h"
#include "sort.h"

/* ------------------------------------------------------------------------- */
/* Helpers                                                                   */
/* ------------------------------------------------------------------------- */

kamak_json_mut *kamak__mut_concat(kamak_json_builder *b, const kamak_allocator *alloc, kamak_str a,
                                  kamak_str c)
{
    kamak__buf buf;
    kamak__buf_init(&buf, alloc, 0);
    kamak_json_mut *v = NULL;
    if (kamak__buf_append(&buf, a.ptr, a.len) == KAMAK_OK &&
        kamak__buf_append(&buf, c.ptr, c.len) == KAMAK_OK) {
        v = kamak_json_mut_string(b, (kamak_str){buf.data, buf.len});
    } else {
        /* Let the builder record the failure through a NULL-propagating call. */
        v = kamak_json_mut_string(b, (kamak_str){NULL, 1});
    }
    kamak__buf_dispose(&buf);
    return v;
}

kamak_status kamak__json_freeze(const kamak_json_builder *b, const kamak_json_mut *v,
                                const kamak_allocator *alloc, kamak_json_doc **out)
{
    char *text = NULL;
    size_t len = 0;
    KAMAK__TRY(kamak_json_mut_write(b, v, alloc, &text, &len));
    kamak_json_limits lim = KAMAK_JSON_LIMITS_INIT;
    lim.max_input_bytes = SIZE_MAX / 2;
    lim.max_string_bytes = SIZE_MAX / 2;
    lim.max_container_items = SIZE_MAX / 2;
    lim.max_depth = 512;
    kamak_status st = kamak_json_parse(text, len, &lim, alloc, out, NULL);
    kamak_free(alloc, text);
    return st;
}

static bool text_ok(kamak_str s)
{
    if (s.ptr == NULL) {
        return s.len == 0;
    }
    return memchr(s.ptr, '\0', s.len) == NULL && kamak_utf8_valid(s);
}

static bool required_ok(kamak_str s)
{
    return s.len != 0 && text_ok(s);
}

/* Tool names: 1-128 characters of A-Z a-z 0-9 _ - . (specification SHOULD, enforced). */
static bool tool_name_ok(kamak_str s)
{
    if (s.ptr == NULL || s.len == 0 || s.len > 128) {
        return false;
    }
    for (size_t i = 0; i < s.len; i++) {
        unsigned char c = (unsigned char)s.ptr[i];
        if (!((c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') ||
              c == '_' || c == '-' || c == '.')) {
            return false;
        }
    }
    return true;
}

/* An absolute URI needs a scheme (RFC 3986: ALPHA *( ALPHA / DIGIT / "+" / "-" / "." ) ":"). */
static bool uri_ok(kamak_str s)
{
    if (!required_ok(s)) {
        return false;
    }
    unsigned char c0 = (unsigned char)s.ptr[0];
    if (!((c0 >= 'A' && c0 <= 'Z') || (c0 >= 'a' && c0 <= 'z'))) {
        return false;
    }
    for (size_t i = 1; i < s.len; i++) {
        unsigned char c = (unsigned char)s.ptr[i];
        if (c == ':') {
            return true;
        }
        if (!((c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') ||
              c == '+' || c == '-' || c == '.')) {
            return false;
        }
    }
    return false;
}

/* Parses optional JSON text of the expected type and copies it into b. NULL text -> no value. */
static kamak_status put_json(kamak_json_builder *b, kamak_json_mut *obj, const char *key,
                             kamak_str text, kamak_json_type expected, const kamak_allocator *alloc,
                             kamak_json_doc **keep)
{
    if (text.len == 0) {
        return KAMAK_OK;
    }
    if (!text_ok(text)) {
        return KAMAK_ERR_INVALID_ARGUMENT;
    }
    kamak_json_doc *doc = NULL;
    KAMAK__TRY(kamak_json_parse(text.ptr, text.len, NULL, alloc, &doc, NULL));
    kamak_status st = KAMAK_OK;
    if (kamak_json_type_of(kamak_json_doc_root(doc)) != expected) {
        st = KAMAK_ERR_TYPE_MISMATCH;
    } else {
        st = kamak_json_mut_obj_put(b, obj, kamak_str_from_cstr(key),
                                    kamak_json_mut_copy(b, kamak_json_doc_root(doc)));
    }
    if (st == KAMAK_OK && keep != NULL) {
        *keep = doc;
    } else {
        kamak_json_doc_free(doc);
    }
    return st;
}

static kamak_status put_str(kamak_json_builder *b, kamak_json_mut *obj, const char *key,
                            kamak_str value)
{
    if (value.len == 0) {
        return KAMAK_OK;
    }
    if (!text_ok(value)) {
        return KAMAK_ERR_INVALID_ARGUMENT;
    }
    return kamak_json_mut_obj_put(b, obj, kamak_str_from_cstr(key),
                                  kamak_json_mut_string(b, value));
}

static kamak_status put_hint(kamak_json_builder *b, kamak_json_mut *obj, const char *key,
                             kamak_hint h)
{
    if (h == KAMAK_HINT_UNSET) {
        return KAMAK_OK;
    }
    if (h != KAMAK_HINT_FALSE && h != KAMAK_HINT_TRUE) {
        return KAMAK_ERR_INVALID_ARGUMENT;
    }
    return kamak_json_mut_obj_put(b, obj, kamak_str_from_cstr(key),
                                  kamak_json_mut_bool(b, h == KAMAK_HINT_TRUE));
}

static bool icons_ok(const kamak_json *icons)
{
    kamak_json_iter it;
    if (!kamak_json_arr_iter_init(icons, &it)) {
        return false;
    }
    const kamak_json *icon;
    while ((icon = kamak_json_arr_iter_next(&it)) != NULL) {
        kamak_str src;
        if (kamak_json_get_string(kamak_json_obj_get(icon, KAMAK_STR("src")), &src) != KAMAK_OK) {
            return false;
        }
    }
    return true;
}

static kamak_status put_icons(kamak_json_builder *b, kamak_json_mut *obj, kamak_str text,
                              const kamak_allocator *alloc)
{
    kamak_json_doc *doc = NULL;
    KAMAK__TRY(put_json(b, obj, "icons", text, KAMAK_JSON_ARRAY, alloc, &doc));
    bool ok = doc == NULL || icons_ok(kamak_json_doc_root(doc));
    kamak_json_doc_free(doc);
    return ok ? KAMAK_OK : KAMAK_ERR_INVALID_ARGUMENT;
}

/* Validates the x-mcp-header annotations of an input schema and records them in e. */
static kamak_status collect_header_params(const kamak_allocator *alloc, kamak__entry *e,
                                          const kamak_json *schema)
{
    return kamak__xhdr_collect(alloc, e->arena, schema, &e->hdr_params, &e->hdr_count, NULL);
}

/* ------------------------------------------------------------------------- */
/* Entries, registries and catalogs                                          */
/* ------------------------------------------------------------------------- */

typedef enum reg_kind { REG_TOOLS, REG_RESOURCES, REG_TEMPLATES, REG_PROMPTS } reg_kind;

static kamak_status entry_new(const kamak_allocator *alloc, kamak__entry **out)
{
    kamak__entry *e = kamak__calloc(alloc, 1, sizeof *e);
    if (e == NULL) {
        return KAMAK_ERR_NO_MEMORY;
    }
    if (kamak_arena_create(alloc, 256, 0, &e->arena) != KAMAK_OK) {
        kamak__free(alloc, e);
        return KAMAK_ERR_NO_MEMORY;
    }
    kamak__atomic_store(&e->refs, 1);
    *out = e;
    return KAMAK_OK;
}

static void entry_unref(const kamak_allocator *alloc, kamak__entry *e)
{
    if (e == NULL || kamak__atomic_add(&e->refs, -1) != 0) {
        return;
    }
    kamak_json_doc_free(e->desc);
    kamak__uritemplate_free(e->tmpl);
    kamak_arena_destroy(e->arena);
    kamak__free(alloc, e);
}

static void registry_dispose(const kamak_allocator *alloc, kamak__registry *r)
{
    for (size_t i = 0; i < r->count; i++) {
        entry_unref(alloc, r->items[i]);
    }
    kamak__free(alloc, (void *)r->items);
    kamak__free(alloc, (void *)r->sorted);
    memset(r, 0, sizeof *r);
}

static kamak_status registry_reserve(const kamak_allocator *alloc, kamak__registry *r, size_t need)
{
    if (need <= r->cap) {
        return KAMAK_OK;
    }
    size_t cap = r->cap != 0 ? r->cap : 8;
    while (cap < need) {
        if (cap > SIZE_MAX / 2) {
            return KAMAK_ERR_LIMIT_EXCEEDED;
        }
        cap *= 2;
    }
    size_t bytes;
    if (kamak__mul_overflow(cap, sizeof(kamak__entry *), &bytes)) {
        return KAMAK_ERR_LIMIT_EXCEEDED;
    }
    kamak__entry **items = (kamak__entry **)kamak__realloc(alloc, (void *)r->items,
                                                           r->cap * sizeof(kamak__entry *), bytes);
    if (items == NULL) {
        return KAMAK_ERR_NO_MEMORY;
    }
    r->items = items;
    r->cap = cap;
    return KAMAK_OK;
}

static size_t registry_index(const kamak__registry *r, kamak_str key)
{
    for (size_t i = 0; i < r->count; i++) {
        if (kamak_str_eq(r->items[i]->key, key)) {
            return i;
        }
    }
    return SIZE_MAX;
}

static int key_cmp(kamak_str a, kamak_str b)
{
    size_t n = a.len < b.len ? a.len : b.len;
    int c = n != 0 ? memcmp(a.ptr, b.ptr, n) : 0;
    if (c != 0) {
        return c;
    }
    return a.len < b.len ? -1 : (a.len > b.len ? 1 : 0);
}

static int entry_cmp(const void *a, const void *b, void *ctx)
{
    (void)ctx;
    return key_cmp(((const kamak__entry *)a)->key, ((const kamak__entry *)b)->key);
}

static int key_entry_cmp(const void *key, const void *entry, void *ctx)
{
    (void)ctx;
    return key_cmp(*(const kamak_str *)key, ((const kamak__entry *)entry)->key);
}

/* (Re)builds the sorted index. */
static kamak_status registry_index_build(const kamak_allocator *alloc, kamak__registry *r)
{
    kamak__free(alloc, (void *)r->sorted);
    r->sorted = NULL;
    if (r->count == 0) {
        return KAMAK_OK;
    }
    r->sorted = (const kamak__entry **)kamak__calloc(alloc, r->count, sizeof *r->sorted);
    if (r->sorted == NULL) {
        return KAMAK_ERR_NO_MEMORY;
    }
    for (size_t i = 0; i < r->count; i++) {
        r->sorted[i] = r->items[i];
    }
    kamak__sort_ptrs((const void **)r->sorted, r->count, entry_cmp, NULL);
    return KAMAK_OK;
}

const kamak__entry *kamak__registry_find(const kamak__registry *r, kamak_str key)
{
    if (r->sorted == NULL) {
        return NULL;
    }
    size_t i =
        kamak__bsearch_ptrs(&key, (const void *const *)r->sorted, r->count, key_entry_cmp, NULL);
    return i != SIZE_MAX ? r->sorted[i] : NULL;
}

/* Copies src into an empty dst, sharing the entries. */
static kamak_status registry_clone(const kamak_allocator *alloc, kamak__registry *dst,
                                   const kamak__registry *src)
{
    if (src->count == 0) {
        return KAMAK_OK;
    }
    KAMAK__TRY(registry_reserve(alloc, dst, src->count));
    dst->sorted = (const kamak__entry **)kamak__calloc(alloc, src->count, sizeof *dst->sorted);
    if (dst->sorted == NULL) {
        return KAMAK_ERR_NO_MEMORY;
    }
    memcpy((void *)dst->items, (const void *)src->items, src->count * sizeof *dst->items);
    if (src->sorted != NULL) {
        memcpy((void *)dst->sorted, (const void *)src->sorted, src->count * sizeof *dst->sorted);
    }
    dst->count = src->count;
    for (size_t i = 0; i < dst->count; i++) {
        kamak__atomic_add(&dst->items[i]->refs, 1);
    }
    return KAMAK_OK;
}

static kamak__registry *catalog_registry(kamak__catalog *c, reg_kind kind)
{
    switch (kind) {
    case REG_TOOLS:
        return &c->tools;
    case REG_RESOURCES:
        return &c->resources;
    case REG_TEMPLATES:
        return &c->templates;
    default:
        return &c->prompts;
    }
}

static kamak__catalog *catalog_new(const kamak_allocator *alloc)
{
    kamak__catalog *c = kamak__calloc(alloc, 1, sizeof *c);
    if (c != NULL) {
        kamak__atomic_store(&c->refs, 1);
    }
    return c;
}

void kamak__catalog_release(const kamak_allocator *alloc, kamak__catalog *c)
{
    if (c == NULL || kamak__atomic_add(&c->refs, -1) != 0) {
        return;
    }
    registry_dispose(alloc, &c->tools);
    registry_dispose(alloc, &c->resources);
    registry_dispose(alloc, &c->templates);
    registry_dispose(alloc, &c->prompts);
    kamak_json_doc_free(c->capabilities);
    kamak_json_doc_free(c->legacy_capabilities);
    kamak__free(alloc, c);
}

kamak__catalog *kamak__catalog_acquire(kamak_server *srv)
{
    kamak__spin_lock(&srv->catalog_lock);
    kamak__catalog *c = srv->catalog;
    kamak__atomic_add(&c->refs, 1);
    kamak__spin_unlock(&srv->catalog_lock);
    return c;
}

bool kamak__catalog_has_tools(const kamak_server *srv, const kamak__catalog *c)
{
    return c->tools.count != 0 || (srv->opts.list_changed & KAMAK_LIST_TOOLS) != 0;
}

bool kamak__catalog_has_resources(const kamak_server *srv, const kamak__catalog *c)
{
    return c->resources.count != 0 || c->templates.count != 0 ||
           (srv->opts.list_changed & KAMAK_LIST_RESOURCES) != 0 || srv->opts.resource_updates;
}

bool kamak__catalog_has_prompts(const kamak_server *srv, const kamak__catalog *c)
{
    return c->prompts.count != 0 || (srv->opts.list_changed & KAMAK_LIST_PROMPTS) != 0;
}

static kamak_status put_flag(kamak_json_builder *b, kamak_json_mut *obj, const char *key, bool on)
{
    return on ? kamak_json_mut_obj_put(b, obj, kamak_str_from_cstr(key),
                                       kamak_json_mut_bool(b, true))
              : KAMAK_OK;
}

/* Builds c->capabilities. */
static kamak_status catalog_capabilities(const kamak_server *srv, kamak__catalog *c)
{
    kamak_json_builder *b = NULL;
    KAMAK__TRY(kamak_json_builder_create(srv->alloc, &b));
    unsigned lc = srv->opts.list_changed;
    kamak_json_mut *caps = kamak_json_mut_object(b);
    kamak_status st = KAMAK_OK;
    if (srv->completion_fn != NULL) {
        st = kamak_json_mut_obj_put(b, caps, KAMAK_STR("completions"), kamak_json_mut_object(b));
    }
    if (st == KAMAK_OK && srv->opts.logging) {
        st = kamak_json_mut_obj_put(b, caps, KAMAK_STR("logging"), kamak_json_mut_object(b));
    }
    if (st == KAMAK_OK && kamak__catalog_has_prompts(srv, c)) {
        kamak_json_mut *o = kamak_json_mut_object(b);
        st = put_flag(b, o, "listChanged", (lc & KAMAK_LIST_PROMPTS) != 0);
        if (st == KAMAK_OK) {
            st = kamak_json_mut_obj_put(b, caps, KAMAK_STR("prompts"), o);
        }
    }
    if (st == KAMAK_OK && kamak__catalog_has_resources(srv, c)) {
        kamak_json_mut *o = kamak_json_mut_object(b);
        st = put_flag(b, o, "listChanged", (lc & KAMAK_LIST_RESOURCES) != 0);
        if (st == KAMAK_OK) {
            st = put_flag(b, o, "subscribe", srv->opts.resource_updates);
        }
        if (st == KAMAK_OK) {
            st = kamak_json_mut_obj_put(b, caps, KAMAK_STR("resources"), o);
        }
    }
    if (st == KAMAK_OK && kamak__catalog_has_tools(srv, c)) {
        kamak_json_mut *o = kamak_json_mut_object(b);
        st = put_flag(b, o, "listChanged", (lc & KAMAK_LIST_TOOLS) != 0);
        if (st == KAMAK_OK) {
            st = kamak_json_mut_obj_put(b, caps, KAMAK_STR("tools"), o);
        }
    }
    /* Extensions are negotiated per request, so session-based revisions do not see them. */
    kamak_json_doc *legacy = NULL;
    if (st == KAMAK_OK) {
        st = kamak__json_freeze(b, caps, srv->alloc, &legacy);
    }
    if (st == KAMAK_OK && srv->tasks_enabled) {
        kamak_json_mut *x = kamak_json_mut_object(b);
        st = kamak_json_mut_obj_put(b, x, KAMAK_STR(KAMAK_EXTENSION_TASKS),
                                    kamak_json_mut_object(b));
        if (st == KAMAK_OK) {
            st = kamak_json_mut_obj_put(b, caps, KAMAK_STR("extensions"), x);
        }
    }
    kamak_json_doc *doc = NULL;
    if (st == KAMAK_OK) {
        st = kamak__json_freeze(b, caps, srv->alloc, &doc);
    }
    kamak_json_builder_free(b);
    if (st == KAMAK_OK) {
        kamak_json_doc_free(c->capabilities);
        kamak_json_doc_free(c->legacy_capabilities);
        c->capabilities = doc;
        c->legacy_capabilities = legacy;
    } else {
        kamak_json_doc_free(legacy);
    }
    return st;
}

/* Builds the indexes and capabilities that make a catalog servable. */
static kamak_status catalog_publishable(const kamak_server *srv, kamak__catalog *c)
{
    for (int k = REG_TOOLS; k <= REG_PROMPTS; k++) {
        KAMAK__TRY(registry_index_build(srv->alloc, catalog_registry(c, (reg_kind)k)));
    }
    return catalog_capabilities(srv, c);
}

static unsigned kind_list(reg_kind kind)
{
    switch (kind) {
    case REG_TOOLS:
        return KAMAK_LIST_TOOLS;
    case REG_PROMPTS:
        return KAMAK_LIST_PROMPTS;
    default:
        return KAMAK_LIST_RESOURCES;
    }
}

/*
 * Adds `add` (taking ownership) or removes the entry keyed `remove`. Before
 * start the catalog is changed in place; afterwards a modified copy is
 * published and subscribers are notified.
 */
static kamak_status registry_change(kamak_server *srv, reg_kind kind, kamak__entry *add,
                                    kamak_str remove)
{
    const kamak_allocator *alloc = srv->alloc;
    kamak__spin_lock(&srv->write_lock);
    bool started = kamak__atomic_load(&srv->started) != 0;
    kamak__catalog *cur = srv->catalog;
    kamak__catalog *c = cur;
    kamak_status st = KAMAK_OK;
    if (started) {
        c = catalog_new(alloc);
        st = c != NULL ? KAMAK_OK : KAMAK_ERR_NO_MEMORY;
        for (int k = REG_TOOLS; k <= REG_PROMPTS && st == KAMAK_OK; k++) {
            st = registry_clone(alloc, catalog_registry(c, (reg_kind)k),
                                catalog_registry(cur, (reg_kind)k));
        }
    }
    kamak__registry *r = c != NULL ? catalog_registry(c, kind) : NULL;
    if (st == KAMAK_OK && r == NULL) {
        st = KAMAK_ERR_INTERNAL;
    }
    kamak__entry *removed = NULL;
    if (st == KAMAK_OK && add != NULL) {
        if (registry_index(r, add->key) != SIZE_MAX) {
            st = KAMAK_ERR_DUPLICATE_KEY;
        } else {
            st = registry_reserve(alloc, r, r->count + 1);
        }
        if (st == KAMAK_OK) {
            r->items[r->count++] = add;
            add = NULL;
        }
    } else if (st == KAMAK_OK) {
        size_t i = registry_index(r, remove);
        if (i == SIZE_MAX) {
            st = KAMAK_ERR_NOT_FOUND;
        } else {
            removed = r->items[i];
            memmove((void *)&r->items[i], (const void *)&r->items[i + 1],
                    (r->count - i - 1) * sizeof *r->items);
            r->count--;
        }
    }
    if (started && st == KAMAK_OK) {
        st = registry_index_build(alloc, r);
        if (st == KAMAK_OK) {
            st = catalog_capabilities(srv, c);
        }
    }
    if (started && st == KAMAK_OK) {
        kamak__spin_lock(&srv->catalog_lock);
        srv->catalog = c;
        kamak__spin_unlock(&srv->catalog_lock);
    }
    kamak__spin_unlock(&srv->write_lock);

    entry_unref(alloc, add); /* not consumed (error) */
    if (started) {
        kamak__catalog_release(alloc, st == KAMAK_OK ? cur : c);
    }
    if (st == KAMAK_OK) {
        entry_unref(alloc, removed);
        if (started && (srv->opts.list_changed & kind_list(kind)) != 0) {
            (void)kamak_server_notify_list_changed(srv, kind_list(kind));
        }
    } else {
        entry_unref(alloc, removed); /* unlinked from the copy that was discarded */
    }
    return st;
}

static kamak_status check_srv(const kamak_server *srv)
{
    return srv == NULL ? KAMAK_ERR_INVALID_ARGUMENT : KAMAK_OK;
}

/* ------------------------------------------------------------------------- */
/* Server lifecycle                                                          */
/* ------------------------------------------------------------------------- */

static kamak_status copy_options(kamak_server *srv, kamak_server_options o)
{
    if (!required_ok(o.info.name) || !required_ok(o.info.version) || !text_ok(o.info.title) ||
        !text_ok(o.info.website_url) || !text_ok(o.info.description) || !text_ok(o.info.icons) ||
        !text_ok(o.instructions) || (o.versions == NULL && o.version_count != 0) ||
        (o.state_keys == NULL && o.state_key_count != 0) || o.discover_cache.ttl_ms < 0 ||
        o.list_cache.ttl_ms < 0 || o.state_key_count > 255 ||
        (o.list_changed &
         ~(unsigned)(KAMAK_LIST_TOOLS | KAMAK_LIST_PROMPTS | KAMAK_LIST_RESOURCES)) != 0) {
        return KAMAK_ERR_INVALID_ARGUMENT;
    }
    if (o.page_size == 0) {
        o.page_size = 100;
    }
    if (o.state_ttl_ms == 0) {
        o.state_ttl_ms = 600000u;
    }
    if (o.max_input_rounds == 0) {
        o.max_input_rounds = 8;
    }
    if (o.max_input_requests == 0) {
        o.max_input_requests = 16;
    }
    if (o.max_state_bytes == 0) {
        o.max_state_bytes = (size_t)16 * 1024;
    }
    if (o.tasks != NULL) {
        if (!KAMAK__OPTS_VALID(o.tasks, kamak_task_options)) {
            return KAMAK__OPTS_ERROR(o.tasks, kamak_task_options);
        }
        kamak_task_options t = KAMAK_TASK_OPTIONS_INIT;
        memcpy(&t, o.tasks, o.tasks->struct_size);
        t.struct_size = (uint32_t)sizeof t;
        if (t.ttl_ms == 0) {
            t.ttl_ms = 3600000;
        }
        if (t.poll_interval_ms == 0) {
            t.poll_interval_ms = 1000;
        }
        if (t.max_tasks == 0) {
            t.max_tasks = 1024;
        }
        srv->task_opts = t;
        srv->tasks_enabled = true;
        o.tasks = &srv->task_opts;
    }
    /* Checked here: the parser would refuse a bad struct_size on every message, blaming the
     * client. */
    KAMAK__TRY(kamak__json_limits_resolve(o.limits, &srv->limits));
    o.limits = &srv->limits;
    kamak_arena *a = srv->arena;
    o.info.name = kamak_arena_strdup(a, o.info.name);
    o.info.version = kamak_arena_strdup(a, o.info.version);
    o.info.title = kamak_arena_strdup(a, o.info.title);
    o.info.website_url = kamak_arena_strdup(a, o.info.website_url);
    o.info.description = kamak_arena_strdup(a, o.info.description);
    o.info.icons = kamak_arena_strdup(a, o.info.icons);
    o.instructions = kamak_arena_strdup(a, o.instructions);
    if (o.info.name.ptr == NULL || o.info.version.ptr == NULL || o.info.title.ptr == NULL ||
        o.info.website_url.ptr == NULL || o.info.description.ptr == NULL ||
        o.info.icons.ptr == NULL || o.instructions.ptr == NULL) {
        return KAMAK_ERR_NO_MEMORY;
    }

    static const char *const defaults[] = {KAMAK_PROTOCOL_2026_07_28, KAMAK_PROTOCOL_2025_11_25,
                                           KAMAK_PROTOCOL_2025_06_18, KAMAK_PROTOCOL_2025_03_26};
    size_t nv = o.version_count != 0 ? o.version_count : KAMAK__ARRAY_LEN(defaults);
    srv->versions = kamak__arena_alloc_n(a, nv, sizeof(kamak_str));
    srv->legacy_versions = kamak__arena_alloc_n(a, nv, sizeof(kamak_str));
    if (srv->versions == NULL || srv->legacy_versions == NULL) {
        return KAMAK_ERR_NO_MEMORY;
    }
    for (size_t i = 0; i < nv; i++) {
        kamak_str v = o.version_count != 0 ? o.versions[i] : kamak_str_from_cstr(defaults[i]);
        if (!required_ok(v)) {
            return KAMAK_ERR_INVALID_ARGUMENT;
        }
        int era = kamak_protocol_version_era(v);
        if (era < 0) {
            return KAMAK_ERR_UNSUPPORTED;
        }
        kamak_str *list = era == 1 ? srv->versions : srv->legacy_versions;
        size_t *count = era == 1 ? &srv->version_count : &srv->legacy_version_count;
        for (size_t k = 0; k < *count; k++) {
            if (kamak_str_eq(list[k], v)) {
                return KAMAK_ERR_INVALID_ARGUMENT;
            }
        }
        list[*count] = kamak_arena_strdup(a, v);
        if (list[*count].ptr == NULL) {
            return KAMAK_ERR_NO_MEMORY;
        }
        (*count)++;
    }
    o.versions = NULL; /* the split lists above are authoritative */
    o.version_count = 0;
    srv->opts = o;
    return KAMAK_OK;
}

static kamak_status copy_keys(kamak_server *srv)
{
    const kamak_server_options *o = &srv->opts;
    size_t n = o->state_key_count != 0 ? o->state_key_count : 1;
    srv->keys = kamak_arena_alloc(srv->arena, n * sizeof(kamak_state_key), 0);
    if (srv->keys == NULL) {
        return KAMAK_ERR_NO_MEMORY;
    }
    if (o->state_key_count == 0) {
        srv->keys[0].id = 0;
        KAMAK__TRY(kamak__server_random(srv, srv->keys[0].key, sizeof srv->keys[0].key));
    } else {
        for (size_t i = 0; i < n; i++) {
            for (size_t k = 0; k < i; k++) {
                if (o->state_keys[k].id == o->state_keys[i].id) {
                    return KAMAK_ERR_INVALID_ARGUMENT;
                }
            }
            srv->keys[i] = o->state_keys[i];
        }
    }
    srv->key_count = n;
    srv->opts.state_keys = NULL; /* never keep a pointer to caller memory */
    return KAMAK_OK;
}

static kamak_status build_server_info(kamak_server *srv)
{
    kamak_json_builder *b = NULL;
    KAMAK__TRY(kamak_json_builder_create(srv->alloc, &b));
    const kamak_implementation *info = &srv->opts.info;
    kamak_json_mut *impl = kamak_json_mut_object(b);
    kamak_status st = put_str(b, impl, "name", info->name);
    if (st == KAMAK_OK) {
        st = put_str(b, impl, "version", info->version);
    }
    if (st == KAMAK_OK) {
        st = put_str(b, impl, "title", info->title);
    }
    if (st == KAMAK_OK) {
        st = put_str(b, impl, "websiteUrl", info->website_url);
    }
    if (st == KAMAK_OK) {
        st = put_str(b, impl, "description", info->description);
    }
    if (st == KAMAK_OK) {
        st = put_icons(b, impl, info->icons, srv->alloc);
    }
    if (st == KAMAK_OK) {
        st = kamak__json_freeze(b, impl, srv->alloc, &srv->server_info);
    }
    kamak_json_builder_free(b);
    return st;
}

kamak_status kamak_server_create(const kamak_server_options *options, kamak_server **out)
{
    if (out == NULL) {
        return KAMAK_ERR_INVALID_ARGUMENT;
    }
    *out = NULL;
    if (!KAMAK__OPTS_VALID(options, kamak_server_options)) {
        return KAMAK__OPTS_ERROR(options, kamak_server_options);
    }
    /* Only the struct_size bytes the caller has are read; later fields keep their defaults. */
    kamak_server_options o = KAMAK_SERVER_OPTIONS_INIT;
    memcpy(&o, options, options->struct_size);
    o.struct_size = (uint32_t)sizeof o;
    const kamak_allocator *alloc = kamak__alloc_or_default(o.allocator);
    kamak_server *srv = kamak__calloc(alloc, 1, sizeof *srv);
    if (srv == NULL) {
        return KAMAK_ERR_NO_MEMORY;
    }
    srv->alloc = alloc;
    srv->catalog = catalog_new(alloc);
    kamak_status st = srv->catalog != NULL ? KAMAK_OK : KAMAK_ERR_NO_MEMORY;
    if (st == KAMAK_OK) {
        st = kamak_arena_create(alloc, 0, 0, &srv->arena);
    }
    if (st == KAMAK_OK) {
        st = copy_options(srv, o);
    }
    if (st == KAMAK_OK) {
        st = copy_keys(srv);
    }
    if (st == KAMAK_OK) {
        st = build_server_info(srv);
    }
    if (st != KAMAK_OK) {
        kamak_server_destroy(srv);
        return st;
    }
    if (srv->opts.logging) {
        kamak__server_deprecated(srv, KAMAK_DEPRECATION_LOGGING,
                                 "the server declares logging (kamak_server_options.logging); "
                                 "log to stderr or use OpenTelemetry");
    }
    *out = srv;
    return KAMAK_OK;
}

void kamak_server_destroy(kamak_server *srv)
{
    if (srv == NULL) {
        return;
    }
    KAMAK__ASSERT(srv->subs == NULL && "kamak_server_destroy with open subscriptions");
    const kamak_allocator *alloc = srv->alloc;
    kamak__tasks_destroy(srv);
    kamak__catalog_release(alloc, srv->catalog);
    kamak_json_doc_free(srv->server_info);
    if (srv->keys != NULL) {
        kamak__wipe(srv->keys, srv->key_count * sizeof *srv->keys);
    }
    kamak_arena_destroy(srv->arena);
    kamak__free(alloc, srv);
}

kamak_status kamak_server_start(kamak_server *srv)
{
    KAMAK__TRY(check_srv(srv));
    kamak__spin_lock(&srv->write_lock);
    kamak_status st =
        kamak__atomic_load(&srv->started) != 0 ? KAMAK_ERR_INVALID_ARGUMENT : KAMAK_OK;
    if (st == KAMAK_OK) {
        st = catalog_publishable(srv, srv->catalog);
    }
    if (st == KAMAK_OK) {
        kamak__atomic_store(&srv->started, 1);
    }
    kamak__spin_unlock(&srv->write_lock);
    return st;
}

/* ------------------------------------------------------------------------- */
/* Registration                                                              */
/* ------------------------------------------------------------------------- */

/* Renders the descriptor in b and freezes it into e->desc; copies the key. */
static kamak_status finish_entry(kamak_server *srv, kamak_json_builder *b, kamak_json_mut *desc,
                                 kamak__entry *e, kamak_str key)
{
    KAMAK__TRY(kamak_json_builder_status(b));
    KAMAK__TRY(kamak__json_freeze(b, desc, srv->alloc, &e->desc));
    e->key = kamak_arena_strdup(e->arena, key);
    return e->key.ptr != NULL ? KAMAK_OK : KAMAK_ERR_NO_MEMORY;
}

static kamak_status tool_descriptor(kamak_server *srv, kamak_json_builder *b,
                                    const kamak_tool_def *d, kamak_json_mut *desc, kamak__entry *e)
{
    KAMAK__TRY(put_str(b, desc, "name", d->name));
    KAMAK__TRY(put_str(b, desc, "title", d->title));
    KAMAK__TRY(put_str(b, desc, "description", d->description));

    kamak_json_doc *schema = NULL;
    if (d->input_schema.len == 0) {
        kamak_json_mut *s = kamak_json_mut_object(b);
        KAMAK__TRY(kamak_json_mut_obj_put(b, s, KAMAK_STR("type"),
                                          kamak_json_mut_string(b, KAMAK_STR("object"))));
        KAMAK__TRY(kamak_json_mut_obj_put(b, desc, KAMAK_STR("inputSchema"), s));
    } else {
        KAMAK__TRY(put_json(b, desc, "inputSchema", d->input_schema, KAMAK_JSON_OBJECT, srv->alloc,
                            &schema));
        kamak_str type;
        const kamak_json *root = kamak_json_doc_root(schema);
        kamak_status st =
            kamak_json_get_string(kamak_json_obj_get(root, KAMAK_STR("type")), &type) == KAMAK_OK &&
                    kamak_str_eq(type, KAMAK_STR("object"))
                ? collect_header_params(srv->alloc, e, root)
                : KAMAK_ERR_INVALID_ARGUMENT;
        kamak_json_doc_free(schema);
        KAMAK__TRY(st);
    }
    KAMAK__TRY(
        put_json(b, desc, "outputSchema", d->output_schema, KAMAK_JSON_OBJECT, srv->alloc, NULL));
    e->has_output_schema = d->output_schema.len != 0;

    const kamak_tool_annotations *an = &d->annotations;
    if (an->title.len != 0 || an->read_only != KAMAK_HINT_UNSET ||
        an->destructive != KAMAK_HINT_UNSET || an->idempotent != KAMAK_HINT_UNSET ||
        an->open_world != KAMAK_HINT_UNSET) {
        kamak_json_mut *ao = kamak_json_mut_object(b);
        KAMAK__TRY(put_str(b, ao, "title", an->title));
        KAMAK__TRY(put_hint(b, ao, "readOnlyHint", an->read_only));
        KAMAK__TRY(put_hint(b, ao, "destructiveHint", an->destructive));
        KAMAK__TRY(put_hint(b, ao, "idempotentHint", an->idempotent));
        KAMAK__TRY(put_hint(b, ao, "openWorldHint", an->open_world));
        KAMAK__TRY(kamak_json_mut_obj_put(b, desc, KAMAK_STR("annotations"), ao));
    }
    KAMAK__TRY(put_icons(b, desc, d->icons, srv->alloc));
    return put_json(b, desc, "_meta", d->meta, KAMAK_JSON_OBJECT, srv->alloc, NULL);
}

/* Builds an entry with a fresh builder: `build` renders desc; then the key is set. */
typedef kamak_status (*describe_fn)(kamak_server *srv, kamak_json_builder *b, kamak_json_mut *desc,
                                    kamak__entry *e, const void *def);

static kamak_status make_entry(kamak_server *srv, describe_fn describe, const void *def,
                               kamak_str key, kamak__entry **out)
{
    kamak__entry *e = NULL;
    KAMAK__TRY(entry_new(srv->alloc, &e));
    kamak_json_builder *b = NULL;
    kamak_status st = kamak_json_builder_create(srv->alloc, &b);
    if (st == KAMAK_OK) {
        kamak_json_mut *desc = kamak_json_mut_object(b);
        st = describe(srv, b, desc, e, def);
        if (st == KAMAK_OK) {
            st = finish_entry(srv, b, desc, e, key);
        }
        kamak_json_builder_free(b);
    }
    if (st != KAMAK_OK) {
        entry_unref(srv->alloc, e);
        return st;
    }
    *out = e;
    return KAMAK_OK;
}

static kamak_status describe_tool(kamak_server *srv, kamak_json_builder *b, kamak_json_mut *desc,
                                  kamak__entry *e, const void *def)
{
    return tool_descriptor(srv, b, def, desc, e);
}

kamak_status kamak_server_add_tool(kamak_server *srv, const kamak_tool_def *def)
{
    KAMAK__TRY(check_srv(srv));
    if (!KAMAK__OPTS_VALID(def, kamak_tool_def)) {
        return KAMAK__OPTS_ERROR(def, kamak_tool_def);
    }
    kamak_tool_def d;
    memset(&d, 0, sizeof d);
    memcpy(&d, def, def->struct_size);
    if (!tool_name_ok(d.name) || d.fn == NULL ||
        (d.task_support != KAMAK_TASK_FORBIDDEN && d.task_support != KAMAK_TASK_OPTIONAL &&
         d.task_support != KAMAK_TASK_REQUIRED) ||
        (d.task_support != KAMAK_TASK_FORBIDDEN && !srv->tasks_enabled)) {
        return KAMAK_ERR_INVALID_ARGUMENT;
    }
    kamak__entry *e = NULL;
    KAMAK__TRY(make_entry(srv, describe_tool, &d, d.name, &e));
    e->fn = d.fn;
    e->user = d.user;
    e->task_support = d.task_support;
    return registry_change(srv, REG_TOOLS, e, (kamak_str){NULL, 0});
}

static kamak_status common_descriptor(kamak_server *srv, kamak_json_builder *b,
                                      kamak_json_mut *desc, kamak_str name, kamak_str title,
                                      kamak_str description, kamak_str mime_type,
                                      kamak_str annotations, kamak_str icons, kamak_str meta)
{
    if (!required_ok(name)) {
        return KAMAK_ERR_INVALID_ARGUMENT;
    }
    KAMAK__TRY(put_str(b, desc, "name", name));
    KAMAK__TRY(put_str(b, desc, "title", title));
    KAMAK__TRY(put_str(b, desc, "description", description));
    KAMAK__TRY(put_str(b, desc, "mimeType", mime_type));
    KAMAK__TRY(put_json(b, desc, "annotations", annotations, KAMAK_JSON_OBJECT, srv->alloc, NULL));
    KAMAK__TRY(put_icons(b, desc, icons, srv->alloc));
    return put_json(b, desc, "_meta", meta, KAMAK_JSON_OBJECT, srv->alloc, NULL);
}

static kamak_status check_cache(kamak_cache_hint h, bool has)
{
    if (has &&
        (h.ttl_ms < 0 || (h.scope != KAMAK_CACHE_PRIVATE && h.scope != KAMAK_CACHE_PUBLIC))) {
        return KAMAK_ERR_INVALID_ARGUMENT;
    }
    return KAMAK_OK;
}

static kamak_status describe_resource(kamak_server *srv, kamak_json_builder *b,
                                      kamak_json_mut *desc, kamak__entry *e, const void *def)
{
    (void)e;
    const kamak_resource_def *d = def;
    KAMAK__TRY(put_str(b, desc, "uri", d->uri));
    KAMAK__TRY(common_descriptor(srv, b, desc, d->name, d->title, d->description, d->mime_type,
                                 d->annotations, d->icons, d->meta));
    if (d->size >= 0) {
        KAMAK__TRY(
            kamak_json_mut_obj_put(b, desc, KAMAK_STR("size"), kamak_json_mut_int64(b, d->size)));
    }
    return KAMAK_OK;
}

kamak_status kamak_server_add_resource(kamak_server *srv, const kamak_resource_def *def)
{
    KAMAK__TRY(check_srv(srv));
    if (!KAMAK__OPTS_VALID(def, kamak_resource_def)) {
        return KAMAK__OPTS_ERROR(def, kamak_resource_def);
    }
    kamak_resource_def d;
    memset(&d, 0, sizeof d);
    d.size = -1;
    memcpy(&d, def, def->struct_size);
    if (!uri_ok(d.uri) || d.fn == NULL || d.size < -1) {
        return KAMAK_ERR_INVALID_ARGUMENT;
    }
    KAMAK__TRY(check_cache(d.cache, d.has_cache));
    kamak__entry *e = NULL;
    KAMAK__TRY(make_entry(srv, describe_resource, &d, d.uri, &e));
    e->fn = d.fn;
    e->user = d.user;
    e->cache = d.cache;
    e->has_cache = d.has_cache;
    return registry_change(srv, REG_RESOURCES, e, (kamak_str){NULL, 0});
}

static kamak_status describe_template(kamak_server *srv, kamak_json_builder *b,
                                      kamak_json_mut *desc, kamak__entry *e, const void *def)
{
    const kamak_resource_template_def *d = def;
    KAMAK__TRY(kamak__uritemplate_compile(srv->alloc, d->uri_template, &e->tmpl));
    KAMAK__TRY(put_str(b, desc, "uriTemplate", d->uri_template));
    return common_descriptor(srv, b, desc, d->name, d->title, d->description, d->mime_type,
                             d->annotations, d->icons, d->meta);
}

kamak_status kamak_server_add_resource_template(kamak_server *srv,
                                                const kamak_resource_template_def *def)
{
    KAMAK__TRY(check_srv(srv));
    if (!KAMAK__OPTS_VALID(def, kamak_resource_template_def)) {
        return KAMAK__OPTS_ERROR(def, kamak_resource_template_def);
    }
    kamak_resource_template_def d;
    memset(&d, 0, sizeof d);
    memcpy(&d, def, def->struct_size);
    if (!required_ok(d.uri_template) || d.fn == NULL) {
        return KAMAK_ERR_INVALID_ARGUMENT;
    }
    KAMAK__TRY(check_cache(d.cache, d.has_cache));
    kamak__entry *e = NULL;
    KAMAK__TRY(make_entry(srv, describe_template, &d, d.uri_template, &e));
    e->fn = d.fn;
    e->user = d.user;
    e->cache = d.cache;
    e->has_cache = d.has_cache;
    return registry_change(srv, REG_TEMPLATES, e, (kamak_str){NULL, 0});
}

static kamak_status describe_prompt(kamak_server *srv, kamak_json_builder *b, kamak_json_mut *desc,
                                    kamak__entry *e, const void *def)
{
    const kamak_prompt_def *d = def;
    KAMAK__TRY(put_str(b, desc, "name", d->name));
    KAMAK__TRY(put_str(b, desc, "title", d->title));
    KAMAK__TRY(put_str(b, desc, "description", d->description));
    if (d->arg_count != 0) {
        kamak_json_mut *args = kamak_json_mut_array(b);
        size_t required = 0;
        for (size_t i = 0; i < d->arg_count; i++) {
            const kamak_prompt_arg *a = &d->args[i];
            if (!required_ok(a->name)) {
                return KAMAK_ERR_INVALID_ARGUMENT;
            }
            for (size_t k = 0; k < i; k++) {
                if (kamak_str_eq(d->args[k].name, a->name)) {
                    return KAMAK_ERR_DUPLICATE_KEY;
                }
            }
            kamak_json_mut *ao = kamak_json_mut_object(b);
            KAMAK__TRY(put_str(b, ao, "name", a->name));
            KAMAK__TRY(put_str(b, ao, "title", a->title));
            KAMAK__TRY(put_str(b, ao, "description", a->description));
            if (a->required) {
                KAMAK__TRY(kamak_json_mut_obj_put(b, ao, KAMAK_STR("required"),
                                                  kamak_json_mut_bool(b, true)));
                required++;
            }
            KAMAK__TRY(kamak_json_mut_arr_push(b, args, ao));
        }
        KAMAK__TRY(kamak_json_mut_obj_put(b, desc, KAMAK_STR("arguments"), args));
        if (required != 0) {
            e->required_args = kamak_arena_alloc(e->arena, required * sizeof(kamak_str), 0);
            if (e->required_args == NULL) {
                return KAMAK_ERR_NO_MEMORY;
            }
            for (size_t i = 0; i < d->arg_count; i++) {
                if (d->args[i].required) {
                    kamak_str copy = kamak_arena_strdup(e->arena, d->args[i].name);
                    if (copy.ptr == NULL) {
                        return KAMAK_ERR_NO_MEMORY;
                    }
                    e->required_args[e->required_count++] = copy;
                }
            }
        }
    }
    KAMAK__TRY(put_icons(b, desc, d->icons, srv->alloc));
    return put_json(b, desc, "_meta", d->meta, KAMAK_JSON_OBJECT, srv->alloc, NULL);
}

kamak_status kamak_server_add_prompt(kamak_server *srv, const kamak_prompt_def *def)
{
    KAMAK__TRY(check_srv(srv));
    if (!KAMAK__OPTS_VALID(def, kamak_prompt_def)) {
        return KAMAK__OPTS_ERROR(def, kamak_prompt_def);
    }
    kamak_prompt_def d;
    memset(&d, 0, sizeof d);
    memcpy(&d, def, def->struct_size);
    if (!required_ok(d.name) || d.fn == NULL || (d.args == NULL && d.arg_count != 0)) {
        return KAMAK_ERR_INVALID_ARGUMENT;
    }
    kamak__entry *e = NULL;
    KAMAK__TRY(make_entry(srv, describe_prompt, &d, d.name, &e));
    e->fn = d.fn;
    e->user = d.user;
    return registry_change(srv, REG_PROMPTS, e, (kamak_str){NULL, 0});
}

static kamak_status remove_entry(kamak_server *srv, reg_kind kind, kamak_str key)
{
    KAMAK__TRY(check_srv(srv));
    if (key.ptr == NULL && key.len != 0) {
        return KAMAK_ERR_INVALID_ARGUMENT;
    }
    return registry_change(srv, kind, NULL, key);
}

kamak_status kamak_server_remove_tool(kamak_server *srv, kamak_str name)
{
    return remove_entry(srv, REG_TOOLS, name);
}

kamak_status kamak_server_remove_resource(kamak_server *srv, kamak_str uri)
{
    return remove_entry(srv, REG_RESOURCES, uri);
}

kamak_status kamak_server_remove_resource_template(kamak_server *srv, kamak_str uri_template)
{
    return remove_entry(srv, REG_TEMPLATES, uri_template);
}

kamak_status kamak_server_remove_prompt(kamak_server *srv, kamak_str name)
{
    return remove_entry(srv, REG_PROMPTS, name);
}

kamak_status kamak_server_set_completion(kamak_server *srv, kamak_handler_fn fn, void *user)
{
    if (srv == NULL || kamak__atomic_load(&srv->started) != 0 || fn == NULL) {
        return KAMAK_ERR_INVALID_ARGUMENT;
    }
    srv->completion_fn = fn;
    srv->completion_user = user;
    return KAMAK_OK;
}

/* ------------------------------------------------------------------------- */
/* Platform services                                                         */
/* ------------------------------------------------------------------------- */

kamak_status kamak__server_random(const kamak_server *srv, void *buf, size_t len)
{
    if (srv->opts.random_fn != NULL) {
        return srv->opts.random_fn(srv->opts.platform_user, buf, len);
    }
    return kamak__os_random(buf, len);
}

uint64_t kamak__server_now(const kamak_server *srv)
{
    if (srv->opts.now_ms_fn != NULL) {
        return srv->opts.now_ms_fn(srv->opts.platform_user);
    }
    return kamak__os_time_ms();
}

const kamak_allocator *kamak__server_alloc(const kamak_server *srv)
{
    return kamak__alloc_or_default(srv->alloc);
}
