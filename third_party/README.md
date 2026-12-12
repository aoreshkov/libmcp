# Vendored third-party code

| Component | Version | Upstream commit | Licence | Used by |
|---|---|---|---|---|
| [yyjson](https://github.com/ibireme/yyjson) | 0.13.0 | `6447536015f3d600f3d65323b10976103b337ca7` | MIT | library (JSON backend) |
| [Monocypher](https://github.com/LoupVaillant/Monocypher) | 4.0.3 | `ab2b16dd619ad5f6979a4fbe69cfa324a6fcc35f` | BSD-2-Clause or CC0-1.0 (we use BSD-2-Clause) | library (XChaCha20-Poly1305, BLAKE2b for `requestState`) |
| [utest.h](https://github.com/sheredom/utest.h) | master | `fc4715da3b3e3bfa936cf69850f2cfe969ed85b7` | Unlicense | unit tests only |

Rules:

- Files are copied unmodified. Configuration happens through macros in the including file
  (see `src/core/json_yyjson.c`), never by editing vendored sources.
- yyjson is compiled with internal linkage, so it never clashes with an application's own copy.
  Distributions can use an installed yyjson instead (`KAMAK_USE_SYSTEM_YYJSON`, see
  [docs/DEPENDENCIES.md](../docs/DEPENDENCIES.md)).
- Monocypher is compiled into `src/core/crypto_monocypher.c` with every external symbol renamed
  to `kamak__crypto_*` by `src/core/monocypher_prefix.h`, regenerated with
  `cmake -P scripts/gen_monocypher_prefix.cmake` after an update. Why it stays bundled is in
  [docs/DEPENDENCIES.md](../docs/DEPENDENCIES.md#why-monocypher-is-bundled).
- Updates follow [docs/DEPENDENCIES.md](../docs/DEPENDENCIES.md): bump in a dedicated PR,
  update this table and `NOTICE`, and run the full sanitizer and fuzz matrix.
