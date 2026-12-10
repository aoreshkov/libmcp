/* SPDX-License-Identifier: Apache-2.0 */
#include "jsonrpc.h"

bool mcp__rpc_id_valid(const mcp_json *id)
{
    switch (mcp_json_type_of(id)) {
    case MCP_JSON_STRING:
        return true;
    case MCP_JSON_NUMBER: {
        int64_t v;
        return mcp_json_is_integer(id) && mcp_json_get_int64(id, &v) == MCP_OK;
    }
    default:
        return false;
    }
}

static void invalid(mcp__rpc_msg *out, const char *reason)
{
    out->kind = MCP__RPC_INVALID;
    out->reason = reason;
}

void mcp__rpc_classify(const mcp_json *root, mcp__rpc_msg *out)
{
    memset(out, 0, sizeof *out);
    if (mcp_json_type_of(root) != MCP_JSON_OBJECT) {
        invalid(out, mcp_json_type_of(root) == MCP_JSON_ARRAY ? "batch requests are not supported"
                                                              : "message must be a JSON object");
        return;
    }
    const mcp_json *id = mcp_json_obj_get(root, MCP_STR("id"));
    if (id != NULL && mcp__rpc_id_valid(id)) {
        out->id = id;
    }
    out->response = mcp_json_obj_get(root, MCP_STR("method")) == NULL &&
                    (mcp_json_obj_get(root, MCP_STR("result")) != NULL ||
                     mcp_json_obj_get(root, MCP_STR("error")) != NULL);

    mcp_str version;
    if (mcp_json_get_string(mcp_json_obj_get(root, MCP_STR("jsonrpc")), &version) != MCP_OK ||
        !mcp_str_eq(version, MCP_STR("2.0"))) {
        invalid(out, "jsonrpc must be \"2.0\"");
        return;
    }

    const mcp_json *method = mcp_json_obj_get(root, MCP_STR("method"));
    if (method != NULL) {
        if (mcp_json_get_string(method, &out->method) != MCP_OK) {
            invalid(out, "method must be a string");
            return;
        }
        if (id != NULL && out->id == NULL) {
            invalid(out, "id must be a string or an integer");
            return;
        }
        const mcp_json *params = mcp_json_obj_get(root, MCP_STR("params"));
        if (params != NULL && mcp_json_type_of(params) != MCP_JSON_OBJECT) {
            invalid(out, "params must be an object");
            return;
        }
        out->params = params;
        out->kind = id != NULL ? MCP__RPC_REQUEST : MCP__RPC_NOTIFICATION;
        return;
    }

    const mcp_json *result = mcp_json_obj_get(root, MCP_STR("result"));
    const mcp_json *error = mcp_json_obj_get(root, MCP_STR("error"));
    if (result != NULL && error != NULL) {
        invalid(out, "a response cannot have both result and error");
        return;
    }
    if (result != NULL) {
        if (out->id == NULL) {
            invalid(out, "a result response needs a valid id");
            return;
        }
        if (mcp_json_type_of(result) != MCP_JSON_OBJECT) {
            invalid(out, "result must be an object");
            return;
        }
        out->result = result;
        out->kind = MCP__RPC_RESULT;
        return;
    }
    if (error != NULL) {
        int64_t code;
        mcp_str message;
        if (mcp_json_type_of(error) != MCP_JSON_OBJECT ||
            !mcp_json_is_integer(mcp_json_obj_get(error, MCP_STR("code"))) ||
            mcp_json_get_int64(mcp_json_obj_get(error, MCP_STR("code")), &code) != MCP_OK ||
            mcp_json_get_string(mcp_json_obj_get(error, MCP_STR("message")), &message) != MCP_OK) {
            invalid(out, "error must be an object with an integer code and a string message");
            return;
        }
        /* null: the peer could not read the id of the message it refuses. */
        if (id != NULL && out->id == NULL && mcp_json_type_of(id) != MCP_JSON_NULL) {
            invalid(out, "id must be a string, an integer or null");
            return;
        }
        out->error = error;
        out->kind = MCP__RPC_ERROR;
        return;
    }
    invalid(out, "message is neither a request, a notification nor a response");
}

mcp_json_mut *mcp__rpc_envelope(mcp_json_builder *b, const mcp_json *id)
{
    mcp_json_mut *env = mcp_json_mut_object(b);
    if (mcp_json_mut_obj_put(b, env, MCP_STR("jsonrpc"), mcp_json_mut_string(b, MCP_STR("2.0"))) !=
        MCP_OK) {
        return NULL;
    }
    if (id != NULL &&
        mcp_json_mut_obj_put(b, env, MCP_STR("id"), mcp_json_mut_copy(b, id)) != MCP_OK) {
        return NULL;
    }
    return env;
}

mcp_json_mut *mcp__rpc_error(mcp_json_builder *b, const mcp_json *id, int64_t code, mcp_str message,
                             mcp_json_mut *data)
{
    mcp_json_mut *env = mcp__rpc_envelope(b, id);
    mcp_json_mut *err = mcp_json_mut_object(b);
    if (env == NULL ||
        mcp_json_mut_obj_put(b, err, MCP_STR("code"), mcp_json_mut_int64(b, code)) != MCP_OK ||
        mcp_json_mut_obj_put(b, err, MCP_STR("message"), mcp_json_mut_string(b, message)) !=
            MCP_OK ||
        (data != NULL && mcp_json_mut_obj_put(b, err, MCP_STR("data"), data) != MCP_OK) ||
        mcp_json_mut_obj_put(b, env, MCP_STR("error"), err) != MCP_OK) {
        return NULL;
    }
    return env;
}

mcp_json_mut *mcp__rpc_result(mcp_json_builder *b, const mcp_json *id, mcp_json_mut *result)
{
    mcp_json_mut *env = mcp__rpc_envelope(b, id);
    if (env == NULL || mcp_json_mut_obj_put(b, env, MCP_STR("result"), result) != MCP_OK) {
        return NULL;
    }
    return env;
}

mcp_json_mut *mcp__rpc_notification(mcp_json_builder *b, mcp_str method, mcp_json_mut *params)
{
    mcp_json_mut *env = mcp__rpc_envelope(b, NULL);
    if (env == NULL ||
        mcp_json_mut_obj_put(b, env, MCP_STR("method"), mcp_json_mut_string(b, method)) != MCP_OK ||
        (params != NULL && mcp_json_mut_obj_put(b, env, MCP_STR("params"), params) != MCP_OK)) {
        return NULL;
    }
    return env;
}
