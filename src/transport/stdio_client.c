/* SPDX-License-Identifier: Apache-2.0 */
/*
 * stdio client transport: launches the server and exchanges newline-delimited
 * JSON-RPC messages over its stdin and stdout. Writes are buffered and
 * non-blocking so a chatty server can never deadlock the client.
 *
 * POSIX: posix_spawnp, non-blocking pipes and poll().
 * Windows: CreateProcessW in a Job Object, overlapped named pipes on our side
 * (ordinary synchronous handles on the server's side) and
 * WaitForMultipleObjects().
 */
#if !defined(_WIN32) && !defined(_POSIX_C_SOURCE)
// NOLINTNEXTLINE(bugprone-reserved-identifier,cert-dcl37-c,cert-dcl51-cpp)
#  define _POSIX_C_SOURCE 200809L
#endif
#if !defined(_WIN32) && !defined(_DEFAULT_SOURCE)
// NOLINTNEXTLINE(bugprone-reserved-identifier,cert-dcl37-c,cert-dcl51-cpp)
#  define _DEFAULT_SOURCE 1 /* posix_spawn_file_actions_addchdir_np */
#endif
#if defined(__APPLE__) && !defined(_DARWIN_C_SOURCE)
// NOLINTNEXTLINE(bugprone-reserved-identifier,cert-dcl37-c,cert-dcl51-cpp)
#  define _DARWIN_C_SOURCE /* posix_spawn_file_actions_addchdir_np, hidden by _POSIX_C_SOURCE */
#endif

#include <limits.h>
#include <string.h>

#if defined(_WIN32)
#  ifndef WIN32_LEAN_AND_MEAN
#    define WIN32_LEAN_AND_MEAN
#  endif
#  include <wchar.h>
#  include <windows.h>
#else
#  include <errno.h>
#  include <fcntl.h>
#  include <poll.h>
#  include <pthread.h>
#  include <signal.h>
#  include <spawn.h>
#  include <sys/socket.h>
#  include <sys/types.h>
#  include <sys/wait.h>
#  include <time.h>
#  include <unistd.h>
#endif

#include "buf.h"
#include "internal.h"
#include "kamak/stdio.h"
#include "platform.h"

#if !defined(_WIN32)
#  if defined(__APPLE__)
#    include <crt_externs.h>
#    define KAMAK__ENVIRON (*_NSGetEnviron())
#  else
extern char **environ;
#    define KAMAK__ENVIRON environ
#  endif

/* KAMAK_HAVE_SPAWN_CHDIR comes from the build's check; the rest covers builds without it. */
#  if defined(__ENVIRONMENT_MAC_OS_X_VERSION_MIN_REQUIRED__) &&                                    \
      __ENVIRONMENT_MAC_OS_X_VERSION_MIN_REQUIRED__ < 101500
/* Built for a macOS that may not have it: the SDK declares it all the same. */
#  elif defined(KAMAK_HAVE_SPAWN_CHDIR) ||                                                         \
      (defined(__GLIBC__) && (__GLIBC__ > 2 || (__GLIBC__ == 2 && __GLIBC_MINOR__ >= 29))) ||      \
      defined(__APPLE__)
#    define KAMAK__HAVE_SPAWN_CHDIR 1
#  endif
#  if defined(KAMAK_DECLARE_SPAWN_CHDIR)
/* Hidden by _POSIX_C_SOURCE in some C libraries (FreeBSD). */
int posix_spawn_file_actions_addchdir_np(posix_spawn_file_actions_t *fa, const char *path);
#  endif
#endif

/*
 * Bytes queued for a server that is not reading its stdin, beyond which a
 * send fails, and the reads one poll makes before it returns to let the
 * client check its timeouts.
 */
#define KAMAK__STDIO_MAX_QUEUE ((size_t)32 * 1024 * 1024)
enum { MAX_READS_PER_POLL = 16 };

typedef struct stdio_tr {
    const kamak_allocator *alloc;
    kamak_client *client;
    kamak__buf in;
    size_t in_start; /* in's bytes before this are delivered lines */
    kamak__buf out;  /* queued bytes not yet handed to the pipe */
    size_t max_line;
    bool skipping; /* dropping the rest of an overlong line */
    bool eof;      /* the server's output ended, or cannot be read further */
    uint32_t shutdown_ms;
#if defined(_WIN32)
    HANDLE proc;  /* NULL: none */
    HANDLE job;   /* NULL: the server could not be placed in a job */
    HANDLE rpipe; /* our end of the server's stdout */
    HANDLE wpipe; /* our end of the server's stdin; NULL once closed */
    HANDLE rev;
    HANDLE wev;
    OVERLAPPED rov;
    OVERLAPPED wov;
    bool reading;  /* a ReadFile into chunk is in flight */
    bool writing;  /* a WriteFile from wr is in flight */
    kamak__buf wr; /* the bytes of the write in flight; out keeps growing meanwhile */
    char chunk[65536];
#else
    pid_t pid; /* 0: no child (descriptor mode) */
    int rfd;   /* the server's stdout; -1: none */
    int wfd;   /* the server's stdin; -1 once closed; may equal rfd (descriptor mode) */
#endif
} stdio_tr;

static void t_attach(void *ctx, kamak_client *client)
{
    ((stdio_tr *)ctx)->client = client;
}

/*
 * Delivers every complete line. Each line is claimed (in_start moves past it)
 * before it is delivered, so a callback that polls again goes on with the next
 * line. The buffer is compacted once, when no complete line is left, rather
 * than once per line.
 */
static kamak_status deliver_lines(stdio_tr *t)
{
    for (;;) {
        size_t start = t->in_start;
        const char *from = NULL;
        const char *nl = NULL;
        if (t->in.len > start) {
            from = t->in.data + start;
            nl = memchr(from, '\n', t->in.len - start);
        }
        if (nl == NULL) {
            if (start != 0) {
                kamak__buf_consume(&t->in, start);
                t->in_start = 0;
            }
            if (t->in.len > t->max_line) {
                kamak__buf_clear(&t->in); /* an overlong line: drop it */
                t->skipping = true;
            }
            return KAMAK_OK;
        }
        size_t len = (size_t)(nl - from);
        if (t->skipping) {
            t->in_start = start + len + 1;
            t->skipping = false;
            continue;
        }
        size_t body = len;
        if (body != 0 && from[body - 1] == '\r') {
            body--;
        }
        char *line = NULL;
        if (body != 0 && body <= t->max_line) {
            line = kamak__malloc(t->alloc, body);
            if (line == NULL) {
                return KAMAK_ERR_NO_MEMORY; /* the line stays for the next poll */
            }
            memcpy(line, from, body);
        }
        t->in_start = start + len + 1;
        if (line != NULL) {
            kamak_status st = kamak_client_deliver(t->client, 0, (kamak_str){line, body});
            kamak__free(t->alloc, line);
            KAMAK__TRY(st);
        }
    }
}

