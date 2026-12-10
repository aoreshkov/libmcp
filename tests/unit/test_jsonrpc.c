/* SPDX-License-Identifier: Apache-2.0 */
#include <string.h>

#include "jsonrpc.h"
#include "utest.h"

static mcp__rpc_kind classify(const char *text, mcp__rpc_msg *msg, mcp_json_doc **doc)
{
    if (mcp_json_parse(text, strlen(text), NULL, NULL, doc, NULL) != MCP_OK) {
        return (mcp__rpc_kind)-1;
    }
    mcp__rpc_classify(mcp_json_doc_root(*doc), msg);
    return msg->kind;
}

UTEST(jsonrpc, classification)
{
    static const struct {
        const char *text;
        mcp__rpc_kind kind;
        bool has_id;
    } cases[] = {
        {"{\"jsonrpc\":\"2.0\",\"id\":1,\"method\":\"m\"}", MCP__RPC_REQUEST, true},
        {"{\"jsonrpc\":\"2.0\",\"id\":\"x\",\"method\":\"m\",\"params\":{}}", MCP__RPC_REQUEST,
         true},
        {"{\"jsonrpc\":\"2.0\",\"method\":\"n\"}", MCP__RPC_NOTIFICATION, false},
        {"{\"jsonrpc\":\"2.0\",\"id\":1,\"result\":{}}", MCP__RPC_RESULT, true},
        {"{\"jsonrpc\":\"2.0\",\"id\":1,\"error\":{\"code\":-1,\"message\":\"m\"}}", MCP__RPC_ERROR,
         true},
        {"{\"jsonrpc\":\"2.0\",\"error\":{\"code\":-1,\"message\":\"m\"}}", MCP__RPC_ERROR, false},
        {"[]", MCP__RPC_INVALID, false},
        {"1", MCP__RPC_INVALID, false},
        {"{\"id\":1,\"method\":\"m\"}", MCP__RPC_INVALID, true},
        {"{\"jsonrpc\":\"2.0\",\"id\":null,\"method\":\"m\"}", MCP__RPC_INVALID, false},
        {"{\"jsonrpc\":\"2.0\",\"id\":1.5,\"method\":\"m\"}", MCP__RPC_INVALID, false},
        {"{\"jsonrpc\":\"2.0\",\"id\":1,\"method\":3}", MCP__RPC_INVALID, true},
        {"{\"jsonrpc\":\"2.0\",\"id\":1,\"method\":\"m\",\"params\":[]}", MCP__RPC_INVALID, true},
        {"{\"jsonrpc\":\"2.0\",\"id\":1,\"result\":{},\"error\":{}}", MCP__RPC_INVALID, true},
        {"{\"jsonrpc\":\"2.0\",\"result\":{}}", MCP__RPC_INVALID, false},
        {"{\"jsonrpc\":\"2.0\",\"id\":1,\"result\":3}", MCP__RPC_INVALID, true},
        {"{\"jsonrpc\":\"2.0\",\"id\":1,\"error\":{\"code\":\"x\",\"message\":\"m\"}}",
         MCP__RPC_INVALID, true},
        {"{\"jsonrpc\":\"2.0\",\"id\":1}", MCP__RPC_INVALID, true},
        {"{\"jsonrpc\":\"2.0\",\"id\":18446744073709551615,\"method\":\"m\"}", MCP__RPC_INVALID,
         false},
    };
    for (size_t i = 0; i < sizeof cases / sizeof cases[0]; i++) {
        mcp__rpc_msg msg;
        mcp_json_doc *doc = NULL;
        EXPECT_EQ((int)cases[i].kind, (int)classify(cases[i].text, &msg, &doc));
        EXPECT_EQ(cases[i].has_id, msg.id != NULL);
        if (msg.kind == MCP__RPC_INVALID) {
            EXPECT_TRUE(msg.reason != NULL);
        }
        mcp_json_doc_free(doc);
    }
}

UTEST(jsonrpc, null_id_errors_and_malformed_responses)
{
    static const struct {
        const char *text;
        mcp__rpc_kind kind;
        bool response; /* shaped like a response */
    } cases[] = {
        /* The peer could not read the id of what it refuses. */
        {"{\"jsonrpc\":\"2.0\",\"id\":null,\"error\":{\"code\":-32700,\"message\":\"m\"}}",
         MCP__RPC_ERROR, true},
        {"{\"jsonrpc\":\"2.0\",\"id\":null,\"result\":{}}", MCP__RPC_INVALID, true},
        {"{\"jsonrpc\":\"2.0\",\"id\":5,\"result\":3}", MCP__RPC_INVALID, true},
        {"{\"jsonrpc\":\"2.0\",\"id\":5,\"error\":{}}", MCP__RPC_INVALID, true},
        {"{\"jsonrpc\":\"2.0\",\"id\":5,\"error\":{},\"result\":{}}", MCP__RPC_INVALID, true},
        {"{\"jsonrpc\":\"1.0\",\"id\":5,\"result\":{}}", MCP__RPC_INVALID, true},
        {"{\"jsonrpc\":\"2.0\",\"id\":5,\"error\":{\"code\":1,\"message\":\"m\"},"
         "\"method\":3}",
         MCP__RPC_INVALID, false},
        {"{\"jsonrpc\":\"2.0\",\"id\":5}", MCP__RPC_INVALID, false},
    };
    for (size_t i = 0; i < sizeof cases / sizeof cases[0]; i++) {
        mcp__rpc_msg msg;
        mcp_json_doc *doc = NULL;
        EXPECT_EQ((int)cases[i].kind, (int)classify(cases[i].text, &msg, &doc));
        EXPECT_EQ(cases[i].response, msg.response);
        EXPECT_TRUE(msg.kind != MCP__RPC_ERROR || msg.id == NULL);
        mcp_json_doc_free(doc);
    }
}

UTEST(jsonrpc, envelopes)
{
    mcp_json_builder *b = NULL;
    ASSERT_EQ(MCP_OK, mcp_json_builder_create(NULL, &b));
    mcp_json_mut *n = mcp__rpc_notification(b, MCP_STR("notifications/x"), NULL);
    char *text = NULL;
    size_t len = 0;
    ASSERT_EQ(MCP_OK, mcp_json_mut_write(b, n, NULL, &text, &len));
    ASSERT_STREQ("{\"jsonrpc\":\"2.0\",\"method\":\"notifications/x\"}", text);
    mcp_free(NULL, text);
    mcp_json_mut *e = mcp__rpc_error(b, NULL, -32600, MCP_STR("bad"), NULL);
    ASSERT_EQ(MCP_OK, mcp_json_mut_write(b, e, NULL, &text, &len));
    ASSERT_STREQ("{\"jsonrpc\":\"2.0\",\"error\":{\"code\":-32600,\"message\":\"bad\"}}", text);
    mcp_free(NULL, text);
    mcp_json_builder_free(b);
}
