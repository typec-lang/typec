#!/usr/bin/env bash
# tests/tools/switch-lane.sh — the switch-dispatch lane: the same VM built
# with TV_USE_COMPUTED_GOTO=0, which is the arm MSVC takes.
#
# Why it exists: gcc, clang and icc all auto-select computed goto, so nothing
# on a developer machine compiles the switch arm. It had 247 compile errors
# the first time anyone tried, having never been built since it was written.
#
# This script builds its own tree, because no other lane's tree has the
# define and an incremental build of one that does not would not pick it up.
#
# Contract: the arm must build clean, pass the whole C battery, and run the
# layered corpus with the same result as the computed-goto interpreter.
#
# Env:  BUILD_DIR (default build-switch) · TYPEC (default build/bin/typec —
#       the compiler is engine-independent, so a normal build is fine)
set -u
ROOT="$(cd "$(dirname "$0")/../.." && pwd)"
BUILD_DIR="${BUILD_DIR:-$ROOT/build-switch}"
TYPEC="${TYPEC:-$ROOT/build/bin/typec}"

echo "switch-lane: configuring $BUILD_DIR with TV_USE_COMPUTED_GOTO=0"
cmake -S "$ROOT" -B "$BUILD_DIR" -DCMAKE_BUILD_TYPE=Release \
      -DCMAKE_C_FLAGS="-DTV_USE_COMPUTED_GOTO=0" >/dev/null || {
    echo "switch-lane: configure failed" >&2; exit 1; }

cmake --build "$BUILD_DIR" -j"$(getconf _NPROCESSORS_ONLN 2>/dev/null || echo 4)" \
      >/tmp/switch-lane-build.log 2>&1 || {
    echo "switch-lane: BUILD FAILED — see /tmp/switch-lane-build.log" >&2
    grep -E ' error: ' /tmp/switch-lane-build.log | head -20 >&2
    exit 1; }
echo "switch-lane: built clean"

BUILD_DIR="$BUILD_DIR/bin" bash "$ROOT/tests/tools/vm-tests.sh" || {
    echo "switch-lane: BATTERY FAILED" >&2; exit 1; }

[ -x "$TYPEC" ] || { echo "switch-lane: no typec at $TYPEC" >&2; exit 1; }
TYPEC="$TYPEC" TYPEV="$BUILD_DIR/bin/typev" TV_NO_ASM=1 \
    OUT="$ROOT/tests/layered/results-switch.tsv" \
    bash "$ROOT/tests/tools/layered-suite.sh" || {
    echo "switch-lane: CORPUS FAILED" >&2; exit 1; }

echo "switch-lane: OK"
