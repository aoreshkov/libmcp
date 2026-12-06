#!/bin/sh
# SPDX-License-Identifier: Apache-2.0
# Runs the pinned MCP conformance suite's client scenarios against
# examples/everything_client (built with libcurl).
#
#   tests/conformance/run_client.sh <path/to/everything_client> [[rev:]scenario...]
#
# A scenario runs with --spec-version rev (default 2026-07-28). Results go to
# $MCP_CONFORMANCE_OUT if set.
# Needs Node.js and `npm ci --ignore-scripts` in tests/conformance first.
set -eu
here=$(cd "$(dirname "$0")" && pwd)
client=$(cd "$(dirname "$1")" && pwd)/$(basename "$1")
shift
# Without scenarios: the core (non-authorization) client scenarios of both
# requirement sets, each run with its revision.
if [ "$#" -eq 0 ]; then
  set -- 2026-07-28:tools_call 2026-07-28:request-metadata \
    2026-07-28:sep-2322-client-request-state 2026-07-28:http-standard-headers \
    2026-07-28:http-custom-headers 2026-07-28:http-invalid-tool-headers \
    2026-07-28:json-schema-ref-no-deref \
    2025-11-25:initialize 2025-11-25:tools_call \
    2025-11-25:elicitation-sep1034-client-defaults 2025-11-25:sse-retry
fi
failed=0
for entry in "$@"; do
  case "$entry" in
    *:*) rev=${entry%%:*}; scenario=${entry#*:} ;;
    *) rev=2026-07-28; scenario=$entry ;;
  esac
  echo "=== $scenario ($rev)"
  if ! node "$here/node_modules/@modelcontextprotocol/conformance/dist/index.js" client \
    --command "$client" --scenario "$scenario" --spec-version "$rev" --timeout 30000 \
    ${MCP_CONFORMANCE_OUT:+-o "$MCP_CONFORMANCE_OUT"}; then
    failed=$((failed + 1))
  fi
done
echo "client scenarios failed: $failed of $#"
[ "$failed" -eq 0 ]
