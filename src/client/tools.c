/* SPDX-License-Identifier: Apache-2.0 */
/*
 * Streamable HTTP clients reject tools whose x-mcp-header annotations are
 * invalid: they are removed from the tools/list result. The header parameters
 * of the valid tools are remembered for the Mcp-Param-* headers of tools/call.
 */
#include <string.h>

#include "client_internal.h"

const kamak__ctool *kamak__tools_find(const kamak_client *c, kamak_str name)
{
    for (const kamak__ctool *t = c->tools; t != NULL; t = t->next) {
        if (kamak_str_eq(t->name, name)) {
            return t;
        }
    }
    return NULL;
}

static kamak_status remember(kamak_client *c, kamak_str name, kamak__hdr_param *params,
                             size_t count)
{
    kamak__ctool *t = kamak_arena_alloc(c->tools_arena, sizeof *t, 0);
    if (t == NULL) {
        return KAMAK_ERR_NO_MEMORY;
    }
    t->name = kamak_arena_strdup(c->tools_arena, name);
    if (t->name.ptr == NULL) {
        return KAMAK_ERR_NO_MEMORY;
    }
    t->params = params;
    t->count = count;
    t->next = c->tools;
    c->tools = t;
    return KAMAK_OK;
}

/* A copy of the result without the tools marked in drop[]. */
static kamak_status rebuild(kamak_client *c, kamak_client_request *rq, const kamak_json *tools,
                            const bool *drop)
{
    kamak_json_builder *b = NULL;
    KAMAK__TRY(kamak_json_builder_create(c->alloc, &b));
    kamak_json_mut *res = kamak_json_mut_object(b);
    kamak_json_iter it;
    const kamak_json *v;
    kamak_str k;
    kamak_status st = KAMAK_OK;
    (void)kamak_json_obj_iter_init(rq->result, &it);
    while (st == KAMAK_OK && (v = kamak_json_obj_iter_next(&it, &k)) != NULL) {
        if (v != tools) {
            st = kamak_json_mut_obj_put(b, res, k, kamak_json_mut_copy(b, v));
            continue;
        }
        kamak_json_mut *arr = kamak_json_mut_array(b);
        kamak_json_iter ti;
        const kamak_json *tool;
        size_t i = 0;
        (void)kamak_json_arr_iter_init(tools, &ti);
        while (st == KAMAK_OK && (tool = kamak_json_arr_iter_next(&ti)) != NULL) {
            if (!drop[i++]) {
                st = kamak_json_mut_arr_push(b, arr, kamak_json_mut_copy(b, tool));
            }
        }
        if (st == KAMAK_OK) {
            st = kamak_json_mut_obj_put(b, res, k, arr);
        }
    }
    char *text = NULL;
    size_t len = 0;
    if (st == KAMAK_OK) {
        st = kamak_json_mut_write(b, res, c->alloc, &text, &len);
    }
    kamak_json_builder_free(b);
    kamak_json_doc *doc = NULL;
    if (st == KAMAK_OK) {
        st = kamak__client_reparse(c, (kamak_str){text, len}, &doc);
    }
    kamak__free(c->alloc, text);
    if (st == KAMAK_OK) {
        kamak_json_doc_free(rq->doc);
        rq->doc = doc;
        rq->result = kamak_json_doc_root(doc);
    }
    return st;
}

kamak_status kamak__tools_filter(kamak_client *c, kamak_client_request *rq)
{
    const kamak_json *tools = kamak_json_obj_get(rq->result, KAMAK_STR("tools"));
    size_t count = kamak_json_size(tools);
    if (kamak_json_type_of(tools) != KAMAK_JSON_ARRAY) {
        return KAMAK_OK;
    }
    const kamak_json *cursor =
        kamak_json_obj_get(kamak_json_doc_root(rq->params_doc), KAMAK_STR("cursor"));
    if (cursor == NULL) {
        /* A first page starts a new snapshot of the tool list. */
        kamak_arena_reset(c->tools_arena);
        c->tools = NULL;
    }
    if (count == 0) {
        return KAMAK_OK;
    }
    bool *drop = kamak__calloc(c->alloc, count, sizeof *drop);
    if (drop == NULL) {
        return KAMAK_ERR_NO_MEMORY;
    }
    kamak_status st = KAMAK_OK;
    bool any = false;
    kamak_json_iter it;
    const kamak_json *tool;
    size_t i = 0;
    (void)kamak_json_arr_iter_init(tools, &it);
    while (st == KAMAK_OK && (tool = kamak_json_arr_iter_next(&it)) != NULL) {
        kamak_str name = {NULL, 0};
        if (kamak_json_get_string(kamak_json_obj_get(tool, KAMAK_STR("name")), &name) != KAMAK_OK) {
            name = (kamak_str){NULL, 0};
        }
        kamak__hdr_param *params = NULL;
        size_t n = 0;
        const char *reason = NULL;
        st = kamak__xhdr_collect(c->alloc, c->tools_arena,
                                 kamak_json_obj_get(tool, KAMAK_STR("inputSchema")), &params, &n,
                                 &reason);
        if (st == KAMAK_ERR_INVALID_ARGUMENT) {
            kamak__client_warn(c, "excluded a tool with an invalid x-mcp-header", name, reason);
            drop[i] = true;
            any = true;
            st = KAMAK_OK;
        } else if (st == KAMAK_OK && name.ptr != NULL) {
            st = remember(c, name, params, n);
        }
        i++;
    }
    if (st == KAMAK_OK && any) {
        st = rebuild(c, rq, tools, drop);
    }
    kamak__free(c->alloc, drop);
    return st;
}
