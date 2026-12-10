/* SPDX-License-Identifier: Apache-2.0 */
/* Server creation, the registry (catalog snapshots) and registration. */
#include "crypto.h"
#include "mcp/protocol.h"
#include "platform.h"
#include "server_internal.h"
#include "sort.h"

/* ------------------------------------------------------------------------- */
/* Helpers                                                                   */
/* ------------------------------------------------------------------------- */

mcp_json_mut *mcp__mut_concat(mcp_json_builder *b, const mcp_allocator *alloc, mcp_str a, mcp_str c)
{
    mcp__buf buf;
    mcp__buf_init(&buf, alloc, 0);
    mcp_json_mut *v = NULL;
    if (mcp__buf_append(&buf, a.ptr, a.len) == MCP_OK &&
        mcp__buf_append(&buf, c.ptr, c.len) == MCP_OK) {
        v = mcp_json_mut_string(b, (mcp_str){buf.data, buf.len});
    } else {
        /* Let the builder record the failure through a NULL-propagating call. */
        v = mcp_json_mut_string(b, (mcp_str){NULL, 1});
    }
    mcp__buf_dispose(&buf);
    return v;
}

mcp_status mcp__json_freeze(const mcp_json_builder *b, const mcp_json_mut *v,
                            const mcp_allocator *alloc, mcp_json_doc **out)
{
    char *text = NULL;
    size_t len = 0;
    MCP__TRY(mcp_json_mut_write(b, v, alloc, &text, &len));
    mcp_json_limits lim = MCP_JSON_LIMITS_INIT;
    lim.max_input_bytes = SIZE_MAX / 2;
    lim.max_string_bytes = SIZE_MAX / 2;
    lim.max_container_items = SIZE_MAX / 2;
    lim.max_depth = 512;
    mcp_status st = mcp_json_parse(text, len, &lim, alloc, out, NULL);
    mcp_free(alloc, text);
    return st;
}

static bool text_ok(mcp_str s)
{
    if (s.ptr == NULL) {
        return s.len == 0;
    }
    return memchr(s.ptr, '\0', s.len) == NULL && mcp_utf8_valid(s);
}

static bool required_ok(mcp_str s)
{
    return s.len != 0 && text_ok(s);
}

/* Tool names: 1-128 characters of A-Z a-z 0-9 _ - . (specification SHOULD, enforced). */
static bool tool_name_ok(mcp_str s)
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
static bool uri_ok(mcp_str s)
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
static mcp_status put_json(mcp_json_builder *b, mcp_json_mut *obj, const char *key, mcp_str text,
                           mcp_json_type expected, const mcp_allocator *alloc, mcp_json_doc **keep)
{
    if (text.len == 0) {
        return MCP_OK;
    }
    if (!text_ok(text)) {
        return MCP_ERR_INVALID_ARGUMENT;
    }
    mcp_json_doc *doc = NULL;
    MCP__TRY(mcp_json_parse(text.ptr, text.len, NULL, alloc, &doc, NULL));
    mcp_status st = MCP_OK;
    if (mcp_json_type_of(mcp_json_doc_root(doc)) != expected) {
        st = MCP_ERR_TYPE_MISMATCH;
    } else {
        st = mcp_json_mut_obj_put(b, obj, mcp_str_from_cstr(key),
                                  mcp_json_mut_copy(b, mcp_json_doc_root(doc)));
    }
    if (st == MCP_OK && keep != NULL) {
        *keep = doc;
    } else {
        mcp_json_doc_free(doc);
    }
    return st;
}

static mcp_status put_str(mcp_json_builder *b, mcp_json_mut *obj, const char *key, mcp_str value)
{
    if (value.len == 0) {
        return MCP_OK;
    }
    if (!text_ok(value)) {
        return MCP_ERR_INVALID_ARGUMENT;
    }
    return mcp_json_mut_obj_put(b, obj, mcp_str_from_cstr(key), mcp_json_mut_string(b, value));
}

static mcp_status put_hint(mcp_json_builder *b, mcp_json_mut *obj, const char *key, mcp_hint h)
{
    if (h == MCP_HINT_UNSET) {
        return MCP_OK;
    }
    if (h != MCP_HINT_FALSE && h != MCP_HINT_TRUE) {
        return MCP_ERR_INVALID_ARGUMENT;
    }
    return mcp_json_mut_obj_put(b, obj, mcp_str_from_cstr(key),
                                mcp_json_mut_bool(b, h == MCP_HINT_TRUE));
}

static bool icons_ok(const mcp_json *icons)
{
    mcp_json_iter it;
    if (!mcp_json_arr_iter_init(icons, &it)) {
        return false;
    }
    const mcp_json *icon;
    while ((icon = mcp_json_arr_iter_next(&it)) != NULL) {
        mcp_str src;
        if (mcp_json_get_string(mcp_json_obj_get(icon, MCP_STR("src")), &src) != MCP_OK) {
            return false;
        }
    }
    return true;
}

static mcp_status put_icons(mcp_json_builder *b, mcp_json_mut *obj, mcp_str text,
                            const mcp_allocator *alloc)
{
    mcp_json_doc *doc = NULL;
    MCP__TRY(put_json(b, obj, "icons", text, MCP_JSON_ARRAY, alloc, &doc));
    bool ok = doc == NULL || icons_ok(mcp_json_doc_root(doc));
    mcp_json_doc_free(doc);
    return ok ? MCP_OK : MCP_ERR_INVALID_ARGUMENT;
}

