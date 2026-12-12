/* SPDX-License-Identifier: Apache-2.0 */
#include <string.h>

#include "test_alloc.h"
#include "uritemplate.h"
#include "utest.h"

static kamak__uritemplate *compile(const char *t)
{
    kamak__uritemplate *ut = NULL;
    return kamak__uritemplate_compile(NULL, kamak_str_from_cstr(t), &ut) == KAMAK_OK ? ut : NULL;
}

/* Appends s and a terminator; false when they do not fit. */
static bool append(char *out, size_t cap, size_t *used, kamak_str s)
{
    if (s.len >= cap - *used) {
        return false;
    }
    if (s.len != 0) { /* s.ptr may be NULL */
        memcpy(out + *used, s.ptr, s.len);
    }
    *used += s.len;
    out[*used] = '\0';
    return true;
}

/* Matches uri against tmpl; writes "name=value;" for each defined variable. */
static bool match_str(const char *tmpl, const char *uri, char *out, size_t cap)
{
    kamak__uritemplate *t = compile(tmpl);
    if (t == NULL) {
        return false;
    }
    kamak__uri_var vars[KAMAK__URITEMPLATE_MAX_VARS];
    bool ok = kamak__uritemplate_match(t, kamak_str_from_cstr(uri), vars);
    out[0] = '\0';
    size_t used = 0;
    for (size_t i = 0; ok && i < kamak__uritemplate_var_count(t); i++) {
        if (!vars[i].defined) {
            continue;
        }
        ok = append(out, cap, &used, vars[i].name) && append(out, cap, &used, KAMAK_STR("=")) &&
             append(out, cap, &used, vars[i].value) && append(out, cap, &used, KAMAK_STR(";"));
    }
    kamak__uritemplate_free(t);
    return ok;
}

UTEST(uritemplate, compile_errors)
{
    kamak__uritemplate *t = NULL;
    ASSERT_EQ(KAMAK_ERR_PARSE, kamak__uritemplate_compile(NULL, KAMAK_STR(""), &t));
    ASSERT_EQ(KAMAK_ERR_PARSE, kamak__uritemplate_compile(NULL, KAMAK_STR("a{b"), &t));
    ASSERT_EQ(KAMAK_ERR_PARSE, kamak__uritemplate_compile(NULL, KAMAK_STR("a{}"), &t));
    ASSERT_EQ(KAMAK_ERR_PARSE, kamak__uritemplate_compile(NULL, KAMAK_STR("a{b{c}}"), &t));
    ASSERT_EQ(KAMAK_ERR_PARSE, kamak__uritemplate_compile(NULL, KAMAK_STR("a b"), &t));
    ASSERT_EQ(KAMAK_ERR_PARSE, kamak__uritemplate_compile(NULL, KAMAK_STR("a%zz"), &t));
    ASSERT_EQ(KAMAK_ERR_PARSE, kamak__uritemplate_compile(NULL, KAMAK_STR("{a:0}"), &t));
    ASSERT_EQ(KAMAK_ERR_PARSE, kamak__uritemplate_compile(NULL, KAMAK_STR("{a:10000}"), &t));
    ASSERT_EQ(KAMAK_ERR_PARSE, kamak__uritemplate_compile(NULL, KAMAK_STR("{a.}"), &t));
    ASSERT_EQ(KAMAK_ERR_UNSUPPORTED, kamak__uritemplate_compile(NULL, KAMAK_STR("{a*}"), &t));
    ASSERT_EQ(KAMAK_ERR_UNSUPPORTED, kamak__uritemplate_compile(NULL, KAMAK_STR("{=a}"), &t));
    ASSERT_EQ(KAMAK_ERR_DUPLICATE_KEY, kamak__uritemplate_compile(NULL, KAMAK_STR("{a}/{a}"), &t));
    ASSERT_EQ(KAMAK_ERR_INVALID_UTF8, kamak__uritemplate_compile(NULL, KAMAK_STR("a\xff"), &t));
    ASSERT_EQ(KAMAK_ERR_INVALID_ARGUMENT, kamak__uritemplate_compile(NULL, KAMAK_STR("a"), NULL));
    ASSERT_TRUE(t == NULL);
}

UTEST(uritemplate, compile_oom_sweep)
{
    for (long fail = 0;; fail++) {
        test_alloc ta;
        test_alloc_init(&ta, fail);
        kamak__uritemplate *t = NULL;
        kamak_status st = kamak__uritemplate_compile(&ta.base, KAMAK_STR("file:///{a}/{b}"), &t);
        kamak__uritemplate_free(t);
        ASSERT_EQ(0, ta.live);
        if (st == KAMAK_OK) {
            break;
        }
        ASSERT_EQ(KAMAK_ERR_NO_MEMORY, st);
    }
}

