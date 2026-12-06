/* SPDX-License-Identifier: Apache-2.0 */
/*
 * Streamable HTTP clients reject tools whose x-mcp-header annotations are
 * invalid: they are removed from the tools/list result. The header parameters
 * of the valid tools are remembered for the Mcp-Param-* headers of tools/call.
 */
#include <string.h>

#include "client_internal.h"

const mcp__ctool *mcp__tools_find(const mcp_client *c, mcp_str name)
{
    for (const mcp__ctool *t = c->tools; t != NULL; t = t->next) {
        if (mcp_str_eq(t->name, name)) {
            return t;
        }
    }
    return NULL;
}

static mcp_status remember(mcp_client *c, mcp_str name, mcp__hdr_param *params, size_t count)
{
    mcp__ctool *t = mcp_arena_alloc(c->tools_arena, sizeof *t, 0);
    if (t == NULL) {
        return MCP_ERR_NO_MEMORY;
    }
    t->name = mcp_arena_strdup(c->tools_arena, name);
    if (t->name.ptr == NULL) {
        return MCP_ERR_NO_MEMORY;
    }
    t->params = params;
    t->count = count;
    t->next = c->tools;
    c->tools = t;
    return MCP_OK;
}

/* A copy of the result without the tools marked in drop[]. */
static mcp_status rebuild(mcp_client *c, mcp_client_request *rq, const mcp_json *tools,
                          const bool *drop)
{
    mcp_json_builder *b = NULL;
    MCP__TRY(mcp_json_builder_create(c->alloc, &b));
    mcp_json_mut *res = mcp_json_mut_object(b);
    mcp_json_iter it;
    const mcp_json *v;
    mcp_str k;
    mcp_status st = MCP_OK;
    (void)mcp_json_obj_iter_init(rq->result, &it);
    while (st == MCP_OK && (v = mcp_json_obj_iter_next(&it, &k)) != NULL) {
        if (v != tools) {
            st = mcp_json_mut_obj_put(b, res, k, mcp_json_mut_copy(b, v));
            continue;
        }
        mcp_json_mut *arr = mcp_json_mut_array(b);
        mcp_json_iter ti;
        const mcp_json *tool;
        size_t i = 0;
        (void)mcp_json_arr_iter_init(tools, &ti);
        while (st == MCP_OK && (tool = mcp_json_arr_iter_next(&ti)) != NULL) {
            if (!drop[i++]) {
                st = mcp_json_mut_arr_push(b, arr, mcp_json_mut_copy(b, tool));
            }
        }
        if (st == MCP_OK) {
            st = mcp_json_mut_obj_put(b, res, k, arr);
        }
    }
    char *text = NULL;
    size_t len = 0;
    if (st == MCP_OK) {
        st = mcp_json_mut_write(b, res, c->alloc, &text, &len);
    }
    mcp_json_builder_free(b);
    mcp_json_doc *doc = NULL;
    if (st == MCP_OK) {
        st = mcp_json_parse(text, len, NULL, c->alloc, &doc, NULL);
    }
    mcp__free(c->alloc, text);
    if (st == MCP_OK) {
        mcp_json_doc_free(rq->doc);
        rq->doc = doc;
        rq->result = mcp_json_doc_root(doc);
    }
    return st;
}

mcp_status mcp__tools_filter(mcp_client *c, mcp_client_request *rq)
{
    const mcp_json *tools = mcp_json_obj_get(rq->result, MCP_STR("tools"));
    size_t count = mcp_json_size(tools);
    if (mcp_json_type_of(tools) != MCP_JSON_ARRAY) {
        return MCP_OK;
    }
    const mcp_json *cursor = mcp_json_obj_get(mcp_json_doc_root(rq->params_doc), MCP_STR("cursor"));
    if (cursor == NULL) {
        /* A first page starts a new snapshot of the tool list. */
        mcp_arena_reset(c->tools_arena);
        c->tools = NULL;
    }
    if (count == 0) {
        return MCP_OK;
    }
    bool *drop = mcp__calloc(c->alloc, count, sizeof *drop);
    if (drop == NULL) {
        return MCP_ERR_NO_MEMORY;
    }
    mcp_status st = MCP_OK;
    bool any = false;
    mcp_json_iter it;
    const mcp_json *tool;
    size_t i = 0;
    (void)mcp_json_arr_iter_init(tools, &it);
    while (st == MCP_OK && (tool = mcp_json_arr_iter_next(&it)) != NULL) {
        mcp_str name = {NULL, 0};
        if (mcp_json_get_string(mcp_json_obj_get(tool, MCP_STR("name")), &name) != MCP_OK) {
            name = (mcp_str){NULL, 0};
        }
        mcp__hdr_param *params = NULL;
        size_t n = 0;
        const char *reason = NULL;
        st =
            mcp__xhdr_collect(c->alloc, c->tools_arena,
                              mcp_json_obj_get(tool, MCP_STR("inputSchema")), &params, &n, &reason);
        if (st == MCP_ERR_INVALID_ARGUMENT) {
            mcp__client_warn(c, "excluded a tool with an invalid x-mcp-header", name, reason);
            drop[i] = true;
            any = true;
            st = MCP_OK;
        } else if (st == MCP_OK && name.ptr != NULL) {
            st = remember(c, name, params, n);
        }
        i++;
    }
    if (st == MCP_OK && any) {
        st = rebuild(c, rq, tools, drop);
    }
    mcp__free(c->alloc, drop);
    return st;
}