/* Validates the x-mcp-header annotations of an input schema and records them in e. */
static mcp_status collect_header_params(const mcp_allocator *alloc, mcp__entry *e,
                                        const mcp_json *schema)
{
    return mcp__xhdr_collect(alloc, e->arena, schema, &e->hdr_params, &e->hdr_count, NULL);
}

/* ------------------------------------------------------------------------- */
/* Entries, registries and catalogs                                          */
/* ------------------------------------------------------------------------- */

typedef enum reg_kind { REG_TOOLS, REG_RESOURCES, REG_TEMPLATES, REG_PROMPTS } reg_kind;

static mcp_status entry_new(const mcp_allocator *alloc, mcp__entry **out)
{
    mcp__entry *e = mcp__calloc(alloc, 1, sizeof *e);
    if (e == NULL) {
        return MCP_ERR_NO_MEMORY;
    }
    if (mcp_arena_create(alloc, 256, 0, &e->arena) != MCP_OK) {
        mcp__free(alloc, e);
        return MCP_ERR_NO_MEMORY;
    }
    mcp__atomic_store(&e->refs, 1);
    *out = e;
    return MCP_OK;
}

static void entry_unref(const mcp_allocator *alloc, mcp__entry *e)
{
    if (e == NULL || mcp__atomic_add(&e->refs, -1) != 0) {
        return;
    }
    mcp_json_doc_free(e->desc);
    mcp__uritemplate_free(e->tmpl);
    mcp_arena_destroy(e->arena);
    mcp__free(alloc, e);
}

static void registry_dispose(const mcp_allocator *alloc, mcp__registry *r)
{
    for (size_t i = 0; i < r->count; i++) {
        entry_unref(alloc, r->items[i]);
    }
    mcp__free(alloc, (void *)r->items);
    mcp__free(alloc, (void *)r->sorted);
    memset(r, 0, sizeof *r);
}

static mcp_status registry_reserve(const mcp_allocator *alloc, mcp__registry *r, size_t need)
{
    if (need <= r->cap) {
        return MCP_OK;
    }
    size_t cap = r->cap != 0 ? r->cap : 8;
    while (cap < need) {
        if (cap > SIZE_MAX / 2) {
            return MCP_ERR_LIMIT_EXCEEDED;
        }
        cap *= 2;
    }
    size_t bytes;
    if (mcp__mul_overflow(cap, sizeof(mcp__entry *), &bytes)) {
        return MCP_ERR_LIMIT_EXCEEDED;
    }
    mcp__entry **items =
        (mcp__entry **)mcp__realloc(alloc, (void *)r->items, r->cap * sizeof(mcp__entry *), bytes);
    if (items == NULL) {
        return MCP_ERR_NO_MEMORY;
    }
    r->items = items;
    r->cap = cap;
    return MCP_OK;
}

static size_t registry_index(const mcp__registry *r, mcp_str key)
{
    for (size_t i = 0; i < r->count; i++) {
        if (mcp_str_eq(r->items[i]->key, key)) {
            return i;
        }
    }
    return SIZE_MAX;
}

static int key_cmp(mcp_str a, mcp_str b)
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
    return key_cmp(((const mcp__entry *)a)->key, ((const mcp__entry *)b)->key);
}

static int key_entry_cmp(const void *key, const void *entry, void *ctx)
{
    (void)ctx;
    return key_cmp(*(const mcp_str *)key, ((const mcp__entry *)entry)->key);
}

/* (Re)builds the sorted index. */
static mcp_status registry_index_build(const mcp_allocator *alloc, mcp__registry *r)
{
    mcp__free(alloc, (void *)r->sorted);
    r->sorted = NULL;
    if (r->count == 0) {
        return MCP_OK;
    }
    r->sorted = (const mcp__entry **)mcp__calloc(alloc, r->count, sizeof *r->sorted);
    if (r->sorted == NULL) {
        return MCP_ERR_NO_MEMORY;
    }
    for (size_t i = 0; i < r->count; i++) {
        r->sorted[i] = r->items[i];
    }
    mcp__sort_ptrs((const void **)r->sorted, r->count, entry_cmp, NULL);
    return MCP_OK;
}

const mcp__entry *mcp__registry_find(const mcp__registry *r, mcp_str key)
{
    if (r->sorted == NULL) {
        return NULL;
    }
    size_t i =
        mcp__bsearch_ptrs(&key, (const void *const *)r->sorted, r->count, key_entry_cmp, NULL);
    return i != SIZE_MAX ? r->sorted[i] : NULL;
}

/* Copies src into an empty dst, sharing the entries. */
static mcp_status registry_clone(const mcp_allocator *alloc, mcp__registry *dst,
                                 const mcp__registry *src)
{
    if (src->count == 0) {
        return MCP_OK;
    }
    MCP__TRY(registry_reserve(alloc, dst, src->count));
    dst->sorted = (const mcp__entry **)mcp__calloc(alloc, src->count, sizeof *dst->sorted);
    if (dst->sorted == NULL) {
        return MCP_ERR_NO_MEMORY;
    }
    memcpy((void *)dst->items, (const void *)src->items, src->count * sizeof *dst->items);
    if (src->sorted != NULL) {
        memcpy((void *)dst->sorted, (const void *)src->sorted, src->count * sizeof *dst->sorted);
    }
    dst->count = src->count;
    for (size_t i = 0; i < dst->count; i++) {
        mcp__atomic_add(&dst->items[i]->refs, 1);
    }
    return MCP_OK;
}

static mcp__registry *catalog_registry(mcp__catalog *c, reg_kind kind)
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

static mcp__catalog *catalog_new(const mcp_allocator *alloc)
{
    mcp__catalog *c = mcp__calloc(alloc, 1, sizeof *c);
    if (c != NULL) {
        mcp__atomic_store(&c->refs, 1);
    }
    return c;
}