UTEST(uritemplate, operators)
{
    char out[256];
    ASSERT_TRUE(match_str("greeting://{name}", "greeting://Ada%20L", out, sizeof out));
    ASSERT_STREQ("name=Ada%20L;", out);
    ASSERT_FALSE(match_str("greeting://{name}", "greeting://a/b", out, sizeof out));
    ASSERT_TRUE(match_str("file:///{+path}", "file:///a/b/c.txt", out, sizeof out));
    ASSERT_STREQ("path=a/b/c.txt;", out);
    ASSERT_TRUE(match_str("x://h{/seg}", "x://h/one", out, sizeof out));
    ASSERT_STREQ("seg=one;", out);
    ASSERT_TRUE(match_str("x://h{/a,b}", "x://h/1/2", out, sizeof out));
    ASSERT_STREQ("a=1;b=2;", out);
    ASSERT_TRUE(match_str("x://h{/a,b}", "x://h/1", out, sizeof out));
    ASSERT_STREQ("a=1;", out);
    ASSERT_TRUE(match_str("x://h{/a}", "x://h", out, sizeof out));
    ASSERT_STREQ("", out);
    ASSERT_TRUE(match_str("x://f{.ext}", "x://f.txt", out, sizeof out));
    ASSERT_STREQ("ext=txt;", out);
    ASSERT_TRUE(match_str("x://p{;a,b}", "x://p;a=1;b", out, sizeof out));
    ASSERT_STREQ("a=1;b=;", out);
    ASSERT_TRUE(match_str("x://s{?q,lang}", "x://s?lang=en&q=cat", out, sizeof out));
    ASSERT_STREQ("q=cat;lang=en;", out);
    ASSERT_TRUE(match_str("x://s{?q}{&n}", "x://s?q=1&n=2", out, sizeof out));
    ASSERT_STREQ("q=1;n=2;", out);
    ASSERT_FALSE(match_str("x://s{?q}", "x://s?other=1", out, sizeof out));
    ASSERT_FALSE(match_str("x://s{?q}", "x://s?q=1&q=2", out, sizeof out));
    ASSERT_TRUE(match_str("x://d{#frag}", "x://d#a/b", out, sizeof out));
    ASSERT_STREQ("frag=a/b;", out);
    ASSERT_TRUE(match_str("x://{a}-{b}", "x://one-two", out, sizeof out)); /* backtracking */
    ASSERT_STREQ("a=one;b=two;", out);
    ASSERT_TRUE(match_str("x://{a:3}{b}", "x://abcdef", out, sizeof out));
    ASSERT_STREQ("a=abc;b=def;", out);
    ASSERT_FALSE(match_str("x://{a}", "y://z", out, sizeof out));
    ASSERT_TRUE(match_str("lit://only", "lit://only", out, sizeof out));
    ASSERT_FALSE(match_str("lit://only", "lit://only/", out, sizeof out));
}

UTEST(uritemplate, long_values_and_adversarial_input_terminate)
{
    char uri[4200];
    char out[8192];
    memcpy(uri, "x://", 4);
    memset(uri + 4, 'a', 4000);
    memcpy(uri + 4004, "-z", 3);
    ASSERT_TRUE(match_str("x://{a}-{b}", uri, out, sizeof out)); /* split beyond 63 units */
    /* Many variables over a long ambiguous run: bounded, so it terminates (and fails). */
    memset(uri + 4, 'a', 4000);
    uri[4004] = '\0';
    ASSERT_FALSE(match_str("x://{a}{b}{c}{d}{e}{f}{g}{h}!", uri, out, sizeof out));
}

UTEST(uritemplate, pct_decode)
{
    char out[16];
    size_t n = 0;
    ASSERT_EQ(KAMAK_OK, kamak__pct_decode(KAMAK_STR("a%20b%2F"), out, &n));
    ASSERT_EQ((size_t)4, n);
    ASSERT_EQ(0, memcmp(out, "a b/", 4));
    ASSERT_EQ(KAMAK_ERR_PARSE, kamak__pct_decode(KAMAK_STR("%2"), out, &n));
    ASSERT_EQ(KAMAK_ERR_PARSE, kamak__pct_decode(KAMAK_STR("%zz"), out, &n));
}
