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
include tests/til/test_service_basic.til
/quit
EOF
)

echo "$OUTPUT"

# Handler must produce RESULT 43 — i.e. n=42 incremented to 43.
RESULT=$(echo "$OUTPUT" | awk '/^RESULT/ { print int($2); exit }')
if [[ -z "${RESULT:-}" ]]; then
    echo "FAIL — no RESULT marker in REPL output"
    exit 1
fi
if (( RESULT != 43 )); then
    echo "FAIL — expected RESULT 43, got ${RESULT}"
    exit 1
fi

if ! echo "$OUTPUT" | grep -q "^DONE$"; then
    echo "FAIL — DONE marker missing (test did not complete)"
    exit 1
fi

if ! echo "$OUTPUT" | grep -q "^HANDLE "; then
    echo "FAIL — HANDLE marker missing (<register> may have failed)"
    exit 1
fi

echo "PASS — service round-trip <register>/<call>/<reply>"
