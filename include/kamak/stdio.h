/* SPDX-License-Identifier: Apache-2.0 */
/**
 * @file stdio.h
 * @brief stdio transport for servers: newline-delimited JSON-RPC on
 *        standard input and output.
 *
 * Only protocol messages are written to the output stream; log to stderr.
 * The server keeps reading until end of input, then cancels requests still in
 * flight, waits for them to complete and returns.
 *
 * On POSIX systems a client that closes its end of the output pipe raises
 * SIGPIPE; ignore it (`signal(SIGPIPE, SIG_IGN)`) to get #KAMAK_ERR_IO instead.
 */
#ifndef KAMAK_STDIO_H
#define KAMAK_STDIO_H

#include "kamak/client.h"
#include "kamak/server.h"

KAMAK_BEGIN_DECLS

/** Options for kamak_stdio_serve(). */
typedef struct kamak_stdio_options {
    uint32_t struct_size; /**< sizeof(kamak_stdio_options); set by the INIT macro. */
    /**
     * Reads up to @p cap bytes into @p buf and stores the count in @p got
     * (0 at end of input). NULL: standard input.
     */
    kamak_status (*read_fn)(void *user, void *buf, size_t cap, size_t *got);
    /** Writes all @p len bytes. NULL: standard output. Called under a lock. */
    kamak_status (*write_fn)(void *user, const void *buf, size_t len);
    void *io_user; /**< Passed to @ref read_fn and @ref write_fn. */
    /** Longest accepted line. 0: 4 MiB. Longer lines are answered with -32600. */
    size_t max_line_bytes;
} kamak_stdio_options;

/** Initializes an ::kamak_stdio_options with its defaults. */
#define KAMAK_STDIO_OPTIONS_INIT KAMAK_STRUCT_INIT(kamak_stdio_options)

/**
 * Serves @p srv (already started) until end of input. @p options may be NULL.
 * Returns #KAMAK_OK at end of input, #KAMAK_ERR_IO if reading or writing failed.
 */
KAMAK_NODISCARD KAMAK_API kamak_status kamak_stdio_serve(kamak_server *srv,
                                                         const kamak_stdio_options *options);

/* ------------------------------------------------------------------------- */
/* Client side: launch a server process                                      */
/* ------------------------------------------------------------------------- */

/** Options for kamak_stdio_client_transport_create(). */
typedef struct kamak_stdio_client_options {
    uint32_t struct_size; /**< sizeof(kamak_stdio_client_options); set by the INIT macro. */
    /**
     * The server command: a NULL-terminated argument vector of UTF-8
     * strings. A bare argv[0] is looked up in the client's PATH; one with a
     * path is used as given (relative to @ref cwd when set). NULL: use
     * @ref read_fd and @ref write_fd instead (POSIX).
     *
     * Windows: ".exe" is tried first when argv[0] has no extension, and the
     * current directory is not searched. The arguments are quoted for the
     * Microsoft C runtime's parser, which most programs use. Batch files
     * (.bat, .cmd) are refused with #KAMAK_ERR_UNSUPPORTED, because cmd.exe
     * would parse their arguments again; launch a wrapper such as
     * `npx.cmd` through its interpreter (for example `node` with the
     * script's path) instead.
     */
    const char *const *argv;
    const char *const *envp; /**< NULL-terminated environment. NULL: inherit. */
    /**
     * Working directory. NULL: inherit. POSIX needs
     * posix_spawn_file_actions_addchdir_np() (glibc 2.29, musl 1.1.24,
     * FreeBSD 13.1, macOS 10.15 or later); without it, creating the
     * transport with a working directory fails with #KAMAK_ERR_UNSUPPORTED.
     */
    const char *cwd;
    bool discard_stderr; /**< Default: the server inherits the client's stderr. */
    /**
     * On destroy: time to wait for the server to exit after its stdin is
     * closed, then again after SIGTERM, before SIGKILL. 0: 2000 ms.
     * Windows has no SIGTERM: after the first wait the server's Job Object
     * is terminated.
     */
    uint32_t shutdown_timeout_ms;
    size_t max_line_bytes; /**< Longest accepted line. 0: 4 MiB; longer lines are dropped. */
    /**
     * With argv NULL: descriptors connected to a server (POSIX); they may be
     * the same descriptor, such as one end of a socketpair. Once the
     * transport is created it owns them and closes them when it is
     * destroyed; if creating it fails, they stay the caller's to close.
     */
    int read_fd;
    int write_fd; /**< See @ref read_fd. */
} kamak_stdio_client_options;

/** Initializes an ::kamak_stdio_client_options with its defaults. */
#define KAMAK_STDIO_CLIENT_OPTIONS_INIT                                                            \
    KAMAK_STRUCT_INIT2(kamak_stdio_client_options, read_fd, -1, write_fd, -1)

/**
 * Launches the server and returns a transport for kamak_client_create(). Set
 * @p out to #KAMAK_CLIENT_TRANSPORT_INIT first. The client sends newline-delimited messages on the
 * server's stdin and reads its stdout. Destroying the client closes stdin, waits, then terminates
 * the server.
 *
 * Messages the server has not yet read are queued, up to 32 MiB; beyond that,
 * sending fails with #KAMAK_ERR_LIMIT_EXCEEDED. If the server stops reading its
 * stdin, sends fail with #KAMAK_ERR_IO, but its output is still read until it
 * closes its stdout, so answers it wrote before arrive.
 *
 * On Windows the server runs in a Job Object, where the system allows one,
 * that is killed when the client is destroyed or exits, so processes the
 * server started end with it. Descriptor mode is not available there
 * (#KAMAK_ERR_UNSUPPORTED).
 *
 * On systems without pipe2(), such as macOS, a process that another thread
 * starts during this call may inherit the server's pipes, and the server then
 * does not see its stdin close until that process ends too. Do not start
 * processes concurrently there.
 *
 * Returns #KAMAK_ERR_NOT_FOUND if the program or the working directory does
 * not exist. POSIX may instead report a missing program when the first
 * request fails with #KAMAK_ERR_IO.
 */
KAMAK_NODISCARD KAMAK_API kamak_status kamak_stdio_client_transport_create(
    const kamak_stdio_client_options *options, kamak_client_transport *out);

KAMAK_END_DECLS

#endif /* KAMAK_STDIO_H */