#if defined(_WIN32)

/* ------------------------------------------------------------------------- */
/* Windows                                                                   */
/* ------------------------------------------------------------------------- */

enum { MAX_WRITE = 1 << 20, MAX_CMDLINE = 32767 };

static bool writable(const stdio_tr *t)
{
    return t->wpipe != NULL;
}

static void cancel_io(HANDLE h, OVERLAPPED *ov, bool *pending);
static void close_handle(HANDLE *h);

/* Writing failed or is over: drop what is queued. Reading goes on until EOF. */
static void close_write(stdio_tr *t)
{
    cancel_io(t->wpipe, &t->wov, &t->writing);
    close_handle(&t->wpipe);
    kamak__buf_clear(&t->wr);
    kamak__buf_clear(&t->out);
}

/*
 * Completes the write in flight if it is done and starts the next one, until
 * a write is pending or nothing is left. A failed write closes the write side.
 */
static kamak_status flush_out(stdio_tr *t)
{
    for (;;) {
        if (t->writing) {
            DWORD n = 0;
            if (!GetOverlappedResult(t->wpipe, &t->wov, &n, FALSE)) {
                if (GetLastError() == ERROR_IO_INCOMPLETE) {
                    return KAMAK_OK;
                }
                t->writing = false;
                close_write(t);
                return KAMAK_ERR_IO;
            }
            t->writing = false;
            kamak__buf_consume(&t->wr, n < t->wr.len ? (size_t)n : t->wr.len);
        }
        if (t->wr.len == 0) {
            if (t->out.len == 0) {
                return KAMAK_OK;
            }
            kamak__buf tmp =
                t->wr; /* the queue becomes the write; the old write buffer the queue */
            t->wr = t->out;
            t->out = tmp;
        }
        if (t->wpipe == NULL) {
            return KAMAK_ERR_IO;
        }
        memset(&t->wov, 0, sizeof t->wov);
        t->wov.hEvent = t->wev;
        DWORD len = t->wr.len > (size_t)MAX_WRITE ? (DWORD)MAX_WRITE : (DWORD)t->wr.len;
        if (!WriteFile(t->wpipe, t->wr.data, len, NULL, &t->wov) &&
            GetLastError() != ERROR_IO_PENDING) {
            close_write(t);
            return KAMAK_ERR_IO;
        }
        t->writing = true;
    }
}

/*
 * Delivers what completed reads brought and keeps one read in flight. Sets
 * *got when bytes arrived. Returns after MAX_READS_PER_POLL reads, so a server
 * that never stops writing cannot hold off the client's timeouts.
 */
static kamak_status pump_read(stdio_tr *t, bool *got)
{
    for (int reads = 0;;) {
        if (t->reading) {
            DWORD n = 0;
            if (!GetOverlappedResult(t->rpipe, &t->rov, &n, FALSE)) {
                if (GetLastError() == ERROR_IO_INCOMPLETE) {
                    return KAMAK_OK;
                }
                t->reading = false; /* ERROR_BROKEN_PIPE: the server closed its stdout */
                t->eof = true;
                return KAMAK_ERR_IO;
            }
            t->reading = false;
            if (n != 0) {
                *got = true;
                if (kamak__buf_append(&t->in, t->chunk, n) != KAMAK_OK) {
                    t->eof = true; /* the bytes are lost: the rest of the stream is unusable */
                    return KAMAK_ERR_NO_MEMORY;
                }
                KAMAK__TRY(deliver_lines(t));
            }
        }
        memset(&t->rov, 0, sizeof t->rov);
        t->rov.hEvent = t->rev;
        if (!ReadFile(t->rpipe, t->chunk, (DWORD)sizeof t->chunk, NULL, &t->rov) &&
            GetLastError() != ERROR_IO_PENDING) {
            t->eof = true;
            return KAMAK_ERR_IO;
        }
        t->reading = true;
        if (++reads == MAX_READS_PER_POLL) {
            return KAMAK_OK; /* with a read in flight, as on every other return */
        }
    }
}

static kamak_status t_poll(void *ctx, int timeout_ms)
{
    stdio_tr *t = ctx;
    if (t->eof) {
        return KAMAK_ERR_IO;
    }
    (void)flush_out(t); /* a failure closes the write side; what the server wrote is still read */
    bool got = false;
    KAMAK__TRY(pump_read(t, &got));
    if (got) {
        return KAMAK_OK; /* delivered something: let the caller look before waiting */
    }
    HANDLE ev[2];
    DWORD n = 0;
    ev[n++] = t->rev;
    if (t->writing) {
        ev[n++] = t->wev;
    }
    DWORD r = WaitForMultipleObjects(n, ev, FALSE, timeout_ms < 0 ? INFINITE : (DWORD)timeout_ms);
    if (r == WAIT_FAILED) {
        return KAMAK_ERR_IO;
    }
    (void)flush_out(t);
    return pump_read(t, &got);
}

static kamak_status t_fds(void *ctx, kamak_poll_fd *fds, size_t cap, size_t *count, int *timeout_ms)
{
    stdio_tr *t = ctx;
    *count = 0;
    *timeout_ms = -1;
    if (t->eof || !t->reading || (!t->writing && t->out.len != 0)) {
        *timeout_ms = 0; /* poll has to report the end, start a read or start a write */
        return KAMAK_OK;
    }
    kamak_poll_fd want[2];
    size_t n = 0;
    want[n++] = (kamak_poll_fd){(intptr_t)t->rev, KAMAK_POLL_HANDLE};
    if (t->writing) {
        want[n++] = (kamak_poll_fd){(intptr_t)t->wev, KAMAK_POLL_HANDLE};
    }
    for (size_t i = 0; i < n && i < cap; i++) {
        fds[i] = want[i];
    }
    *count = n;
    return KAMAK_OK;
}

/* Cancels the operation in flight on h, if any, and waits until it is over. */
static void cancel_io(HANDLE h, OVERLAPPED *ov, bool *pending)
{
    if (*pending) {
        DWORD n = 0;
        (void)CancelIoEx(h, ov);
        (void)GetOverlappedResult(h, ov, &n, TRUE);
        *pending = false;
    }
}

static void close_handle(HANDLE *h)
{
    if (*h != NULL && *h != INVALID_HANDLE_VALUE) {
        CloseHandle(*h);
    }
    *h = NULL;
}

