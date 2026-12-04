#!/usr/bin/env bash
# Copyright (c) 2026 Mark Deazley. All rights reserved.
# SPDX-License-Identifier: BSD-3-Clause
# Build all ETIL dependencies for CI.
# Builds both debug and release into the prefix directory.
#
# Usage:
#   ./ci/deps/build-deps.sh [PREFIX]
#
# Default PREFIX: /opt/etil-deps/v1
# Run inside the CI container for ABI compatibility.

set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "$0")" && pwd)"
PREFIX="${1:-/opt/etil-deps/v1}"
MODE_ARG="${2:-all}"  # debug|release|all

echo "=== Building ETIL dependencies ==="
echo "Prefix: $PREFIX"
echo "Mode:   $MODE_ARG"
echo "Script: $SCRIPT_DIR/CMakeLists.txt"
echo ""

# Determine which modes to build
case "$MODE_ARG" in
    debug)   MODES="debug" ;;
    release) MODES="release" ;;
    all)     MODES="debug release" ;;
    *)
        echo "Error: invalid mode '$MODE_ARG' (expected: debug|release|all)"
        exit 1
        ;;
esac

for MODE in $MODES; do
    INSTALL_DIR="$PREFIX/$MODE"
    BUILD_DIR="/tmp/etil-deps-build-$MODE"

    if [ "$MODE" = "debug" ]; then
        BUILD_TYPE="Debug"
    else
        BUILD_TYPE="Release"
    fi

    echo "--- Building $MODE ($BUILD_TYPE) ---"
    echo "Install: $INSTALL_DIR"
    echo "Build:   $BUILD_DIR"

    mkdir -p "$INSTALL_DIR"
    rm -rf "$BUILD_DIR"

    cmake -GNinja \
        -DCMAKE_BUILD_TYPE="$BUILD_TYPE" \
        -DDEPS_INSTALL_PREFIX="$INSTALL_DIR" \
        -S "$SCRIPT_DIR" \
        -B "$BUILD_DIR"

    # ETIL_JOBS, when present in the ENVIRONMENT, bounds the whole build at
    # about ETIL_JOBS compiles: dependencies build one at a time (-j1), each
    # with ETIL_JOBS jobs (CMAKE_BUILD_PARALLEL_LEVEL). CI sets 2 on a small
    # host. scripts/env.sh does not export ETIL_JOBS, so a local run without
    # it keeps the historical -j4 and per-dependency default parallelism.
    if [ -n "${ETIL_JOBS:-}" ]; then
        CMAKE_BUILD_PARALLEL_LEVEL="$ETIL_JOBS" ninja -j1 -C "$BUILD_DIR"
    else
        ninja -j4 -C "$BUILD_DIR"
    fi

    echo "--- $MODE complete ---"
    echo ""
done

# Copy manifest for version tracking
cp "$SCRIPT_DIR/manifest.json" "$PREFIX/manifest.json"

echo "=== All dependencies built ==="
echo "Debug:   $PREFIX/debug"
echo "Release: $PREFIX/release"
echo "Manifest: $PREFIX/manifest.json"
