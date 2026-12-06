#!/usr/bin/env bash
# SPDX-License-Identifier: Apache-2.0
# Adds the apt.llvm.org repository for LLVM ${LLVM_VERSION} to an Ubuntu CI runner, then installs
# the packages given (from that repository or from Ubuntu's own).
# Usage: LLVM_VERSION=21 .github/scripts/apt-llvm.sh PACKAGE...
# apt trusts the repository only after its key matches the fingerprint pinned here.
set -euo pipefail

: "${LLVM_VERSION:?set LLVM_VERSION, e.g. 21}"
# "Sylvestre Ledru - Debian LLVM packages", the apt.llvm.org signing key.
KEY_FINGERPRINT="6084F3CF814B57C1CF12EFD515CF4D18AF4F7421"
KEYRING="/etc/apt/keyrings/apt.llvm.org.gpg"

codename="$(. /etc/os-release && echo "${VERSION_CODENAME}")"
work="$(mktemp -d)"
trap 'rm -rf "${work}"' EXIT

curl -fsSL --retry 3 -o "${work}/key.asc" https://apt.llvm.org/llvm-snapshot.gpg.key
# Exactly one primary key, with the pinned fingerprint (a second key would be trusted too).
keys="$(gpg --batch --show-keys --with-colons "${work}/key.asc")"
primaries="$(awk -F: '$1 == "pub"' <<<"${keys}" | wc -l)"
fingerprint="$(awk -F: '$1 == "fpr" { print $10; exit }' <<<"${keys}")"
if [[ "${primaries}" -ne 1 || "${fingerprint}" != "${KEY_FINGERPRINT}" ]]; then
  echo "::error::unexpected apt.llvm.org key: ${primaries} primary key(s), first ${fingerprint:-none}" >&2
  exit 1
fi
gpg --batch --dearmor -o "${work}/llvm.gpg" "${work}/key.asc"
sudo install -D -m 0644 "${work}/llvm.gpg" "${KEYRING}"
echo "deb [signed-by=${KEYRING}] https://apt.llvm.org/${codename}/ llvm-toolchain-${codename}-${LLVM_VERSION} main" |
  sudo tee /etc/apt/sources.list.d/apt.llvm.org.list >/dev/null
sudo apt-get update
sudo apt-get install -y --no-install-recommends "$@"
