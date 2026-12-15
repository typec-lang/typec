#!/usr/bin/env bash
# tests/tools/lsan-lane.sh — the LeakSanitizer lane: the VM's test binaries
# with leak detection on, zero tolerance for an unsuppressed report.
#
# LeakSanitizer does not see mimalloc's heap, so the lane needs a tree built
# with the system allocator and AddressSanitizer:
#   cmake -B build-lsan -DCMAKE_BUILD_TYPE=RelWithDebInfo -DTV_USE_MIMALLOC=OFF -DADDR_SAN=ON
#   cmake --build build-lsan -j"$(nproc)"
# This script builds nothing itself; it refuses to run without the binaries.
#
# Suppressions: tests/tools/lsan.supp names the one class that is deliberate
# (a hand-built test program's literal table). Anything else is a finding.
#
# Env:  BUILD_DIR (default build-lsan/bin) · OUT (default tests/layered/results-lsan.tsv)
set -u
ROOT="$(cd "$(dirname "$0")/../.." && pwd)"
BUILD_DIR="${BUILD_DIR:-$ROOT/build-lsan/bin}"
OUT="${OUT:-$ROOT/tests/layered/results-lsan.tsv}"
LOG="${OUT%.tsv}.log"
SUPP="$ROOT/tests/tools/lsan.supp"
mkdir -p "$(dirname "$OUT")"
if [ -z "$(ls "$BUILD_DIR"/typev_* 2>/dev/null)" ]; then
    echo "lsan-lane: no test binaries under $BUILD_DIR — build the mimalloc-off ASan tree first" >&2
    exit 2
fi
if grep -q "TV_USE_MIMALLOC:BOOL=ON" "$BUILD_DIR/../CMakeCache.txt" 2>/dev/null; then
    echo "lsan-lane: $BUILD_DIR was built with mimalloc; LeakSanitizer sees nothing there" >&2
    exit 2
fi
export ASAN_OPTIONS="handle_segv=0:allow_user_segv_handler=1:detect_leaks=1:abort_on_error=0"
export LSAN_OPTIONS="suppressions=$SUPP:print_suppressions=0"
BUILD_DIR="$BUILD_DIR" bash "$ROOT/tests/tools/vm-tests.sh" > "$LOG" 2>&1
rc=$?
sed 's/\x1b\[[0-9;]*m//g' "$LOG" | grep -E "✗|Total tests|Passed:|Failed:" > "$OUT"
leaks=$(grep -c "ERROR: LeakSanitizer" "$LOG" || true)
cat "$OUT"
if [ "$rc" -eq 0 ] && [ "$leaks" -eq 0 ]; then
    echo "lsan-lane: CLEAN — no unsuppressed leak in any test binary → $LOG"
    exit 0
fi
echo "lsan-lane: $leaks binaries report leaks (vm-tests rc=$rc) — see $LOG"
exit 1