/* Releases everything; the process must already be gone or never started. */
static void release(stdio_tr *t)
{
    cancel_io(t->wpipe, &t->wov, &t->writing);
    cancel_io(t->rpipe, &t->rov, &t->reading);
    close_handle(&t->wpipe);
    close_handle(&t->rpipe);
    close_handle(&t->proc);
    close_handle(&t->job); /* KILL_ON_JOB_CLOSE: also ends what the server left running */
    close_handle(&t->wev);
    close_handle(&t->rev);
    kamak__buf_dispose(&t->in);
    kamak__buf_dispose(&t->out);
    kamak__buf_dispose(&t->wr);
}

static void t_destroy(void *ctx)
{
    stdio_tr *t = ctx;
    /* Give queued messages (such as cancellations) a brief chance to leave. */
    uint64_t end = kamak__os_mono_ms() + 100;
    while (flush_out(t) == KAMAK_OK && t->writing) {
        uint64_t now = kamak__os_mono_ms();
        if (now >= end) {
            break;
        }
        (void)WaitForSingleObject(t->wev, (DWORD)(end - now));
    }
    close_write(t); /* EOF on the server's stdin: the polite request to exit */
    /* Windows has no SIGTERM to send console servers: after one wait, terminate. */
    if (t->proc != NULL && WaitForSingleObject(t->proc, t->shutdown_ms) != WAIT_OBJECT_0) {
        if (t->job == NULL || !TerminateJobObject(t->job, 1)) {
            (void)TerminateProcess(t->proc, 1);
        }
        (void)WaitForSingleObject(t->proc, INFINITE);
    }
    release(t);
    kamak__free(t->alloc, t);
}

/* ---- Launching ----------------------------------------------------------- */

/* UTF-8 (n bytes, which may include NULs) to a NUL-terminated UTF-16 copy. */
static kamak_status to_wide(const kamak_allocator *a, const char *s, size_t n, wchar_t **out)
{
    *out = NULL;
    if (n > (size_t)INT_MAX) {
        return KAMAK_ERR_INVALID_ARGUMENT;
    }
    int len = 0;
    if (n != 0) {
        len = MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, s, (int)n, NULL, 0);
        if (len <= 0) {
            return KAMAK_ERR_INVALID_ARGUMENT;
        }
    }
    wchar_t *w = kamak__malloc_n(a, (size_t)len + 1, sizeof *w);
    if (w == NULL) {
        return KAMAK_ERR_NO_MEMORY;
    }
    if (len != 0 && MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, s, (int)n, w, len) != len) {
        kamak__free(a, w);
        return KAMAK_ERR_INVALID_ARGUMENT;
    }
    w[len] = L'\0';
    *out = w;
    return KAMAK_OK;
}

/*
 * Appends one argument quoted for the Microsoft C runtime's parser (also
 * CommandLineToArgvW): backslashes are literal unless they precede a quote.
 */
static kamak_status quote_arg(kamak__buf *b, const char *arg)
{
    if (arg[0] != '\0' && strpbrk(arg, " \t\n\v\"") == NULL) {
        return kamak__buf_append(b, arg, strlen(arg));
    }
    KAMAK__TRY(kamak__buf_append_byte(b, '"'));
    for (const char *p = arg;; p++) {
        size_t slashes = 0;
        while (*p == '\\') {
            slashes++;
            p++;
        }
        size_t emit = *p == '\0' ? slashes * 2 : *p == '"' ? slashes * 2 + 1 : slashes;
        for (size_t i = 0; i < emit; i++) {
            KAMAK__TRY(kamak__buf_append_byte(b, '\\'));
        }
        if (*p == '\0') {
            break;
        }
        KAMAK__TRY(kamak__buf_append_byte(b, *p));
    }
    return kamak__buf_append_byte(b, '"');
}

/*
 * The command line: argv[0] in plain quotes (the runtime does not unescape
 * the program name, and file names cannot contain quotes), then each
 * argument quoted as needed.
 */
static kamak_status build_cmdline(const kamak_allocator *a, const char *const *argv, wchar_t **out)
{
    *out = NULL;
    if (strchr(argv[0], '"') != NULL) {
        return KAMAK_ERR_INVALID_ARGUMENT;
    }
    kamak__buf b;
    kamak__buf_init(&b, a, (size_t)MAX_CMDLINE * 4);
    kamak_status st = kamak__buf_append_byte(&b, '"');
    st = st != KAMAK_OK ? st : kamak__buf_append(&b, argv[0], strlen(argv[0]));
    st = st != KAMAK_OK ? st : kamak__buf_append_byte(&b, '"');
    for (size_t i = 1; st == KAMAK_OK && argv[i] != NULL; i++) {
        st = kamak__buf_append_byte(&b, ' ');
        st = st != KAMAK_OK ? st : quote_arg(&b, argv[i]);
    }
    if (st == KAMAK_OK) {
        st = to_wide(a, b.data, b.len, out);
    }
    kamak__buf_dispose(&b);
    if (st == KAMAK_ERR_LIMIT_EXCEEDED) {
        st = KAMAK_ERR_INVALID_ARGUMENT; /* longer than Windows allows */
    }
    if (st == KAMAK_OK && wcslen(*out) >= (size_t)MAX_CMDLINE) {
        kamak__free(a, *out);
        *out = NULL;
        st = KAMAK_ERR_INVALID_ARGUMENT;
    }
    return st;
}

/* "k=v\0k=v\0\0" in UTF-16, for CREATE_UNICODE_ENVIRONMENT. */
static kamak_status build_env(const kamak_allocator *a, const char *const *envp, wchar_t **out)
{
    *out = NULL;
    kamak__buf b;
    kamak__buf_init(&b, a, 0);
    kamak_status st = KAMAK_OK;
    for (size_t i = 0; st == KAMAK_OK && envp[i] != NULL; i++) {
        if (envp[i][0] == '\0') {
            continue; /* an empty string would end the block early */
        }
        st = kamak__buf_append(&b, envp[i], strlen(envp[i]) + 1);
    }
    st = st != KAMAK_OK ? st : kamak__buf_append_byte(&b, '\0');
    if (st == KAMAK_OK && b.len == 1) {
        st = kamak__buf_append_byte(&b, '\0'); /* an empty block still needs two NULs */
    }
    if (st == KAMAK_OK) {
        st = to_wide(a, b.data, b.len, out);
    }
    kamak__buf_dispose(&b);
    return st;
}

static bool is_sep(wchar_t c)
{
    return c == L'\\' || c == L'/';
}

