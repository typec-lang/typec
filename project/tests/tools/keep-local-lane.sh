#!/usr/bin/env bash
# tests/tools/keep-local-lane.sh — the same VM built with TV_PLACED_KEEP_LOCAL.
#
# Why it exists: the define is off by default, so no other lane compiles or
# runs the code behind it.
#
# This script builds its own tree, because no other lane's tree has the define.
#
# Contract: the tree must build clean and pass the whole C battery. The
# local-queue test checks the placed push for the way the tree was built.
#
# Env:  BUILD_DIR (default build-keep-local)
set -u
ROOT="$(cd "$(dirname "$0")/../.." && pwd)"
BUILD_DIR="${BUILD_DIR:-$ROOT/build-keep-local}"
LOG="${TMPDIR:-/tmp}/keep-local-lane-build.log"

echo "keep-local-lane: configuring $BUILD_DIR with TV_PLACED_KEEP_LOCAL"
cmake -S "$ROOT" -B "$BUILD_DIR" -DCMAKE_BUILD_TYPE=Release \
      -DCMAKE_C_FLAGS="-DTV_PLACED_KEEP_LOCAL" >/dev/null || {
    echo "keep-local-lane: configure failed" >&2; exit 1; }

cmake --build "$BUILD_DIR" -j"$(getconf _NPROCESSORS_ONLN 2>/dev/null || echo 4)" \
      >"$LOG" 2>&1 || {
    echo "keep-local-lane: BUILD FAILED — see $LOG" >&2
    grep -E ' error: ' "$LOG" | head -20 >&2
    exit 1; }
echo "keep-local-lane: built clean"

BUILD_DIR="$BUILD_DIR/bin" bash "$ROOT/tests/tools/vm-tests.sh" || {
    echo "keep-local-lane: BATTERY FAILED" >&2; exit 1; }

echo "keep-local-lane: OK"
