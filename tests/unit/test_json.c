/* SPDX-License-Identifier: Apache-2.0 */
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "mcp/mcp.h"
#include "spec_examples.h"
#include "test_alloc.h"
#include "utest.h"

static mcp_status parse_lim(const char *s, const mcp_json_limits *lim, mcp_json_doc **doc)
{
    return mcp_json_parse(s, strlen(s), lim, NULL, doc, NULL);
}

static mcp_status parse_status(const char *s)
{
    mcp_json_doc *doc = NULL;
    mcp_status st = parse_lim(s, NULL, &doc);
    mcp_json_doc_free(doc);
    return st;
}

UTEST(json, parse_and_access)
{
    const char *text = "{\"id\":42,\"neg\":-7,\"pi\":3.25,\"ok\":true,\"name\":\"caf\\u00e9\","
                       "\"nul\":null,\"list\":[1,\"two\",[3]],\"obj\":{\"k\":\"v\"}}";
    mcp_json_error err;
    mcp_json_doc *doc = NULL;
    ASSERT_EQ(MCP_OK, mcp_json_parse(text, strlen(text), NULL, NULL, &doc, &err));
    const mcp_json *root = mcp_json_doc_root(doc);
    ASSERT_EQ(MCP_JSON_OBJECT, mcp_json_type_of(root));
    ASSERT_EQ((size_t)8, mcp_json_size(root));

    int64_t i;
    ASSERT_EQ(MCP_OK, mcp_json_get_int64(mcp_json_obj_get(root, MCP_STR("id")), &i));
    ASSERT_EQ((int64_t)42, i);
    ASSERT_EQ(MCP_OK, mcp_json_get_int64(mcp_json_obj_get(root, MCP_STR("neg")), &i));
    ASSERT_EQ((int64_t)-7, i);

    const mcp_json *pi = mcp_json_obj_get(root, MCP_STR("pi"));
    ASSERT_FALSE(mcp_json_is_integer(pi));
    ASSERT_EQ(MCP_ERR_TYPE_MISMATCH, mcp_json_get_int64(pi, &i));
    double d;
    ASSERT_EQ(MCP_OK, mcp_json_get_double(pi, &d));
    ASSERT_TRUE(d == 3.25);

    bool b;
    ASSERT_EQ(MCP_OK, mcp_json_get_bool(mcp_json_obj_get(root, MCP_STR("ok")), &b));
    ASSERT_TRUE(b);

    mcp_str s;
    ASSERT_EQ(MCP_OK, mcp_json_get_string(mcp_json_obj_get(root, MCP_STR("name")), &s));
    ASSERT_TRUE(mcp_str_eq(s, MCP_STR("caf\xC3\xA9")));
    ASSERT_EQ('\0', s.ptr[s.len]);

    ASSERT_EQ(MCP_JSON_NULL, mcp_json_type_of(mcp_json_obj_get(root, MCP_STR("nul"))));
    ASSERT_TRUE(mcp_json_obj_get(root, MCP_STR("missing")) == NULL);
    ASSERT_EQ(MCP_JSON_INVALID, mcp_json_type_of(NULL));
    ASSERT_EQ(MCP_ERR_TYPE_MISMATCH, mcp_json_get_string(root, &s));

    const mcp_json *list = mcp_json_obj_get(root, MCP_STR("list"));
    ASSERT_EQ((size_t)3, mcp_json_size(list));
    ASSERT_EQ(MCP_JSON_ARRAY, mcp_json_type_of(mcp_json_arr_get(list, 2)));
    ASSERT_TRUE(mcp_json_arr_get(list, 3) == NULL);
    ASSERT_TRUE(mcp_json_obj_get(list, MCP_STR("x")) == NULL);

    mcp_json_iter it;
    ASSERT_TRUE(mcp_json_arr_iter_init(list, &it));
    int count = 0;
    while (mcp_json_arr_iter_next(&it) != NULL) {
        count++;
    }
    ASSERT_EQ(3, count);
    ASSERT_FALSE(mcp_json_arr_iter_init(root, &it));

    ASSERT_TRUE(mcp_json_obj_iter_init(root, &it));
    mcp_str key;
    const mcp_json *v = mcp_json_obj_iter_next(&it, &key);
    ASSERT_TRUE(v != NULL);
    ASSERT_TRUE(mcp_str_eq(key, MCP_STR("id")));
    count = 1;
    while (mcp_json_obj_iter_next(&it, &key) != NULL) {
        count++;
    }
    ASSERT_EQ(8, count);
    ASSERT_TRUE(mcp_str_eq(key, MCP_STR("obj")));

    mcp_json_doc_free(doc);
    mcp_json_doc_free(NULL);
}

