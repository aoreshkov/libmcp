/* SPDX-License-Identifier: Apache-2.0 */
/*
 * JSON-RPC 2.0 message classification and envelopes (internal), restricted to
 * the MCP profile: ids are strings or integers, and params and results are
 * objects. The one null id accepted is that of an error response to a message
 * whose id could not be read. A batch is not a message: only revision
 * 2025-03-26 has them, and the engines split them up first.
 */
#ifndef KAMAK_JSONRPC_H
#define KAMAK_JSONRPC_H

#include "internal.h"
#include "kamak/json.h"

/* The most messages a batch from a client may hold. */
#define KAMAK__BATCH_MAX 100

typedef enum kamak__rpc_kind {
    KAMAK__RPC_INVALID = 0,
    KAMAK__RPC_REQUEST,
    KAMAK__RPC_NOTIFICATION,
    KAMAK__RPC_RESULT,
    KAMAK__RPC_ERROR
} kamak__rpc_kind;

typedef struct kamak__rpc_msg {
    kamak__rpc_kind kind;
    const kamak_json *id;     /* a valid RequestId, or NULL if absent or unusable */
    kamak_str method;         /* requests and notifications */
    const kamak_json *params; /* object or NULL */
    const kamak_json *result; /* KAMAK__RPC_RESULT */
    const kamak_json *error;  /* KAMAK__RPC_ERROR */
    const char *reason;       /* KAMAK__RPC_INVALID: static English description */
    bool response; /* no method, but a result or an error: never answered, even if invalid */
} kamak__rpc_msg;

/* True for a JSON string or an integer that fits int64. */
KAMAK__HIDDEN bool kamak__rpc_id_valid(const kamak_json *id);

/* Classifies a parsed message. Never fails; invalid input yields KAMAK__RPC_INVALID. */
KAMAK__HIDDEN void kamak__rpc_classify(const kamak_json *root, kamak__rpc_msg *out);

/* {"jsonrpc":"2.0"} plus "id" when id is non-NULL. NULL on builder failure. */
KAMAK__HIDDEN kamak_json_mut *kamak__rpc_envelope(kamak_json_builder *b, const kamak_json *id);

/* Complete error response. data may be NULL. */
KAMAK__HIDDEN kamak_json_mut *kamak__rpc_error(kamak_json_builder *b, const kamak_json *id,
                                               int64_t code, kamak_str message,
                                               kamak_json_mut *data);

/* Complete result response wrapping result. */
KAMAK__HIDDEN kamak_json_mut *kamak__rpc_result(kamak_json_builder *b, const kamak_json *id,
                                                kamak_json_mut *result);

/* Complete notification. params may be NULL. */
KAMAK__HIDDEN kamak_json_mut *kamak__rpc_notification(kamak_json_builder *b, kamak_str method,
                                                      kamak_json_mut *params);

#endif /* KAMAK_JSONRPC_H */
