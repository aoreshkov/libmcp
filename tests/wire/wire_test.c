/* SPDX-License-Identifier: Apache-2.0 */
/*
 * Golden wire tests for a stdio server.
 *
 *   kamak_wire_test --server PATH --schema spec/2026-07-28/schema.json tests/wire/2026-07-28.cases
 *
 * Starts the server, writes each case's messages to its standard input, and
 * checks every message it writes back:
 *   1. it validates against the schema as a JSONRPCMessage, and as each
 *      definition the case names ("result:DEF" checks the result member);
 *   2. it matches the expected JSON exactly: same members, same array items,
 *      same types (1 and 1.0 differ), same values.
 * After the last case the server's input is closed; it must then exit with
 * status 0 and write nothing more.
 *
 * A case file is read line by line:
 *   # ...          a comment (also blank lines)
 *   case NAME      starts a case
 *   send LINE      writes LINE as one message, as it stands
 *   expect [DEF]   the next message the server writes; the expected JSON is on
 *                  the lines that follow, up to a blank line or the next
 *                  directive
 * In expected JSON, the string "<any>" matches any value and
 * "<capture:NAME>" matches any value and stores it. "<ref:NAME>" stands for a
 * stored value, both in expected JSON and, quotes included, in sent lines.
 *
 * The harness frames lines and compares JSON itself, with a separate yyjson
 * build: it shares no code with the library it tests.
 * Exit status: 0 every case passed, 1 a case failed, 2 usage or case file error.
 */
#if !defined(_WIN32) && !defined(_POSIX_C_SOURCE)
// NOLINTNEXTLINE(bugprone-reserved-identifier,cert-dcl37-c,cert-dcl51-cpp)
#  define _POSIX_C_SOURCE 200809L
#endif
#include <stdarg.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "schema_check.h"
#include "yyjson.h"

#if defined(_WIN32)
#  ifndef WIN32_LEAN_AND_MEAN
#    define WIN32_LEAN_AND_MEAN
#  endif
#  include <windows.h>
#else
#  include <errno.h>
#  include <fcntl.h>
#  include <poll.h>
#  include <signal.h>
#  include <spawn.h>
#  include <sys/types.h>
#  include <sys/wait.h>
#  include <time.h>
#  include <unistd.h>
#  if defined(__APPLE__)
#    include <crt_externs.h>
#    define WIRE_ENVIRON (*_NSGetEnviron())
#  else
extern char **environ;
#    define WIRE_ENVIRON environ
#  endif
#endif

#if (defined(__GNUC__) || defined(__clang__)) && !defined(_WIN32)
#  define PRINTF_LIKE(f, a) __attribute__((format(printf, f, a)))
#else
#  define PRINTF_LIKE(f, a)
#endif

enum { TIMEOUT_MS = 30000, SHOWN_CAP = 120 };

static void *xmalloc(size_t n)
{
    void *p = malloc(n ? n : 1);
    if (p == NULL) {
        (void)fputs("out of memory\n", stderr);
        exit(2);
    }
    return p;
}

static void *xrealloc(void *p, size_t n)
{
    void *q = realloc(p, n ? n : 1);
    if (q == NULL) {
        (void)fputs("out of memory\n", stderr);
        exit(2);
    }
    return q;
}

static char *xstrndup(const char *s, size_t n)
{
    char *d = xmalloc(n + 1);
    memcpy(d, s, n);
    d[n] = '\0';
    return d;
}

/* ------------------------------------------------------------------------- */
/* Growable text                                                             */
/* ------------------------------------------------------------------------- */

typedef struct {
    char *s;
    size_t len;
    size_t cap;
} text;

static void text_add(text *t, const char *s, size_t n)
{
    if (t->len + n + 1 > t->cap) {
        size_t cap = t->cap ? t->cap : 256;
        while (cap < t->len + n + 1) {
            cap *= 2;
        }
        t->s = xrealloc(t->s, cap);
        t->cap = cap;
    }
    memcpy(t->s + t->len, s, n);
    t->len += n;
    t->s[t->len] = '\0';
}

static void text_addf(text *t, const char *fmt, ...) PRINTF_LIKE(2, 3);

static void text_addf(text *t, const char *fmt, ...)
{
    char buf[1024];
    va_list ap;
    va_start(ap, fmt);
    int n = vsnprintf(buf, sizeof buf, fmt, ap);
    va_end(ap);
    if (n > 0) {
        text_add(t, buf, (size_t)n < sizeof buf ? (size_t)n : sizeof buf - 1);
    }
}

static void text_free(text *t)
{
    free(t->s);
    memset(t, 0, sizeof *t);
}