UTEST(json, integer_ranges)
{
    mcp_json_doc *doc = NULL;
    int64_t i;
    ASSERT_EQ(MCP_OK, parse_lim("[9223372036854775807,-9223372036854775808,9223372036854775808,"
                                "18446744073709551616,1.0,1e2]",
                                NULL, &doc));
    const mcp_json *a = mcp_json_doc_root(doc);
    ASSERT_EQ(MCP_OK, mcp_json_get_int64(mcp_json_arr_get(a, 0), &i));
    ASSERT_EQ(INT64_MAX, i);
    ASSERT_EQ(MCP_OK, mcp_json_get_int64(mcp_json_arr_get(a, 1), &i));
    ASSERT_EQ(INT64_MIN, i);
    ASSERT_EQ(MCP_ERR_OUT_OF_RANGE, mcp_json_get_int64(mcp_json_arr_get(a, 2), &i));
    ASSERT_FALSE(mcp_json_is_integer(mcp_json_arr_get(a, 3))); /* beyond uint64: real */
    ASSERT_FALSE(mcp_json_is_integer(mcp_json_arr_get(a, 4)));
    ASSERT_FALSE(mcp_json_is_integer(mcp_json_arr_get(a, 5)));
    mcp_json_doc_free(doc);
}

UTEST(json, strictness)
{
    ASSERT_EQ(MCP_ERR_PARSE, parse_status("[1,]"));
    ASSERT_EQ(MCP_ERR_PARSE, parse_status("{\"a\":1,}"));
    ASSERT_EQ(MCP_ERR_PARSE, parse_status("[1] // c"));
    ASSERT_EQ(MCP_ERR_PARSE, parse_status("/* c */ [1]"));
    ASSERT_EQ(MCP_ERR_PARSE, parse_status("[NaN]"));
    ASSERT_EQ(MCP_ERR_PARSE, parse_status("[Infinity]"));
    ASSERT_EQ(MCP_ERR_PARSE, parse_status("['a']"));
    ASSERT_EQ(MCP_ERR_PARSE, parse_status("[01]"));
    ASSERT_EQ(MCP_ERR_PARSE, parse_status("{} {}"));
    ASSERT_EQ(MCP_ERR_PARSE, parse_status("[1] x"));
    ASSERT_EQ(MCP_ERR_PARSE, parse_status("   "));
    ASSERT_EQ(MCP_ERR_PARSE, parse_status("\xEF\xBB\xBF{}")); /* BOM */
    ASSERT_EQ(MCP_ERR_PARSE, parse_status("[\"\\ud800\"]"));  /* unpaired high surrogate */
    ASSERT_EQ(MCP_ERR_PARSE, parse_status("[\"\\udc00\"]"));  /* unpaired low surrogate */
    ASSERT_EQ(MCP_ERR_PARSE, parse_status("[\"a\x01\"]"));    /* raw control character */
    ASSERT_EQ(MCP_ERR_INVALID_UTF8, parse_status("[\"\xC0\x80\"]"));
    ASSERT_EQ(MCP_OK, parse_status("[\"\\ud83d\\ude00\"]")); /* valid pair */
    ASSERT_EQ(MCP_OK, parse_status(" \t\r\n[1] \n"));

    mcp_json_doc *doc = NULL;
    ASSERT_EQ(MCP_ERR_PARSE, mcp_json_parse("", 0, NULL, NULL, &doc, NULL));
    ASSERT_EQ(MCP_ERR_INVALID_ARGUMENT, mcp_json_parse(NULL, 3, NULL, NULL, &doc, NULL));
    ASSERT_EQ(MCP_ERR_INVALID_ARGUMENT, mcp_json_parse("[]", 2, NULL, NULL, NULL, NULL));
}

