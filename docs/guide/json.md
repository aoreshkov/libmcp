# JSON

MCP messages are JSON, and so are tool arguments, results and schemas.
`mcp/json.h` reads and builds JSON through opaque handles: `mcp_json` for
values of a parsed document, which are read-only, and `mcp_json_mut` for
values being built.

## Reading

Handlers and clients mostly read values that libmcp parsed already
(`mcp_call_arguments()`, `mcp_client_request_result()`). Lookups are
forgiving: `mcp_json_obj_get()` and `mcp_json_arr_get()` return NULL for a
missing member or element, and also when given NULL or a value of another
type, so a path can be followed without a check at every step. The typed
getters then fail on NULL or on the wrong type, which is the one check that
is needed:

```c
/* {"user":{"name":"Ada","langs":["C","Ada"]},"age":36} */
static void read_person(const mcp_json *v)
{
    mcp_str name;
    if (mcp_json_get_string(mcp_json_obj_get(mcp_json_obj_get(v, MCP_STR("user")), MCP_STR("name")),
                            &name) == MCP_OK) {
        printf("name: %.*s\n", (int)name.len, name.ptr); /* borrowed from the document */
    }
    int64_t age;
    if (mcp_json_get_int64(mcp_json_obj_get(v, MCP_STR("age")), &age) == MCP_OK) {
        printf("age: %lld\n", (long long)age);
    }
    mcp_json_iter it;
    const mcp_json *langs =
        mcp_json_obj_get(mcp_json_obj_get(v, MCP_STR("user")), MCP_STR("langs"));
    if (mcp_json_arr_iter_init(langs, &it)) {
        const mcp_json *lang;
        while ((lang = mcp_json_arr_iter_next(&it)) != NULL) {
            mcp_str s;
            if (mcp_json_get_string(lang, &s) == MCP_OK) {
                printf("speaks %.*s\n", (int)s.len, s.ptr);
            }
        }
    }
}
```

| Function | Gets |
|---|---|
| `mcp_json_type_of()` | The kind of value: `MCP_JSON_NULL`, `BOOL`, `NUMBER`, `STRING`, `ARRAY`, `OBJECT`, or `MCP_JSON_INVALID` for NULL. |
| `mcp_json_get_bool()`, `mcp_json_get_string()` | A boolean, a string (NUL-terminated, borrowed). |
| `mcp_json_get_int64()`, `mcp_json_get_double()` | An integer (fails for fractions and out of range), any number. `mcp_json_is_integer()` tells which. |
| `mcp_json_size()` | The number of elements or members. |
| `mcp_json_obj_iter_init()`, `mcp_json_obj_iter_next()` | Each member of an object, with its name, in document order. |
| `mcp_json_equal()` | Deep equality, ignoring member order. |
| `mcp_json_write()` | Compact JSON text, allocated: free it with `mcp_free()`. |

Strings and values borrowed from a document live as long as the document:
for a handler, the call; for a client, until the request is freed. Copy what
must live longer.

### Parsing

To parse JSON of its own, an application uses `mcp_json_parse()`:

```c
static mcp_status load_config(const char *text, size_t len)
{
    mcp_json_doc *doc = NULL;
    mcp_json_error err;
    mcp_status st =
        mcp_json_parse(text, len, NULL /* default limits */, NULL /* malloc */, &doc, &err);
    if (st != MCP_OK) {
        fprintf(stderr, "config: %s at byte %zu\n", err.message, err.offset);
        return st;
    }
    const mcp_json *root = mcp_json_doc_root(doc);
    printf("%zu settings\n", mcp_json_size(root));
    mcp_json_doc_free(doc);
    return MCP_OK;
}
```

The parser is strict: RFC 8259 and the I-JSON rules (well-formed UTF-8, no
lone surrogates, no duplicate member names), with no comments or trailing
commas. `mcp_json_limits` bounds the input size, the nesting depth, the
length of strings and the number of items, which matters for untrusted
input. libmcp parses every inbound message with the limits in the server or
client options (`limits`), whose defaults suit untrusted peers.

## Building values

A handler builds its result with the call's builder, `mcp_call_builder()`,
and never frees anything: the values belong to the call. Elsewhere,
`mcp_json_builder_create()` makes a builder that `mcp_json_builder_free()`
releases with all its values.

```c
static mcp_status build_and_print(void)
{
    mcp_json_builder *b = NULL;
    mcp_status st = mcp_json_builder_create(NULL, &b);
    if (st != MCP_OK) {
        return st;
    }
    mcp_json_mut *obj = mcp_json_mut_object(b);
    mcp_json_mut *tags = mcp_json_mut_array(b);
    /* Errors are sticky: check the statuses as you go, or once at the end. */
    st = mcp_json_mut_arr_push(b, tags, mcp_json_mut_string(b, MCP_STR("fast")));
    if (st == MCP_OK) {
        st = mcp_json_mut_arr_push(b, tags, mcp_json_mut_string(b, MCP_STR("cheap")));
    }
    if (st == MCP_OK) {
        st = mcp_json_mut_obj_put(b, obj, MCP_STR("name"),
                                  mcp_json_mut_string(b, MCP_STR("a \"quoted\" name")));
    }
    if (st == MCP_OK) {
        st = mcp_json_mut_obj_put(b, obj, MCP_STR("tags"), tags);
    }
    if (st == MCP_OK) {
        st = mcp_json_mut_obj_put(b, obj, MCP_STR("count"), mcp_json_mut_int64(b, 3));
    }
    char *text = NULL;
    size_t len = 0;
    if (st == MCP_OK) {
        st = mcp_json_mut_write(b, obj, NULL, &text, &len);
    }
    if (st == MCP_OK) {
        printf("%.*s\n", (int)len,
               text); /* {"name":"a \"quoted\" name","tags":["fast","cheap"],"count":3} */
        mcp_free(NULL, text);
    }
    mcp_json_builder_free(b);
    return st;
}
```

Constructors return NULL once something failed (memory, invalid UTF-8, a NaN),
and the builder remembers the first error: passing that NULL on makes the
next `obj_put` or `arr_push` fail with it, and
`mcp_json_builder_status()` reports it. So a whole value can be built and
checked once.

Two shortcuts help with fixed shapes:

- `mcp_json_mut_parse()` parses JSON text into the builder, for a schema or a
  template that is easier to write as text.
- `mcp_json_mut_copy()` copies a value of a parsed document, for example a
  part of the request to echo back.