static const wchar_t *base_name(const wchar_t *path)
{
    const wchar_t *base = path;
    for (const wchar_t *p = path; *p != L'\0'; p++) {
        if (is_sep(*p) || *p == L':') {
            base = p + 1;
        }
    }
    return base;
}

static const wchar_t *extension(const wchar_t *path)
{
    const wchar_t *dot = wcsrchr(base_name(path), L'.');
    return dot != NULL ? dot : L"";
}

/* ASCII case-insensitive comparison with a lowercase literal. */
static bool ext_is(const wchar_t *ext, const wchar_t *lower)
{
    for (; *lower != L'\0'; ext++, lower++) {
        wchar_t c = *ext >= L'A' && *ext <= L'Z' ? (wchar_t)(*ext - L'A' + L'a') : *ext;
        if (c != *lower) {
            return false;
        }
    }
    return *ext == L'\0';
}

static bool is_file(const wchar_t *path)
{
    DWORD attr = GetFileAttributesW(path);
    return attr != INVALID_FILE_ATTRIBUTES && (attr & FILE_ATTRIBUTE_DIRECTORY) == 0;
}

/* dir (dlen units, may be 0) + separator + name + ext, if that is a file. */
static kamak_status try_path(const kamak_allocator *a, const wchar_t *dir, size_t dlen,
                             const wchar_t *name, const wchar_t *ext, wchar_t **out)
{
    size_t nlen = wcslen(name);
    size_t elen = wcslen(ext);
    size_t units;
    if (kamak__add_overflow(dlen, nlen, &units) || kamak__add_overflow(units, elen, &units) ||
        kamak__add_overflow(units, 2, &units)) {
        return KAMAK_ERR_NO_MEMORY;
    }
    wchar_t *p = kamak__malloc_n(a, units, sizeof *p);
    if (p == NULL) {
        return KAMAK_ERR_NO_MEMORY;
    }
    size_t k = 0;
    if (dlen != 0) {
        memcpy(p, dir, dlen * sizeof *p);
        k = dlen;
        if (!is_sep(dir[dlen - 1])) {
            p[k++] = L'\\';
        }
    }
    memcpy(p + k, name, nlen * sizeof *p);
    k += nlen;
    memcpy(p + k, ext, elen * sizeof *p);
    k += elen;
    p[k] = L'\0';
    if (!is_file(p)) {
        kamak__free(a, p);
        return KAMAK_ERR_NOT_FOUND;
    }
    *out = p;
    return KAMAK_OK;
}

/* Tries name, adding ".exe" first when it has no extension. */
static kamak_status try_program(const kamak_allocator *a, const wchar_t *dir, size_t dlen,
                                const wchar_t *name, wchar_t **out)
{
    if (extension(name)[0] == L'\0') {
        kamak_status st = try_path(a, dir, dlen, name, L".exe", out);
        if (st != KAMAK_ERR_NOT_FOUND) {
            return st;
        }
    }
    return try_path(a, dir, dlen, name, L"", out);
}

/*
 * Finds the program the way posix_spawnp does: a name with a path is used as
 * it is (relative to cwd when one is given), a bare name is looked up in the
 * client's PATH. Unlike CreateProcess, the current directory is never
 * searched.
 */
static kamak_status resolve_program(const kamak_allocator *a, const wchar_t *name,
                                    const wchar_t *cwd, wchar_t **out)
{
    *out = NULL;
    if (name[0] == L'\0') {
        return KAMAK_ERR_INVALID_ARGUMENT;
    }
    if (wcspbrk(name, L"\\/:") != NULL) {
        bool relative = !is_sep(name[0]) && name[1] != L':';
        const wchar_t *dir = relative && cwd != NULL ? cwd : L"";
        return try_program(a, dir, wcslen(dir), name, out);
    }
    DWORD need = GetEnvironmentVariableW(L"PATH", NULL, 0);
    if (need == 0) {
        return KAMAK_ERR_NOT_FOUND;
    }
    wchar_t *path = kamak__malloc(a, (size_t)need * sizeof *path);
    if (path == NULL) {
        return KAMAK_ERR_NO_MEMORY;
    }
    DWORD got = GetEnvironmentVariableW(L"PATH", path, need);
    kamak_status st = KAMAK_ERR_NOT_FOUND;
    if (got != 0 && got < need) {
        for (wchar_t *p = path; st == KAMAK_ERR_NOT_FOUND && *p != L'\0';) {
            wchar_t *semi = wcschr(p, L';');
            size_t len = semi != NULL ? (size_t)(semi - p) : wcslen(p);
            const wchar_t *dir = p;
            size_t dlen = len;
            if (dlen >= 2 && dir[0] == L'"' && dir[dlen - 1] == L'"') {
                dir++;
                dlen -= 2;
            }
            if (dlen != 0) {
                st = try_program(a, dir, dlen, name, out);
            }
            p = semi != NULL ? semi + 1 : p + len;
        }
    }
    kamak__free(a, path);
    return st;
}

static void append_hex(wchar_t *buf, size_t *k, uint32_t v)
{
    static const wchar_t digits[] = L"0123456789abcdef";
    for (int shift = 28; shift >= 0; shift -= 4) {
        buf[(*k)++] = digits[(v >> (unsigned)shift) & 0xFu];
    }
}

/*
 * A pipe whose server end (ours) is overlapped and whose client end (the
 * child's) is an ordinary synchronous handle. Neither is inheritable:
 * create_process makes the child's end inheritable only for the moment it
 * needs. The name is random and the first instance is ours, so no other
 * process can claim it.
 */
static kamak_status make_pipe(bool inbound, HANDLE *ours, HANDLE *theirs)
{
    static volatile LONG counter;
    uint32_t rnd[2];
    KAMAK__TRY(kamak__os_random(rnd, sizeof rnd));
    static const wchar_t prefix[] = L"\\\\.\\pipe\\libkamak-";
    wchar_t name[sizeof prefix / sizeof prefix[0] + 4 * 9];
    size_t k = sizeof prefix / sizeof prefix[0] - 1;
    memcpy(name, prefix, k * sizeof name[0]);
    append_hex(name, &k, (uint32_t)GetCurrentProcessId());
    name[k++] = L'-';
    append_hex(name, &k, (uint32_t)InterlockedIncrement(&counter));
    name[k++] = L'-';
    append_hex(name, &k, rnd[0]);
    append_hex(name, &k, rnd[1]);
    name[k] = L'\0';

    DWORD open_mode = (inbound ? PIPE_ACCESS_INBOUND : PIPE_ACCESS_OUTBOUND) |
                      FILE_FLAG_OVERLAPPED | FILE_FLAG_FIRST_PIPE_INSTANCE;
    HANDLE s = CreateNamedPipeW(name, open_mode,
                                PIPE_TYPE_BYTE | PIPE_READMODE_BYTE | PIPE_WAIT |
                                    PIPE_REJECT_REMOTE_CLIENTS,
                                1, 65536, 65536, 0, NULL);
    if (s == INVALID_HANDLE_VALUE) {
        return KAMAK_ERR_IO;
    }
    DWORD access =
        inbound ? (GENERIC_WRITE | FILE_READ_ATTRIBUTES) : (GENERIC_READ | FILE_WRITE_ATTRIBUTES);
    HANDLE c = CreateFileW(name, access, 0, NULL, OPEN_EXISTING, 0, NULL);
    if (c == INVALID_HANDLE_VALUE) {
        CloseHandle(s);
        return KAMAK_ERR_IO;
    }
    *ours = s;
    *theirs = c;
    return KAMAK_OK;
}

