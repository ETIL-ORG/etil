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
include tests/til/test_service_e2e_multisession.til
/quit
EOF
)

echo "$OUTPUT"

fail() { echo "FAIL — $1"; exit 1; }

# Both services registered and got non-zero handles.
echo "$OUTPUT" | grep -q "^HANDLE-ADD "  || fail "HANDLE-ADD missing — math.add register failed"
echo "$OUTPUT" | grep -q "^HANDLE-MUL "  || fail "HANDLE-MUL missing — math.mul register failed"

# Round-trip results.
SUM=$(echo "$OUTPUT" | awk '/^SUM / { print int($2); exit }')
[[ -n "${SUM:-}" ]] || fail "SUM marker missing"
(( SUM == 42 ))     || fail "expected SUM 42 (17+25), got ${SUM}"

PROD=$(echo "$OUTPUT" | awk '/^PROD / { print int($2); exit }')
[[ -n "${PROD:-}" ]] || fail "PROD marker missing"
(( PROD == 42 ))     || fail "expected PROD 42 (6*7), got ${PROD}"

# Stats on a missing service surfaces "not-found" via the error map.
echo "$OUTPUT" | grep -q "^MISS not-found" || fail "MISS marker missing/wrong"

# Detach flips the flag and the service still works after detach.
DETACHED=$(echo "$OUTPUT" | awk '/^DETACHED / { print $2; exit }')
[[ "${DETACHED:-}" == "true" ]] || fail "expected DETACHED true, got '${DETACHED}'"

DSUM=$(echo "$OUTPUT" | awk '/^DETACHED-SUM / { print int($2); exit }')
[[ -n "${DSUM:-}" ]] || fail "DETACHED-SUM marker missing"
(( DSUM == 3 ))      || fail "expected DETACHED-SUM 3 (1+2), got ${DSUM}"

# Done marker must land.
echo "$OUTPUT" | grep -q "^DONE$" || fail "DONE marker missing"

echo "PASS — service E2E (register + call + list + stats + detach + unregister)"
