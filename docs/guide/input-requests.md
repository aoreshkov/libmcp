# Input requests

Sometimes a handler needs something only the client can provide before it
can answer: a confirmation from the user, a value typed into a form, or (in
deprecated features) a completion from the client's model or the client's
list of roots. These are **input requests**:

| Method | Asks | Client capability |
|---|---|---|
| `elicitation/create`, form mode | The user, through a form built from a flat JSON Schema. | `elicitation` (`KAMAK_CLIENT_CAP_ELICITATION_FORM`) |
| `elicitation/create`, URL mode | The user, to visit a URL (a sign-in, a payment) out of band. | `elicitation.url` (`KAMAK_CLIENT_CAP_ELICITATION_URL`) |
| `sampling/createMessage` | The client's model. Deprecated. | `sampling` |
| `roots/list` | The client's roots. Deprecated. | `roots` |

## How it works

In the 2026-07-28 revision, a server never sends requests of its own. The
handler records its input requests and returns `KAMAK_INPUT_REQUIRED`; the
engine answers with an `InputRequiredResult`. The client gets the answers
(from the user, usually) and sends the original request again, with the
answers and an opaque `requestState`. The handler then runs again **from the
top**, finds the answers, and finishes. Each such exchange is a *round*.

In a session of an earlier revision (2025-11-25 and before), the engine turns
the same input requests into real requests to the client, waits for the
responses, and runs the handler again. The handler is the same code for both
eras.

So a handler that asks for input follows one pattern: look for the answer;
if it is not there yet, ask and return `KAMAK_INPUT_REQUIRED`.

## Asking the user (elicitation)

```c
static kamak_status delete_project(kamak_call *call, void *user)
{
    (void)user;
    const kamak_json *answer = kamak_call_input_response(call, KAMAK_STR("confirm"));
    if (answer == NULL) {
        /* First round: ask. The schema is a flat object of primitive fields. */
        kamak_json_builder *b = kamak_call_builder(call);
        kamak_json_mut *schema = kamak_json_mut_parse(
            b, KAMAK_STR("{\"type\":\"object\",\"properties\":{"
                       "\"really\":{\"type\":\"boolean\",\"title\":\"Delete everything?\"},"
                       "\"reason\":{\"type\":\"string\",\"maxLength\":200}},"
                       "\"required\":[\"really\"]}"));
        kamak_status st = kamak_call_request_elicitation(
            call, KAMAK_STR("confirm"), KAMAK_STR("This deletes the project and its data."), schema);
        if (st != KAMAK_OK) {
            return st; /* KAMAK_ERR_UNSUPPORTED: the client cannot elicit (-32021) */
        }
        return KAMAK_INPUT_REQUIRED;
    }
    /* Later round: {"action":"accept","content":{...}}, or "decline", or "cancel". */
    kamak_str action = KAMAK_STR("");
    bool really = false;
    const kamak_json *content = kamak_json_obj_get(answer, KAMAK_STR("content"));
    if (kamak_json_get_string(kamak_json_obj_get(answer, KAMAK_STR("action")), &action) != KAMAK_OK ||
        !kamak_str_eq(action, KAMAK_STR("accept")) ||
        kamak_json_get_bool(kamak_json_obj_get(content, KAMAK_STR("really")), &really) != KAMAK_OK ||
        !really) {
        return kamak_call_add_text(call, KAMAK_STR("Nothing was deleted."));
    }
    /* ... delete ... */
    return kamak_call_add_text(call, KAMAK_STR("The project was deleted."));
}
```

The key (`"confirm"`) names the input request; the answer comes back under
the same key. A handler may ask for several inputs in one round (up to
`kamak_server_options.max_input_requests`, 16 by default), each under its own
key, and may ask again in a later round, up to `max_input_rounds` (8) rounds.
`kamak_call_round()` counts the rounds: 0 the first time.

The answer is what the client sent; the handler must check it as it checks
any other input. A user can decline or cancel, and a client can fill the
form with anything the schema allows.

### Remembering what was done before

