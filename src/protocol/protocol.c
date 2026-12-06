/* SPDX-License-Identifier: Apache-2.0 */
#include "mcp/protocol.h"
#include "internal.h"

static const char *const level_names[] = {"debug", "info",     "notice", "warning",
                                          "error", "critical", "alert",  "emergency"};

const char *mcp_log_level_name(mcp_log_level level)
{
    unsigned i = (unsigned)level;
    return i < MCP__ARRAY_LEN(level_names) ? level_names[i] : NULL;
}

mcp_status mcp_log_level_parse(mcp_str name, mcp_log_level *out)
{
    if (out == NULL) {
        return MCP_ERR_INVALID_ARGUMENT;
    }
    for (size_t i = 0; i < MCP__ARRAY_LEN(level_names); i++) {
        if (mcp_str_eq(name, mcp_str_from_cstr(level_names[i]))) {
            *out = (mcp_log_level)i;
            return MCP_OK;
        }
    }
    return MCP_ERR_NOT_FOUND;
}

int mcp_protocol_version_era(mcp_str version)
{
    static const char *const legacy[] = {MCP_PROTOCOL_2025_11_25, MCP_PROTOCOL_2025_06_18,
                                         MCP_PROTOCOL_2025_03_26};
    if (mcp_str_eq(version, MCP_STR(MCP_PROTOCOL_2026_07_28))) {
        return 1;
    }
    for (size_t i = 0; i < MCP__ARRAY_LEN(legacy); i++) {
        if (mcp_str_eq(version, mcp_str_from_cstr(legacy[i]))) {
            return 0;
        }
    }
    return -1;
}
