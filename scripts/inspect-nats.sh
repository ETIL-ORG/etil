#!/usr/bin/env bash
# Copyright (c) 2026 Mark Deazley. All rights reserved.
# SPDX-License-Identifier: BSD-3-Clause
#
# inspect-nats.sh — Read-only inspection of the deployed NATS broker:
#   1. etil-net Docker bridge membership (containers + IPs)
#   2. ESTABLISHED TCP connections into nats:4222 with per-client counts
#   3. Per-connection identity from NATS /connz (cid, role, subject, msgs)
#
# All commands are read-only; safe to run against production at any time.
# Requires: ssh access to the deployment host (set via ETIL_SSH_HOST or
# the equivalent in your ~/.ssh/config); jq on the remote host; the
# `nats` container exposing its monitoring HTTP endpoint on 127.0.0.1:8222
# (default per deploy/production/docker-compose.prod.yml).

set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
source "$SCRIPT_DIR/env.sh"

usage() {
    cat <<EOF
Usage: $(basename "$0") [section]

Sections (omit to print all):
  network    docker network inspect etil-net (containers + IPs)
  conns      ESTABLISHED TCP conns into nats:4222 (counts per client)
  identity   per-connection identity from /connz (cid, msgs, subjects)

Environment:
  ETIL_SSH_HOST  ssh target (default: $ETIL_SSH_HOST)
EOF
    exit 0
}

case "${1:-}" in -h|--help) usage ;; esac

SECTION="${1:-all}"

remote() {
    ssh "$ETIL_SSH_HOST" "$@"
}

show_network() {
    echo "=== etil-net membership ==="
    remote 'docker network inspect etil-net --format "{{range .Containers}}{{.Name}}\t{{.IPv4Address}}{{println}}{{end}}"'
}

show_conns() {
    echo "=== ESTABLISHED TCP into nats:4222 (per-client counts) ==="
    remote 'docker exec nats netstat -tn 2>/dev/null | awk "/:4222.*ESTABLISHED/ {n=split(\$5,a,\":\"); print a[n-1]}" | sort | uniq -c'
}

show_identity() {
    echo "=== per-connection identity from /connz ==="
    remote 'curl -s http://127.0.0.1:8222/connz?subs=1 | jq ".connections | map({cid, ip, port, in_msgs, out_msgs, idle, subjects: (.subscriptions_list // [])})"'
}

case "$SECTION" in
    network)  show_network ;;
    conns)    show_conns ;;
    identity) show_identity ;;
    all)      show_network; echo; show_conns; echo; show_identity ;;
    *)        echo "Unknown section: $SECTION"; usage ;;
esac