UTEST(json, embedded_nul_in_string)
{
    mcp_json_doc *doc = NULL;
    ASSERT_EQ(MCP_OK, parse_lim("[\"a\\u0000b\"]", NULL, &doc));
    mcp_str s;
    ASSERT_EQ(MCP_OK, mcp_json_get_string(mcp_json_arr_get(mcp_json_doc_root(doc), 0), &s));
    ASSERT_EQ((size_t)3, s.len);
    ASSERT_EQ(0, memcmp(s.ptr, "a\0b", 3));
    mcp_json_doc_free(doc);
}

static char *nested(int depth, const char *inner)
{
    size_t n = (size_t)depth * 2 + strlen(inner) + 1;
    char *s = malloc(n);
    size_t o = 0;
    for (int i = 0; i < depth; i++) {
        s[o++] = '[';
    }
    memcpy(s + o, inner, strlen(inner));
    o += strlen(inner);
    for (int i = 0; i < depth; i++) {
        s[o++] = ']';
    }
    s[o] = '\0';
    return s;
}

UTEST(json, depth_limit)
{
    mcp_json_error err;
    mcp_json_doc *doc = NULL;
    char *ok = nested(64, "");
    ASSERT_EQ(MCP_OK, mcp_json_parse(ok, strlen(ok), NULL, NULL, &doc, &err));
    mcp_json_doc_free(doc);
    free(ok);

    char *deep = nested(65, "");
    ASSERT_EQ(MCP_ERR_LIMIT_EXCEEDED, mcp_json_parse(deep, strlen(deep), NULL, NULL, &doc, &err));
    ASSERT_EQ(MCP_ERR_LIMIT_EXCEEDED, err.status);
    ASSERT_EQ((size_t)64, err.offset);
    ASSERT_TRUE(doc == NULL);
    free(deep);

    /* Brackets inside strings do not count, including after escaped quotes. */
    char *str = nested(60, "\"[[[[[[[[[[\\\"[[[[[[[[[[\"");
    ASSERT_EQ(MCP_OK, mcp_json_parse(str, strlen(str), NULL, NULL, &doc, &err));
    mcp_json_doc_free(doc);
    free(str);

    mcp_json_limits lim = MCP_JSON_LIMITS_INIT;
    lim.max_depth = 0;
    ASSERT_EQ(MCP_OK, parse_lim("\"scalar\"", &lim, &doc));
    mcp_json_doc_free(doc);
    ASSERT_EQ(MCP_ERR_LIMIT_EXCEEDED, parse_lim("[]", &lim, &doc));
}

UTEST(json, duplicate_keys)
{
    mcp_json_doc *doc = NULL;
    ASSERT_EQ(MCP_ERR_DUPLICATE_KEY, parse_status("{\"a\":1,\"a\":2}"));
    ASSERT_EQ(MCP_ERR_DUPLICATE_KEY, parse_status("{\"x\":{\"b\":1,\"c\":2,\"b\":3}}"));
    ASSERT_EQ(MCP_ERR_DUPLICATE_KEY,
              parse_status("[{\"\\u0061\":1,\"a\":2}]")); /* after unescaping */
    ASSERT_EQ(MCP_OK, parse_status("{\"a\":1,\"A\":2,\"ab\":3}"));

    /* Larger objects take the sort-based path. */
    char big[512] = "{";
    for (int i = 0; i < 20; i++) {
        char member[32];
        snprintf(member, sizeof member, "%s\"k%d\":%d", i ? "," : "", i, i);
        ASSERT_LT(strlen(big) + strlen(member) + 1, sizeof big);
        strcat(big, member);
    }
    strcat(big, "}");
    ASSERT_EQ(MCP_OK, parse_status(big));
    big[strlen(big) - 1] = '\0';
    strcat(big, ",\"k7\":0}");
    ASSERT_EQ(MCP_ERR_DUPLICATE_KEY, parse_status(big));

    mcp_json_limits lim = MCP_JSON_LIMITS_INIT;
    lim.allow_duplicate_keys = true;
    ASSERT_EQ(MCP_OK, parse_lim("{\"a\":1,\"a\":2}", &lim, &doc));
    int64_t v;
    ASSERT_EQ(MCP_OK,
              mcp_json_get_int64(mcp_json_obj_get(mcp_json_doc_root(doc), MCP_STR("a")), &v));
    ASSERT_EQ((int64_t)1, v); /* first wins */
    mcp_json_doc_free(doc);
}