/* A handle for the server's stderr (not yet inheritable): ours, or NUL. */
static HANDLE stderr_for_child(bool discard)
{
    if (!discard) {
        HANDLE e = GetStdHandle(STD_ERROR_HANDLE);
        HANDLE dup = NULL;
        if (e != NULL && e != INVALID_HANDLE_VALUE &&
            DuplicateHandle(GetCurrentProcess(), e, GetCurrentProcess(), &dup, 0, FALSE,
                            DUPLICATE_SAME_ACCESS)) {
            return dup;
        }
    }
    HANDLE nul = CreateFileW(L"NUL", GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE, NULL,
                             OPEN_EXISTING, 0, NULL);
    return nul != INVALID_HANDLE_VALUE ? nul : NULL;
}

/* A job that kills its processes when its last handle closes; NULL if unavailable. */
static HANDLE make_job(void)
{
    HANDLE job = CreateJobObjectW(NULL, NULL);
    if (job == NULL) {
        return NULL;
    }
    JOBOBJECT_EXTENDED_LIMIT_INFORMATION li;
    memset(&li, 0, sizeof li);
    li.BasicLimitInformation.LimitFlags = JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE;
    if (!SetInformationJobObject(job, JobObjectExtendedLimitInformation, &li, (DWORD)sizeof li)) {
        CloseHandle(job);
        return NULL;
    }
    return job;
}

static kamak_status launch_error(DWORD e)
{
    switch (e) {
    case ERROR_FILE_NOT_FOUND:
    case ERROR_PATH_NOT_FOUND:
    case ERROR_DIRECTORY:
        return KAMAK_ERR_NOT_FOUND;
    case ERROR_NOT_ENOUGH_MEMORY:
    case ERROR_OUTOFMEMORY:
        return KAMAK_ERR_NO_MEMORY;
    default:
        return KAMAK_ERR_IO;
    }
}

/* Sets or clears the inherit flag on each handle; false if one could not be set. */
static bool set_inherit(HANDLE *h, size_t n, bool on)
{
    bool ok = true;
    for (size_t i = 0; i < n; i++) {
        ok = SetHandleInformation(h[i], HANDLE_FLAG_INHERIT, on ? HANDLE_FLAG_INHERIT : 0) && ok;
    }
    return ok;
}

/* Starts the process suspended, places it in the job, then lets it run. */
static kamak_status create_process(stdio_tr *t, wchar_t *app, wchar_t *cmdline, wchar_t *env,
                                   const wchar_t *cwd, HANDLE child_in, HANDLE child_out,
                                   HANDLE child_err)
{
    /*
     * Only these three handles reach the server, even if other threads spawn
     * too. They are inheritable only while CreateProcessW runs, so a process
     * another thread starts with every inheritable handle is unlikely to get
     * them; HANDLE_LIST needs them inheritable, so the window cannot be closed.
     */
    HANDLE inherit[3] = {child_in, child_out, child_err};
    SIZE_T size = 0;
    (void)InitializeProcThreadAttributeList(NULL, 1, 0, &size);
    LPPROC_THREAD_ATTRIBUTE_LIST list = size != 0 ? kamak__malloc(t->alloc, size) : NULL;
    if (list == NULL) {
        return KAMAK_ERR_NO_MEMORY;
    }
    if (!InitializeProcThreadAttributeList(list, 1, 0, &size)) {
        kamak__free(t->alloc, list);
        return KAMAK_ERR_IO;
    }
    kamak_status st = KAMAK_OK;
    if (!UpdateProcThreadAttribute(list, 0, PROC_THREAD_ATTRIBUTE_HANDLE_LIST, inherit,
                                   sizeof inherit, NULL, NULL)) {
        st = KAMAK_ERR_IO;
    }
    PROCESS_INFORMATION pi;
    memset(&pi, 0, sizeof pi);
    if (st == KAMAK_OK) {
        STARTUPINFOEXW si;
        memset(&si, 0, sizeof si);
        si.StartupInfo.cb = (DWORD)sizeof si;
        si.StartupInfo.dwFlags = STARTF_USESTDHANDLES;
        si.StartupInfo.hStdInput = child_in;
        si.StartupInfo.hStdOutput = child_out;
        si.StartupInfo.hStdError = child_err;
        si.lpAttributeList = list;
        DWORD flags = EXTENDED_STARTUPINFO_PRESENT | CREATE_UNICODE_ENVIRONMENT | CREATE_SUSPENDED;
        if (GetConsoleWindow() == NULL) {
            flags |= CREATE_NO_WINDOW; /* no console of our own: do not pop one up for the server */
        }
        if (!set_inherit(inherit, 3, true)) {
            st = KAMAK_ERR_IO;
        } else if (!CreateProcessW(app, cmdline, NULL, NULL, TRUE, flags, env, cwd, &si.StartupInfo,
                                   &pi)) {
            st = launch_error(GetLastError());
        }
        (void)set_inherit(inherit, 3, false);
    }
    DeleteProcThreadAttributeList(list);
    kamak__free(t->alloc, list);
    if (st != KAMAK_OK) {
        return st;
    }
    t->job = make_job();
    if (t->job != NULL && !AssignProcessToJobObject(t->job, pi.hProcess)) {
        close_handle(&t->job); /* run without one; destroy falls back to TerminateProcess */
    }
    if (ResumeThread(pi.hThread) == (DWORD)-1) {
        (void)TerminateProcess(pi.hProcess, 1);
        (void)WaitForSingleObject(pi.hProcess, INFINITE);
        CloseHandle(pi.hThread);
        CloseHandle(pi.hProcess);
        close_handle(&t->job);
        return KAMAK_ERR_IO;
    }
    CloseHandle(pi.hThread);
    t->proc = pi.hProcess;
    return KAMAK_OK;
}