void mcp__catalog_release(const mcp_allocator *alloc, mcp__catalog *c)
{
    if (c == NULL || mcp__atomic_add(&c->refs, -1) != 0) {
        return;
    }
    registry_dispose(alloc, &c->tools);
    registry_dispose(alloc, &c->resources);
    registry_dispose(alloc, &c->templates);
    registry_dispose(alloc, &c->prompts);
    mcp_json_doc_free(c->capabilities);
    mcp_json_doc_free(c->legacy_capabilities);
    mcp__free(alloc, c);
}

mcp__catalog *mcp__catalog_acquire(mcp_server *srv)
{
    mcp__spin_lock(&srv->catalog_lock);
    mcp__catalog *c = srv->catalog;
    mcp__atomic_add(&c->refs, 1);
    mcp__spin_unlock(&srv->catalog_lock);
    return c;
}

bool mcp__catalog_has_tools(const mcp_server *srv, const mcp__catalog *c)
{
    return c->tools.count != 0 || (srv->opts.list_changed & MCP_LIST_TOOLS) != 0;
}

bool mcp__catalog_has_resources(const mcp_server *srv, const mcp__catalog *c)
{
    return c->resources.count != 0 || c->templates.count != 0 ||
           (srv->opts.list_changed & MCP_LIST_RESOURCES) != 0 || srv->opts.resource_updates;
}

bool mcp__catalog_has_prompts(const mcp_server *srv, const mcp__catalog *c)
{
    return c->prompts.count != 0 || (srv->opts.list_changed & MCP_LIST_PROMPTS) != 0;
}

static mcp_status put_flag(mcp_json_builder *b, mcp_json_mut *obj, const char *key, bool on)
{
    return on ? mcp_json_mut_obj_put(b, obj, mcp_str_from_cstr(key), mcp_json_mut_bool(b, true))
              : MCP_OK;
}

/* Builds c->capabilities. */
static mcp_status catalog_capabilities(const mcp_server *srv, mcp__catalog *c)
{
    mcp_json_builder *b = NULL;
    MCP__TRY(mcp_json_builder_create(srv->alloc, &b));
    unsigned lc = srv->opts.list_changed;
    mcp_json_mut *caps = mcp_json_mut_object(b);
    mcp_status st = MCP_OK;
    if (srv->completion_fn != NULL) {
        st = mcp_json_mut_obj_put(b, caps, MCP_STR("completions"), mcp_json_mut_object(b));
    }
    if (st == MCP_OK && srv->opts.logging) {
        st = mcp_json_mut_obj_put(b, caps, MCP_STR("logging"), mcp_json_mut_object(b));
    }
    if (st == MCP_OK && mcp__catalog_has_prompts(srv, c)) {
        mcp_json_mut *o = mcp_json_mut_object(b);
        st = put_flag(b, o, "listChanged", (lc & MCP_LIST_PROMPTS) != 0);
        if (st == MCP_OK) {
            st = mcp_json_mut_obj_put(b, caps, MCP_STR("prompts"), o);
        }
    }
    if (st == MCP_OK && mcp__catalog_has_resources(srv, c)) {
        mcp_json_mut *o = mcp_json_mut_object(b);
        st = put_flag(b, o, "listChanged", (lc & MCP_LIST_RESOURCES) != 0);
        if (st == MCP_OK) {
            st = put_flag(b, o, "subscribe", srv->opts.resource_updates);
        }
        if (st == MCP_OK) {
            st = mcp_json_mut_obj_put(b, caps, MCP_STR("resources"), o);
        }
    }
    if (st == MCP_OK && mcp__catalog_has_tools(srv, c)) {
        mcp_json_mut *o = mcp_json_mut_object(b);
        st = put_flag(b, o, "listChanged", (lc & MCP_LIST_TOOLS) != 0);
        if (st == MCP_OK) {
            st = mcp_json_mut_obj_put(b, caps, MCP_STR("tools"), o);
        }
    }
    /* Extensions are negotiated per request, so session-based revisions do not see them. */
    mcp_json_doc *legacy = NULL;
    if (st == MCP_OK) {
        st = mcp__json_freeze(b, caps, srv->alloc, &legacy);
    }
    if (st == MCP_OK && srv->tasks_enabled) {
        mcp_json_mut *x = mcp_json_mut_object(b);
        st = mcp_json_mut_obj_put(b, x, MCP_STR(MCP_EXTENSION_TASKS), mcp_json_mut_object(b));
        if (st == MCP_OK) {
            st = mcp_json_mut_obj_put(b, caps, MCP_STR("extensions"), x);
        }
    }
    mcp_json_doc *doc = NULL;
    if (st == MCP_OK) {
        st = mcp__json_freeze(b, caps, srv->alloc, &doc);
    }
    mcp_json_builder_free(b);
    if (st == MCP_OK) {
        mcp_json_doc_free(c->capabilities);
        mcp_json_doc_free(c->legacy_capabilities);
        c->capabilities = doc;
        c->legacy_capabilities = legacy;
    } else {
        mcp_json_doc_free(legacy);
    }
    return st;
}

/* Builds the indexes and capabilities that make a catalog servable. */
static mcp_status catalog_publishable(const mcp_server *srv, mcp__catalog *c)
{
    for (int k = REG_TOOLS; k <= REG_PROMPTS; k++) {
        MCP__TRY(registry_index_build(srv->alloc, catalog_registry(c, (reg_kind)k)));
    }
    return catalog_capabilities(srv, c);
}

