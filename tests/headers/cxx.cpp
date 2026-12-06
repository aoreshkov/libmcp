// SPDX-License-Identifier: Apache-2.0
// Public headers must be consumable from C++.
#include "mcp/mcp.h"

int mcp_header_check_cxx();
int mcp_header_check_cxx()
{
    mcp_str s = MCP_STR("x");
    mcp_json_limits lim = MCP_JSON_LIMITS_INIT;
    return static_cast<int>(s.len) + static_cast<int>(lim.max_depth);
}
