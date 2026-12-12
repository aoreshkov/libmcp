/* SPDX-License-Identifier: Apache-2.0 */
/*
 * Test-only JSON Schema validator for the vendored MCP schemas.
 *
 * It implements the subset of JSON Schema draft 2020-12 that the schemas in
 * spec/ (and spec/ext-tasks/) use, and fails closed: loading a schema that uses any other keyword,
 * a $ref outside "#/$defs/<name>", or an unknown format is an error, so a spec update that needs
 * more than this subset breaks the build instead of passing silently.
 *
 * Supported keywords: type, properties, required, additionalProperties,
 * propertyNames, items, $ref, const, enum, anyOf, allOf, not, minimum, maximum,
 * maxItems, format (uri, uri-template, byte), and the annotations $schema,
 * $defs, $comment, description, title, default, examples, deprecated, readOnly,
 * writeOnly, and $id at the root (it does not change how $ref resolves).
 *
 * Unlike the reference validators, formats are asserted, and instances with a
 * duplicate object key are rejected.
 *
 * It parses with yyjson directly and shares no code with libkamak, so it can
 * check what libkamak emits.
 */
#ifndef KAMAK_TEST_SCHEMA_CHECK_H
#define KAMAK_TEST_SCHEMA_CHECK_H

#include <stdbool.h>
#include <stddef.h>

typedef struct schema_check schema_check;

/* Receives one violation: `where` is a JSON Pointer into the instance. */
typedef void schema_check_report_fn(void *ctx, const char *where, const char *message);

/* Loads and checks a schema document. Returns NULL with a message in err on
 * failure, including any use of an unsupported keyword. */
schema_check *schema_check_load(const char *text, size_t len, char *err, size_t err_size);
schema_check *schema_check_load_file(const char *path, char *err, size_t err_size);
void schema_check_free(schema_check *sc);

bool schema_check_has_def(const schema_check *sc, const char *def);

/* Validates a JSON text against $defs/<def>. Returns true when it is valid;
 * otherwise reports every violation (report may be NULL). Text that is not
 * valid JSON, or names an unknown definition, is reported as a violation. */
bool schema_check_text(const schema_check *sc, const char *def, const char *text, size_t len,
                       schema_check_report_fn *report, void *ctx);

/* True when s[0..len) satisfies the named format; false for unknown formats. */
bool schema_check_format(const char *format, const char *s, size_t len);

/* Reads a whole file into a NUL-terminated buffer the caller frees. */
char *schema_check_read_file(const char *path, size_t *len);

#endif /* KAMAK_TEST_SCHEMA_CHECK_H */
