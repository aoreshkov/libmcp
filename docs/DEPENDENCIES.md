# Dependency policy

## Current dependencies

| Dependency | How | Required | Purpose |
|---|---|---|---|
| yyjson | vendored, internal linkage; or an installed yyjson ≥ 0.10.0 with `KAMAK_USE_SYSTEM_YYJSON=ON` (`Requires.private` in `kamak.pc`) | yes | JSON parsing and serialisation; a second, test-only build backs the schema validator (`tests/support/schema_check.c`) and the wire test harness (`tests/wire/wire_test.c`); with an installed yyjson, the test tools use it too |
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
6. **Installed instead of vendored.** For distributions, `KAMAK_USE_SYSTEM_YYJSON=ON` replaces the
   bundled yyjson with an installed one. The oldest supported release (0.10.0, the oldest in a
   supported distribution release) is checked at configure time and tested in CI next to the
   bundled release. yyjson 0.13.0 fixed an uninitialised read in its number parser (upstream
   commit `1e4b0d8`, reachable from untrusted input), so a distribution with an older yyjson
   should carry that one-line fix. Monocypher stays bundled; see
   [Why Monocypher is bundled](#why-monocypher-is-bundled).

## Why Monocypher is bundled

Unlike yyjson (rule 6), Monocypher has no option to use an installed copy. The reasons, as of
December 2026:

- **Upstream intends it.** Monocypher's README says: "The easiest way to use Monocypher is to
  include `src/monocypher.h` and `src/monocypher.c` directly into your project." Debian Policy
  §4.13 allows such convenience copies when "the included package is explicitly intended to be
  used in this way".
- **Not every distribution could use an installed copy.** libkamak needs the 4.x interface
  (`crypto_aead_lock`, `crypto_blake2b_init`). Debian unstable, Ubuntu 27.04, FreeBSD, Guix, Nix
  and Void ship 4.0.3, but Fedora, EPEL and pkgsrc ship only 3.x, whose interface is different.
  An option would still need the bundled copy as the default.
- **It stays out of the link domain.** Every external symbol is renamed to `kamak__crypto_*`, so
  an application that links its own Monocypher, of any version, never clashes with libkamak's
  copy. The copy is unmodified, at the upstream 4.0.3 tag (`third_party/README.md`).
- **It is small and contained.** libkamak calls six functions (AEAD lock and unlock, BLAKE2b
  init, update and final, wipe), all in `src/core/crypto_monocypher.c` behind
  `src/core/crypto.h`. Nothing else sees Monocypher's types or names.
- **Security fixes reach users through a libkamak release**, within the 7 days of rule 3.

An option to use an installed Monocypher 4.x can be added when distributions packaging libkamak
ask for one. The backend already sits behind one file, so it would follow the pattern of
`KAMAK_USE_SYSTEM_YYJSON`.