UTEST(json, size_limits)
{
    mcp_json_doc *doc = NULL;
    mcp_json_limits lim = MCP_JSON_LIMITS_INIT;
    lim.max_string_bytes = 4;
    ASSERT_EQ(MCP_OK, parse_lim("[\"abcd\"]", &lim, &doc));
    mcp_json_doc_free(doc);
    ASSERT_EQ(MCP_ERR_LIMIT_EXCEEDED, parse_lim("[\"abcde\"]", &lim, &doc));
    ASSERT_EQ(MCP_ERR_LIMIT_EXCEEDED, parse_lim("{\"abcde\":1}", &lim, &doc)); /* keys too */

    lim = (mcp_json_limits)MCP_JSON_LIMITS_INIT;
    lim.max_container_items = 2;
    ASSERT_EQ(MCP_OK, parse_lim("[[1,2],{\"a\":1,\"b\":2}]", &lim, &doc));
    mcp_json_doc_free(doc);
    ASSERT_EQ(MCP_ERR_LIMIT_EXCEEDED, parse_lim("[[1,2,3]]", &lim, &doc));
    ASSERT_EQ(MCP_ERR_LIMIT_EXCEEDED, parse_lim("[{\"a\":1,\"b\":2,\"c\":3}]", &lim, &doc));

    lim = (mcp_json_limits)MCP_JSON_LIMITS_INIT;
    lim.max_input_bytes = 3;
    ASSERT_EQ(MCP_OK, parse_lim("[1]", &lim, &doc));
    mcp_json_doc_free(doc);
    ASSERT_EQ(MCP_ERR_LIMIT_EXCEEDED, parse_lim("[12]", &lim, &doc));
}

UTEST(json, limits_struct_versioning)
{
    mcp_json_doc *doc = NULL;
    mcp_json_limits lim = MCP_JSON_LIMITS_INIT;
    lim.struct_size = 2;
    ASSERT_EQ(MCP_ERR_INVALID_ARGUMENT, parse_lim("[]", &lim, &doc));
    lim.struct_size = (uint32_t)sizeof lim + 8;
    ASSERT_EQ(MCP_ERR_UNSUPPORTED, parse_lim("[]", &lim, &doc));
    /* An older caller that only knew struct_size and max_depth: the rest default. */
    lim.struct_size = (uint32_t)(offsetof(mcp_json_limits, max_depth) + sizeof(uint32_t));
    lim.max_depth = 1;
    lim.max_input_bytes = 1; /* ignored: beyond struct_size */
    ASSERT_EQ(MCP_OK, parse_lim("[1,2]", &lim, &doc));
    mcp_json_doc_free(doc);
    ASSERT_EQ(MCP_ERR_LIMIT_EXCEEDED, parse_lim("[[1]]", &lim, &doc));
}

UTEST(json, error_details)
{
    mcp_json_error err;
    mcp_json_doc *doc = NULL;
    ASSERT_EQ(MCP_ERR_PARSE, mcp_json_parse("[1,,2]", 6, NULL, NULL, &doc, &err));
    ASSERT_EQ(MCP_ERR_PARSE, err.status);
    ASSERT_EQ((size_t)3, err.offset);
    ASSERT_GT(strlen(err.message), (size_t)0);
}

