/* SPDX-License-Identifier: Apache-2.0 */
/*
 * The loopback redirect helper (RFC 8252 §7.3), against a scripted browser
 * on another thread, and the system browser launcher.
 */
#if !defined(_WIN32) && !defined(_POSIX_C_SOURCE)
#  define _POSIX_C_SOURCE 200809L
#endif
#if defined(_WIN32)
#  ifndef WIN32_LEAN_AND_MEAN
#    define WIN32_LEAN_AND_MEAN
#  endif
#  include <winsock2.h>
#  include <ws2tcpip.h>
#endif

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "kamak/oauth.h"
#include "sys.h"
#include "utest.h"

#if defined(_WIN32)
typedef SOCKET tsock;
#  define TBAD INVALID_SOCKET
#  define TSHUT_WR SD_SEND
static void tclose(tsock s)
{
    closesocket(s);
}
#else
#  include <arpa/inet.h>
#  include <fcntl.h>
#  include <netinet/in.h>
#  include <signal.h>
#  include <sys/socket.h>
#  include <unistd.h>
typedef int tsock;
#  define TBAD (-1)
#  define TSHUT_WR SHUT_WR
static void tclose(tsock s)
{
    close(s);
}
#endif

static void sleep_ms(unsigned ms)
{
#if defined(_WIN32)
    Sleep(ms);
#else
    struct timespec ts = {(time_t)(ms / 1000u), (long)(ms % 1000u) * 1000000L};
    (void)nanosleep(&ts, NULL);
#endif
}

static uint16_t port_of(const char *redirect_uri)
{
    return (uint16_t)strtoul(redirect_uri + strlen("http://127.0.0.1:"), NULL, 10);
}

static tsock tconnect(uint16_t port)
{
    tsock s = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    if (s == TBAD) {
        return TBAD;
    }
    struct sockaddr_in a;
    memset(&a, 0, sizeof a);
    a.sin_family = AF_INET;
    a.sin_port = htons(port);
    a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    if (connect(s, (struct sockaddr *)&a, sizeof a) != 0) {
        tclose(s);
        return TBAD;
    }
    return s;
}

/* Sends one request and reads the answer until the server closes. Returns its status. */
static int request(uint16_t port, const char *req, char *resp, size_t cap)
{
    resp[0] = '\0';
    tsock s = tconnect(port);
    if (s == TBAD) {
        return -1;
    }
    (void)send(s, req, (int)strlen(req), 0);
    size_t len = 0;
    for (;;) {
        long n = (long)recv(s, resp + len, (int)(cap - 1 - len), 0);
        if (n <= 0) {
            break;
        }
        len += (size_t)n;
        if (len + 1 == cap) {
            break;
        }
    }
    resp[len] = '\0';
    tclose(s);
    int status = -1;
    return sscanf(resp, "HTTP/1.1 %d", &status) == 1 ? status : -1;
}

/* ---- A scripted browser ---------------------------------------------------------------- */

enum browser_mode {
    BROWSER_NONE,     /* the user never comes back */
    BROWSER_STRAYS,   /* stray requests first, then the redirect */
    BROWSER_REDIRECT, /* only the redirect */
    BROWSER_CANCEL,   /* the application gives up */
    BROWSER_FLOOD,    /* another local process holds every slot and the backlog first */
    BROWSER_HALF      /* the redirect, then a half-close before the answer */
};

#define FLOOD_CONNS 24 /* the 8 slots, and a full listen backlog */

typedef struct browser {
    enum browser_mode mode;
    kamak_oauth_loopback *lb;
    uint16_t port;
    const char *query; /* the redirect's query */
    int opened;
    kamak_status open_result;
    int status[6];
    char page[2048]; /* the redirect's answer */
    kamak__thread th;
    bool running;
} browser;

static browser g_br;

