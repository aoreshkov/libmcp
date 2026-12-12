/* SPDX-License-Identifier: Apache-2.0 */
/*
 * Tests for the test-only schema validator: every keyword accepts and
 * rejects, unsupported schemas are refused, formats follow their RFCs, and
 * one mutation per keyword of an official example fails against the real
 * schema with the expected message.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "schema_check.h"
#include "utest.h"
#include "yyjson.h"

#ifndef KAMAK_SPEC_DIR
#  error "KAMAK_SPEC_DIR must name the spec/ directory"
#endif

/* ---- helpers ------------------------------------------------------------ */

typedef struct {
    char text[4096];
    size_t len;
    int count;
} reports;

static void collect(void *ctx, const char *where, const char *message)
{
    reports *r = ctx;
    int n = snprintf(r->text + r->len, sizeof r->text - r->len, "[%s] %s\n", where, message);
    if (n > 0 && r->len + (size_t)n < sizeof r->text) {
        r->len += (size_t)n;
    }
    r->count++;
}

static schema_check *load(const char *json)
{
    char err[256];
    schema_check *sc = schema_check_load(json, strlen(json), err, sizeof err);
    if (sc == NULL) {
        printf("load failed: %s\n", err);
    }
    return sc;
}

static bool refused(const char *json, const char *expect)
{
    char err[256] = "";
    schema_check *sc = schema_check_load(json, strlen(json), err, sizeof err);
    if (sc != NULL) {
        schema_check_free(sc);
        printf("accepted: %s\n", json);
        return false;
    }
    if (strstr(err, expect) == NULL) {
        printf("error \"%s\" lacks \"%s\"\n", err, expect);
        return false;
    }
    return true;
}

static bool valid(const schema_check *sc, const char *def, const char *doc)
{
    return schema_check_text(sc, def, doc, strlen(doc), NULL, NULL);
}

/* Validates doc, expecting it to fail with `expect` among the reports. */
static bool fails_with(const schema_check *sc, const char *def, const char *doc, const char *expect)
{
    reports r;
    memset(&r, 0, sizeof r);
    if (schema_check_text(sc, def, doc, strlen(doc), collect, &r)) {
        printf("valid: %s\n", doc);
        return false;
    }
    if (r.count == 0 || strstr(r.text, expect) == NULL) {
        printf("reports for %s lack \"%s\":\n%s", doc, expect, r.text);
        return false;
    }
    return true;
}

/* ---- keywords ----------------------------------------------------------- */

static const char keywords_schema[] =
    "{\"$schema\":\"https://json-schema.org/draft/2020-12/schema\",\"$defs\":{"
    "\"Str\":{\"type\":\"string\",\"description\":\"d\",\"title\":\"t\"},"
    "\"StrOrNull\":{\"type\":[\"string\",\"null\"]},"
    "\"Int\":{\"type\":\"integer\"},"
    "\"Num\":{\"type\":\"number\",\"minimum\":0,\"maximum\":1},"
    "\"Bool\":{\"type\":\"boolean\"},"
    "\"Obj\":{\"type\":\"object\",\"properties\":{\"a\":{\"type\":\"integer\"},"
    "\"a/b\":{\"type\":\"string\"}},\"required\":[\"a\"]},"
    "\"Closed\":{\"type\":\"object\",\"properties\":{\"a\":{}},\"additionalProperties\":false},"
    "\"Map\":{\"type\":\"object\",\"additionalProperties\":{\"type\":\"string\"}},"
    "\"Arr\":{\"type\":\"array\",\"items\":{\"type\":\"boolean\"},\"maxItems\":2},"
    "\"Ref\":{\"$ref\":\"#/$defs/Obj\"},"
    "\"Const\":{\"const\":{\"x\":[1,\"y\"],\"z\":null}},"
    "\"Enum\":{\"enum\":[\"a\",1,null]},"
    "\"Any\":{\"anyOf\":[{\"type\":\"string\"},{\"type\":\"integer\"}]},"
    "\"All\":{\"allOf\":[{\"$ref\":\"#/$defs/Obj\"},{\"properties\":{\"b\":{\"const\":2}}}]},"
    "\"Uri\":{\"type\":\"string\",\"format\":\"uri\"},"
    "\"Names\":{\"propertyNames\":{\"enum\":[\"a\",\"b\"]}},"
    "\"NotInt\":{\"not\":{\"type\":\"integer\"}},"
    "\"Empty\":{\"additionalProperties\":{\"not\":{}}},"
    "\"Never\":false,\"Always\":true,"
    "\"Tree\":{\"type\":\"object\",\"properties\":{\"kids\":{\"type\":\"array\","
    "\"items\":{\"$ref\":\"#/$defs/Tree\"}}}},"
    "\"Loop\":{\"$ref\":\"#/$defs/Loop\"}"
    "}}";