UTEST(json, equal_and_write)
{
    mcp_json_doc *a = NULL;
    mcp_json_doc *b = NULL;
    ASSERT_EQ(MCP_OK, parse_lim("{ \"a\" : [1, 2.5, \"x\\ny\"], \"b\": {\"c\": null} }", NULL, &a));
    ASSERT_EQ(MCP_OK, parse_lim("{\"b\":{\"c\":null},\"a\":[1,2.5,\"x\\ny\"]}", NULL, &b));
    ASSERT_TRUE(mcp_json_equal(mcp_json_doc_root(a), mcp_json_doc_root(b)));

    char *out = NULL;
    size_t len = 0;
    ASSERT_EQ(MCP_OK, mcp_json_write(mcp_json_doc_root(a), NULL, &out, &len));
    ASSERT_STREQ("{\"a\":[1,2.5,\"x\\ny\"],\"b\":{\"c\":null}}", out);
    ASSERT_EQ(strlen(out), len);
    ASSERT_TRUE(strchr(out, '\n') == NULL);
    mcp_free(NULL, out);

    ASSERT_FALSE(
        mcp_json_equal(mcp_json_doc_root(a), mcp_json_obj_get(mcp_json_doc_root(a), MCP_STR("a"))));
    ASSERT_TRUE(mcp_json_equal(NULL, NULL));
    ASSERT_FALSE(mcp_json_equal(mcp_json_doc_root(a), NULL));
    mcp_json_doc_free(a);
    mcp_json_doc_free(b);
}

UTEST(json, builder)
{
    mcp_json_builder *b = NULL;
    ASSERT_EQ(MCP_OK, mcp_json_builder_create(NULL, &b));
    mcp_json_mut *root = mcp_json_mut_object(b);
    mcp_json_mut *arr = mcp_json_mut_array(b);
    ASSERT_EQ(MCP_OK, mcp_json_mut_arr_push(b, arr, mcp_json_mut_int64(b, -1)));
    ASSERT_EQ(MCP_OK, mcp_json_mut_arr_push(b, arr, mcp_json_mut_double(b, 0.5)));
    ASSERT_EQ(MCP_OK, mcp_json_mut_arr_push(b, arr, mcp_json_mut_bool(b, false)));
    ASSERT_EQ(MCP_OK, mcp_json_mut_arr_push(b, arr, mcp_json_mut_null(b)));
    ASSERT_EQ(MCP_OK, mcp_json_mut_obj_put(b, root, MCP_STR("jsonrpc"),
                                           mcp_json_mut_string(b, MCP_STR("2.0"))));
    ASSERT_EQ(MCP_OK, mcp_json_mut_obj_put(b, root, MCP_STR("list"), arr));
    ASSERT_EQ(MCP_OK,
              mcp_json_mut_obj_put(b, root, MCP_STR("schema"),
                                   mcp_json_mut_parse(b, MCP_STR("{\"type\":\"object\"}"))));
    /* Put replaces an existing member. */
    ASSERT_EQ(MCP_OK, mcp_json_mut_obj_put(b, root, MCP_STR("jsonrpc"),
                                           mcp_json_mut_string(b, MCP_STR("2.0"))));
    ASSERT_EQ(MCP_OK, mcp_json_builder_status(b));

    char *out = NULL;
    ASSERT_EQ(MCP_OK, mcp_json_mut_write(b, root, NULL, &out, NULL));
    mcp_json_doc *doc = NULL;
    mcp_json_doc *want = NULL;
    ASSERT_EQ(MCP_OK, parse_lim(out, NULL, &doc));
    ASSERT_EQ(MCP_OK, parse_lim("{\"list\":[-1,0.5,false,null],\"schema\":{\"type\":\"object\"},"
                                "\"jsonrpc\":\"2.0\"}",
                                NULL, &want));
    ASSERT_TRUE(mcp_json_equal(mcp_json_doc_root(doc), mcp_json_doc_root(want)));
    ASSERT_EQ((size_t)3, mcp_json_size(mcp_json_doc_root(doc)));
    mcp_free(NULL, out);

    /* Deep copy of an immutable value. */
    mcp_json_mut *copy = mcp_json_mut_copy(b, mcp_json_doc_root(want));
    ASSERT_EQ(MCP_OK, mcp_json_mut_write(b, copy, NULL, &out, NULL));
    mcp_free(NULL, out);

    mcp_json_doc_free(doc);
    mcp_json_doc_free(want);
    mcp_json_builder_free(b);
}