static void browse(void *arg)
{
    browser *b = arg;
    char req[1024];
    char resp[2048];
    if (b->mode == BROWSER_CANCEL) {
        sleep_ms(50);
        kamak_oauth_loopback_cancel(b->lb);
        return;
    }
    tsock idle = TBAD;
    if (b->mode == BROWSER_HALF) {
        tsock s = tconnect(b->port);
        (void)snprintf(req, sizeof req, "GET /callback?%s HTTP/1.1\r\nHost: 127.0.0.1:%u\r\n\r\n",
                       b->query, (unsigned)b->port);
        (void)send(s, req, (int)strlen(req), 0);
        (void)shutdown(s, TSHUT_WR); /* the request and the FIN arrive together */
        long n = (long)recv(s, b->page, (int)sizeof b->page - 1, 0);
        b->page[n > 0 ? n : 0] = '\0';
        tclose(s);
        return;
    }
    tsock flood[FLOOD_CONNS];
    size_t flooded = 0;
    if (b->mode == BROWSER_FLOOD) {
        for (; flooded < FLOOD_CONNS; flooded++) {
            flood[flooded] = tconnect(b->port); /* silent, never closed until the end */
            if (flood[flooded] == TBAD) {
                break;
            }
        }
        sleep_ms(50);
    }
    if (b->mode == BROWSER_STRAYS) {
        idle = tconnect(b->port); /* a speculative connection that never sends anything */
        (void)snprintf(req, sizeof req, "GET /favicon.ico HTTP/1.1\r\nHost: 127.0.0.1:%u\r\n\r\n",
                       (unsigned)b->port);
        b->status[0] = request(b->port, req, resp, sizeof resp);
        (void)snprintf(
            req, sizeof req,
            "GET /callback?code=forged&state=other HTTP/1.1\r\nHost: 127.0.0.1:%u\r\n\r\n",
            (unsigned)b->port);
        b->status[1] = request(b->port, req, resp, sizeof resp);
        (void)snprintf(req, sizeof req,
                       "GET /callback?%s HTTP/1.1\r\nHost: attacker.example:%u\r\n\r\n", b->query,
                       (unsigned)b->port);
        b->status[2] = request(b->port, req, resp, sizeof resp);
        (void)snprintf(
            req, sizeof req,
            "POST /callback?%s HTTP/1.1\r\nHost: 127.0.0.1:%u\r\nContent-Length: 0\r\n\r\n",
            b->query, (unsigned)b->port);
        b->status[3] = request(b->port, req, resp, sizeof resp);
        b->status[4] =
            request(b->port, "GET /callback HTTP/1.1\r\nHost\r\n\r\n", resp, sizeof resp);
    }
    (void)snprintf(req, sizeof req, "GET /callback?%s HTTP/1.1\r\nHost: 127.0.0.1:%u\r\n\r\n",
                   b->query, (unsigned)b->port);
    b->status[5] = request(b->port, req, b->page, sizeof b->page);
    if (idle != TBAD) {
        tclose(idle);
    }
    while (flooded > 0) {
        tclose(flood[--flooded]);
    }
}

static kamak_status open_url(void *user, const char *url)
{
    browser *b = user;
    b->opened++;
    if (strncmp(url, "https://as.example/authorize?", 29) != 0 || b->open_result != KAMAK_OK) {
        return b->open_result != KAMAK_OK ? b->open_result : KAMAK_ERR_PROTOCOL;
    }
    if (b->mode != BROWSER_NONE) {
        b->running = kamak__thread_create(&b->th, browse, b) == KAMAK_OK;
    }
    return KAMAK_OK;
}

static void browser_join(browser *b)
{
    if (b->running) {
        kamak__thread_join(&b->th);
        b->running = false;
    }
}

static kamak_oauth_loopback *make_loopback(uint32_t timeout_ms)
{
    memset(&g_br, 0, sizeof g_br);
    kamak_oauth_loopback_options o = KAMAK_OAUTH_LOOPBACK_OPTIONS_INIT;
    o.timeout_ms = timeout_ms;
    o.open_url = open_url;
    o.user = &g_br;
    kamak_oauth_loopback *lb = NULL;
    if (kamak_oauth_loopback_create(&o, &lb) != KAMAK_OK) {
        return NULL;
    }
    g_br.lb = lb;
    g_br.port = port_of(kamak_oauth_loopback_redirect_uri(lb));
    return lb;
}

/* ---- Tests ----------------------------------------------------------------------------- */