UTEST(schema_check, type)
{
    schema_check *sc = load(keywords_schema);
    ASSERT_TRUE(sc != NULL);
    EXPECT_TRUE(valid(sc, "Str", "\"x\""));
    EXPECT_TRUE(fails_with(sc, "Str", "1", "[] expected string, got integer"));
    EXPECT_TRUE(valid(sc, "StrOrNull", "null"));
    EXPECT_TRUE(fails_with(sc, "StrOrNull", "[]", "expected string or null, got array"));
    EXPECT_TRUE(valid(sc, "Int", "-7"));
    EXPECT_TRUE(valid(sc, "Int", "1.0")); /* integral number */
    EXPECT_TRUE(fails_with(sc, "Int", "1.5", "expected integer, got number"));
    EXPECT_TRUE(fails_with(sc, "Int", "true", "expected integer, got boolean"));
    EXPECT_TRUE(valid(sc, "Num", "0.5"));
    EXPECT_TRUE(fails_with(sc, "Num", "\"0.5\"", "expected number, got string"));
    EXPECT_TRUE(valid(sc, "Bool", "false"));
    EXPECT_TRUE(fails_with(sc, "Bool", "0", "expected boolean"));
    schema_check_free(sc);
}

UTEST(schema_check, properties_and_required)
{
    schema_check *sc = load(keywords_schema);
    ASSERT_TRUE(sc != NULL);
    EXPECT_TRUE(valid(sc, "Obj", "{\"a\":1,\"other\":true}"));
    EXPECT_TRUE(fails_with(sc, "Obj", "{}", "[] missing required property \"a\""));
    EXPECT_TRUE(fails_with(sc, "Obj", "{\"a\":\"1\"}", "[/a] expected integer"));
    EXPECT_TRUE(fails_with(sc, "Obj", "{\"a\":1,\"a/b\":2}", "[/a~1b] expected string"));
    EXPECT_TRUE(fails_with(sc, "Obj", "{\"a\":1,\"a\":2}", "[/a] duplicate key"));
    schema_check_free(sc);
}

UTEST(schema_check, additional_properties)
{
    schema_check *sc = load(keywords_schema);
    ASSERT_TRUE(sc != NULL);
    EXPECT_TRUE(valid(sc, "Closed", "{\"a\":[1]}"));
    EXPECT_TRUE(fails_with(sc, "Closed", "{\"a\":1,\"b\":2}", "[/b] unexpected property"));
    EXPECT_TRUE(valid(sc, "Map", "{\"x\":\"1\",\"y\":\"2\"}"));
    EXPECT_TRUE(fails_with(sc, "Map", "{\"x\":\"1\",\"y\":2}", "[/y] expected string"));
    schema_check_free(sc);
}

UTEST(schema_check, items_and_max_items)
{
    schema_check *sc = load(keywords_schema);
    ASSERT_TRUE(sc != NULL);
    EXPECT_TRUE(valid(sc, "Arr", "[true,false]"));
    EXPECT_TRUE(fails_with(sc, "Arr", "[true,1]", "[/1] expected boolean"));
    EXPECT_TRUE(fails_with(sc, "Arr", "[true,true,true]", "3 items, at most 2 allowed"));
    schema_check_free(sc);
}

