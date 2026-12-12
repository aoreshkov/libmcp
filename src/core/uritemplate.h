/* SPDX-License-Identifier: Apache-2.0 */
/*
 * RFC 6570 URI templates (internal): compile once, then match concrete URIs
 * against the template to recover variable values.
 *
 * Supported: every operator (none, +, #, ., /, ;, ?, &), comma-separated
 * variable lists and the prefix modifier (":n", enforced as a maximum length).
 * The explode modifier ("*") is rejected with KAMAK_ERR_UNSUPPORTED.
 *
 * Matching rules (expansion is ambiguous in general, so matching picks one
 * reading): the defined variables of an expression must be a leading subset of
 * its list; values consist of the characters the operator leaves unencoded;
 * "?"/"&" parameters may appear in any order but must all be template variables.
 * Backtracking is bounded, so adversarial URIs cannot cause blow-ups.
 * Freestanding-clean.
 */
#ifndef KAMAK_URITEMPLATE_H
#define KAMAK_URITEMPLATE_H

#include "internal.h"

typedef struct kamak__uritemplate kamak__uritemplate;

typedef struct kamak__uri_var {
    kamak_str name;  /* borrowed from the template */
    kamak_str value; /* raw (still percent-encoded) slice of the matched URI */
    bool defined;
} kamak__uri_var;

#define KAMAK__URITEMPLATE_MAX_VARS 32

KAMAK__HIDDEN kamak_status kamak__uritemplate_compile(const kamak_allocator *alloc, kamak_str tmpl,
                                                      kamak__uritemplate **out);
KAMAK__HIDDEN void kamak__uritemplate_free(kamak__uritemplate *t);

KAMAK__HIDDEN size_t kamak__uritemplate_var_count(const kamak__uritemplate *t);
KAMAK__HIDDEN kamak_str kamak__uritemplate_var_name(const kamak__uritemplate *t, size_t i);

/* vars must have room for kamak__uritemplate_var_count(t) entries. */
KAMAK__HIDDEN bool kamak__uritemplate_match(const kamak__uritemplate *t, kamak_str uri,
                                            kamak__uri_var *vars);

/* Percent-decodes in into out (capacity >= in.len). Fails on malformed escapes. */
KAMAK__HIDDEN kamak_status kamak__pct_decode(kamak_str in, char *out, size_t *out_len);

#endif /* KAMAK_URITEMPLATE_H */