static kamak_status spawn(stdio_tr *t, const kamak_stdio_client_options *o)
{
    const kamak_allocator *a = t->alloc;
    wchar_t *wname = NULL;
    wchar_t *wcwd = NULL;
    wchar_t *app = NULL;
    wchar_t *cmdline = NULL;
    wchar_t *env = NULL;
    HANDLE child_in = NULL;
    HANDLE child_out = NULL;
    HANDLE child_err = NULL;
    kamak_status st = to_wide(a, o->argv[0], strlen(o->argv[0]), &wname);
    if (st == KAMAK_OK && o->cwd != NULL) {
        st = to_wide(a, o->cwd, strlen(o->cwd), &wcwd);
    }
    st = st != KAMAK_OK ? st : resolve_program(a, wname, wcwd, &app);
    if (st == KAMAK_OK) {
        /* cmd.exe would reparse a batch file's arguments: refuse rather than risk injection. */
        const wchar_t *ext = extension(app);
        if (ext_is(ext, L".bat") || ext_is(ext, L".cmd")) {
            st = KAMAK_ERR_UNSUPPORTED;
        }
    }
    st = st != KAMAK_OK ? st : build_cmdline(a, o->argv, &cmdline);
    if (st == KAMAK_OK && o->envp != NULL) {
        st = build_env(a, o->envp, &env);
    }
    if (st == KAMAK_OK) {
        t->rev = CreateEventW(NULL, TRUE, FALSE, NULL);
        t->wev = CreateEventW(NULL, TRUE, FALSE, NULL);
        if (t->rev == NULL || t->wev == NULL) {
            st = KAMAK_ERR_IO;
        }
    }
    st = st != KAMAK_OK ? st : make_pipe(false, &t->wpipe, &child_in);
    st = st != KAMAK_OK ? st : make_pipe(true, &t->rpipe, &child_out);
    if (st == KAMAK_OK) {
        child_err = stderr_for_child(o->discard_stderr);
        if (child_err == NULL) {
            st = KAMAK_ERR_IO;
        }
    }
    if (st == KAMAK_OK) {
        st = create_process(t, app, cmdline, env, wcwd, child_in, child_out, child_err);
    }
    close_handle(&child_in); /* the server holds its own copies now */
    close_handle(&child_out);
    close_handle(&child_err);
    kamak__free(a, wname);
    kamak__free(a, wcwd);
    kamak__free(a, app);
    kamak__free(a, cmdline);
    kamak__free(a, env);
    return st;
}

static kamak_status init_platform(stdio_tr *t, const kamak_stdio_client_options *o)
{
    kamak__buf_init(&t->wr, t->alloc, 0);
    if (o->argv == NULL) {
        return KAMAK_ERR_UNSUPPORTED; /* descriptor mode is POSIX only */
    }
    kamak_status st = spawn(t, o);
    if (st != KAMAK_OK) {
        release(t);
    }
    return st;
}

#else

/* ------------------------------------------------------------------------- */
/* POSIX                                                                     */
/* ------------------------------------------------------------------------- */

static bool writable(const stdio_tr *t)
{
    return t->wfd >= 0;
}

#  if defined(KAMAK_DECLARE_PIPE2)
int pipe2(int fds[2], int flags); /* hidden by _POSIX_C_SOURCE in glibc and the BSDs */
#  endif

/* A pipe that is close-on-exec from the start where pipe2 exists, so a spawn
 * on another thread cannot inherit it. set_flags still runs on every end. */
static int cloexec_pipe(int fds[2])
{
#  if defined(KAMAK_HAVE_PIPE2)
    if (pipe2(fds, O_CLOEXEC) == 0) {
        return 0;
    }
    if (errno != ENOSYS) {
        return -1;
    }
#  endif
    return pipe(fds);
}

static bool set_flags(int fd, bool nonblock)
{
    int fl = fcntl(fd, F_GETFD);
    if (fl < 0 || fcntl(fd, F_SETFD, fl | FD_CLOEXEC) < 0) {
        return false;
    }
    if (nonblock) {
        fl = fcntl(fd, F_GETFL);
        if (fl < 0 || fcntl(fd, F_SETFL, fl | O_NONBLOCK) < 0) {
            return false;
        }
    }
    return true;
}

/* Turns SIGPIPE off for writes to fd where the system can (macOS, NetBSD). */
static void no_sigpipe(int fd)
{
#  if defined(F_SETNOSIGPIPE)
    (void)fcntl(fd, F_SETNOSIGPIPE, 1); /* on failure write_nosigpipe() still tries */
#  else
    (void)fd;
#  endif
}

/*
 * Writes without letting SIGPIPE kill the process if the server is gone:
 * SIGPIPE is blocked for the write and a signal it raised is consumed. That
 * is enough where the signal goes to the writing thread; where it goes to the
 * process (macOS), another thread could take it, so no_sigpipe() is used too.
 */
static ssize_t write_nosigpipe(int fd, const void *buf, size_t len)
{
    sigset_t pipe_set;
    sigset_t old;
    sigset_t pending;
    sigemptyset(&pipe_set);
    sigaddset(&pipe_set, SIGPIPE);
    sigpending(&pending);
    bool was_pending = sigismember(&pending, SIGPIPE) == 1;
    pthread_sigmask(SIG_BLOCK, &pipe_set, &old);
    ssize_t n = write(fd, buf, len);
    int saved = errno;
    if (n < 0 && saved == EPIPE && !was_pending) {
        sigpending(&pending);
        if (sigismember(&pending, SIGPIPE) == 1) {
            int sig = 0;
            sigwait(&pipe_set, &sig);
        }
    }
    pthread_sigmask(SIG_SETMASK, &old, NULL);
    errno = saved;
    return n;
}

/*
 * Writing failed or is over: drop what is queued. Reading goes on until EOF.
 * A descriptor that also reads is only shut down for writing (a no-op unless
 * it is a socket); it is closed with the read side.
 */
static void close_write(stdio_tr *t)
{
    if (t->wfd >= 0) {
        if (t->wfd == t->rfd) {
            (void)shutdown(t->wfd, SHUT_WR);
        } else {
            close(t->wfd);
        }
        t->wfd = -1;
    }
    kamak__buf_clear(&t->out);
}

