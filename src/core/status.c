/* SPDX-License-Identifier: Apache-2.0 */
#include "internal.h"

const char *mcp_status_str(mcp_status status)
{
    switch (status) {
    case MCP_OK:
        return "ok";
    case MCP_ERR_INVALID_ARGUMENT:
        return "invalid argument";
    case MCP_ERR_NO_MEMORY:
        return "out of memory";
    case MCP_ERR_LIMIT_EXCEEDED:
        return "limit exceeded";
    case MCP_ERR_INVALID_UTF8:
        return "invalid UTF-8";
    case MCP_ERR_PARSE:
        return "parse error";
    case MCP_ERR_TYPE_MISMATCH:
        return "type mismatch";
    case MCP_ERR_NOT_FOUND:
        return "not found";
    case MCP_ERR_OUT_OF_RANGE:
        return "out of range";
    case MCP_ERR_DUPLICATE_KEY:
        return "duplicate key";
    case MCP_ERR_BUFFER_TOO_SMALL:
        return "buffer too small";
    case MCP_ERR_UNSUPPORTED:
        return "unsupported";
    case MCP_ERR_IO:
        return "I/O error";
    case MCP_ERR_PROTOCOL:
        return "protocol error";
    case MCP_ERR_INTERNAL:
        return "internal error";
    case MCP_PENDING:
        return "pending";
    case MCP_INPUT_REQUIRED:
        return "input required";
    case MCP_ERR_RPC:
        return "JSON-RPC error";
    case MCP_ERR_CANCELLED:
        return "cancelled";
    case MCP_ERR_TIMEOUT:
        return "timed out";
    case MCP_ERR_UNAUTHORIZED:
        return "unauthorized";
    }
    return "unknown status";
}