UTEST(json, builder_sticky_errors)
{
    mcp_json_builder *b = NULL;
    ASSERT_EQ(MCP_OK, mcp_json_builder_create(NULL, &b));
    mcp_json_mut *root = mcp_json_mut_object(b);
    mcp_str bad = {"\xFF", 1};
    ASSERT_TRUE(mcp_json_mut_string(b, bad) == NULL);
    ASSERT_EQ(MCP_ERR_INVALID_UTF8, mcp_json_builder_status(b));
    /* Later operations report the first error and do nothing. */
    ASSERT_TRUE(mcp_json_mut_int64(b, 1) == NULL);
    ASSERT_EQ(MCP_ERR_INVALID_UTF8, mcp_json_mut_obj_put(b, root, MCP_STR("k"), NULL));
    char *out = NULL;
    ASSERT_EQ(MCP_ERR_INVALID_UTF8, mcp_json_mut_write(b, root, NULL, &out, NULL));
    ASSERT_TRUE(out == NULL);
    mcp_json_builder_free(b);

    ASSERT_EQ(MCP_OK, mcp_json_builder_create(NULL, &b));
    ASSERT_TRUE(mcp_json_mut_double(b, NAN) == NULL);
    ASSERT_EQ(MCP_ERR_INVALID_ARGUMENT, mcp_json_builder_status(b));
    mcp_json_builder_free(b);

    ASSERT_EQ(MCP_OK, mcp_json_builder_create(NULL, &b));
    ASSERT_TRUE(mcp_json_mut_double(b, INFINITY) == NULL);
    mcp_json_builder_free(b);

    ASSERT_EQ(MCP_OK, mcp_json_builder_create(NULL, &b));
    mcp_json_mut *arr = mcp_json_mut_array(b);
    ASSERT_EQ(MCP_ERR_INVALID_ARGUMENT,
              mcp_json_mut_obj_put(b, arr, MCP_STR("k"), mcp_json_mut_null(b)));
    mcp_json_builder_free(b);

    ASSERT_EQ(MCP_OK, mcp_json_builder_create(NULL, &b));
    ASSERT_TRUE(mcp_json_mut_parse(b, MCP_STR("{bad")) == NULL);
    ASSERT_EQ(MCP_ERR_PARSE, mcp_json_builder_status(b));
    mcp_json_builder_free(b);

    ASSERT_EQ(MCP_ERR_INVALID_ARGUMENT, mcp_json_builder_status(NULL));
    mcp_json_builder_free(NULL);
}

/* Every allocation failure point must be reported cleanly and leak nothing. */
UTEST(json, out_of_memory_sweep_parse)
{
    const char *text = "{\"a\":[1,2,3,{\"b\":\"ccccccccccccccccccccccccccccccc\"}],"
                       "\"k0\":0,\"k1\":1,\"k2\":2,\"k3\":3,\"k4\":4,\"k5\":5,\"k6\":6,\"k7\":7,"
                       "\"k8\":8,\"k9\":9}";
    for (long n = 0;; n++) {
        test_alloc t;
        test_alloc_init(&t, n);
        mcp_json_doc *doc = NULL;
        mcp_status st = mcp_json_parse(text, strlen(text), NULL, &t.base, &doc, NULL);
        if (st == MCP_OK) {
            char *out = NULL;
            mcp_status wst = mcp_json_write(mcp_json_doc_root(doc), &t.base, &out, NULL);
            ASSERT_TRUE(wst == MCP_OK || wst == MCP_ERR_NO_MEMORY);
            mcp_free(&t.base, out);
            mcp_json_doc_free(doc);
            ASSERT_EQ(0L, t.live);
            if (t.failures == 0) {
                break;
            }
            continue;
        }
        ASSERT_EQ(MCP_ERR_NO_MEMORY, st);
        ASSERT_TRUE(doc == NULL);
        ASSERT_EQ(0L, t.live);
        ASSERT_LT(n, 1000L);
    }
}

