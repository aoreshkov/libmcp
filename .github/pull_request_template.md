## What and why

<!-- What does this change, and which issue does it address? (Fixes #123) -->

## Checklist

- [ ] Every commit is signed off (`git commit -s`, [DCO](https://developercertificate.org/))
- [ ] Unit tests added or updated; a fuzz target for any new parser of untrusted input
- [ ] `ctest --preset dev` and `ctest --preset asan` pass locally
- [ ] `clang-format` applied
- [ ] Public headers document pointer ownership; no ABI break, or the break is labelled `breaking`
- [ ] `CHANGELOG.md` updated under `Unreleased` for user-visible changes