UTEST(schema_check, minimum_maximum)
{
    schema_check *sc = load(keywords_schema);
    ASSERT_TRUE(sc != NULL);
    EXPECT_TRUE(valid(sc, "Num", "0"));
    EXPECT_TRUE(valid(sc, "Num", "1"));
    EXPECT_TRUE(fails_with(sc, "Num", "-0.5", "-0.5 is less than the minimum 0"));
    EXPECT_TRUE(fails_with(sc, "Num", "2", "2 is greater than the maximum 1"));
    schema_check_free(sc);
}

UTEST(schema_check, ref_const_enum)
{
    schema_check *sc = load(keywords_schema);
    ASSERT_TRUE(sc != NULL);
    EXPECT_TRUE(valid(sc, "Ref", "{\"a\":1}"));
    EXPECT_TRUE(fails_with(sc, "Ref", "{\"a\":null}", "[/a] expected integer"));
    /* Objects compare unordered, numbers by value. */
    EXPECT_TRUE(valid(sc, "Const", "{\"z\":null,\"x\":[1.0,\"y\"]}"));
    EXPECT_TRUE(fails_with(sc, "Const", "{\"x\":[1,\"y\"]}", "expected the constant"));
    EXPECT_TRUE(fails_with(sc, "Const", "{\"x\":[1,\"y\"],\"z\":false}", "expected the constant"));
    EXPECT_TRUE(valid(sc, "Enum", "null"));
    EXPECT_TRUE(valid(sc, "Enum", "1"));
    EXPECT_TRUE(fails_with(sc, "Enum", "\"b\"", "\"b\" is not one of the allowed values"));
    EXPECT_TRUE(fails_with(sc, "Enum", "true", "true is not one of the allowed values"));
    schema_check_free(sc);
}

UTEST(schema_check, any_of_all_of)
{
    schema_check *sc = load(keywords_schema);
    ASSERT_TRUE(sc != NULL);
    EXPECT_TRUE(valid(sc, "Any", "\"s\""));
    EXPECT_TRUE(valid(sc, "Any", "3"));
    EXPECT_TRUE(fails_with(sc, "Any", "3.5", "[] matches none of the 2 anyOf alternatives"));
    EXPECT_TRUE(valid(sc, "All", "{\"a\":1,\"b\":2}"));
    EXPECT_TRUE(fails_with(sc, "All", "{\"a\":1,\"b\":3}", "[/b] expected the constant 2"));
    EXPECT_TRUE(fails_with(sc, "All", "{\"b\":2}", "missing required property \"a\""));
    schema_check_free(sc);
}

UTEST(schema_check, property_names_and_not)
{
    schema_check *sc = load(keywords_schema);
    ASSERT_TRUE(sc != NULL);
    EXPECT_TRUE(valid(sc, "Names", "{\"a\":1,\"b\":[]}"));
    EXPECT_TRUE(valid(sc, "Names", "7")); /* applies to objects only */
    EXPECT_TRUE(fails_with(sc, "Names", "{\"a\":1,\"c\":2}", "[/c] \"c\" is not one of"));
    EXPECT_TRUE(valid(sc, "NotInt", "\"x\""));
    EXPECT_TRUE(fails_with(sc, "NotInt", "3", "[] matches a schema it must not match"));
    EXPECT_TRUE(valid(sc, "Empty", "{}"));
    EXPECT_TRUE(fails_with(sc, "Empty", "{\"x\":null}", "[/x] matches a schema it must not"));
    schema_check_free(sc);
}

UTEST(schema_check, boolean_schemas_and_recursion)
{
    schema_check *sc = load(keywords_schema);
    ASSERT_TRUE(sc != NULL);
    EXPECT_TRUE(valid(sc, "Always", "{\"anything\":[]}"));
    EXPECT_TRUE(fails_with(sc, "Never", "1", "no value is allowed here"));
    EXPECT_TRUE(valid(sc, "Tree", "{\"kids\":[{\"kids\":[{}]},{}]}"));
    EXPECT_TRUE(
        fails_with(sc, "Tree", "{\"kids\":[{\"kids\":[1]}]}", "[/kids/0/kids/0] expected object"));
    EXPECT_TRUE(fails_with(sc, "Loop", "1", "applied too deeply"));
    schema_check_free(sc);
}