Because the handler runs again from the top, work it did before asking would
be repeated. To carry results from one round to the next, store them as
**state**: opaque bytes that come back with the answers.

```c
static kamak_status transfer(kamak_call *call, void *user)
{
    (void)user;
    const void *state = NULL;
    size_t state_len = 0;
    if (!kamak_call_state(call, &state, &state_len)) {
        /* First round: compute a quote once, keep it, and ask. */
        static const char quote[] = "quote-7781:EUR 120.00";
        kamak_status st = kamak_call_set_state(call, quote, sizeof quote - 1);
        kamak_json_builder *b = kamak_call_builder(call);
        kamak_json_mut *schema = kamak_json_mut_parse(
            b, KAMAK_STR("{\"type\":\"object\",\"properties\":{\"ok\":{\"type\":\"boolean\"}},"
                       "\"required\":[\"ok\"]}"));
        if (st == KAMAK_OK) {
            st = kamak_call_request_elicitation(call, KAMAK_STR("confirm"),
                                              KAMAK_STR("Transfer EUR 120.00?"), schema);
        }
        return st != KAMAK_OK ? st : KAMAK_INPUT_REQUIRED;
    }
    /* Later round: the state is exactly what the first round stored. */
    const kamak_json *answer = kamak_call_input_response(call, KAMAK_STR("confirm"));
    bool ok = false;
    if (kamak_json_get_bool(
            kamak_json_obj_get(kamak_json_obj_get(answer, KAMAK_STR("content")), KAMAK_STR("ok")), &ok) !=
            KAMAK_OK ||
        !ok) {
        return kamak_call_add_text(call, KAMAK_STR("Transfer cancelled."));
    }
    char text[96];
    int n = snprintf(text, sizeof text, "Transferred (%.*s).", (int)state_len, (const char *)state);
    if (n < 0 || (size_t)n >= sizeof text) {
        return KAMAK_ERR_INTERNAL;
    }
    return kamak_call_add_text(call, (kamak_str){text, (size_t)n});
}
```

The engine seals the state with XChaCha20-Poly1305 before it leaves the
server, bound to the method, the request's parameters, the caller and an
expiry (`state_ttl_ms`, 10 minutes by default). The client can neither read
nor change it, nor replay it for another request or another user. The state
is limited to `max_state_bytes` (16 KiB by default): keep an id there, and
the data itself on the server, if it is larger.

Keys: by default each process seals with a random key of its own, so a retry
must reach the same process. A server that runs as several instances behind
a load balancer gives all of them the same key ring:

```c
static kamak_status create_replicated_server(const uint8_t key[32], kamak_server **out)
{
    kamak_state_key ring[1];
    ring[0].id = 1;
    memcpy(ring[0].key, key,
           sizeof ring[0].key); /* from a secret store, the same on every instance */
    kamak_server_options o = KAMAK_SERVER_OPTIONS_INIT;
    o.info.name = KAMAK_STR("bank");
    o.info.version = KAMAK_STR("1.0.0");
    o.state_keys = ring; /* copied */
    o.state_key_count = 1;
    return kamak_server_create(&o, out);
}
```

The first key seals; all of them open. To rotate, put a new key first and
keep the old one until `state_ttl_ms` has passed.

### URL mode

To send the user to a web page, for a sign-in at a third party or a payment,
ask with `kamak_call_request_input()` and the URL-mode parameters. The client
shows the URL and asks the user for consent; the result says only whether
the user accepted, so the server learns the outcome from its own web
application, and the handler checks there when it runs again:

```c
static kamak_status ask_to_sign_in(kamak_call *call)
{
    kamak_json_builder *b = kamak_call_builder(call);
    kamak_json_mut *params =
        kamak_json_mut_parse(b, KAMAK_STR("{\"mode\":\"url\",\"elicitationId\":\"signin-5f2c\","
                                      "\"url\":\"https://example.com/connect?session=5f2c\","
                                      "\"message\":\"Sign in to your calendar to continue.\"}"));
    kamak_status st = kamak_call_request_input(call, KAMAK_STR("signin"),
                                           KAMAK_STR(KAMAK_METHOD_ELICITATION_CREATE), params);
    return st != KAMAK_OK ? st : KAMAK_INPUT_REQUIRED;
}
```