UTEST(oauth_loopback, options_are_validated)
{
    kamak_oauth_loopback *lb = NULL;
    EXPECT_EQ(KAMAK_ERR_INVALID_ARGUMENT, kamak_oauth_loopback_create(NULL, NULL));
    static const char *const bad_paths[] = {"",     "callback", "/a b",        "/a?x",
                                            "/a#x", "/a%20",    "/caf\xc3\xa9"};
    for (size_t i = 0; i < sizeof bad_paths / sizeof bad_paths[0]; i++) {
        kamak_oauth_loopback_options o = KAMAK_OAUTH_LOOPBACK_OPTIONS_INIT;
        o.path = bad_paths[i];
        EXPECT_EQ(KAMAK_ERR_INVALID_ARGUMENT, kamak_oauth_loopback_create(&o, &lb));
        EXPECT_TRUE(lb == NULL);
    }
    kamak_oauth_loopback_options o = KAMAK_OAUTH_LOOPBACK_OPTIONS_INIT;
    o.struct_size = 0;
    EXPECT_EQ(KAMAK_ERR_INVALID_ARGUMENT, kamak_oauth_loopback_create(&o, &lb));
    o.struct_size = (uint32_t)(sizeof o + 8); /* from a newer libkamak */
    EXPECT_EQ(KAMAK_ERR_UNSUPPORTED, kamak_oauth_loopback_create(&o, &lb));
    EXPECT_TRUE(lb == NULL);

    /* The defaults: a port the system chose, "/callback". */
    ASSERT_EQ(KAMAK_OK, kamak_oauth_loopback_create(NULL, &lb));
    const char *uri = kamak_oauth_loopback_redirect_uri(lb);
    EXPECT_EQ(0, strncmp(uri, "http://127.0.0.1:", 17));
    uint16_t port = port_of(uri);
    EXPECT_NE(0, port);
    char want[64];
    (void)snprintf(want, sizeof want, "http://127.0.0.1:%u/callback", (unsigned)port);
    EXPECT_STREQ(want, uri);

    /* What authorize refuses before showing anything. */
    char out[256];
    EXPECT_EQ(KAMAK_ERR_INVALID_ARGUMENT,
              kamak_oauth_loopback_authorize(lb, "https://as.example/a?state=s",
                                             "http://127.0.0.1:1/callback", out, sizeof out));
    EXPECT_EQ(KAMAK_ERR_INVALID_ARGUMENT,
              kamak_oauth_loopback_authorize(lb, "https://as.example/a?x=1", uri, out, sizeof out));
    EXPECT_EQ(
        KAMAK_ERR_INVALID_ARGUMENT,
        kamak_oauth_loopback_authorize(lb, "https://as.example/a?state=", uri, out, sizeof out));
    EXPECT_EQ(
        KAMAK_ERR_INVALID_ARGUMENT,
        kamak_oauth_loopback_authorize(lb, "https://as.example/a#?state=s", uri, out, sizeof out));
    EXPECT_EQ(KAMAK_ERR_INVALID_ARGUMENT,
              kamak_oauth_loopback_authorize(lb, "https://as.example/a?state=s", uri, NULL, 0));
    EXPECT_EQ(
        KAMAK_ERR_INVALID_ARGUMENT,
        kamak_oauth_loopback_authorize(NULL, "https://as.example/a?state=s", uri, out, sizeof out));
    kamak_oauth_loopback_destroy(lb);

    /* A fixed port and path; the port can be taken again once it is free, not before. */
    o = (kamak_oauth_loopback_options)KAMAK_OAUTH_LOOPBACK_OPTIONS_INIT;
    o.port = port;
    o.path = "/oauth/cb-1.x_~";
    ASSERT_EQ(KAMAK_OK, kamak_oauth_loopback_create(&o, &lb));
    (void)snprintf(want, sizeof want, "http://127.0.0.1:%u/oauth/cb-1.x_~", (unsigned)port);
    EXPECT_STREQ(want, kamak_oauth_loopback_redirect_uri(lb));
    kamak_oauth_loopback *second = NULL;
    EXPECT_EQ(KAMAK_ERR_IO, kamak_oauth_loopback_create(&o, &second));
    EXPECT_TRUE(second == NULL);
    kamak_oauth_loopback_destroy(lb);

    EXPECT_TRUE(kamak_oauth_loopback_redirect_uri(NULL) == NULL);
    kamak_oauth_loopback_cancel(NULL);
    kamak_oauth_loopback_destroy(NULL);
}