UTEST(schema_check, reports_every_violation)
{
    schema_check *sc = load(keywords_schema);
    ASSERT_TRUE(sc != NULL);
    reports r;
    memset(&r, 0, sizeof r);
    const char doc[] = "{\"a\":\"x\",\"a/b\":1}";
    EXPECT_FALSE(schema_check_text(sc, "Obj", doc, strlen(doc), collect, &r));
    EXPECT_EQ(2, r.count);
    schema_check_free(sc);
}

UTEST(schema_check, bad_instances)
{
    schema_check *sc = load(keywords_schema);
    ASSERT_TRUE(sc != NULL);
    EXPECT_TRUE(fails_with(sc, "Str", "\"x", "invalid JSON"));
    EXPECT_TRUE(fails_with(sc, "Str", "\"x\" 1", "invalid JSON"));
    EXPECT_TRUE(fails_with(sc, "Str", "\"\xff\"", "invalid JSON"));
    EXPECT_TRUE(fails_with(sc, "Missing", "1", "no definition \"Missing\""));
    EXPECT_FALSE(schema_check_has_def(sc, "Missing"));
    EXPECT_TRUE(schema_check_has_def(sc, "Str"));
    schema_check_free(sc);
}

/* ---- fail closed ---------------------------------------------------------- */

UTEST(schema_check, refuses_unsupported_schemas)
{
    EXPECT_TRUE(
        refused("{\"$defs\":{\"X\":{\"pattern\":\"a\"}}}", "unsupported keyword \"pattern\""));
    EXPECT_TRUE(refused("{\"$defs\":{\"X\":{\"oneOf\":[{}]}}}", "unsupported keyword \"oneOf\""));
    EXPECT_TRUE(refused("{\"$defs\":{\"X\":{\"properties\":{\"p\":{\"minLength\":1}}}}}",
                        "'/$defs/X/properties/p/minLength'"));
    EXPECT_TRUE(refused("{\"$defs\":{\"X\":{\"$ref\":\"other.json#/$defs/X\"}}}", "reference"));
    EXPECT_TRUE(refused("{\"$defs\":{\"X\":{\"$ref\":\"#/definitions/X\"}}}", "reference"));
    EXPECT_TRUE(refused("{\"$defs\":{\"X\":{\"$ref\":\"#/$defs/Missing\"}}}", "reference"));
    EXPECT_TRUE(refused("{\"$defs\":{\"X\":{\"$ref\":\"#/$defs/X/properties\"}}}", "reference"));
    EXPECT_TRUE(refused("{\"$defs\":{\"X\":{\"$id\":\"x\"}}}", "unsupported keyword \"$id\""));
    EXPECT_TRUE(refused("{\"$id\":1}", "must be a string"));
    EXPECT_TRUE(refused("{\"$defs\":{\"X\":{\"format\":\"email\"}}}", "unsupported format"));
    EXPECT_TRUE(refused("{\"$defs\":{\"X\":{\"type\":\"float\"}}}", "unknown type"));
    EXPECT_TRUE(refused("{\"$defs\":{\"X\":{\"type\":[]}}}", "non-empty array"));
    EXPECT_TRUE(refused("{\"$defs\":{\"X\":{\"required\":\"a\"}}}", "must be an array"));
    EXPECT_TRUE(refused("{\"$defs\":{\"X\":{\"anyOf\":[]}}}", "non-empty array"));
    EXPECT_TRUE(refused("{\"$defs\":{\"X\":{\"maxItems\":-1}}}", "non-negative integer"));
    EXPECT_TRUE(refused("{\"$defs\":{\"X\":{\"minimum\":\"0\"}}}", "must be a number"));
    EXPECT_TRUE(refused("{\"$defs\":{\"X\":{\"items\":1}}}", "object or a boolean"));
    EXPECT_TRUE(refused("{\"$defs\":{\"X\":{},\"X\":{}}}", "duplicate key"));
    EXPECT_TRUE(refused("[]", "must be an object"));
    EXPECT_TRUE(refused("{", "invalid JSON"));
}