static unsigned kind_list(reg_kind kind)
{
    switch (kind) {
    case REG_TOOLS:
        return MCP_LIST_TOOLS;
    case REG_PROMPTS:
        return MCP_LIST_PROMPTS;
    default:
        return MCP_LIST_RESOURCES;
    }
}

/*
 * Adds `add` (taking ownership) or removes the entry keyed `remove`. Before
 * start the catalog is changed in place; afterwards a modified copy is
 * published and subscribers are notified.
 */
static mcp_status registry_change(mcp_server *srv, reg_kind kind, mcp__entry *add, mcp_str remove)
{
    const mcp_allocator *alloc = srv->alloc;
    mcp__spin_lock(&srv->write_lock);
    bool started = mcp__atomic_load(&srv->started) != 0;
    mcp__catalog *cur = srv->catalog;
    mcp__catalog *c = cur;
    mcp_status st = MCP_OK;
    if (started) {
        c = catalog_new(alloc);
        st = c != NULL ? MCP_OK : MCP_ERR_NO_MEMORY;
        for (int k = REG_TOOLS; k <= REG_PROMPTS && st == MCP_OK; k++) {
            st = registry_clone(alloc, catalog_registry(c, (reg_kind)k),
                                catalog_registry(cur, (reg_kind)k));
        }
    }
    mcp__registry *r = c != NULL ? catalog_registry(c, kind) : NULL;
    if (st == MCP_OK && r == NULL) {
        st = MCP_ERR_INTERNAL;
    }
    mcp__entry *removed = NULL;
    if (st == MCP_OK && add != NULL) {
        if (registry_index(r, add->key) != SIZE_MAX) {
            st = MCP_ERR_DUPLICATE_KEY;
        } else {
            st = registry_reserve(alloc, r, r->count + 1);
        }
        if (st == MCP_OK) {
            r->items[r->count++] = add;
            add = NULL;
        }
    } else if (st == MCP_OK) {
        size_t i = registry_index(r, remove);
        if (i == SIZE_MAX) {
            st = MCP_ERR_NOT_FOUND;
        } else {
            removed = r->items[i];
            memmove((void *)&r->items[i], (const void *)&r->items[i + 1],
                    (r->count - i - 1) * sizeof *r->items);
            r->count--;
        }
    }
    if (started && st == MCP_OK) {
        st = registry_index_build(alloc, r);
        if (st == MCP_OK) {
            st = catalog_capabilities(srv, c);
        }
    }
    if (started && st == MCP_OK) {
        mcp__spin_lock(&srv->catalog_lock);
        srv->catalog = c;
        mcp__spin_unlock(&srv->catalog_lock);
    }
    mcp__spin_unlock(&srv->write_lock);

    entry_unref(alloc, add); /* not consumed (error) */
    if (started) {
        mcp__catalog_release(alloc, st == MCP_OK ? cur : c);
    }
    if (st == MCP_OK) {
        entry_unref(alloc, removed);
        if (started && (srv->opts.list_changed & kind_list(kind)) != 0) {
            (void)mcp_server_notify_list_changed(srv, kind_list(kind));
        }
    } else {
        entry_unref(alloc, removed); /* unlinked from the copy that was discarded */
    }
    return st;
}

static mcp_status check_srv(const mcp_server *srv)
{
    return srv == NULL ? MCP_ERR_INVALID_ARGUMENT : MCP_OK;
}

/* ------------------------------------------------------------------------- */
/* Server lifecycle                                                          */
/* ------------------------------------------------------------------------- */

