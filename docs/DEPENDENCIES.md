# Dependency policy

## Current dependencies

| Dependency | How | Required | Purpose |
|---|---|---|---|
| yyjson | vendored, internal linkage | yes | JSON parsing and serialisation; a second, test-only build backs the schema validator (`tests/support/schema_check.c`) and the wire test harness (`tests/wire/wire_test.c`) |
| Monocypher | vendored, symbols prefixed `kamak__crypto_` | yes | sealing `requestState` (XChaCha20-Poly1305, BLAKE2b) |
| pthreads / Win32, BSD sockets / Winsock 2 | system | yes (hosted builds) | stdio and HTTP transports (threads, `poll`/`WSAPoll`); `bcrypt` for randomness and `ws2_32` for sockets on Windows |
| libcurl ≥ 7.68 | system library, `Requires.private` in `kamak.pc` | optional (`KAMAK_WITH_CURL=AUTO\|ON\|OFF`; `KAMAK_HAS_HTTP_CLIENT` in `kamak/config.h`) | Streamable HTTP client transport (`kamak/http_client.h`); OAuth in P5. Without it `kamak_http_client_transport_create()` returns `KAMAK_ERR_UNSUPPORTED` |
| utest.h | vendored | tests only | unit test framework |
| LLVM 21: clang-format, clang-tidy, clang, llvm-profdata, llvm-cov; jq | apt.llvm.org, signing key pinned by fingerprint (`.github/scripts/apt-llvm.sh`); jq from Ubuntu | CI only | formatting and static analysis checks; line coverage gate (`scripts/coverage.sh`) |
| Node.js + `@modelcontextprotocol/conformance` | npm, pinned by lockfile, `--ignore-scripts` | CI only | server and client conformance suites (`tests/conformance/`) |
| `@modelcontextprotocol/client` | npm, pinned by lockfile, `--ignore-scripts` | CI only | interop tests: the TypeScript SDK client drives the example server (`tests/interop/ts-client/`) |

## Rules

1. **Minimal and permissive.** New runtime dependencies need maintainer approval and an
   Apache-2.0-compatible licence (MIT, BSD, Apache-2.0, ISC, CC0, Unlicense).
2. **Pinned.** Vendored code is copied unmodified at a recorded commit, and a release tag where upstream has one; both are listed in `third_party/README.md`.
   CI actions are pinned by commit SHA.
3. **Updates.**
   - Security fixes in a dependency are adopted within 7 days of the upstream release.
   - Routine updates are reviewed monthly; Dependabot opens the PRs (GitHub Actions and npm lockfiles).
   - Every update runs the full sanitizer and fuzz matrix.
4. **No dependency leaks.** Vendored libraries never appear in public headers or exported symbols.
5. **System libraries are optional.** Optional dependencies sit behind `KAMAK_WITH_*` CMake options,
   and their absence disables only the features that need them.
