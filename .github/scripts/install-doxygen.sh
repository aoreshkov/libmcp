#!/usr/bin/env bash
# SPDX-License-Identifier: Apache-2.0
# Installs the Doxygen release that builds the API reference on a Linux x86-64 CI runner and puts
# it on the PATH of the job's later steps. Used by the `api docs` job (ci.yml) and by pages.yml,
# so both build with the same release.
# Usage: .github/scripts/install-doxygen.sh
# The archive is used only after its SHA-256 matches the one pinned here.
set -euo pipefail

# The release tested locally: other versions warn about different things.
DOXYGEN_VERSION="1.15.0"
DOXYGEN_SHA256="0ec2e5b2c3cd82b7106d19cb42d8466450730b8cb7a9e85af712be38bf4523a1"

: "${RUNNER_TEMP:?run this in a GitHub Actions job}"
: "${GITHUB_PATH:?run this in a GitHub Actions job}"

archive="${RUNNER_TEMP}/doxygen.tar.gz"
curl -fsSL --retry 3 -o "${archive}" \
  "https://github.com/doxygen/doxygen/releases/download/Release_${DOXYGEN_VERSION//./_}/doxygen-${DOXYGEN_VERSION}.linux.bin.tar.gz"
echo "${DOXYGEN_SHA256}  ${archive}" | sha256sum -c -
tar -xzf "${archive}" -C "${RUNNER_TEMP}"
rm -f "${archive}"
echo "${RUNNER_TEMP}/doxygen-${DOXYGEN_VERSION}/bin" >> "${GITHUB_PATH}"