/* Writes what the pipe takes now. A failed write closes the write side. */
static kamak_status flush_out(stdio_tr *t)
{
    while (t->out.len != 0) {
        if (t->wfd < 0) {
            return KAMAK_ERR_IO;
        }
        ssize_t n = write_nosigpipe(t->wfd, t->out.data, t->out.len);
        if (n < 0) {
            if (errno == EINTR) {
                continue;
            }
            if (errno == EAGAIN
#  if EAGAIN != EWOULDBLOCK
                || errno == EWOULDBLOCK
#  endif
            ) {
                return KAMAK_OK;
            }
            close_write(t); /* EPIPE: the server stopped reading, but may still be writing */
            return KAMAK_ERR_IO;
        }
        kamak__buf_consume(&t->out, (size_t)n);
    }
    return KAMAK_OK;
}

/*
 * Reads until the pipe is empty, or MAX_READS_PER_POLL reads, so a server that
 * never stops writing cannot hold off the client's timeouts.
 */
static kamak_status read_some(stdio_tr *t)
{
    char chunk[65536];
    for (int reads = 0; reads < MAX_READS_PER_POLL;) {
        ssize_t n = read(t->rfd, chunk, sizeof chunk);
        if (n > 0) {
            if (kamak__buf_append(&t->in, chunk, (size_t)n) != KAMAK_OK) {
                t->eof = true; /* the bytes are lost: the rest of the stream is unusable */
                return KAMAK_ERR_NO_MEMORY;
            }
            KAMAK__TRY(deliver_lines(t));
            reads++;
            continue;
        }
        if (n == 0) {
            t->eof = true;
            return KAMAK_ERR_IO;
        }
        if (errno == EINTR) {
            continue;
        }
        if (errno == EAGAIN
#  if EAGAIN != EWOULDBLOCK
            || errno == EWOULDBLOCK
#  endif
        ) {
            return KAMAK_OK;
        }
        t->eof = true;
        return KAMAK_ERR_IO;
    }
    return KAMAK_OK;
}

static kamak_status t_poll(void *ctx, int timeout_ms)
{
    stdio_tr *t = ctx;
    if (t->eof) {
        return KAMAK_ERR_IO;
    }
    struct pollfd p[2];
    nfds_t n = 0;
    p[n++] = (struct pollfd){t->rfd, POLLIN, 0};
    if (t->out.len != 0 && t->wfd >= 0) {
        p[n++] = (struct pollfd){t->wfd, POLLOUT, 0};
    }
    int r = poll(p, n, timeout_ms);
    if (r < 0) {
        return errno == EINTR ? KAMAK_OK : KAMAK_ERR_IO;
    }
    if (n == 2 && (p[1].revents & (POLLOUT | POLLERR | POLLHUP)) != 0) {
        (void)flush_out(
            t); /* a failure closes the write side; what the server wrote is still read */
    }
    if ((p[0].revents & (POLLIN | POLLERR | POLLHUP)) != 0) {
        return read_some(t);
    }
    return KAMAK_OK;
}

static kamak_status t_fds(void *ctx, kamak_poll_fd *fds, size_t cap, size_t *count, int *timeout_ms)
{
    stdio_tr *t = ctx;
    *count = 0;
    *timeout_ms = -1;
    if (t->eof) {
        *timeout_ms = 0; /* poll reports the end */
        return KAMAK_OK;
    }
    kamak_poll_fd want[2];
    size_t n = 0;
    want[n++] = (kamak_poll_fd){t->rfd, KAMAK_POLL_IN};
    if (t->out.len != 0 && t->wfd >= 0) {
        if (t->wfd == t->rfd) {
            want[0].events |= KAMAK_POLL_OUT; /* descriptor mode with one descriptor */
        } else {
            want[n++] = (kamak_poll_fd){t->wfd, KAMAK_POLL_OUT};
        }
    }
    for (size_t i = 0; i < n && i < cap; i++) {
        fds[i] = want[i];
    }
    *count = n;
    return KAMAK_OK;
}

static bool wait_exit(pid_t pid, uint32_t ms)
{
    uint64_t end = kamak__os_mono_ms() + ms;
    for (;;) {
        int status = 0;
        pid_t r = waitpid(pid, &status, WNOHANG);
        if (r == pid || (r < 0 && errno != EINTR)) {
            return true;
        }
        if (kamak__os_mono_ms() >= end) {
            return false;
        }
        struct timespec ts = {0, 5 * 1000000L};
        nanosleep(&ts, NULL);
    }
}

static void t_destroy(void *ctx)
{
    stdio_tr *t = ctx;
    /* Give queued messages (such as cancellations) a brief chance to leave. */
    uint64_t end = kamak__os_mono_ms() + 100;
    while (t->out.len != 0 && t->wfd >= 0 && flush_out(t) == KAMAK_OK &&
           kamak__os_mono_ms() < end) {
        struct pollfd p = {t->wfd, POLLOUT, 0};
        (void)poll(&p, 1, 10);
    }
    close_write(t); /* EOF on the server's stdin: the polite request to exit */
    if (t->pid > 0 && !wait_exit(t->pid, t->shutdown_ms)) {
        kill(t->pid, SIGTERM);
        if (!wait_exit(t->pid, t->shutdown_ms)) {
            kill(t->pid, SIGKILL);
            int status = 0;
            while (waitpid(t->pid, &status, 0) < 0 && errno == EINTR) {
            }
        }
    }
    if (t->rfd >= 0) {
        close(t->rfd);
    }
    kamak__buf_dispose(&t->in);
    kamak__buf_dispose(&t->out);
    kamak__free(t->alloc, t);
}