UTEST(oauth_loopback, captures_the_redirect)
{
    kamak_oauth_loopback *lb = make_loopback(10000);
    ASSERT_TRUE(lb != NULL);
    const char *uri = kamak_oauth_loopback_redirect_uri(lb);

    /*
     * Stray requests are refused and the wait goes on: another path, a forged
     * state, another Host (DNS rebinding), another method, a malformed head,
     * and an idle connection. The state matches after decoding.
     */
    g_br.mode = BROWSER_STRAYS;
    g_br.query = "code=abc&state=a%2bb%2f&iss=https%3A%2F%2Fas.example";
    char out[512];
    EXPECT_EQ(KAMAK_OK, kamak_oauth_loopback_authorize(
                            lb, "https://as.example/authorize?client_id=c&state=a%2Bb%2F&x=1", uri,
                            out, sizeof out));
    browser_join(&g_br);
    EXPECT_EQ(1, g_br.opened);
    EXPECT_EQ(404, g_br.status[0]);
    EXPECT_EQ(400, g_br.status[1]);
    EXPECT_EQ(400, g_br.status[2]);
    EXPECT_EQ(405, g_br.status[3]);
    EXPECT_EQ(400, g_br.status[4]);
    EXPECT_EQ(200, g_br.status[5]);
    char want[512];
    (void)snprintf(want, sizeof want, "%s?%s", uri, g_br.query);
    EXPECT_STREQ(want, out);
    EXPECT_TRUE(strstr(g_br.page, "Content-Type: text/html; charset=utf-8\r\n") != NULL);
    EXPECT_TRUE(strstr(g_br.page, "Cache-Control: no-store\r\n") != NULL);
    EXPECT_TRUE(strstr(g_br.page, "Referrer-Policy: no-referrer\r\n") != NULL);
    EXPECT_TRUE(strstr(g_br.page, "Authorization complete") != NULL);

    /* The same helper, again: a denial is passed on for the OAuth client to report. */
    g_br.mode = BROWSER_REDIRECT;
    g_br.query = "error=access_denied&state=s2";
    EXPECT_EQ(KAMAK_OK, kamak_oauth_loopback_authorize(lb, "https://as.example/authorize?state=s2",
                                                       uri, out, sizeof out));
    browser_join(&g_br);
    (void)snprintf(want, sizeof want, "%s?%s", uri, g_br.query);
    EXPECT_STREQ(want, out);
    EXPECT_TRUE(strstr(g_br.page, "not granted") != NULL);

    /* A redirect URL longer than the buffer. */
    g_br.query = "code=abc&state=s3";
    EXPECT_EQ(KAMAK_ERR_BUFFER_TOO_SMALL,
              kamak_oauth_loopback_authorize(lb, "https://as.example/authorize?state=s3", uri, out,
                                             strlen(uri) + 4));
    browser_join(&g_br);
    EXPECT_EQ(500, g_br.status[5]);
    EXPECT_STREQ("", out);
    kamak_oauth_loopback_destroy(lb);
}

UTEST(oauth_loopback, outlasts_a_local_flood)
{
    /*
     * Silent connections fill every slot and the backlog before the browser
     * connects; each slot would hold for 10 s. The redirect still arrives well
     * within the 5 s wait, because new connections replace silent ones.
     */
    kamak_oauth_loopback *lb = make_loopback(5000);
    ASSERT_TRUE(lb != NULL);
    const char *uri = kamak_oauth_loopback_redirect_uri(lb);
    g_br.mode = BROWSER_FLOOD;
    g_br.query = "code=abc&state=f1";
    char out[512];
    uint64_t t0 = kamak__mono_ms();
    EXPECT_EQ(KAMAK_OK, kamak_oauth_loopback_authorize(lb, "https://as.example/authorize?state=f1",
                                                       uri, out, sizeof out));
    browser_join(&g_br);
    EXPECT_EQ(200, g_br.status[5]);
    EXPECT_LT(kamak__mono_ms() - t0, (uint64_t)4000);

    /* A client that half-closes right after its request is still answered. */
    g_br.mode = BROWSER_HALF;
    g_br.query = "code=abc&state=h1";
    EXPECT_EQ(KAMAK_OK, kamak_oauth_loopback_authorize(lb, "https://as.example/authorize?state=h1",
                                                       uri, out, sizeof out));
    browser_join(&g_br);
    char want[512];
    (void)snprintf(want, sizeof want, "%s?%s", uri, g_br.query);
    EXPECT_STREQ(want, out);
    EXPECT_TRUE(strncmp(g_br.page, "HTTP/1.1 200", 12) == 0);
    kamak_oauth_loopback_destroy(lb);
}

