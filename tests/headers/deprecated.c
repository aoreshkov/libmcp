/* SPDX-License-Identifier: Apache-2.0 */
/*
 * Uses of deprecated API. Built twice: with MCP_NO_DEPRECATION_WARNINGS as
 * part of the normal build (the opt-out must silence every warning), and
 * by the deprecation_warnings test with those warnings as errors, which must
 * fail with both warnings (the test matches their messages, which this file
 * must not contain).
 */
#include "mcp/mcp.h"

void mcp_deprecated_probe(mcp_call *call);

void mcp_deprecated_probe(mcp_call *call)
{
    mcp_client_options o = MCP_CLIENT_OPTIONS_INIT;
    o.on_sample = NULL; /* a deprecated member (not marked for MSVC's C) */
    (void)o;
    /* a deprecated function, called in an assignment: MSVC's C does not
     * warn on one called in an initializer */
    mcp_status st;
    st = mcp_call_log_text(call, MCP_LOG_INFO, MCP_STR(""), MCP_STR("text"));
    (void)st;
}