static mcp_status copy_options(mcp_server *srv, mcp_server_options o)
{
    if (!required_ok(o.info.name) || !required_ok(o.info.version) || !text_ok(o.info.title) ||
        !text_ok(o.info.website_url) || !text_ok(o.info.description) || !text_ok(o.info.icons) ||
        !text_ok(o.instructions) || (o.versions == NULL && o.version_count != 0) ||
        (o.state_keys == NULL && o.state_key_count != 0) || o.discover_cache.ttl_ms < 0 ||
        o.list_cache.ttl_ms < 0 || o.state_key_count > 255 ||
        (o.list_changed & ~(unsigned)(MCP_LIST_TOOLS | MCP_LIST_PROMPTS | MCP_LIST_RESOURCES)) !=
            0) {
        return MCP_ERR_INVALID_ARGUMENT;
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
        if (!MCP__OPTS_VALID(o.tasks, mcp_task_options)) {
            return MCP__OPTS_ERROR(o.tasks, mcp_task_options);
        }
        mcp_task_options t = MCP_TASK_OPTIONS_INIT;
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
    MCP__TRY(mcp__json_limits_resolve(o.limits, &srv->limits));
    o.limits = &srv->limits;
    mcp_arena *a = srv->arena;
    o.info.name = mcp_arena_strdup(a, o.info.name);
    o.info.version = mcp_arena_strdup(a, o.info.version);
    o.info.title = mcp_arena_strdup(a, o.info.title);
    o.info.website_url = mcp_arena_strdup(a, o.info.website_url);
    o.info.description = mcp_arena_strdup(a, o.info.description);
    o.info.icons = mcp_arena_strdup(a, o.info.icons);
    o.instructions = mcp_arena_strdup(a, o.instructions);
    if (o.info.name.ptr == NULL || o.info.version.ptr == NULL || o.info.title.ptr == NULL ||
        o.info.website_url.ptr == NULL || o.info.description.ptr == NULL ||
        o.info.icons.ptr == NULL || o.instructions.ptr == NULL) {
        return MCP_ERR_NO_MEMORY;
    }

    static const char *const defaults[] = {MCP_PROTOCOL_2026_07_28, MCP_PROTOCOL_2025_11_25,
                                           MCP_PROTOCOL_2025_06_18, MCP_PROTOCOL_2025_03_26};
    size_t nv = o.version_count != 0 ? o.version_count : MCP__ARRAY_LEN(defaults);
    srv->versions = mcp_arena_alloc(a, nv * sizeof(mcp_str), 0);
    srv->legacy_versions = mcp_arena_alloc(a, nv * sizeof(mcp_str), 0);
    if (srv->versions == NULL || srv->legacy_versions == NULL) {
        return MCP_ERR_NO_MEMORY;
    }
    for (size_t i = 0; i < nv; i++) {
        mcp_str v = o.version_count != 0 ? o.versions[i] : mcp_str_from_cstr(defaults[i]);
        if (!required_ok(v)) {
            return MCP_ERR_INVALID_ARGUMENT;
        }
        int era = mcp_protocol_version_era(v);
        if (era < 0) {
            return MCP_ERR_UNSUPPORTED;
        }
        mcp_str *list = era == 1 ? srv->versions : srv->legacy_versions;
        size_t *count = era == 1 ? &srv->version_count : &srv->legacy_version_count;
        for (size_t k = 0; k < *count; k++) {
            if (mcp_str_eq(list[k], v)) {
                return MCP_ERR_INVALID_ARGUMENT;
            }
        }
        list[*count] = mcp_arena_strdup(a, v);
        if (list[*count].ptr == NULL) {
            return MCP_ERR_NO_MEMORY;
        }
        (*count)++;
    }
    o.versions = NULL; /* the split lists above are authoritative */
    o.version_count = 0;
    srv->opts = o;
    return MCP_OK;
}

static mcp_status copy_keys(mcp_server *srv)
{
    const mcp_server_options *o = &srv->opts;
    size_t n = o->state_key_count != 0 ? o->state_key_count : 1;
    srv->keys = mcp_arena_alloc(srv->arena, n * sizeof(mcp_state_key), 0);
    if (srv->keys == NULL) {
        return MCP_ERR_NO_MEMORY;
    }
    if (o->state_key_count == 0) {
        srv->keys[0].id = 0;
        MCP__TRY(mcp__server_random(srv, srv->keys[0].key, sizeof srv->keys[0].key));
    } else {
        for (size_t i = 0; i < n; i++) {
            for (size_t k = 0; k < i; k++) {
                if (o->state_keys[k].id == o->state_keys[i].id) {
                    return MCP_ERR_INVALID_ARGUMENT;
                }
            }
            srv->keys[i] = o->state_keys[i];
        }
    }
    srv->key_count = n;
    srv->opts.state_keys = NULL; /* never keep a pointer to caller memory */
    return MCP_OK;
}

static mcp_status build_server_info(mcp_server *srv)
{
    mcp_json_builder *b = NULL;
    MCP__TRY(mcp_json_builder_create(srv->alloc, &b));
    const mcp_implementation *info = &srv->opts.info;
    mcp_json_mut *impl = mcp_json_mut_object(b);
    mcp_status st = put_str(b, impl, "name", info->name);
    if (st == MCP_OK) {
        st = put_str(b, impl, "version", info->version);
    }
    if (st == MCP_OK) {
        st = put_str(b, impl, "title", info->title);
    }
    if (st == MCP_OK) {
        st = put_str(b, impl, "websiteUrl", info->website_url);
    }
    if (st == MCP_OK) {
        st = put_str(b, impl, "description", info->description);
    }
    if (st == MCP_OK) {
        st = put_icons(b, impl, info->icons, srv->alloc);
    }
    if (st == MCP_OK) {
        st = mcp__json_freeze(b, impl, srv->alloc, &srv->server_info);
    }
    mcp_json_builder_free(b);
    return st;
}

mcp_status mcp_server_create(const mcp_server_options *options, mcp_server **out)
{
    if (out == NULL) {
        return MCP_ERR_INVALID_ARGUMENT;
    }
    *out = NULL;
    if (!MCP__OPTS_VALID(options, mcp_server_options)) {
        return MCP__OPTS_ERROR(options, mcp_server_options);
    }
    /* Only the struct_size bytes the caller has are read; later fields keep their defaults. */
    mcp_server_options o = MCP_SERVER_OPTIONS_INIT;
    memcpy(&o, options, options->struct_size);
    o.struct_size = (uint32_t)sizeof o;
    const mcp_allocator *alloc = mcp__alloc_or_default(o.allocator);
    mcp_server *srv = mcp__calloc(alloc, 1, sizeof *srv);
    if (srv == NULL) {
        return MCP_ERR_NO_MEMORY;
    }
    srv->alloc = alloc;
    srv->catalog = catalog_new(alloc);
    mcp_status st = srv->catalog != NULL ? MCP_OK : MCP_ERR_NO_MEMORY;
    if (st == MCP_OK) {
        st = mcp_arena_create(alloc, 0, 0, &srv->arena);
    }
    if (st == MCP_OK) {
        st = copy_options(srv, o);
    }
    if (st == MCP_OK) {
        st = copy_keys(srv);
    }
    if (st == MCP_OK) {
        st = build_server_info(srv);
    }
    if (st != MCP_OK) {
        mcp_server_destroy(srv);
        return st;
    }
    if (srv->opts.logging) {
        mcp__server_deprecated(srv, MCP_DEPRECATION_LOGGING,
                               "the server declares logging (mcp_server_options.logging); "
                               "log to stderr or use OpenTelemetry");
    }
    *out = srv;
    return MCP_OK;
}

void mcp_server_destroy(mcp_server *srv)
{
    if (srv == NULL) {
        return;
    }
    MCP__ASSERT(srv->subs == NULL && "mcp_server_destroy with open subscriptions");
    const mcp_allocator *alloc = srv->alloc;
    mcp__tasks_destroy(srv);
    mcp__catalog_release(alloc, srv->catalog);
    mcp_json_doc_free(srv->server_info);
    if (srv->keys != NULL) {
        mcp__wipe(srv->keys, srv->key_count * sizeof *srv->keys);
    }
    mcp_arena_destroy(srv->arena);
    mcp__free(alloc, srv);
}

mcp_status mcp_server_start(mcp_server *srv)
{
    MCP__TRY(check_srv(srv));
    mcp__spin_lock(&srv->write_lock);
    mcp_status st = mcp__atomic_load(&srv->started) != 0 ? MCP_ERR_INVALID_ARGUMENT : MCP_OK;
    if (st == MCP_OK) {
        st = catalog_publishable(srv, srv->catalog);
    }
    if (st == MCP_OK) {
        mcp__atomic_store(&srv->started, 1);
    }
    mcp__spin_unlock(&srv->write_lock);
    return st;
}

/* ------------------------------------------------------------------------- */
/* Registration                                                              */
/* ------------------------------------------------------------------------- */

/* Renders the descriptor in b and freezes it into e->desc; copies the key. */
static mcp_status finish_entry(mcp_server *srv, mcp_json_builder *b, mcp_json_mut *desc,
                               mcp__entry *e, mcp_str key)
{
    MCP__TRY(mcp_json_builder_status(b));
    MCP__TRY(mcp__json_freeze(b, desc, srv->alloc, &e->desc));
    e->key = mcp_arena_strdup(e->arena, key);
    return e->key.ptr != NULL ? MCP_OK : MCP_ERR_NO_MEMORY;
}

static mcp_status tool_descriptor(mcp_server *srv, mcp_json_builder *b, const mcp_tool_def *d,
                                  mcp_json_mut *desc, mcp__entry *e)
{
    MCP__TRY(put_str(b, desc, "name", d->name));
    MCP__TRY(put_str(b, desc, "title", d->title));
    MCP__TRY(put_str(b, desc, "description", d->description));

    mcp_json_doc *schema = NULL;
    if (d->input_schema.len == 0) {
        mcp_json_mut *s = mcp_json_mut_object(b);
        MCP__TRY(
            mcp_json_mut_obj_put(b, s, MCP_STR("type"), mcp_json_mut_string(b, MCP_STR("object"))));
        MCP__TRY(mcp_json_mut_obj_put(b, desc, MCP_STR("inputSchema"), s));
    } else {
        MCP__TRY(put_json(b, desc, "inputSchema", d->input_schema, MCP_JSON_OBJECT, srv->alloc,
                          &schema));
        mcp_str type;
        const mcp_json *root = mcp_json_doc_root(schema);
        mcp_status st =
            mcp_json_get_string(mcp_json_obj_get(root, MCP_STR("type")), &type) == MCP_OK &&
                    mcp_str_eq(type, MCP_STR("object"))
                ? collect_header_params(srv->alloc, e, root)
                : MCP_ERR_INVALID_ARGUMENT;
        mcp_json_doc_free(schema);
        MCP__TRY(st);
    }
    MCP__TRY(
        put_json(b, desc, "outputSchema", d->output_schema, MCP_JSON_OBJECT, srv->alloc, NULL));
    e->has_output_schema = d->output_schema.len != 0;

    const mcp_tool_annotations *an = &d->annotations;
    if (an->title.len != 0 || an->read_only != MCP_HINT_UNSET ||
        an->destructive != MCP_HINT_UNSET || an->idempotent != MCP_HINT_UNSET ||
        an->open_world != MCP_HINT_UNSET) {
        mcp_json_mut *ao = mcp_json_mut_object(b);
        MCP__TRY(put_str(b, ao, "title", an->title));
        MCP__TRY(put_hint(b, ao, "readOnlyHint", an->read_only));
        MCP__TRY(put_hint(b, ao, "destructiveHint", an->destructive));
        MCP__TRY(put_hint(b, ao, "idempotentHint", an->idempotent));
        MCP__TRY(put_hint(b, ao, "openWorldHint", an->open_world));
        MCP__TRY(mcp_json_mut_obj_put(b, desc, MCP_STR("annotations"), ao));
    }
    MCP__TRY(put_icons(b, desc, d->icons, srv->alloc));
    return put_json(b, desc, "_meta", d->meta, MCP_JSON_OBJECT, srv->alloc, NULL);
}

/* Builds an entry with a fresh builder: `build` renders desc; then the key is set. */
typedef mcp_status (*describe_fn)(mcp_server *srv, mcp_json_builder *b, mcp_json_mut *desc,
                                  mcp__entry *e, const void *def);

static mcp_status make_entry(mcp_server *srv, describe_fn describe, const void *def, mcp_str key,
                             mcp__entry **out)
{
    mcp__entry *e = NULL;
    MCP__TRY(entry_new(srv->alloc, &e));
    mcp_json_builder *b = NULL;
    mcp_status st = mcp_json_builder_create(srv->alloc, &b);
    if (st == MCP_OK) {
        mcp_json_mut *desc = mcp_json_mut_object(b);
        st = describe(srv, b, desc, e, def);
        if (st == MCP_OK) {
            st = finish_entry(srv, b, desc, e, key);
        }
        mcp_json_builder_free(b);
    }
    if (st != MCP_OK) {
        entry_unref(srv->alloc, e);
        return st;
    }
    *out = e;
    return MCP_OK;
}

static mcp_status describe_tool(mcp_server *srv, mcp_json_builder *b, mcp_json_mut *desc,
                                mcp__entry *e, const void *def)
{
    return tool_descriptor(srv, b, def, desc, e);
}

mcp_status mcp_server_add_tool(mcp_server *srv, const mcp_tool_def *def)
{
    MCP__TRY(check_srv(srv));
    if (!MCP__OPTS_VALID(def, mcp_tool_def)) {
        return MCP__OPTS_ERROR(def, mcp_tool_def);
    }
    mcp_tool_def d;
    memset(&d, 0, sizeof d);
    memcpy(&d, def, def->struct_size);
    if (!tool_name_ok(d.name) || d.fn == NULL ||
        (d.task_support != MCP_TASK_FORBIDDEN && d.task_support != MCP_TASK_OPTIONAL &&
         d.task_support != MCP_TASK_REQUIRED) ||
        (d.task_support != MCP_TASK_FORBIDDEN && !srv->tasks_enabled)) {
        return MCP_ERR_INVALID_ARGUMENT;
    }
    mcp__entry *e = NULL;
    MCP__TRY(make_entry(srv, describe_tool, &d, d.name, &e));
    e->fn = d.fn;
    e->user = d.user;
    e->task_support = d.task_support;
    return registry_change(srv, REG_TOOLS, e, (mcp_str){NULL, 0});
}

static mcp_status common_descriptor(mcp_server *srv, mcp_json_builder *b, mcp_json_mut *desc,
                                    mcp_str name, mcp_str title, mcp_str description,
                                    mcp_str mime_type, mcp_str annotations, mcp_str icons,
                                    mcp_str meta)
{
    if (!required_ok(name)) {
        return MCP_ERR_INVALID_ARGUMENT;
    }
    MCP__TRY(put_str(b, desc, "name", name));
    MCP__TRY(put_str(b, desc, "title", title));
    MCP__TRY(put_str(b, desc, "description", description));
    MCP__TRY(put_str(b, desc, "mimeType", mime_type));
    MCP__TRY(put_json(b, desc, "annotations", annotations, MCP_JSON_OBJECT, srv->alloc, NULL));
    MCP__TRY(put_icons(b, desc, icons, srv->alloc));
    return put_json(b, desc, "_meta", meta, MCP_JSON_OBJECT, srv->alloc, NULL);
}

static mcp_status check_cache(mcp_cache_hint h, bool has)
{
    if (has && (h.ttl_ms < 0 || (h.scope != MCP_CACHE_PRIVATE && h.scope != MCP_CACHE_PUBLIC))) {
        return MCP_ERR_INVALID_ARGUMENT;
    }
    return MCP_OK;
}

static mcp_status describe_resource(mcp_server *srv, mcp_json_builder *b, mcp_json_mut *desc,
                                    mcp__entry *e, const void *def)
{
    (void)e;
    const mcp_resource_def *d = def;
    MCP__TRY(put_str(b, desc, "uri", d->uri));
    MCP__TRY(common_descriptor(srv, b, desc, d->name, d->title, d->description, d->mime_type,
                               d->annotations, d->icons, d->meta));
    if (d->size >= 0) {
        MCP__TRY(mcp_json_mut_obj_put(b, desc, MCP_STR("size"), mcp_json_mut_int64(b, d->size)));
    }
    return MCP_OK;
}

mcp_status mcp_server_add_resource(mcp_server *srv, const mcp_resource_def *def)
{
    MCP__TRY(check_srv(srv));
    if (!MCP__OPTS_VALID(def, mcp_resource_def)) {
        return MCP__OPTS_ERROR(def, mcp_resource_def);
    }
    mcp_resource_def d;
    memset(&d, 0, sizeof d);
    d.size = -1;
    memcpy(&d, def, def->struct_size);
    if (!uri_ok(d.uri) || d.fn == NULL || d.size < -1) {
        return MCP_ERR_INVALID_ARGUMENT;
    }
    MCP__TRY(check_cache(d.cache, d.has_cache));
    mcp__entry *e = NULL;
    MCP__TRY(make_entry(srv, describe_resource, &d, d.uri, &e));
    e->fn = d.fn;
    e->user = d.user;
    e->cache = d.cache;
    e->has_cache = d.has_cache;
    return registry_change(srv, REG_RESOURCES, e, (mcp_str){NULL, 0});
}

static mcp_status describe_template(mcp_server *srv, mcp_json_builder *b, mcp_json_mut *desc,
                                    mcp__entry *e, const void *def)
{
    const mcp_resource_template_def *d = def;
    MCP__TRY(mcp__uritemplate_compile(srv->alloc, d->uri_template, &e->tmpl));
    MCP__TRY(put_str(b, desc, "uriTemplate", d->uri_template));
    return common_descriptor(srv, b, desc, d->name, d->title, d->description, d->mime_type,
                             d->annotations, d->icons, d->meta);
}

mcp_status mcp_server_add_resource_template(mcp_server *srv, const mcp_resource_template_def *def)
{
    MCP__TRY(check_srv(srv));
    if (!MCP__OPTS_VALID(def, mcp_resource_template_def)) {
        return MCP__OPTS_ERROR(def, mcp_resource_template_def);
    }
    mcp_resource_template_def d;
    memset(&d, 0, sizeof d);
    memcpy(&d, def, def->struct_size);
    if (!required_ok(d.uri_template) || d.fn == NULL) {
        return MCP_ERR_INVALID_ARGUMENT;
    }
    MCP__TRY(check_cache(d.cache, d.has_cache));
    mcp__entry *e = NULL;
    MCP__TRY(make_entry(srv, describe_template, &d, d.uri_template, &e));
    e->fn = d.fn;
    e->user = d.user;
    e->cache = d.cache;
    e->has_cache = d.has_cache;
    return registry_change(srv, REG_TEMPLATES, e, (mcp_str){NULL, 0});
}

static mcp_status describe_prompt(mcp_server *srv, mcp_json_builder *b, mcp_json_mut *desc,
                                  mcp__entry *e, const void *def)
{
    const mcp_prompt_def *d = def;
    MCP__TRY(put_str(b, desc, "name", d->name));
    MCP__TRY(put_str(b, desc, "title", d->title));
    MCP__TRY(put_str(b, desc, "description", d->description));
    if (d->arg_count != 0) {
        mcp_json_mut *args = mcp_json_mut_array(b);
        size_t required = 0;
        for (size_t i = 0; i < d->arg_count; i++) {
            const mcp_prompt_arg *a = &d->args[i];
            if (!required_ok(a->name)) {
                return MCP_ERR_INVALID_ARGUMENT;
            }
            for (size_t k = 0; k < i; k++) {
                if (mcp_str_eq(d->args[k].name, a->name)) {
                    return MCP_ERR_DUPLICATE_KEY;
                }
            }
            mcp_json_mut *ao = mcp_json_mut_object(b);
            MCP__TRY(put_str(b, ao, "name", a->name));
            MCP__TRY(put_str(b, ao, "title", a->title));
            MCP__TRY(put_str(b, ao, "description", a->description));
            if (a->required) {
                MCP__TRY(
                    mcp_json_mut_obj_put(b, ao, MCP_STR("required"), mcp_json_mut_bool(b, true)));
                required++;
            }
            MCP__TRY(mcp_json_mut_arr_push(b, args, ao));
        }
        MCP__TRY(mcp_json_mut_obj_put(b, desc, MCP_STR("arguments"), args));
        if (required != 0) {
            e->required_args = mcp_arena_alloc(e->arena, required * sizeof(mcp_str), 0);
            if (e->required_args == NULL) {
                return MCP_ERR_NO_MEMORY;
            }
            for (size_t i = 0; i < d->arg_count; i++) {
                if (d->args[i].required) {
                    mcp_str copy = mcp_arena_strdup(e->arena, d->args[i].name);
                    if (copy.ptr == NULL) {
                        return MCP_ERR_NO_MEMORY;
                    }
                    e->required_args[e->required_count++] = copy;
                }
            }
        }
    }
    MCP__TRY(put_icons(b, desc, d->icons, srv->alloc));
    return put_json(b, desc, "_meta", d->meta, MCP_JSON_OBJECT, srv->alloc, NULL);
}

mcp_status mcp_server_add_prompt(mcp_server *srv, const mcp_prompt_def *def)
{
    MCP__TRY(check_srv(srv));
    if (!MCP__OPTS_VALID(def, mcp_prompt_def)) {
        return MCP__OPTS_ERROR(def, mcp_prompt_def);
    }
    mcp_prompt_def d;
    memset(&d, 0, sizeof d);
    memcpy(&d, def, def->struct_size);
    if (!required_ok(d.name) || d.fn == NULL || (d.args == NULL && d.arg_count != 0)) {
        return MCP_ERR_INVALID_ARGUMENT;
    }
    mcp__entry *e = NULL;
    MCP__TRY(make_entry(srv, describe_prompt, &d, d.name, &e));
    e->fn = d.fn;
    e->user = d.user;
    return registry_change(srv, REG_PROMPTS, e, (mcp_str){NULL, 0});
}

static mcp_status remove_entry(mcp_server *srv, reg_kind kind, mcp_str key)
{
    MCP__TRY(check_srv(srv));
    if (key.ptr == NULL && key.len != 0) {
        return MCP_ERR_INVALID_ARGUMENT;
    }
    return registry_change(srv, kind, NULL, key);
}

mcp_status mcp_server_remove_tool(mcp_server *srv, mcp_str name)
{
    return remove_entry(srv, REG_TOOLS, name);
}

mcp_status mcp_server_remove_resource(mcp_server *srv, mcp_str uri)
{
    return remove_entry(srv, REG_RESOURCES, uri);
}

mcp_status mcp_server_remove_resource_template(mcp_server *srv, mcp_str uri_template)
{
    return remove_entry(srv, REG_TEMPLATES, uri_template);
}

mcp_status mcp_server_remove_prompt(mcp_server *srv, mcp_str name)
{
    return remove_entry(srv, REG_PROMPTS, name);
}

mcp_status mcp_server_set_completion(mcp_server *srv, mcp_handler_fn fn, void *user)
{
    if (srv == NULL || mcp__atomic_load(&srv->started) != 0 || fn == NULL) {
        return MCP_ERR_INVALID_ARGUMENT;
    }
    srv->completion_fn = fn;
    srv->completion_user = user;
    return MCP_OK;
}

/* ------------------------------------------------------------------------- */
/* Platform services                                                         */
/* ------------------------------------------------------------------------- */

mcp_status mcp__server_random(const mcp_server *srv, void *buf, size_t len)
{
    if (srv->opts.random_fn != NULL) {
        return srv->opts.random_fn(srv->opts.platform_user, buf, len);
    }
    return mcp__os_random(buf, len);
}

uint64_t mcp__server_now(const mcp_server *srv)
{
    if (srv->opts.now_ms_fn != NULL) {
        return srv->opts.now_ms_fn(srv->opts.platform_user);
    }
    return mcp__os_time_ms();
}

const mcp_allocator *mcp__server_alloc(const mcp_server *srv)
{
    return mcp__alloc_or_default(srv->alloc);
}