/* ---- formats -------------------------------------------------------------- */

static bool fmt(const char *format, const char *s)
{
    return schema_check_format(format, s, strlen(s));
}

UTEST(schema_check, format_uri)
{
    static const char *const good[] = {
        "https://example.com/a?b=c#d",
        "file:///project/src/main.rs",
        "urn:isbn:0451450523",
        "mailto:user@example.com",
        "http://[::1]:8080/",
        "ldap://[2001:db8::7]/c=GB?objectClass?one",
        "http://[::ffff:192.0.2.1]/",
        "http://[v7.fe80::1]/",
        "http://user:pw@host:80/p",
        "http://192.0.2.16:80/",
        "data:text/plain;base64,SGk=",
        "s3://bucket/key%20x",
        "x:",
        "tel:+1-816-555-1212",
    };
    static const char *const bad[] = {
        "",
        "/relative",
        "relative/path",
        "aGk=",
        "1http://x",
        "http://a b",
        "http://h/%zz",
        "http://h/%4",
        "http://[::1/",
        "http://[1:2:3:4:5:6:7:8:9]/",
        "http://[1::2::3]/",
        "http://[1:2:3:4:5:6:7]/",
        "http://[::1.2.3.256]/",
        "http://[]/",
        "http://h:80a/",
        "http://h/#a#b",
        "http://h/{a}",
        "http://a@b@c/",
        "http://\xc3\xbc.de/",
    };
    for (size_t i = 0; i < sizeof good / sizeof good[0]; i++) {
        EXPECT_TRUE_MSG(fmt("uri", good[i]), good[i]);
    }
    for (size_t i = 0; i < sizeof bad / sizeof bad[0]; i++) {
        EXPECT_FALSE_MSG(fmt("uri", bad[i]), bad[i]);
    }
}

UTEST(schema_check, format_uri_template)
{
    static const char *const good[] = {
        "",
        "file:///{path}",
        "http://h/{+path}{?q,r}",
        "{#frag}",
        "{var:30}",
        "{list*}",
        "{a.b}",
        "{%41}",
        "/users/{id}/repos{?page,per_page}",
        "caf\xc3\xa9/{x}",
        "{/a,b*,c:9999}",
    };
    static const char *const bad[] = {
        "{",   "}",    "{}",  "{=x}",   "{a,}", "{a:0}", "{a:10000}", "{a b}",
        "a b", "x%zz", "{.}", "{a..b}", "<x>",  "{{a}}", "{a*b}",
    };
    for (size_t i = 0; i < sizeof good / sizeof good[0]; i++) {
        EXPECT_TRUE_MSG(fmt("uri-template", good[i]), good[i]);
    }
    for (size_t i = 0; i < sizeof bad / sizeof bad[0]; i++) {
        EXPECT_FALSE_MSG(fmt("uri-template", bad[i]), bad[i]);
    }
}

UTEST(schema_check, format_byte)
{
    static const char *const good[] = {"", "Zg==", "Zm8=", "Zm9v", "UklGRiQAAAA+/w=="};
    static const char *const bad[] = {"Zg",    "Zg=",  "Z===",     "Zm9v!",
                                      "Zm 9v", "Zm=v", "Zg==Zg==", "Zm9v_-=="};
    for (size_t i = 0; i < sizeof good / sizeof good[0]; i++) {
        EXPECT_TRUE_MSG(fmt("byte", good[i]), good[i]);
    }
    for (size_t i = 0; i < sizeof bad / sizeof bad[0]; i++) {
        EXPECT_FALSE_MSG(fmt("byte", bad[i]), bad[i]);
    }
    EXPECT_FALSE(fmt("email", "a@b.c"));
}

/* ---- the real schemas ------------------------------------------------------ */