static kamak_status spawn(stdio_tr *t, const kamak_stdio_client_options *o)
{
    int in[2] = {-1, -1};
    int out[2] = {-1, -1};
    if (cloexec_pipe(in) != 0) {
        return KAMAK_ERR_IO;
    }
    if (cloexec_pipe(out) != 0) {
        close(in[0]);
        close(in[1]);
        return KAMAK_ERR_IO;
    }
    kamak_status st = KAMAK_OK;
    if (!set_flags(in[0], false) || !set_flags(in[1], true) || !set_flags(out[0], true) ||
        !set_flags(out[1], false)) {
        st = KAMAK_ERR_IO;
    }
    posix_spawn_file_actions_t fa;
    posix_spawnattr_t attr;
    bool fa_ok = st == KAMAK_OK && posix_spawn_file_actions_init(&fa) == 0;
    bool attr_ok = fa_ok && posix_spawnattr_init(&attr) == 0;
    if (!attr_ok) {
        st = st == KAMAK_OK ? KAMAK_ERR_NO_MEMORY : st;
    }
    if (st == KAMAK_OK) {
        int e = posix_spawn_file_actions_adddup2(&fa, in[0], 0);
        e = e != 0 ? e : posix_spawn_file_actions_adddup2(&fa, out[1], 1);
        if (e == 0 && o->discard_stderr) {
            e = posix_spawn_file_actions_addopen(&fa, 2, "/dev/null", O_WRONLY, 0);
        }
        if (e == 0 && o->cwd != NULL) {
#  if defined(KAMAK__HAVE_SPAWN_CHDIR)
            e = posix_spawn_file_actions_addchdir_np(&fa, o->cwd);
#  else
            st = KAMAK_ERR_UNSUPPORTED; /* documented with the option */
#  endif
        }
        /* The server starts with default SIGPIPE handling and no blocked signals. */
        sigset_t def;
        sigset_t none;
        sigemptyset(&def);
        sigaddset(&def, SIGPIPE);
        sigemptyset(&none);
        e = e != 0 ? e : posix_spawnattr_setsigdefault(&attr, &def);
        e = e != 0 ? e : posix_spawnattr_setsigmask(&attr, &none);
        e = e != 0
                ? e
                : posix_spawnattr_setflags(&attr, POSIX_SPAWN_SETSIGDEF | POSIX_SPAWN_SETSIGMASK);
        if (e != 0 && st == KAMAK_OK) {
            st = e == ENOMEM ? KAMAK_ERR_NO_MEMORY : KAMAK_ERR_IO;
        }
    }
    if (st == KAMAK_OK) {
        /* posix_spawn takes non-const vectors for historical reasons; it does not write them. */
        char *const *argv = NULL;
        char *const *envp = KAMAK__ENVIRON;
        memcpy((void *)&argv, (const void *)&o->argv, sizeof argv);
        if (o->envp != NULL) {
            memcpy((void *)&envp, (const void *)&o->envp, sizeof envp);
        }
        int e = posix_spawnp(&t->pid, o->argv[0], &fa, &attr, argv, envp);
        if (e != 0) {
            t->pid = 0;
            st = e == ENOENT ? KAMAK_ERR_NOT_FOUND : KAMAK_ERR_IO;
        }
    }
    if (attr_ok) {
        posix_spawnattr_destroy(&attr);
    }
    if (fa_ok) {
        posix_spawn_file_actions_destroy(&fa);
    }
    close(in[0]);
    close(out[1]);
    if (st != KAMAK_OK) {
        close(in[1]);
        close(out[0]);
        return st;
    }
    t->wfd = in[1];
    t->rfd = out[0];
    return KAMAK_OK;
}

static kamak_status init_platform(stdio_tr *t, const kamak_stdio_client_options *o)
{
    t->rfd = -1;
    t->wfd = -1;
    kamak_status st;
    if (o->argv != NULL) {
        st = spawn(t, o);
    } else {
        /* The descriptors become the transport's only on success. */
        bool ok = set_flags(o->read_fd, true) &&
                  (o->write_fd == o->read_fd || set_flags(o->write_fd, true));
        st = ok ? KAMAK_OK : KAMAK_ERR_IO;
        if (ok) {
            t->rfd = o->read_fd;
            t->wfd = o->write_fd;
        }
    }
    if (st != KAMAK_OK) {
        kamak__buf_dispose(&t->in);
        kamak__buf_dispose(&t->out);
    } else {
        no_sigpipe(t->wfd);
    }
    return st;
}

#endif /* _WIN32 */

static kamak_status t_send(void *ctx, const kamak_client_message *msg)
{
    stdio_tr *t = ctx;
    if (!writable(t) || t->eof) {
        return KAMAK_ERR_IO;
    }
    if (memchr(msg->body.ptr, '\n', msg->body.len) != NULL) {
        return KAMAK_ERR_INVALID_ARGUMENT; /* never happens: messages are compact */
    }
    /* A server that does not read its stdin cannot make the queue grow without bound. */
    size_t queued = t->out.len;
#if defined(_WIN32)
    queued += t->wr.len;
#endif
    if (queued != 0 &&
        (queued >= KAMAK__STDIO_MAX_QUEUE || msg->body.len >= KAMAK__STDIO_MAX_QUEUE - queued)) {
        return KAMAK_ERR_LIMIT_EXCEEDED;
    }
    /* All or nothing: a body without its newline would run into the next message. */
    size_t need;
    if (kamak__add_overflow(msg->body.len, 1, &need)) {
        return KAMAK_ERR_NO_MEMORY;
    }
    KAMAK__TRY(kamak__buf_reserve(&t->out, need));
    KAMAK__TRY(kamak__buf_append(&t->out, msg->body.ptr, msg->body.len));
    KAMAK__TRY(kamak__buf_append_byte(&t->out, '\n'));
    return flush_out(t);
}

kamak_status kamak_stdio_client_transport_create(const kamak_stdio_client_options *options,
                                                 kamak_client_transport *out)
{
    if (!KAMAK__OUT_VALID(out)) {
        return KAMAK_ERR_INVALID_ARGUMENT;
    }
    if (!KAMAK__OPTS_VALID(options, kamak_stdio_client_options)) {
        return KAMAK__OPTS_ERROR(options, kamak_stdio_client_options);
    }
    kamak_stdio_client_options o = KAMAK_STDIO_CLIENT_OPTIONS_INIT;
    memcpy(&o, options, options->struct_size);
    if (o.argv != NULL ? o.argv[0] == NULL : (o.read_fd < 0 || o.write_fd < 0)) {
        return KAMAK_ERR_INVALID_ARGUMENT;
    }
    const kamak_allocator *alloc = kamak_allocator_default();
    stdio_tr *t = kamak__calloc(alloc, 1, sizeof *t);
    if (t == NULL) {
        return KAMAK_ERR_NO_MEMORY;
    }
    t->alloc = alloc;
    t->max_line = o.max_line_bytes != 0 ? o.max_line_bytes : (size_t)4 << 20;
    t->shutdown_ms = o.shutdown_timeout_ms != 0 ? o.shutdown_timeout_ms : 2000;
    kamak__buf_init(&t->in, alloc, 0);
    kamak__buf_init(&t->out, alloc, 0);
    kamak_status st = init_platform(t, &o);
    if (st != KAMAK_OK) {
        kamak__free(alloc, t);
        return st;
    }
    kamak_client_transport tr = KAMAK_CLIENT_TRANSPORT_INIT;
    tr.attach = t_attach;
    tr.send = t_send;
    tr.poll = t_poll;
    tr.fds = t_fds;
    tr.destroy = t_destroy;
    tr.ctx = t;
    kamak__out_copy(out, &tr, sizeof tr);
    return KAMAK_OK;
}