/* ------------------------------------------------------------------------- */
/* Case files                                                                */
/* ------------------------------------------------------------------------- */

typedef struct {
    int line;
    char **defs;
    size_t ndefs;
    yyjson_doc *doc;
} expectation;

typedef struct {
    char *name;
    int line;
    char **sends;
    size_t nsends;
    expectation *expects;
    size_t nexpects;
} wire_case;

typedef struct {
    wire_case *items;
    size_t count;
} case_list;

static bool starts_with_word(const char *line, size_t n, const char *word)
{
    size_t w = strlen(word);
    return n >= w && memcmp(line, word, w) == 0 && (n == w || line[w] == ' ');
}

static bool ends_json_block(const char *line, size_t n)
{
    unsigned char c = n ? (unsigned char)line[0] : '\0';
    return n == 0 || c == '#' || (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z');
}

static void split_defs(expectation *e, const char *s, size_t n)
{
    size_t i = 0;
    while (i < n) {
        while (i < n && s[i] == ' ') {
            i++;
        }
        size_t start = i;
        while (i < n && s[i] != ' ') {
            i++;
        }
        if (i > start) {
            e->defs = (char **)xrealloc((void *)e->defs, (e->ndefs + 1) * sizeof *e->defs);
            e->defs[e->ndefs++] = xstrndup(s + start, i - start);
        }
    }
}

static void free_cases(case_list *cl)
{
    for (size_t i = 0; i < cl->count; i++) {
        wire_case *c = &cl->items[i];
        for (size_t j = 0; j < c->nsends; j++) {
            free(c->sends[j]);
        }
        for (size_t j = 0; j < c->nexpects; j++) {
            for (size_t k = 0; k < c->expects[j].ndefs; k++) {
                free(c->expects[j].defs[k]);
            }
            free((void *)c->expects[j].defs);
            yyjson_doc_free(c->expects[j].doc);
        }
        free(c->name);
        free((void *)c->sends);
        free(c->expects);
    }
    free(cl->items);
    memset(cl, 0, sizeof *cl);
}

/* Splits text into lines in place, dropping a trailing "\r" from each. */
typedef struct {
    char *p;
    char *end;
    int no;
} line_reader;

static bool next_line(line_reader *r, char **line, size_t *n)
{
    if (r->p >= r->end) {
        return false;
    }
    char *s = r->p;
    char *nl = memchr(s, '\n', (size_t)(r->end - s));
    char *e = nl ? nl : r->end;
    r->p = nl ? nl + 1 : r->end;
    r->no++;
    if (e > s && e[-1] == '\r') {
        e--;
    }
    *line = s;
    *n = (size_t)(e - s);
    return true;
}

static bool load_error(const char *path, int line, const char *msg, const char *detail)
{
    (void)fprintf(stderr, "ERROR %s:%d: %s%s%s\n", path, line, msg, detail ? ": " : "",
                  detail ? detail : "");
    return false;
}

static bool check_defs(const char *path, const expectation *e, const schema_check *sc)
{
    for (size_t i = 0; i < e->ndefs; i++) {
        const char *d = e->defs[i];
        if (strncmp(d, "result:", 7) == 0) {
            d += 7;
        }
        if (!schema_check_has_def(sc, d)) {
            return load_error(path, e->line, "no such definition in the schema", d);
        }
    }
    return true;
}

static bool load_cases(const char *path, const schema_check *sc, case_list *out)
{
    size_t size;
    char *buf = schema_check_read_file(path, &size);
    if (buf == NULL) {
        (void)fprintf(stderr, "ERROR %s: cannot read the file\n", path);
        return false;
    }
    bool ok = true;
    line_reader r = {buf, buf + size, 0};
    char *line;
    size_t n;
    bool have = next_line(&r, &line, &n);
    while (ok && have) {
        wire_case *c = out->count ? &out->items[out->count - 1] : NULL;
        if (n == 0 || line[0] == '#') {
            have = next_line(&r, &line, &n);
        } else if (starts_with_word(line, n, "case")) {
            if (n <= 5) {
                ok = load_error(path, r.no, "a case needs a name", NULL);
                break;
            }
            out->items = xrealloc(out->items, (out->count + 1) * sizeof *out->items);
            c = &out->items[out->count++];
            memset(c, 0, sizeof *c);
            c->name = xstrndup(line + 5, n - 5);
            c->line = r.no;
            have = next_line(&r, &line, &n);
        } else if (starts_with_word(line, n, "send")) {
            if (c == NULL || n <= 5) {
                ok = load_error(path, r.no, c ? "nothing to send" : "send before the first case",
                                NULL);
                break;
            }
            c->sends = (char **)xrealloc((void *)c->sends, (c->nsends + 1) * sizeof *c->sends);
            c->sends[c->nsends++] = xstrndup(line + 5, n - 5);
            have = next_line(&r, &line, &n);
        } else if (starts_with_word(line, n, "expect")) {
            if (c == NULL) {
                ok = load_error(path, r.no, "expect before the first case", NULL);
                break;
            }
            c->expects = xrealloc(c->expects, (c->nexpects + 1) * sizeof *c->expects);
            expectation *e = &c->expects[c->nexpects++];
            memset(e, 0, sizeof *e);
            e->line = r.no;
            split_defs(e, line + 6, n - 6);
            text json = {0};
            while ((have = next_line(&r, &line, &n)) && !ends_json_block(line, n)) {
                text_add(&json, line, n);
                text_add(&json, "\n", 1);
            }
            if (json.len == 0) {
                ok = load_error(path, e->line, "expect needs the expected JSON on the next lines",
                                NULL);
            } else {
                yyjson_read_err err;
                e->doc = yyjson_read_opts(json.s, json.len, 0, NULL, &err);
                if (e->doc == NULL) {
                    ok = load_error(path, e->line, "invalid expected JSON", err.msg);
                } else {
                    ok = check_defs(path, e, sc);
                }
            }
            text_free(&json);
        } else {
            ok = load_error(path, r.no, "expected case, send, expect or a comment", NULL);
        }
    }
    if (ok && out->count == 0) {
        ok = load_error(path, 1, "no cases", NULL);
    }
    free(buf);
    return ok;
}

/* ------------------------------------------------------------------------- */
/* Captured values                                                           */
/* ------------------------------------------------------------------------- */

typedef struct {
    char **names;
    char **values; /* JSON text */
    size_t count;
} captures;

static const char *capture_get(const captures *cs, const char *name, size_t n)
{
    for (size_t i = 0; i < cs->count; i++) {
        if (strlen(cs->names[i]) == n && memcmp(cs->names[i], name, n) == 0) {
            return cs->values[i];
        }
    }
    return NULL;
}

static void capture_set(captures *cs, const char *name, size_t n, yyjson_val *v)
{
    char *json = yyjson_val_write(v, 0, NULL);
    if (json == NULL) {
        (void)fputs("out of memory\n", stderr);
        exit(2);
    }
    for (size_t i = 0; i < cs->count; i++) {
        if (strlen(cs->names[i]) == n && memcmp(cs->names[i], name, n) == 0) {
            free(cs->values[i]);
            cs->values[i] = json;
            return;
        }
    }
    cs->names = (char **)xrealloc((void *)cs->names, (cs->count + 1) * sizeof *cs->names);
    cs->values = (char **)xrealloc((void *)cs->values, (cs->count + 1) * sizeof *cs->values);
    cs->names[cs->count] = xstrndup(name, n);
    cs->values[cs->count++] = json;
}

static void captures_free(captures *cs)
{
    for (size_t i = 0; i < cs->count; i++) {
        free(cs->names[i]);
        free(cs->values[i]);
    }
    free((void *)cs->names);
    free((void *)cs->values);
    memset(cs, 0, sizeof *cs);
}

/* Replaces each "<ref:NAME>", quotes included, with the stored JSON. */
static bool substitute(const char *line, const captures *cs, text *out, text *problems)
{
    static const char open[] = "\"<ref:";
    const char *p = line;
    for (;;) {
        const char *at = strstr(p, open);
        if (at == NULL) {
            text_add(out, p, strlen(p));
            return true;
        }
        const char *name = at + sizeof open - 1;
        const char *close = strstr(name, ">\"");
        const char *value = close ? capture_get(cs, name, (size_t)(close - name)) : NULL;
        if (value == NULL) {
            int shown = close ? (int)(close - name) : (int)strlen(name);
            text_addf(problems, "nothing captured as <ref:%.*s>\n", shown, name);
            return false;
        }
        text_add(out, p, (size_t)(at - p));
        text_add(out, value, strlen(value));
        p = close + 2;
    }
}

/* ------------------------------------------------------------------------- */
/* Comparison                                                                */
/* ------------------------------------------------------------------------- */

typedef struct {
    char s[1024];
    size_t len;
} pointer;

static size_t pointer_push(pointer *p, const char *seg, size_t n)
{
    size_t mark = p->len;
    char tmp[sizeof p->s];
    size_t k = 0;
    tmp[k++] = '/';
    for (size_t i = 0; i < n && k + 2 < sizeof tmp; i++) {
        if (seg[i] == '~' || seg[i] == '/') {
            tmp[k++] = '~';
            tmp[k++] = seg[i] == '~' ? '0' : '1';
        } else {
            tmp[k++] = seg[i];
        }
    }
    if (p->len + k < sizeof p->s) {
        memcpy(p->s + p->len, tmp, k);
        p->len += k;
        p->s[p->len] = '\0';
    }
    return mark;
}

static size_t pointer_push_index(pointer *p, size_t i)
{
    char seg[32];
    int n = snprintf(seg, sizeof seg, "%zu", i);
    return pointer_push(p, seg, n > 0 ? (size_t)n : 0);
}

static void pointer_pop(pointer *p, size_t mark)
{
    p->len = mark;
    p->s[mark] = '\0';
}

static void shown(yyjson_val *v, char *out, size_t cap)
{
    size_t len = 0;
    char *json = yyjson_val_write(v, 0, &len);
    if (json == NULL) {
        (void)snprintf(out, cap, "(value)");
        return;
    }
    if (len < cap && len <= SHOWN_CAP) {
        memcpy(out, json, len + 1);
    } else {
        size_t keep = cap - 4 < SHOWN_CAP ? cap - 4 : SHOWN_CAP;
        memcpy(out, json, keep);
        memcpy(out + keep, "...", 4);
    }
    free(json);
}

static bool placeholder(yyjson_val *v, const char *kind, const char **name, size_t *n)
{
    size_t k = strlen(kind);
    const char *s = yyjson_get_str(v);
    size_t len = yyjson_get_len(v);
    if (s == NULL || len < k + 2 || s[0] != '<' || memcmp(s + 1, kind, k) != 0 ||
        s[len - 1] != '>') {
        return false;
    }
    *name = s + 1 + k;
    *n = len - k - 2;
    return true;
}

static void mismatch(text *problems, const pointer *at, yyjson_val *expected, yyjson_val *actual)
{
    char e[SHOWN_CAP + 8];
    char a[SHOWN_CAP + 8];
    shown(expected, e, sizeof e);
    shown(actual, a, sizeof a);
    text_addf(problems, "at '%s': expected %s, got %s\n", at->s, e, a);
}

static void match(yyjson_val *expected, yyjson_val *actual, pointer *at, captures *cs,
                  text *problems)
{
    const char *name;
    size_t n;
    if (yyjson_equals_str(expected, "<any>")) {
        return;
    }
    if (placeholder(expected, "capture:", &name, &n)) {
        capture_set(cs, name, n, actual);
        return;
    }
    if (placeholder(expected, "ref:", &name, &n)) {
        const char *json = capture_get(cs, name, n);
        yyjson_doc *ref = json ? yyjson_read(json, strlen(json), 0) : NULL;
        if (ref == NULL) {
            text_addf(problems, "at '%s': nothing captured as <ref:%.*s>\n", at->s, (int)n, name);
        } else {
            match(yyjson_doc_get_root(ref), actual, at, cs, problems);
            yyjson_doc_free(ref);
        }
        return;
    }
    if (yyjson_is_obj(expected) && yyjson_is_obj(actual)) {
        yyjson_obj_iter it = yyjson_obj_iter_with(expected);
        yyjson_val *key;
        while ((key = yyjson_obj_iter_next(&it)) != NULL) {
            const char *k = yyjson_get_str(key);
            size_t kn = yyjson_get_len(key);
            size_t mark = pointer_push(at, k, kn);
            yyjson_val *a = yyjson_obj_getn(actual, k, kn);
            if (a == NULL) {
                text_addf(problems, "at '%s': missing\n", at->s);
            } else {
                match(yyjson_obj_iter_get_val(key), a, at, cs, problems);
            }
            pointer_pop(at, mark);
        }
        it = yyjson_obj_iter_with(actual);
        while ((key = yyjson_obj_iter_next(&it)) != NULL) {
            const char *k = yyjson_get_str(key);
            size_t kn = yyjson_get_len(key);
            if (yyjson_obj_getn(expected, k, kn) == NULL) {
                char a[SHOWN_CAP + 8];
                size_t mark = pointer_push(at, k, kn);
                shown(yyjson_obj_iter_get_val(key), a, sizeof a);
                text_addf(problems, "at '%s': unexpected %s\n", at->s, a);
                pointer_pop(at, mark);
            }
        }
        return;
    }
    if (yyjson_is_arr(expected) && yyjson_is_arr(actual)) {
        if (yyjson_arr_size(expected) != yyjson_arr_size(actual)) {
            mismatch(problems, at, expected, actual);
            return;
        }
        for (size_t i = 0; i < yyjson_arr_size(expected); i++) {
            size_t mark = pointer_push_index(at, i);
            match(yyjson_arr_get(expected, i), yyjson_arr_get(actual, i), at, cs, problems);
            pointer_pop(at, mark);
        }
        return;
    }
    /* yyjson_equals compares numbers by kind and value: 1 and 1.0 differ. */
    if (!yyjson_equals(expected, actual)) {
        mismatch(problems, at, expected, actual);
    }
}

/* ------------------------------------------------------------------------- */
/* The server process                                                        */
/* ------------------------------------------------------------------------- */

typedef struct {
#if defined(_WIN32)
    HANDLE process;
    HANDLE in;  /* the server's standard input */
    HANDLE out; /* the server's standard output */
#else
    pid_t pid;
    int in;
    int out;
#endif
    char buf[65536];
    size_t buffered;
    bool eof;
} server;

typedef enum { READ_OK, READ_EOF, READ_TIMEOUT, READ_ERROR } read_status;

#if defined(_WIN32)

static bool server_start(server *s, const char *path)
{
    SECURITY_ATTRIBUTES sa = {sizeof sa, NULL, TRUE};
    HANDLE child_in = NULL;
    HANDLE child_out = NULL;
    memset(s, 0, sizeof *s);
    if (!CreatePipe(&child_in, &s->in, &sa, 0)) {
        return false;
    }
    if (!CreatePipe(&s->out, &child_out, &sa, 0)) {
        CloseHandle(child_in);
        CloseHandle(s->in);
        return false;
    }
    (void)SetHandleInformation(s->in, HANDLE_FLAG_INHERIT, 0);
    (void)SetHandleInformation(s->out, HANDLE_FLAG_INHERIT, 0);
    STARTUPINFOA si;
    memset(&si, 0, sizeof si);
    si.cb = sizeof si;
    si.dwFlags = STARTF_USESTDHANDLES;
    si.hStdInput = child_in;
    si.hStdOutput = child_out;
    si.hStdError = GetStdHandle(STD_ERROR_HANDLE);
    char cmd[2048];
    (void)snprintf(cmd, sizeof cmd, "\"%s\"", path);
    PROCESS_INFORMATION pi;
    BOOL started = CreateProcessA(NULL, cmd, NULL, NULL, TRUE, 0, NULL, NULL, &si, &pi);
    CloseHandle(child_in);
    CloseHandle(child_out);
    if (!started) {
        CloseHandle(s->in);
        CloseHandle(s->out);
        return false;
    }
    CloseHandle(pi.hThread);
    s->process = pi.hProcess;
    return true;
}

static bool server_write(server *s, const char *p, size_t n)
{
    while (n > 0) {
        DWORD chunk = n > 65536 ? 65536 : (DWORD)n;
        DWORD wrote = 0;
        if (!WriteFile(s->in, p, chunk, &wrote, NULL) || wrote == 0) {
            return false;
        }
        p += wrote;
        n -= wrote;
    }
    return true;
}

static void server_close_input(server *s)
{
    if (s->in != NULL) {
        CloseHandle(s->in);
        s->in = NULL;
    }
}

/* Reads more output into buf, waiting at most until deadline (GetTickCount64). */
static read_status server_fill(server *s, unsigned long long deadline)
{
    for (;;) {
        DWORD avail = 0;
        if (!PeekNamedPipe(s->out, NULL, 0, NULL, &avail, NULL)) {
            return GetLastError() == ERROR_BROKEN_PIPE ? READ_EOF : READ_ERROR;
        }
        if (avail > 0) {
            DWORD room = (DWORD)(sizeof s->buf - s->buffered);
            DWORD got = 0;
            if (!ReadFile(s->out, s->buf + s->buffered, avail < room ? avail : room, &got, NULL)) {
                return GetLastError() == ERROR_BROKEN_PIPE ? READ_EOF : READ_ERROR;
            }
            s->buffered += got;
            return READ_OK;
        }
        if (GetTickCount64() >= deadline) {
            return READ_TIMEOUT;
        }
        Sleep(2);
    }
}

static unsigned long long deadline_after(unsigned ms)
{
    return GetTickCount64() + ms;
}

/* Returns the exit status, or -1 if the server had to be killed. */
static int server_wait(server *s, unsigned ms)
{
    server_close_input(s);
    int status = -1;
    if (WaitForSingleObject(s->process, ms) == WAIT_OBJECT_0) {
        DWORD code = 0;
        if (GetExitCodeProcess(s->process, &code)) {
            status = (int)code;
        }
    } else {
        (void)TerminateProcess(s->process, 1);
        (void)WaitForSingleObject(s->process, INFINITE);
    }
    CloseHandle(s->process);
    CloseHandle(s->out);
    return status;
}

#else /* POSIX */

static bool server_start(server *s, const char *path)
{
    int in[2];
    int out[2];
    memset(s, 0, sizeof *s);
    if (pipe(in) != 0) {
        return false;
    }
    if (pipe(out) != 0) {
        (void)close(in[0]);
        (void)close(in[1]);
        return false;
    }
    /* Only the duplicated ends reach the server. */
    for (int i = 0; i < 2; i++) {
        (void)fcntl(in[i], F_SETFD, FD_CLOEXEC);
        (void)fcntl(out[i], F_SETFD, FD_CLOEXEC);
    }
    posix_spawn_file_actions_t fa;
    posix_spawnattr_t attr;
    int e = posix_spawn_file_actions_init(&fa);
    if (e == 0) {
        e = posix_spawnattr_init(&attr);
        if (e != 0) {
            posix_spawn_file_actions_destroy(&fa);
        }
    }
    if (e == 0) {
        /* The harness ignores SIGPIPE; the server starts with the default. */
        sigset_t def;
        sigemptyset(&def);
        sigaddset(&def, SIGPIPE);
        e = posix_spawn_file_actions_adddup2(&fa, in[0], 0);
        e = e ? e : posix_spawn_file_actions_adddup2(&fa, out[1], 1);
        e = e ? e : posix_spawnattr_setsigdefault(&attr, &def);
        e = e ? e : posix_spawnattr_setflags(&attr, POSIX_SPAWN_SETSIGDEF);
        /* posix_spawn takes a non-const argv; give it a copy of the path. */
        char prog[4096];
        e = e ? e : (strlen(path) < sizeof prog ? 0 : ENAMETOOLONG);
        (void)snprintf(prog, sizeof prog, "%s", path);
        char *argv[2] = {prog, NULL};
        e = e ? e : posix_spawn(&s->pid, path, &fa, &attr, argv, WIRE_ENVIRON);
        posix_spawnattr_destroy(&attr);
        posix_spawn_file_actions_destroy(&fa);
    }
    (void)close(in[0]);
    (void)close(out[1]);
    if (e != 0) {
        (void)close(in[1]);
        (void)close(out[0]);
        return false;
    }
    s->in = in[1];
    s->out = out[0];
    return true;
}

static bool server_write(server *s, const char *p, size_t n)
{
    while (n > 0) {
        ssize_t w = write(s->in, p, n);
        if (w < 0 && errno == EINTR) {
            continue;
        }
        if (w <= 0) {
            return false;
        }
        p += w;
        n -= (size_t)w;
    }
    return true;
}

static void server_close_input(server *s)
{
    if (s->in >= 0) {
        (void)close(s->in);
        s->in = -1;
    }
}

static unsigned long long now_ms(void)
{
    struct timespec ts;
    (void)clock_gettime(CLOCK_MONOTONIC, &ts);
    return (unsigned long long)ts.tv_sec * 1000u + (unsigned long long)ts.tv_nsec / 1000000u;
}

static unsigned long long deadline_after(unsigned ms)
{
    return now_ms() + ms;
}

static read_status server_fill(server *s, unsigned long long deadline)
{
    for (;;) {
        unsigned long long now = now_ms();
        if (now >= deadline) {
            return READ_TIMEOUT;
        }
        struct pollfd pfd = {s->out, POLLIN, 0};
        int r = poll(&pfd, 1, (int)(deadline - now));
        if (r < 0 && errno == EINTR) {
            continue;
        }
        if (r < 0) {
            return READ_ERROR;
        }
        if (r == 0) {
            return READ_TIMEOUT;
        }
        ssize_t got = read(s->out, s->buf + s->buffered, sizeof s->buf - s->buffered);
        if (got < 0 && errno == EINTR) {
            continue;
        }
        if (got < 0) {
            return READ_ERROR;
        }
        if (got == 0) {
            return READ_EOF;
        }
        s->buffered += (size_t)got;
        return READ_OK;
    }
}

static int server_wait(server *s, unsigned ms)
{
    server_close_input(s);
    unsigned long long deadline = deadline_after(ms);
    int status = -1;
    for (;;) {
        int st;
        pid_t r = waitpid(s->pid, &st, WNOHANG);
        if (r == s->pid) {
            status = WIFEXITED(st) ? WEXITSTATUS(st) : -1;
            break;
        }
        if (r < 0 && errno != EINTR) {
            break;
        }
        if (now_ms() >= deadline) {
            (void)kill(s->pid, SIGKILL);
            (void)waitpid(s->pid, &st, 0);
            break;
        }
        struct timespec ts = {0, 5 * 1000000L};
        (void)nanosleep(&ts, NULL);
    }
    (void)close(s->out);
    return status;
}

#endif

/* Reads one line, without its "\n"; the caller frees it. */
static read_status server_read_line(server *s, char **line, size_t *len)
{
    unsigned long long deadline = deadline_after(TIMEOUT_MS);
    for (;;) {
        char *nl = memchr(s->buf, '\n', s->buffered);
        if (nl != NULL) {
            *len = (size_t)(nl - s->buf);
            *line = xstrndup(s->buf, *len);
            s->buffered -= *len + 1;
            memmove(s->buf, nl + 1, s->buffered);
            return READ_OK;
        }
        if (s->eof) {
            return READ_EOF;
        }
        if (s->buffered == sizeof s->buf) {
            return READ_ERROR; /* a line longer than the buffer */
        }
        read_status st = server_fill(s, deadline);
        if (st == READ_EOF) {
            s->eof = true;
        } else if (st != READ_OK) {
            return st;
        }
    }
}

/* ------------------------------------------------------------------------- */
/* Running a suite                                                           */
/* ------------------------------------------------------------------------- */

typedef struct {
    text *problems;
    const char *def;
    const char *prefix;
} schema_report;

static void report_violation(void *ctx, const char *where, const char *message)
{
    schema_report *r = ctx;
    text_addf(r->problems, "schema %s at '%s%s': %s\n", r->def, r->prefix, where, message);
}

static void check_schema(const schema_check *sc, const char *def, const char *line, size_t len,
                         yyjson_val *root, text *problems)
{
    schema_report r = {problems, def, ""};
    if (strncmp(def, "result:", 7) != 0) {
        (void)schema_check_text(sc, def, line, len, report_violation, &r);
        return;
    }
    r.def = def + 7;
    r.prefix = "/result";
    yyjson_val *result = yyjson_obj_get(root, "result");
    if (result == NULL) {
        text_addf(problems, "schema %s: the message has no result\n", r.def);
        return;
    }
    size_t n = 0;
    char *json = yyjson_val_write(result, 0, &n);
    if (json == NULL) {
        (void)fputs("out of memory\n", stderr);
        exit(2);
    }
    (void)schema_check_text(sc, r.def, json, n, report_violation, &r);
    free(json);
}

/* Checks one message the server wrote; false if the run cannot go on. */
static bool check_message(server *s, const schema_check *sc, const expectation *e, captures *cs,
                          text *problems, size_t *emitted)
{
    char *line = NULL;
    size_t len = 0;
    read_status st = server_read_line(s, &line, &len);
    if (st != READ_OK) {
        static const char *const why[] = {"", "the server closed its output",
                                          "timed out waiting for the server",
                                          "reading the server's output failed"};
        text_addf(problems, "%s\n", why[st]);
        return false;
    }
    ++*emitted;
    if (len > 0 && line[len - 1] == '\r') {
        text_addf(problems, "the message ends with a carriage return\n");
    }
    yyjson_read_err err;
    yyjson_doc *doc = yyjson_read_opts(line, len, 0, NULL, &err);
    if (doc == NULL) {
        text_addf(problems, "not JSON at byte %zu (%s): %.*s\n", err.pos, err.msg,
                  len > SHOWN_CAP ? SHOWN_CAP : (int)len, line);
    } else {
        yyjson_val *root = yyjson_doc_get_root(doc);
        check_schema(sc, "JSONRPCMessage", line, len, root, problems);
        for (size_t i = 0; i < e->ndefs; i++) {
            check_schema(sc, e->defs[i], line, len, root, problems);
        }
        pointer at = {{0}, 0};
        match(yyjson_doc_get_root(e->doc), root, &at, cs, problems);
        yyjson_doc_free(doc);
    }
    free(line);
    return true;
}

/* Runs one case; false if the run cannot go on. */
static bool run_case(server *s, const schema_check *sc, const wire_case *c, captures *cs,
                     text *problems, size_t *emitted)
{
    for (size_t i = 0; i < c->nsends; i++) {
        text line = {0};
        bool ok = substitute(c->sends[i], cs, &line, problems);
        if (ok) {
            text_add(&line, "\n", 1);
            ok = server_write(s, line.s, line.len);
            if (!ok) {
                text_addf(problems, "writing to the server failed\n");
            }
        }
        text_free(&line);
        if (!ok) {
            return false;
        }
    }
    for (size_t i = 0; i < c->nexpects; i++) {
        size_t before = problems->len;
        bool go_on = check_message(s, sc, &c->expects[i], cs, problems, emitted);
        if (c->nexpects > 1 && problems->len > before) {
            /* Label the problems of this message with its line in the case file. */
            text labeled = {0};
            text_add(&labeled, problems->s, before);
            const char *p = problems->s + before;
            while (*p != '\0') {
                const char *nl = strchr(p, '\n');
                size_t n = nl ? (size_t)(nl - p) + 1 : strlen(p);
                text_addf(&labeled, "message %zu (line %d): ", i + 1, c->expects[i].line);
                text_add(&labeled, p, n);
                p += n;
            }
            text_free(problems);
            *problems = labeled;
        }
        if (!go_on) {
            return false;
        }
    }
    return true;
}

static void print_problems(const text *problems)
{
    const char *p = problems->s;
    while (p != NULL && *p != '\0') {
        const char *nl = strchr(p, '\n');
        int n = nl ? (int)(nl - p) : (int)strlen(p);
        (void)printf("     %.*s\n", n, p);
        p += n + (nl ? 1 : 0);
    }
}

static int run_suite(const char *server_path, const schema_check *sc, const case_list *cl)
{
    server s;
    if (!server_start(&s, server_path)) {
        (void)printf("FAIL cannot start %s\n", server_path);
        return 1;
    }
    captures cs = {0};
    size_t passed = 0;
    size_t emitted = 0;
    bool go_on = true;
    for (size_t i = 0; i < cl->count && go_on; i++) {
        const wire_case *c = &cl->items[i];
        text problems = {0};
        go_on = run_case(&s, sc, c, &cs, &problems, &emitted);
        if (problems.len == 0) {
            passed++;
            (void)printf("ok   %s\n", c->name);
        } else {
            (void)printf("FAIL %s (line %d)\n", c->name, c->line);
            print_problems(&problems);
        }
        text_free(&problems);
        (void)fflush(stdout);
        if (!go_on && i + 1 < cl->count) {
            (void)printf("FAIL stopped: %zu case(s) not run\n", cl->count - i - 1);
        }
    }
    bool clean = go_on;
    if (go_on) {
        /* With its input closed the server must finish without writing more. */
        server_close_input(&s);
        unsigned long long deadline = deadline_after(TIMEOUT_MS);
        read_status st = READ_OK;
        while (st == READ_OK && s.buffered < sizeof s.buf) {
            st = server_fill(&s, deadline);
        }
        if (st != READ_EOF) {
            (void)printf("FAIL the server did not close its output\n");
            clean = false;
        }
        if (s.buffered > 0) {
            (void)printf("FAIL unexpected trailing output: %.*s\n",
                         s.buffered > 200 ? 200 : (int)s.buffered, s.buf);
            clean = false;
        }
    }
    /* After a failure the server may be stuck: give it less time before killing it. */
    int code = server_wait(&s, go_on ? TIMEOUT_MS : 5000);
    if (code != 0) {
        (void)printf("FAIL server exit status %d\n", code);
        clean = false;
    }
    captures_free(&cs);
    (void)printf("%zu/%zu cases passed; %zu emitted messages schema-validated\n", passed, cl->count,
                 emitted);
    return passed == cl->count && clean ? 0 : 1;
}

static int usage(void)
{
    (void)fputs("usage: kamak_wire_test --server PATH --schema FILE CASES\n", stderr);
    return 2;
}

int main(int argc, char **argv)
{
    const char *server_path = NULL;
    const char *schema_path = NULL;
    const char *cases_path = NULL;
    for (int i = 1; i < argc; i++) {
        if (strcmp(argv[i], "--server") == 0 && i + 1 < argc) {
            server_path = argv[++i];
        } else if (strcmp(argv[i], "--schema") == 0 && i + 1 < argc) {
            schema_path = argv[++i];
        } else if (argv[i][0] != '-' && cases_path == NULL) {
            cases_path = argv[i];
        } else {
            return usage();
        }
    }
    if (server_path == NULL || schema_path == NULL || cases_path == NULL) {
        return usage();
    }
#if !defined(_WIN32)
    (void)signal(SIGPIPE, SIG_IGN); /* a server that exits early fails the write instead */
#endif
    char err[512];
    schema_check *sc = schema_check_load_file(schema_path, err, sizeof err);
    if (sc == NULL) {
        (void)fprintf(stderr, "ERROR %s: %s\n", schema_path, err);
        return 2;
    }
    case_list cl = {0};
    int status = 2;
    if (load_cases(cases_path, sc, &cl)) {
        (void)printf("== %s\n", cases_path);
        (void)fflush(stdout);
        status = run_suite(server_path, sc, &cl);
    }
    free_cases(&cl);
    schema_check_free(sc);
    return status;
}
