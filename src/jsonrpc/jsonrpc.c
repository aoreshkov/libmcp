/* SPDX-License-Identifier: Apache-2.0 */
#include "jsonrpc.h"

bool kamak__rpc_id_valid(const kamak_json *id)
{
    switch (kamak_json_type_of(id)) {
    case KAMAK_JSON_STRING:
        return true;
    case KAMAK_JSON_NUMBER: {
        int64_t v;
        return kamak_json_is_integer(id) && kamak_json_get_int64(id, &v) == KAMAK_OK;
    }
    default:
        return false;
    }
}

static void invalid(kamak__rpc_msg *out, const char *reason)
{
    out->kind = KAMAK__RPC_INVALID;
    out->reason = reason;
}

void kamak__rpc_classify(const kamak_json *root, kamak__rpc_msg *out)
{
    memset(out, 0, sizeof *out);
    if (kamak_json_type_of(root) != KAMAK_JSON_OBJECT) {
        invalid(out, kamak_json_type_of(root) == KAMAK_JSON_ARRAY
                         ? "batch requests are not supported"
                         : "message must be a JSON object");
        return;
    }
    const kamak_json *id = kamak_json_obj_get(root, KAMAK_STR("id"));
    if (id != NULL && kamak__rpc_id_valid(id)) {
        out->id = id;
    }
    out->response = kamak_json_obj_get(root, KAMAK_STR("method")) == NULL &&
                    (kamak_json_obj_get(root, KAMAK_STR("result")) != NULL ||
                     kamak_json_obj_get(root, KAMAK_STR("error")) != NULL);

    kamak_str version;
    if (kamak_json_get_string(kamak_json_obj_get(root, KAMAK_STR("jsonrpc")), &version) !=
            KAMAK_OK ||
        !kamak_str_eq(version, KAMAK_STR("2.0"))) {
        invalid(out, "jsonrpc must be \"2.0\"");
        return;
    }

    const kamak_json *method = kamak_json_obj_get(root, KAMAK_STR("method"));
    if (method != NULL) {
        if (kamak_json_get_string(method, &out->method) != KAMAK_OK) {
            invalid(out, "method must be a string");
            return;
        }
        if (id != NULL && out->id == NULL) {
            invalid(out, "id must be a string or an integer");
            return;
        }
        const kamak_json *params = kamak_json_obj_get(root, KAMAK_STR("params"));
        if (params != NULL && kamak_json_type_of(params) != KAMAK_JSON_OBJECT) {
            invalid(out, "params must be an object");
            return;
        }
        out->params = params;
        out->kind = id != NULL ? KAMAK__RPC_REQUEST : KAMAK__RPC_NOTIFICATION;
        return;
    }

    const kamak_json *result = kamak_json_obj_get(root, KAMAK_STR("result"));
    const kamak_json *error = kamak_json_obj_get(root, KAMAK_STR("error"));
    if (result != NULL && error != NULL) {
        invalid(out, "a response cannot have both result and error");
        return;
    }
    if (result != NULL) {
        if (out->id == NULL) {
            invalid(out, "a result response needs a valid id");
            return;
        }
        if (kamak_json_type_of(result) != KAMAK_JSON_OBJECT) {
            invalid(out, "result must be an object");
            return;
        }
        out->result = result;
        out->kind = KAMAK__RPC_RESULT;
        return;
    }
    if (error != NULL) {
        int64_t code;
        kamak_str message;
        if (kamak_json_type_of(error) != KAMAK_JSON_OBJECT ||
            !kamak_json_is_integer(kamak_json_obj_get(error, KAMAK_STR("code"))) ||
            kamak_json_get_int64(kamak_json_obj_get(error, KAMAK_STR("code")), &code) != KAMAK_OK ||
            kamak_json_get_string(kamak_json_obj_get(error, KAMAK_STR("message")), &message) !=
                KAMAK_OK) {
            invalid(out, "error must be an object with an integer code and a string message");
            return;
        }
        /* null: the peer could not read the id of the message it refuses. */
        if (id != NULL && out->id == NULL && kamak_json_type_of(id) != KAMAK_JSON_NULL) {
            invalid(out, "id must be a string, an integer or null");
            return;
        }
        out->error = error;
        out->kind = KAMAK__RPC_ERROR;
        return;
    }
    invalid(out, "message is neither a request, a notification nor a response");
}

kamak_json_mut *kamak__rpc_envelope(kamak_json_builder *b, const kamak_json *id)
{
    kamak_json_mut *env = kamak_json_mut_object(b);
    if (kamak_json_mut_obj_put(b, env, KAMAK_STR("jsonrpc"),
                               kamak_json_mut_string(b, KAMAK_STR("2.0"))) != KAMAK_OK) {
        return NULL;
    }
    if (id != NULL &&
        kamak_json_mut_obj_put(b, env, KAMAK_STR("id"), kamak_json_mut_copy(b, id)) != KAMAK_OK) {
        return NULL;
    }
    return env;
}

kamak_json_mut *kamak__rpc_error(kamak_json_builder *b, const kamak_json *id, int64_t code,
                                 kamak_str message, kamak_json_mut *data)
{
    kamak_json_mut *env = kamak__rpc_envelope(b, id);
    kamak_json_mut *err = kamak_json_mut_object(b);
    if (env == NULL ||
        kamak_json_mut_obj_put(b, err, KAMAK_STR("code"), kamak_json_mut_int64(b, code)) !=
            KAMAK_OK ||
        kamak_json_mut_obj_put(b, err, KAMAK_STR("message"), kamak_json_mut_string(b, message)) !=
            KAMAK_OK ||
        (data != NULL && kamak_json_mut_obj_put(b, err, KAMAK_STR("data"), data) != KAMAK_OK) ||
        kamak_json_mut_obj_put(b, env, KAMAK_STR("error"), err) != KAMAK_OK) {
        return NULL;
    }
    return env;
}

kamak_json_mut *kamak__rpc_result(kamak_json_builder *b, const kamak_json *id,
                                  kamak_json_mut *result)
{
    kamak_json_mut *env = kamak__rpc_envelope(b, id);
    if (env == NULL || kamak_json_mut_obj_put(b, env, KAMAK_STR("result"), result) != KAMAK_OK) {
        return NULL;
    }
    return env;
}

kamak_json_mut *kamak__rpc_notification(kamak_json_builder *b, kamak_str method,
                                        kamak_json_mut *params)
{
    kamak_json_mut *env = kamak__rpc_envelope(b, NULL);
    if (env == NULL ||
        kamak_json_mut_obj_put(b, env, KAMAK_STR("method"), kamak_json_mut_string(b, method)) !=
            KAMAK_OK ||
        (params != NULL &&
         kamak_json_mut_obj_put(b, env, KAMAK_STR("params"), params) != KAMAK_OK)) {
        return NULL;
    }
    return env;
}