UTEST(oauth_loopback, times_out_and_cancels)
{
    kamak_oauth_loopback *lb = make_loopback(200);
    ASSERT_TRUE(lb != NULL);
    const char *uri = kamak_oauth_loopback_redirect_uri(lb);
    const char *url = "https://as.example/authorize?state=s";
    char out[256];

    /* Nobody comes back. */
    uint64_t t0 = kamak__mono_ms();
    EXPECT_EQ(KAMAK_ERR_TIMEOUT, kamak_oauth_loopback_authorize(lb, url, uri, out, sizeof out));
    EXPECT_GE(kamak__mono_ms() - t0, (uint64_t)190);
    EXPECT_EQ(1, g_br.opened);

    /* Cancelled before the wait: the URL is not shown, and the next wait is not cancelled. */
    kamak_oauth_loopback_cancel(lb);
    EXPECT_EQ(KAMAK_ERR_CANCELLED, kamak_oauth_loopback_authorize(lb, url, uri, out, sizeof out));
    EXPECT_EQ(1, g_br.opened);
    EXPECT_EQ(KAMAK_ERR_TIMEOUT, kamak_oauth_loopback_authorize(lb, url, uri, out, sizeof out));
    EXPECT_EQ(2, g_br.opened);

    /* Cancelled from another thread during the wait, well before the timeout. */
    kamak_oauth_loopback_destroy(lb);
    lb = make_loopback(60000);
    ASSERT_TRUE(lb != NULL);
    uri = kamak_oauth_loopback_redirect_uri(lb);
    g_br.mode = BROWSER_CANCEL;
    t0 = kamak__mono_ms();
    EXPECT_EQ(KAMAK_ERR_CANCELLED, kamak_oauth_loopback_authorize(lb, url, uri, out, sizeof out));
    browser_join(&g_br);
    EXPECT_LT(kamak__mono_ms() - t0, (uint64_t)30000);

    /* The URL could not be shown: its status is returned. */
    g_br.mode = BROWSER_NONE;
    g_br.open_result = KAMAK_ERR_UNSUPPORTED;
    EXPECT_EQ(KAMAK_ERR_UNSUPPORTED, kamak_oauth_loopback_authorize(lb, url, uri, out, sizeof out));
    kamak_oauth_loopback_destroy(lb);
}

#if defined(__linux__)
#  include <errno.h>
#  include <sys/resource.h>
#  include <sys/wait.h>

/*
 * Out of descriptors, accept fails and leaves the connection queued, so the
 * listener stays readable: the wait ends with KAMAK_ERR_IO instead of polling
 * it again until the timeout. Run in a child, whose descriptors can be used up.
 */
UTEST(oauth_loopback, ends_when_accept_keeps_failing)
{
    kamak_oauth_loopback *lb = make_loopback(5000);
    ASSERT_TRUE(lb != NULL);
    const char *uri = kamak_oauth_loopback_redirect_uri(lb);
    uint64_t t0 = kamak__mono_ms();
    pid_t pid = fork();
    ASSERT_NE(-1, (int)pid);
    if (pid == 0) {
        struct rlimit rl;
        if (getrlimit(RLIMIT_NOFILE, &rl) != 0) {
            _exit(2);
        }
        rl.rlim_cur = rl.rlim_cur < 256 ? rl.rlim_cur : 256;
        if (setrlimit(RLIMIT_NOFILE, &rl) != 0) {
            _exit(3);
        }
        while (dup(0) >= 0) {
        }
        if (errno != EMFILE) {
            _exit(4);
        }
        char out[256];
        kamak_status st = kamak_oauth_loopback_authorize(lb, "https://as.example/authorize?state=s",
                                                         uri, out, sizeof out);
        _exit(st == KAMAK_ERR_IO ? 0 : st == KAMAK_ERR_TIMEOUT ? 5 : 6);
    }
    sleep_ms(100);
    tsock s = tconnect(g_br.port); /* queued; the child cannot accept it */
    EXPECT_TRUE(s != TBAD);
    int status = 0;
    EXPECT_EQ((int)pid, (int)waitpid(pid, &status, 0));
    EXPECT_TRUE(WIFEXITED(status));
    EXPECT_EQ(0, WEXITSTATUS(status));
    EXPECT_LT(kamak__mono_ms() - t0, (uint64_t)4000);
    if (s != TBAD) {
        tclose(s);
    }
    kamak_oauth_loopback_destroy(lb);
}
#endif

