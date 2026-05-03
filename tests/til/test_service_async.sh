#!/usr/bin/env bash
# Copyright (c) 2026 Mark Deazley. All rights reserved.
# SPDX-License-Identifier: BSD-3-Clause
set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
PROJECT_DIR="$(cd "$SCRIPT_DIR/../.." && pwd)"
REPL="${ETIL_REPL:-$PROJECT_DIR/build-debug/bin/etil_repl}"

if [[ ! -x "$REPL" ]]; then
    echo "REPL not found at $REPL" >&2
    exit 1
fi

OUTPUT=$(cd "$PROJECT_DIR" && "$REPL" --quiet --data-dir "$PROJECT_DIR/data" 2>&1 <<'EOF'
include tests/til/test_service_async.til
/quit
EOF
)

echo "$OUTPUT"

fail() { echo "FAIL — $1"; exit 1; }

echo "$OUTPUT" | grep -q "^HANDLE "    || fail "HANDLE marker missing (<register> failed)"
echo "$OUTPUT" | grep -q "^REQID "     || fail "REQID marker missing (<call-async> didn't return)"

OUT=$(echo "$OUTPUT" | awk '/^OUT / { print int($2); exit }')
[[ -n "${OUT:-}" ]]  || fail "OUT marker missing (handler reply not delivered via obs)"
(( OUT == 50 ))      || fail "expected OUT 50 (k=5 * 10), got ${OUT}"

LIST_LEN=$(echo "$OUTPUT" | awk '/^LIST-LEN / { print int($2); exit }')
[[ -n "${LIST_LEN:-}" ]] || fail "LIST-LEN marker missing"
(( LIST_LEN >= 1 ))      || fail "expected at least 1 entry in <list>, got ${LIST_LEN}"

HANDLED=$(echo "$OUTPUT" | awk '/^HANDLED / { print int($2); exit }')
(( HANDLED == 1 ))       || fail "expected total_handled 1 after one async call, got ${HANDLED}"

DETACHED=$(echo "$OUTPUT" | awk '/^DETACHED / { print $2; exit }')
[[ "${DETACHED:-}" == "true" ]] || fail "expected detached=true after <detach>, got '${DETACHED}'"

echo "$OUTPUT" | grep -q "^DONE$"  || fail "DONE marker missing"

echo "PASS — service async + introspection round-trip"