UTEST(json, out_of_memory_sweep_build)
{
    for (long n = 0;; n++) {
        test_alloc t;
        test_alloc_init(&t, n);
        mcp_json_builder *b = NULL;
        mcp_status st = mcp_json_builder_create(&t.base, &b);
        if (st != MCP_OK) {
            ASSERT_EQ(MCP_ERR_NO_MEMORY, st);
            ASSERT_EQ(0L, t.live);
            continue;
        }
        mcp_json_mut *root = mcp_json_mut_object(b);
        for (int i = 0; i < 50; i++) {
            char key[16];
            snprintf(key, sizeof key, "key%d", i);
            mcp_status put =
                mcp_json_mut_obj_put(b, root, mcp_str_from_cstr(key),
                                     mcp_json_mut_string(b, MCP_STR("some value text")));
            ASSERT_TRUE(put == MCP_OK || put == MCP_ERR_NO_MEMORY);
        }
        char *out = NULL;
        st = mcp_json_mut_write(b, root, &t.base, &out, NULL);
        ASSERT_TRUE(st == MCP_OK || st == MCP_ERR_NO_MEMORY);
        mcp_free(&t.base, out);
        mcp_json_builder_free(b);
        ASSERT_EQ(0L, t.live);
        if (st == MCP_OK && t.failures == 0) {
            break;
        }
        ASSERT_LT(n, 1000L);
    }
}

static char *read_file(const char *path, size_t *len)
{
    FILE *f = fopen(path, "rb");
    if (f == NULL) {
        return NULL;
    }
    fseek(f, 0, SEEK_END);
    long n = ftell(f);
    fseek(f, 0, SEEK_SET);
    char *buf = malloc((size_t)n + 1);
    size_t got = fread(buf, 1, (size_t)n, f);
    fclose(f);
    buf[got] = '\0';
    *len = got;
    return buf;
}

/* The official schema examples parse, serialise and re-parse to an equal value. */
UTEST(json, spec_examples_roundtrip)
{
    ASSERT_GT(MCP_SPEC_EXAMPLE_COUNT, (size_t)100);
    for (size_t i = 0; i < MCP_SPEC_EXAMPLE_COUNT; i++) {
        size_t len = 0;
        char *text = read_file(mcp_spec_examples[i], &len);
        ASSERT_TRUE(text != NULL);
        mcp_json_doc *doc = NULL;
        mcp_json_error err;
        mcp_status st = mcp_json_parse(text, len, NULL, NULL, &doc, &err);
        if (st != MCP_OK) {
            printf("%s: %s at %zu\n", mcp_spec_examples[i], err.message, err.offset);
        }
        ASSERT_EQ(MCP_OK, st);
        char *out = NULL;
        size_t out_len = 0;
        ASSERT_EQ(MCP_OK, mcp_json_write(mcp_json_doc_root(doc), NULL, &out, &out_len));
        ASSERT_TRUE(memchr(out, '\n', out_len) == NULL);
        mcp_json_doc *again = NULL;
        ASSERT_EQ(MCP_OK, mcp_json_parse(out, out_len, NULL, NULL, &again, NULL));
        ASSERT_TRUE(mcp_json_equal(mcp_json_doc_root(doc), mcp_json_doc_root(again)));
        mcp_json_doc_free(again);
        mcp_free(NULL, out);
        mcp_json_doc_free(doc);
        free(text);
    }
}
