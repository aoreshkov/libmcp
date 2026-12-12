# Authorization

MCP authorization is OAuth 2.1, and applies to Streamable HTTP. The MCP
server is a **resource server**: it accepts requests that carry a bearer
access token and checks the token. The tokens come from an **authorization
server** (an identity provider such as Keycloak, Auth0 or Entra ID), which
the MCP server names in a metadata document. The MCP client is an **OAuth
client**: when the server refuses a request, it discovers the authorization
server, sends the user there to sign in, and gets a token.

Over stdio there is no such protocol: a server takes its credentials from
its environment or configuration.

## Protecting a server

Set `kamak_http_options.auth`. Every request must then carry
`Authorization: Bearer <token>`, and libkamak answers the ones that do not
(with `401` and a challenge that tells the client where to authorize). It
also serves the Protected Resource Metadata document (RFC 9728) at
`/.well-known/oauth-protected-resource/mcp`.

Checking the token itself is the application's: the signature and issuer of
a JWT, or a call to the authorization server's introspection endpoint. It
happens in the `verify` callback, which reports what the token grants:

```c
/* What the application's JWT library returns (not part of libkamak). */
typedef struct app_claims {
    char sub[128];
    char aud[256];
    char scope[512];
    long long exp;
} app_claims;
/* 0: signature valid and issued by a trusted issuer; claims filled in. */
int app_jwt_verify(const char *token, size_t len, app_claims *claims);

static kamak_status verify_token(void *user, kamak_str token, kamak_auth_grant *grant)
{
    (void)user;
    app_claims claims;
    if (app_jwt_verify(token.ptr, token.len, &claims) != 0) {
        return KAMAK_ERR_UNAUTHORIZED; /* 401 invalid_token */
    }
    kamak_status st = kamak_auth_grant_set_subject(grant, kamak_str_from_cstr(claims.sub));
    if (st == KAMAK_OK) {
        st = kamak_auth_grant_add_audience(grant, kamak_str_from_cstr(claims.aud));
    }
    if (st == KAMAK_OK) {
        st = kamak_auth_grant_add_scopes(grant, kamak_str_from_cstr(claims.scope));
    }
    kamak_auth_grant_set_expiry(grant, (int64_t)claims.exp);
    return st;
}
```

Report the audience and the expiry as the token states them: libkamak itself
rejects a token whose audiences do not include this server, or that has
expired, so a mistake in the callback cannot let such a token through.
Return `KAMAK_ERR_IO` or `KAMAK_ERR_TIMEOUT` when the token cannot be checked
right now (the introspection endpoint is down): the client then gets `503`
rather than being told its token is bad.

The configuration names the server and its authorization servers:

```c
static kamak_status serve_protected(kamak_server *srv)
{
    static const kamak_str issuers[] = {KAMAK_STR_INIT("https://auth.example.com")};
    static const kamak_str supported[] = {KAMAK_STR_INIT("files:read"), KAMAK_STR_INIT("files:write")};
    static const kamak_str required[] = {KAMAK_STR_INIT("files:read")};
    kamak_auth_resource_options auth = KAMAK_AUTH_RESOURCE_OPTIONS_INIT;
    auth.resource = KAMAK_STR("https://mcp.example.com/mcp"); /* as clients reach it */
    auth.authorization_servers = issuers;
    auth.authorization_server_count = 1;
    auth.scopes_supported = supported; /* advertised in the metadata */
    auth.scopes_supported_count = 2;
    auth.required_scopes = required; /* needed for every request */
    auth.required_scope_count = 1;
    auth.resource_name = KAMAK_STR("Files");
    auth.verify = verify_token;

    static const kamak_str hosts[] = {KAMAK_STR_INIT("mcp.example.com")};
    kamak_http_options http = KAMAK_HTTP_OPTIONS_INIT;
    http.auth = &auth; /* copied, with everything it points to */
    http.allowed_hosts = hosts;
    http.allowed_host_count = 1;
    kamak_http_server_options ho = KAMAK_HTTP_SERVER_OPTIONS_INIT;
    ho.port = 3001;
    ho.http = &http;
    return kamak_http_serve(srv, &ho);
}
```

`resource` is the URL clients use, which behind a proxy is the proxy's
public URL, not the server's local address. Tokens are accepted only if they
were issued for it (or for one of `audiences`, when set).

### Scopes per operation

`required_scopes` apply to every request. An operation that needs more,
such as a tool that writes, says so through `operation_scopes`; a token
without those scopes gets `403` with `insufficient_scope`, and the client
can ask the user for more:

```c
static kamak_status scopes_for(void *user, kamak_str method, kamak_str name, const kamak_str **scopes,
                             size_t *count)
{
    (void)user;
    static const kamak_str write[] = {KAMAK_STR_INIT("files:write")};
    *scopes = NULL;
    *count = 0;
    if (kamak_str_eq(method, KAMAK_STR(KAMAK_METHOD_TOOLS_CALL)) &&
        (kamak_str_eq(name, KAMAK_STR("write_file")) || kamak_str_eq(name, KAMAK_STR("delete_file")))) {
        *scopes = write;
        *count = 1;
    }
    return KAMAK_OK;
}
```

Set it as `auth.operation_scopes`. A handler can also look at the caller's
scopes itself with `kamak_call_has_scope()`, and at who the caller is with
`kamak_call_principal()`.

The token's subject becomes the request's principal. Sessions, sealed
`requestState` and tasks are bound to it, so one user cannot continue
another's. With tokens from several authorization servers, make the subject
unique across them, for example the issuer, a space, and `sub`.

The token itself never reaches handlers. A server that calls other APIs for
the user gets its own tokens for them; it must not pass on the client's.

