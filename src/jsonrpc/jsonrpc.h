/* SPDX-License-Identifier: Apache-2.0 */
/*
 * JSON-RPC 2.0 message classification and envelopes (internal), restricted to
 * the MCP profile: ids are strings or integers, and params and results are
 * objects. The one null id accepted is that of an error response to a message
 * whose id could not be read. A batch is not a message: only revision
 * 2025-03-26 has them, and the engines split them up first.
 */
#ifndef MCP_JSONRPC_H
#define MCP_JSONRPC_H

#include "internal.h"
#include "mcp/json.h"

/* The most messages a batch from a client may hold. */
#define MCP__BATCH_MAX 100

typedef enum mcp__rpc_kind {
    MCP__RPC_INVALID = 0,
    MCP__RPC_REQUEST,
    MCP__RPC_NOTIFICATION,
    MCP__RPC_RESULT,
    MCP__RPC_ERROR
} mcp__rpc_kind;

typedef struct mcp__rpc_msg {
    mcp__rpc_kind kind;
    const mcp_json *id;     /* a valid RequestId, or NULL if absent or unusable */
    mcp_str method;         /* requests and notifications */
    const mcp_json *params; /* object or NULL */
    const mcp_json *result; /* MCP__RPC_RESULT */
    const mcp_json *error;  /* MCP__RPC_ERROR */
    const char *reason;     /* MCP__RPC_INVALID: static English description */
    bool response; /* no method, but a result or an error: never answered, even if invalid */
} mcp__rpc_msg;

/* True for a JSON string or an integer that fits int64. */
MCP__HIDDEN bool mcp__rpc_id_valid(const mcp_json *id);

/* Classifies a parsed message. Never fails; invalid input yields MCP__RPC_INVALID. */
MCP__HIDDEN void mcp__rpc_classify(const mcp_json *root, mcp__rpc_msg *out);

/* {"jsonrpc":"2.0"} plus "id" when id is non-NULL. NULL on builder failure. */
MCP__HIDDEN mcp_json_mut *mcp__rpc_envelope(mcp_json_builder *b, const mcp_json *id);

/* Complete error response. data may be NULL. */
MCP__HIDDEN mcp_json_mut *mcp__rpc_error(mcp_json_builder *b, const mcp_json *id, int64_t code,
                                         mcp_str message, mcp_json_mut *data);

/* Complete result response wrapping result. */
MCP__HIDDEN mcp_json_mut *mcp__rpc_result(mcp_json_builder *b, const mcp_json *id,
                                          mcp_json_mut *result);

/* Complete notification. params may be NULL. */
MCP__HIDDEN mcp_json_mut *mcp__rpc_notification(mcp_json_builder *b, mcp_str method,
                                                mcp_json_mut *params);

#endif /* MCP_JSONRPC_H */
