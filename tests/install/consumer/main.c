/* SPDX-License-Identifier: Apache-2.0 */
#include <stdio.h>

#include "mcp/mcp.h"

int main(void)
{
    const char *s = mcp_status_str(MCP_OK);
    if (s == NULL) {
        return 1;
    }
    puts(s);
    return 0;
}
