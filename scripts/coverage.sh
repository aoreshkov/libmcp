#!/usr/bin/env bash
# SPDX-License-Identifier: Apache-2.0
# Line coverage of src/ with Clang source-based coverage; the CI gate.
# Usage:
#   CC=clang CXX=clang++ cmake --preset coverage && cmake --build --preset coverage
#   scripts/coverage.sh [MIN_PERCENT]
# Runs ctest --preset coverage with a fresh profile directory, prints a per-file report, writes
# build/coverage/coverage.lcov and fails if the line coverage of src/ is below MIN_PERCENT.
# Needs jq, and llvm-profdata and llvm-cov of the compiler's LLVM version
# (override the names with LLVM_PROFDATA and LLVM_COV, e.g. llvm-cov-21).
set -euo pipefail

MIN="${1:-0}"
ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
BUILD="${ROOT}/build/coverage"
PROFDATA="${LLVM_PROFDATA:-llvm-profdata}"
COV="${LLVM_COV:-llvm-cov}"

rm -rf "${BUILD}/profiles"
(cd "${ROOT}" && LLVM_PROFILE_FILE="${BUILD}/profiles/%p-%m.profraw" ctest --preset coverage)

shopt -s nullglob
raw=("${BUILD}"/profiles/*.profraw)
if ((${#raw[@]} == 0)); then
  echo "error: no profiles written; configure the coverage preset with Clang (CC=clang CXX=clang++)" >&2
  exit 2
fi
"${PROFDATA}" merge -sparse -o "${BUILD}/coverage.profdata" "${raw[@]}"

# Every instrumented executable in the build tree; the examples count too, since the wire tests
# run one. Examples that no test runs make llvm-cov warn about their main(): harmless.
objects=()
while IFS= read -r -d '' f; do
  if grep -q __llvm_covmap "${f}"; then
    # llvm-cov takes the first binary as a plain argument, the rest after -object.
    objects+=(${objects[0]+-object} "${f}")
  fi
done < <(find "${BUILD}" -type f -perm -u+x -print0 | sort -z)

args=(-instr-profile="${BUILD}/coverage.profdata" "${objects[@]}" "${ROOT}/src")
"${COV}" report "${args[@]}"
"${COV}" export -format=lcov "${args[@]}" >"${BUILD}/coverage.lcov"
summary="$("${COV}" export -summary-only "${args[@]}")"
read -r percent count < <(jq -r '.data[0].totals.lines | "\(.percent) \(.count)"' <<<"${summary}")
LC_ALL=C printf 'src/ line coverage: %.2f%% of %s lines (minimum %s%%)\n' "${percent}" "${count}" "${MIN}"
if ! jq -e --argjson min "${MIN}" '.data[0].totals.lines.percent >= $min' <<<"${summary}" >/dev/null; then
  echo "error: line coverage of src/ is below ${MIN}%" >&2
  exit 1
fi
