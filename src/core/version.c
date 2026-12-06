/* SPDX-License-Identifier: Apache-2.0 */
#include "internal.h"

const char *mcp_version_string(void)
{
    return MCP_VERSION_STRING;
}

uint32_t mcp_version_number(void)
{
    return ((uint32_t)MCP_VERSION_MAJOR << 16) | ((uint32_t)MCP_VERSION_MINOR << 8) |
           (uint32_t)MCP_VERSION_PATCH;
}