UTEST(oauth_loopback, opens_only_web_urls)
{
    static const char *const bad[] = {
        "file:///etc/passwd",      "javascript:alert(1)",
        "ftp://a.example/",        "https://",
        "https://a.example/ b",    "https://a.example/\n",
        "https://a.example/\"x\"", "https://a.example/caf\xc3\xa9",
        "-https://a.example/",     "mailto:a@example.com",
        "https://a.example/a|b",   "https://a.example/<x>",
        "https://a.example/a\\b",  "https://a.example/`id`",
        "https://a.example/{x}",   "https://a.example/a^b",
    };
    EXPECT_EQ(KAMAK_ERR_INVALID_ARGUMENT, kamak_oauth_open_browser(NULL));
    for (size_t i = 0; i < sizeof bad / sizeof bad[0]; i++) {
        EXPECT_EQ(KAMAK_ERR_INVALID_ARGUMENT, kamak_oauth_open_browser(bad[i]));
    }
}

#if !defined(_WIN32) && !defined(__APPLE__)
/* xdg-open, replaced by a script that records its argument. */
UTEST(oauth_loopback, launches_xdg_open)
{
    char dir[] = "/tmp/mcp-xdg-XXXXXX";
    ASSERT_TRUE(mkdtemp(dir) != NULL);
    char script[64];
    char opened[64];
    char tmp[64];
    (void)snprintf(script, sizeof script, "%s/xdg-open", dir);
    (void)snprintf(opened, sizeof opened, "%s/opened", dir);
    (void)snprintf(tmp, sizeof tmp, "%s/opened.tmp", dir);
    int fd = open(script, O_WRONLY | O_CREAT | O_EXCL, 0700);
    ASSERT_GE(fd, 0);
    FILE *f = fdopen(fd, "w");
    ASSERT_TRUE(f != NULL);
    (void)fprintf(f, "#!/bin/sh\nprintf '%%s' \"$1\" > '%s' && mv '%s' '%s'\n", tmp, tmp, opened);
    (void)fclose(f);

    const char *old = getenv("PATH");
    char *saved = old != NULL ? strdup(old) : NULL;
    char path[128];
    (void)snprintf(path, sizeof path, "%s:/usr/bin:/bin", dir);
    ASSERT_EQ(0, setenv("PATH", path, 1));
    const char *url = "https://as.example/authorize?a=1&b=$(id);c='x'&d=%22";
    EXPECT_EQ(KAMAK_OK, kamak_oauth_open_browser(url));
    char got[256] = "";
    for (int i = 0; i < 500 && got[0] == '\0'; i++) { /* it runs in the background */
        f = fopen(opened, "r");
        if (f != NULL) {
            size_t n = fread(got, 1, sizeof got - 1, f);
            got[n] = '\0';
            (void)fclose(f);
        } else {
            sleep_ms(10);
        }
    }
    EXPECT_STREQ(url, got);

    /* No xdg-open on PATH, also when the application ignores SIGCHLD (no exit status). */
    (void)snprintf(path, sizeof path, "%s/none", dir);
    ASSERT_EQ(0, setenv("PATH", path, 1));
    EXPECT_EQ(KAMAK_ERR_UNSUPPORTED, kamak_oauth_open_browser(url));
    void (*prev)(int) = signal(SIGCHLD, SIG_IGN);
    EXPECT_EQ(KAMAK_ERR_UNSUPPORTED, kamak_oauth_open_browser(url));
    (void)signal(SIGCHLD, prev);

    if (saved != NULL) {
        (void)setenv("PATH", saved, 1);
        free(saved);
    } else {
        (void)unsetenv("PATH");
    }
    (void)unlink(opened);
    (void)unlink(script);
    (void)rmdir(dir);
}
#endif
