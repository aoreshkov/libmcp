#!/bin/sh
# SPDX-License-Identifier: Apache-2.0
# Runs the pinned MCP conformance suite against examples/everything_server,
# once per requirement set (MCP_CONFORMANCE_REVISIONS, default both).
#
#   tests/conformance/run.sh <path/to/everything_server> [extra conformance args]
#
# Needs Node.js and `npm ci --ignore-scripts` in tests/conformance first.
set -eu
here=$(cd "$(dirname "$0")" && pwd)
server=$1
shift
port=${MCP_CONFORMANCE_PORT:-3001}
"$server" --port "$port" &
pid=$!
trap 'kill "$pid" 2>/dev/null || true; wait "$pid" 2>/dev/null || true' EXIT
# Stop on Ctrl-C or TERM (the EXIT trap still stops the server); without these
# the remaining requirement sets would run against a dead server.
trap 'exit 130' INT
trap 'exit 143' TERM
i=0
until curl -fsS "http://127.0.0.1:$port/healthz" >/dev/null 2>&1; do
  i=$((i + 1))
  if [ "$i" -gt 50 ]; then
    echo "everything_server did not start" >&2
    exit 1
  fi
  sleep 0.1
done
# Both eras against the same server: the stateless revision, then the
# session-based one (initialize, Mcp-Session-Id).
status=0
for rev in ${MCP_CONFORMANCE_REVISIONS:-2026-07-28 2025-11-25}; do
  echo "=== requirements $rev"
  node "$here/node_modules/@modelcontextprotocol/conformance/dist/index.js" server \
    --url "http://localhost:$port/mcp" --requirements "$rev" \
    --expected-failures "$here/conformance-baseline.yml" "$@" || status=1
done
exit $status
