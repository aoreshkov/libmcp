/* SPDX-License-Identifier: Apache-2.0 */
/*
 * RFC 6570 URI templates (internal): compile once, then match concrete URIs
 * against the template to recover variable values.
 *
 * Supported: every operator (none, +, #, ., /, ;, ?, &), comma-separated
 * variable lists and the prefix modifier (":n", enforced as a maximum length).
 * The explode modifier ("*") is rejected with MCP_ERR_UNSUPPORTED.
 *
 * Matching rules (expansion is ambiguous in general, so matching picks one
 * reading): the defined variables of an expression must be a leading subset of
 * its list; values consist of the characters the operator leaves unencoded;
 * "?"/"&" parameters may appear in any order but must all be template variables.
 * Backtracking is bounded, so adversarial URIs cannot cause blow-ups.
 * Freestanding-clean.
 */
#ifndef MCP_URITEMPLATE_H
#define MCP_URITEMPLATE_H

#include "internal.h"

typedef struct mcp__uritemplate mcp__uritemplate;

typedef struct mcp__uri_var {
    mcp_str name;  /* borrowed from the template */
    mcp_str value; /* raw (still percent-encoded) slice of the matched URI */
    bool defined;
} mcp__uri_var;

#define MCP__URITEMPLATE_MAX_VARS 32

MCP__HIDDEN mcp_status mcp__uritemplate_compile(const mcp_allocator *alloc, mcp_str tmpl,
                                                mcp__uritemplate **out);
MCP__HIDDEN void mcp__uritemplate_free(mcp__uritemplate *t);

MCP__HIDDEN size_t mcp__uritemplate_var_count(const mcp__uritemplate *t);
MCP__HIDDEN mcp_str mcp__uritemplate_var_name(const mcp__uritemplate *t, size_t i);

/* vars must have room for mcp__uritemplate_var_count(t) entries. */
MCP__HIDDEN bool mcp__uritemplate_match(const mcp__uritemplate *t, mcp_str uri, mcp__uri_var *vars);

/* Percent-decodes in into out (capacity >= in.len). Fails on malformed escapes. */
MCP__HIDDEN mcp_status mcp__pct_decode(mcp_str in, char *out, size_t *out_len);

#endif /* MCP_URITEMPLATE_H */
