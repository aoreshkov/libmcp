#!/usr/bin/env bash
# SPDX-License-Identifier: Apache-2.0
# Compares the ABI of the shared library at BASE (a commit) with the working tree, using
# libabigail's abidiff. Only types reachable from the public headers count.
# Usage:
#   scripts/abi_check.sh BASE
# Builds both into build/abi/ (RelWithDebInfo, so the library has the DWARF abidiff reads),
# prints the report and writes it to build/abi/report.txt. Exit status:
#   0  no change, compatible changes only, or incompatible changes before 1.0
#      (any 0.y minor may break the ABI; see docs/VERSIONING.md)
#   1  incompatible changes from 1.0 on, unless the major version went up
#   2  usage, build or tool error
# Needs git, cmake, a C compiler and libabigail (abidiff). Extra CMake arguments for both builds
# can be passed in ABI_CMAKE_ARGS, e.g. -G Ninja.
set -euo pipefail

if (($# != 1)); then
  echo "usage: $0 BASE" >&2
  exit 2
fi
BASE="$1"
ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
OUT="${ROOT}/build/abi"
SRC_BASE="${OUT}/base-src"
read -r -a EXTRA <<<"${ABI_CMAKE_ARGS:-}"

base_sha="$(git -C "${ROOT}" rev-parse --verify "${BASE}^{commit}")" || exit 2
rm -rf "${OUT}"
mkdir -p "${OUT}"
# The base source tree, without touching the working tree or the index.
mkdir -p "${SRC_BASE}"
git -C "${ROOT}" archive "${base_sha}" | tar -x -C "${SRC_BASE}"

# The library name of a source tree: kamak, or mcp before the rename to Kamak.
# TODO: drop the mcp case once no base of a comparison predates the rename.
name() { # name SOURCE_DIR
  if [[ -d "$1/include/kamak" ]]; then echo kamak; else echo mcp; fi
}
build() { # build SOURCE_DIR BUILD_DIR
  local n N
  n="$(name "$1")"
  N="${n^^}"
  cmake -S "$1" -B "$2" "${EXTRA[@]}" -DCMAKE_BUILD_TYPE=RelWithDebInfo -DBUILD_SHARED_LIBS=ON \
    "-D${N}_BUILD_TESTS=OFF" "-D${N}_BUILD_EXAMPLES=OFF" "-D${N}_BUILD_FUZZERS=OFF" "-D${N}_INSTALL=OFF" \
    >"$2.log" 2>&1 &&
    cmake --build "$2" --target "${n}" >>"$2.log" 2>&1 || {
    cat "$2.log" >&2
    echo "error: building $1 failed" >&2
    exit 2
  }
}
build "${SRC_BASE}" "${OUT}/base"
build "${ROOT}" "${OUT}/head"

lib() { # lib BUILD_DIR NAME: the real file, not a SONAME symlink
  local f
  f="$(find "$1" -name "lib$2.so.*.*.*" -type f | head -n 1)"
  if [[ -z "${f}" ]]; then
    echo "error: no lib$2.so.X.Y.Z under $1" >&2
    exit 2
  fi
  echo "${f}"
}
version() { # version SOURCE_DIR: the project VERSION from CMakeLists.txt
  sed -n 's/^ *VERSION \([0-9][0-9.]*\).*/\1/p' "$1/CMakeLists.txt" | head -n 1
}
base_ver="$(version "${SRC_BASE}")"
head_ver="$(version "${ROOT}")"

set +e
base_name="$(name "${SRC_BASE}")"
abidiff \
  --headers-dir1 "${SRC_BASE}/include/${base_name}" --headers-dir1 "${OUT}/base/include/${base_name}" \
  --headers-dir2 "${ROOT}/include/kamak" --headers-dir2 "${OUT}/head/include/kamak" \
  "$(lib "${OUT}/base" "${base_name}")" "$(lib "${OUT}/head" kamak)" >"${OUT}/report.txt" 2>&1
rc=$?
set -e
cat "${OUT}/report.txt"

# abidiff's status is a bit field: 1 error, 2 usage, 4 ABI change, 8 incompatible change.
if ((rc & 3)); then
  echo "error: abidiff failed (status ${rc})" >&2
  exit 2
fi
echo "base ${base_sha:0:12} (${base_ver}) -> working tree (${head_ver})"
if ((rc == 0)); then
  echo "ABI: no change"
elif (((rc & 8) == 0)); then
  echo "ABI: compatible changes only"
elif [[ "${head_ver%%.*}" == 0 ]]; then
  echo "ABI: incompatible changes; before 1.0 they may ship only in a new minor version"
elif ((${head_ver%%.*} > ${base_ver%%.*})); then
  echo "ABI: incompatible changes, with a new major version"
else
  echo "ABI: incompatible changes in ${head_ver}; they need a new major version" >&2
  exit 1
fi