### Sampling and roots (deprecated)

`sampling/createMessage` and `roots/list` work the same way through
`kamak_call_request_input()`. Both are deprecated protocol features: new
servers should call their LLM provider directly, and take directories as
tool parameters or resource URIs (see
[Operating libkamak](operations.md#deprecated-protocol-features)).

## Answering on the client

A client that can answer elicitations says so by setting `on_elicit`, which
declares the capability; `elicit_url` also declares URL mode. The callback
gets each input request and answers it:

```c
static kamak_status on_elicit(kamak_client_input *input, void *user)
{
    (void)user;
    const kamak_json *params = kamak_client_input_params(input);
    kamak_str mode = KAMAK_STR("");
    kamak_str message = KAMAK_STR("");
    if (kamak_json_get_string(kamak_json_obj_get(params, KAMAK_STR("mode")), &mode) != KAMAK_OK) {
        mode = KAMAK_STR("form"); /* the default */
    }
    if (kamak_json_get_string(kamak_json_obj_get(params, KAMAK_STR("message")), &message) != KAMAK_OK) {
        message = KAMAK_STR("");
    }
    if (!kamak_str_eq(mode, KAMAK_STR("form"))) {
        return kamak_client_input_respond(input, KAMAK_STR("{\"action\":\"decline\"}"));
    }
    /* A real client builds a form from params.requestedSchema and shows it. */
    printf("The server asks: %.*s [y/N] ", (int)message.len, message.ptr);
    fflush(stdout);
    int c = getchar();
    if (c == 'y' || c == 'Y') {
        return kamak_client_input_respond(
            input, KAMAK_STR("{\"action\":\"accept\",\"content\":{\"really\":true,\"ok\":true}}"));
    }
    return kamak_client_input_respond(input, KAMAK_STR("{\"action\":\"decline\"}"));
}

static kamak_status create_eliciting_client(kamak_client_transport *tr, kamak_client **out)
{
    kamak_client_options o = KAMAK_CLIENT_OPTIONS_INIT;
    o.info.name = KAMAK_STR("cli");
    o.info.version = KAMAK_STR("1.0.0");
    o.on_elicit = on_elicit; /* declares `elicitation` */
    return kamak_client_create(&o, tr, out);
}
```

Once every input request of a round is answered, the client retries the
request with the answers and the state; the application's `kamak_client_wait()`
or `on_done` sees only the final result. `kamak_client_input_key()` and
`kamak_client_input_request()` tell which request asked.

A user interface that cannot block in the callback answers later: return
`KAMAK_PENDING`, keep the handle, and call `kamak_client_input_respond()` (or
`kamak_client_input_fail()` to give up) from the thread that drives the client
when the user has decided. Meanwhile `kamak_client_wait()` returns
`KAMAK_PENDING` instead of blocking:

```c
static kamak_client_input *g_pending_input; /* the dialog's state, in a real program */

static kamak_status on_elicit_later(kamak_client_input *input, void *user)
{
    (void)user;
    g_pending_input = input; /* show a dialog; answer when the user clicks */
    return KAMAK_PENDING;
}

/* Called from the UI loop, on the client's thread. */
static void on_dialog_closed(bool accepted)
{
    kamak_client_input *input = g_pending_input;
    g_pending_input = NULL;
    if (input == NULL) {
        return;
    }
    kamak_status st = kamak_client_input_respond(
        input, accepted ? KAMAK_STR("{\"action\":\"accept\",\"content\":{\"ok\":true}}")
                        : KAMAK_STR("{\"action\":\"cancel\"}"));
    if (st == KAMAK_ERR_CANCELLED) {
        /* the request ended meanwhile (timeout, cancellation): nothing to do */
    }
}
```

A client without `on_elicit` does not declare the capability: a server
handler that needs it fails, and the request ends with the missing capability
error (`-32021`) instead of an input request. A round with
more input requests than `kamak_client_options.max_input_requests` fails the
request.
