#!/usr/bin/env bash
# Refresh the vendored MCP schema files and examples from the specification repository.
# Usage: spec/update.sh [git-ref]   (default: main; a branch, tag or commit).
# Records the resolved commit in spec/VERSIONS. Needs only git.
set -euo pipefail

REF="${1:-main}"
REPO="modelcontextprotocol/modelcontextprotocol"
VERSIONS=("2026-07-28" "2025-11-25")
HERE="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"

# Shallow, blobless, sparse fetch: downloads only the files checked out below.
work="$(mktemp -d)"
trap 'rm -rf "${work}"' EXIT
git -C "${work}" init -q
git -C "${work}" remote add origin "https://github.com/${REPO}"
git -C "${work}" fetch -q --depth 1 --filter=blob:none origin "${REF}"
sha="$(git -C "${work}" rev-parse FETCH_HEAD)"
dirs=()
for v in "${VERSIONS[@]}"; do dirs+=("schema/${v}"); done
git -C "${work}" sparse-checkout set "${dirs[@]}" # cone mode: top-level files (LICENSE) too
git -C "${work}" checkout -q FETCH_HEAD

cp "${work}/LICENSE" "${HERE}/LICENSE"
for v in "${VERSIONS[@]}"; do
  src="${work}/schema/${v}"
  mkdir -p "${HERE}/${v}"
  cp "${src}/schema.json" "${HERE}/${v}/schema.json"
  rm -rf "${HERE}/${v}/examples"
  [[ -d "${src}/examples" ]] || continue # older revisions ship no examples
  (cd "${src}" && find examples -type f -name '*.json') | while read -r rel; do
    mkdir -p "${HERE}/${v}/$(dirname "${rel}")"
    cp "${src}/${rel}" "${HERE}/${v}/${rel}"
  done
done

# The Tasks extension's schema, from its own repository (EXT_TASKS_REF, default main).
EXT_REPO="modelcontextprotocol/ext-tasks"
EXT_REF="${EXT_TASKS_REF:-main}"
ext="$(mktemp -d)"
trap 'rm -rf "${work}" "${ext}"' EXIT
git -C "${ext}" init -q
git -C "${ext}" remote add origin "https://github.com/${EXT_REPO}"
git -C "${ext}" fetch -q --depth 1 --filter=blob:none origin "${EXT_REF}"
ext_sha="$(git -C "${ext}" rev-parse FETCH_HEAD)"
git -C "${ext}" sparse-checkout set "schema/2026-07-28"
git -C "${ext}" checkout -q FETCH_HEAD
mkdir -p "${HERE}/ext-tasks/2026-07-28"
cp "${ext}/LICENSE" "${HERE}/ext-tasks/LICENSE"
cp "${ext}/schema/2026-07-28/schema.json" "${HERE}/ext-tasks/2026-07-28/schema.json"

{
  echo "# Vendored from https://github.com/${REPO}"
  echo "commit=${sha}"
  echo "versions=${VERSIONS[*]}"
  echo "# Tasks extension schema (spec/ext-tasks), from https://github.com/${EXT_REPO}"
  echo "ext_tasks_commit=${ext_sha}"
} > "${HERE}/VERSIONS"
echo "spec vendored at ${sha}, Tasks extension at ${ext_sha}"