static schema_check *load_spec(const char *version)
{
    char path[1024];
    char err[512];
    (void)snprintf(path, sizeof path, "%s/%s/schema.json", KAMAK_SPEC_DIR, version);
    schema_check *sc = schema_check_load_file(path, err, sizeof err);
    if (sc == NULL) {
        printf("%s: %s\n", path, err);
    }
    return sc;
}

UTEST(schema_check, vendored_schemas_load)
{
    schema_check *sc = load_spec("2026-07-28");
    EXPECT_TRUE(sc != NULL);
    schema_check_free(sc);
    sc = load_spec("2025-11-25");
    EXPECT_TRUE(sc != NULL);
    schema_check_free(sc);
    sc = load_spec("ext-tasks/2026-07-28"); /* carries a root $id */
    EXPECT_TRUE(sc != NULL);
    EXPECT_TRUE(sc != NULL && schema_check_has_def(sc, "GetTaskResult"));
    schema_check_free(sc);
}

/* Reads an official example and sets (json) or removes (NULL) the value at a
 * JSON Pointer; with ptr NULL the example is returned unchanged. */
static char *example(const char *rel, const char *ptr, const char *json, size_t *len)
{
    char path[1024];
    (void)snprintf(path, sizeof path, "%s/2026-07-28/examples/%s", KAMAK_SPEC_DIR, rel);
    size_t n;
    char *text = schema_check_read_file(path, &n);
    if (text == NULL) {
        printf("cannot read %s\n", path);
        return NULL;
    }
    yyjson_doc *doc = yyjson_read(text, n, 0);
    free(text);
    yyjson_mut_doc *m = yyjson_doc_mut_copy(doc, NULL);
    yyjson_doc_free(doc);
    bool ok = m != NULL;
    if (ok && ptr != NULL && json == NULL) {
        ok = yyjson_mut_doc_ptr_remove(m, ptr) != NULL;
    } else if (ok && ptr != NULL) {
        yyjson_doc *v = yyjson_read(json, strlen(json), 0);
        ok = v != NULL &&
             yyjson_mut_doc_ptr_set(m, ptr, yyjson_val_mut_copy(m, yyjson_doc_get_root(v)));
        yyjson_doc_free(v);
    }
    char *out = ok ? yyjson_mut_write(m, 0, len) : NULL;
    yyjson_mut_doc_free(m);
    if (out == NULL) {
        printf("cannot apply %s to %s\n", ptr, rel);
    }
    return out;
}

