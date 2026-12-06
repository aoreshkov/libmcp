/* SPDX-License-Identifier: Apache-2.0 */
/* Public headers must compile as strict C11 with every warning enabled. */
#include "mcp/mcp.h"

int mcp_header_check_c11(void);
int mcp_header_check_c11(void)
{
    mcp_str s = MCP_STR("x");
    mcp_json_limits lim = MCP_JSON_LIMITS_INIT;
    return (int)s.len + (int)lim.max_depth;
}