With the [embedded adapter](transports.md#embedding-the-http-adapter),
route `GET` requests for `kamak_http_endpoint_metadata_path()` to
`kamak_http_endpoint_metadata()`.

## Authorizing a client

The HTTP client transport authorizes when the server asks for it, if it is
given an `kamak_oauth_client` (built with libcurl). A desktop or command-line
application uses the loopback helper, which receives the authorization
server's redirect on `127.0.0.1` and opens the system browser:

```c
static kamak_status connect_with_oauth(const char *url, kamak_oauth_loopback **lb_out,
                                     kamak_oauth_client **oc_out, kamak_client_transport *tr)
{
    /* Listens on a free port until destroyed, so the redirect URI stays the same. */
    kamak_status st = kamak_oauth_loopback_create(NULL, lb_out);
    if (st != KAMAK_OK) {
        return st;
    }
    kamak_oauth_client_options oo = KAMAK_OAUTH_CLIENT_OPTIONS_INIT;
    oo.redirect_uri = kamak_oauth_loopback_redirect_uri(*lb_out);
    oo.authorize = kamak_oauth_loopback_authorize; /* opens the browser, waits for the redirect */
    oo.user = *lb_out;
    oo.client_name = "My MCP Host";
    oo.offline_access = true; /* ask for a refresh token */
    st = kamak_oauth_client_create(&oo, oc_out);
    if (st != KAMAK_OK) {
        return st; /* KAMAK_ERR_UNSUPPORTED without libcurl */
    }
    kamak_http_client_options ho = KAMAK_HTTP_CLIENT_OPTIONS_INIT;
    ho.url = url;
    ho.oauth = *oc_out; /* not owned: destroy it after the client */
    *tr = (kamak_client_transport)KAMAK_CLIENT_TRANSPORT_INIT;
    return kamak_http_client_transport_create(&ho, tr);
}
```

When a request is refused with `401`, the transport:

1. fetches the server's Protected Resource Metadata and the authorization
   server's metadata, and checks that they belong together;
2. finds or gets a client identity at that authorization server (see
   below);
3. runs the authorization code flow with PKCE: `authorize` shows the
   authorization page and waits for the redirect;
4. exchanges the code for tokens, and sends the request again with the
   access token.

Later `401`s try the refresh token first. A `403` with `insufficient_scope`
asks the user again for the larger set of scopes (step-up authorization). The
user is asked at most once per request.

Tokens are sent only to `https` servers, or `http` on a loopback address,
and the authorization server's endpoints must be `https`. Request timeouts
should leave the user time to sign in (minutes, not seconds).

The flow runs inside `kamak_client_poll()` and blocks it until the user is
done. An application that must stay responsive authorizes first, on a
worker thread, with `kamak_oauth_client_authorize()`, then connects.

### The client's identity

An authorization server knows its clients. libkamak finds an identity for each
authorization server in this order:

1. **Pre-registered credentials** for that issuer, given as
   `credentials` (`kamak_oauth_credentials`: issuer, client id, optional
   secret).
2. A **Client ID Metadata Document**: an HTTPS URL that the application
   publishes, which describes it and serves as its client id
   (`client_metadata_url`), for authorization servers that support it. This
   is the preferred way for applications that talk to many servers.
3. **Dynamic Client Registration** (RFC 7591), a deprecated feature kept for
   authorization servers without metadata document support.
   `no_dynamic_registration` turns it off. A registration is reported through
   `save_registration`; give it back next time with
   `kamak_oauth_client_set_registration()`, or the client registers again.

### Keeping tokens across runs

libkamak writes nothing to disk. To spare the user a sign-in on every start,
save what `save_tokens` reports, and give it back to the next OAuth client:

```c
/* The application's secure storage, such as the system keychain (not part of libkamak). */
void app_keychain_store(const char *server_url, const kamak_oauth_tokens *tokens);
void app_keychain_forget(const char *server_url);

static void save_tokens(void *user, const kamak_oauth_tokens *t)
{
    (void)user;
    if (t->access_token == NULL && t->refresh_token == NULL) {
        app_keychain_forget(t->server_url); /* the tokens were dropped */
    } else {
        app_keychain_store(t->server_url, t); /* copy what you need: valid during the call only */
    }
}

/* On the next start, with the strings read back from storage. */
static kamak_status restore_tokens(kamak_oauth_client *oc, const char *server_url, const char *resource,
                                 const char *issuer, const char *access, const char *refresh)
{
    kamak_oauth_tokens t = KAMAK_OAUTH_TOKENS_INIT;
    t.server_url = server_url; /* exactly as given to the transport */
    t.resource = resource;
    t.issuer = issuer;
    t.access_token = access;
    t.refresh_token = refresh;
    return kamak_oauth_client_set_tokens(oc, &t); /* copied */
}
```

Set `save_tokens` in `kamak_oauth_client_options`. Access tokens, refresh
tokens and client secrets are credentials: store them where only the user can
read them.

### Other settings

- `require_iss` refuses authorization servers that do not support RFC 9207,
  which protects against mix-up attacks when a client talks to several
  authorization servers. `iss` is always checked when it is sent.
- `log` receives a reason, in English, whenever an authorization fails.
- `ca_file`, `timeout_ms` and `configure` set up the HTTPS requests of the
  flow, as for the transport.
- `kamak_oauth_loopback_options` sets a fixed port or path, a timeout, and an
  `open_url` callback for applications that show the URL themselves (a
  headless machine prints it instead of opening a browser).
  `kamak_oauth_loopback_cancel()` ends a wait from another thread, when the user
  gives up.

The OAuth client is not thread-safe. It may serve several transports on the
same thread, and keeps tokens per server URL.