static const struct mutation {
    const char *def;
    const char *example;
    const char *ptr;
    const char *json; /* NULL removes the member */
    const char *expect;
} mutations[] = {
    {"CallToolRequest", "CallToolRequest/call-tool-request.json", "/jsonrpc", NULL,
     "[] missing required property \"jsonrpc\""},
    {"CallToolRequest", "CallToolRequest/call-tool-request.json", "/jsonrpc", "\"1.0\"",
     "[/jsonrpc] expected the constant \"2.0\""},
    {"CallToolRequest", "CallToolRequest/call-tool-request.json", "/params/name", "5",
     "[/params/name] expected string, got integer"},
    {"GetPromptRequestParams", "GetPromptRequestParams/get-code-review-prompt.json",
     "/arguments/code", "true", "[/arguments/code] expected string, got boolean"},
    {"ClientCapabilities", "ClientCapabilities/extensions-ui-mime-types.json",
     "/extensions/io.modelcontextprotocol~1ui/mimeTypes/0", "0.5",
     "[/extensions/io.modelcontextprotocol~1ui/mimeTypes] matches none of the 3 anyOf "
     "alternatives"},
    {"CompleteResult", "CompleteResult/single-completion-value.json", "/completion/values/0", "5",
     "[/completion/values/0] expected string, got integer"},
    {"CompleteResult", "CompleteResult/single-completion-value.json", "/completion/values",
     "[\"0\",\"1\",\"2\",\"3\",\"4\",\"5\",\"6\",\"7\",\"8\",\"9\",\"0\",\"1\",\"2\",\"3\",\"4\","
     "\"5\",\"6\",\"7\",\"8\",\"9\",\"0\",\"1\",\"2\",\"3\",\"4\",\"5\",\"6\",\"7\",\"8\",\"9\","
     "\"0\",\"1\",\"2\",\"3\",\"4\",\"5\",\"6\",\"7\",\"8\",\"9\",\"0\",\"1\",\"2\",\"3\",\"4\","
     "\"5\",\"6\",\"7\",\"8\",\"9\",\"0\",\"1\",\"2\",\"3\",\"4\",\"5\",\"6\",\"7\",\"8\",\"9\","
     "\"0\",\"1\",\"2\",\"3\",\"4\",\"5\",\"6\",\"7\",\"8\",\"9\",\"0\",\"1\",\"2\",\"3\",\"4\","
     "\"5\",\"6\",\"7\",\"8\",\"9\",\"0\",\"1\",\"2\",\"3\",\"4\",\"5\",\"6\",\"7\",\"8\",\"9\","
     "\"0\",\"1\",\"2\",\"3\",\"4\",\"5\",\"6\",\"7\",\"8\",\"9\",\"0\"]",
     "[/completion/values] 101 items, at most 100 allowed"},
    {"ListResourceTemplatesResult",
     "ListResourceTemplatesResult/resource-templates-list-with-cursor-and-ttl.json", "/ttlMs", "-1",
     "[/ttlMs] -1 is less than the minimum 0"},
    {"ListResourceTemplatesResult",
     "ListResourceTemplatesResult/resource-templates-list-with-cursor-and-ttl.json", "/ttlMs",
     "1.5", "[/ttlMs] expected integer, got number"},
    {"ListResourceTemplatesResult",
     "ListResourceTemplatesResult/resource-templates-list-with-cursor-and-ttl.json",
     "/resourceTemplates/0/uriTemplate", "\"file:///{path\"",
     "[/resourceTemplates/0/uriTemplate] \"file:///{path\" is not a valid uri-template"},
    {"ImageContent", "ImageContent/image-png-content-with-annotations.json",
     "/annotations/priority", "1.5", "[/annotations/priority] 1.5 is greater than the maximum 1"},
    {"ImageContent", "ImageContent/image-png-content-with-annotations.json", "/data",
     "\"not base64\"", "[/data] \"not base64\" is not a valid byte"},
    {"LoggingMessageNotificationParams",
     "LoggingMessageNotificationParams/log-database-connection-failed.json", "/level", "\"loud\"",
     "[/level] \"loud\" is not one of the allowed values"},
    {"CallToolResult", "CallToolResult/result-with-unstructured-text.json", "/content/0/type",
     "\"video\"", "[/content/0] matches none of the"},
    {"HeaderMismatchError", "HeaderMismatchError/header-mismatch.json", "/error/code", "-32000",
     "[/error/code] expected the constant -32020"},
    {"HeaderMismatchError", "HeaderMismatchError/header-mismatch.json", "/error/message", NULL,
     "[/error] missing required property \"message\""},
    {"BlobResourceContents", "BlobResourceContents/image-file-contents.json", "/uri",
     "\"not a uri\"", "[/uri] \"not a uri\" is not a valid uri"},
};

UTEST(schema_check, official_example_mutations)
{
    schema_check *sc = load_spec("2026-07-28");
    ASSERT_TRUE(sc != NULL);
    for (size_t i = 0; i < sizeof mutations / sizeof mutations[0]; i++) {
        const struct mutation *m = &mutations[i];
        size_t len;
        char *doc = example(m->example, NULL, NULL, &len);
        ASSERT_TRUE(doc != NULL);
        EXPECT_TRUE_MSG(schema_check_text(sc, m->def, doc, len, NULL, NULL), m->example);
        free(doc);

        doc = example(m->example, m->ptr, m->json, &len);
        ASSERT_TRUE(doc != NULL);
        EXPECT_TRUE_MSG(fails_with(sc, m->def, doc, m->expect), m->expect);
        free(doc);
    }
    schema_check_free(sc);
}

UTEST_MAIN()
