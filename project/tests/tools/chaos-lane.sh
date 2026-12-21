#!/usr/bin/env bash
# tests/tools/chaos-lane.sh — the chaos lane: the scheduler's concurrency test
# set built with TV_CHAOS_HOOKS and ThreadSanitizer together, repeated. Every
# state transition yields the thread first, so interleavings that plain timing
# rarely produces are forced.
#
# Needs the chaos build (GCC or Clang: the yield report uses a constructor):
#   cmake -B build-chaos -DCMAKE_BUILD_TYPE=RelWithDebInfo -DTHRD_SAN=ON -DTV_CHAOS_HOOKS=ON
#   cmake --build build-chaos -j"$(getconf _NPROCESSORS_ONLN)"
# This script builds nothing itself; it refuses to run without the binaries.
#
# Contract: zero ThreadSanitizer reports, zero bad exits, and a non-zero yield
# count for every test at REPEATS repeats. Exit 0: clean. Exit 1: findings (a
# report, a crash, an abort or a timeout). Exit 2: cannot judge (no binaries,
# a binary missing, or a test that never yielded while exiting cleanly — built
# without the hooks). Findings are reported before the zero-yield verdict.
#
# Env:  BUILD_DIR (default build-chaos/bin) · REPEATS (default 25)
#       TV_TEST_TIMEOUT (seconds per run, default 300)
#       TV_CHAOS_DELAY_MS (optional, 1, 2 or 5, checked on every run)
#       OUT (default tests/layered/results-chaos.tsv)
set -u
ROOT="$(cd "$(dirname "$0")/../.." && pwd)"
BUILD_DIR="${BUILD_DIR:-$ROOT/build-chaos/bin}"
REPEATS="${REPEATS:-25}"
OUT="${OUT:-$ROOT/tests/layered/results-chaos.tsv}"
WARN_LOG="${OUT%.tsv}-warnings.log"
mkdir -p "$(dirname "$OUT")"

TEST_TIMEOUT="${TV_TEST_TIMEOUT:-300}"
if command -v timeout >/dev/null 2>&1; then
    TIMEOUT_CMD=(timeout -s KILL "$TEST_TIMEOUT")
elif command -v gtimeout >/dev/null 2>&1; then
    TIMEOUT_CMD=(gtimeout -s KILL "$TEST_TIMEOUT")
else
    TIMEOUT_CMD=()
    echo "chaos-lane: no timeout tool found; tests run unbounded" >&2
fi

TESTS=(
    typev_packed_state_test
    typev_runnext_test
    typev_local_queue_test
    typev_deque_growth_test
    typev_race_test
    typev_adoption_queue_test
    typev_pid_gen_wrap_test
    typev_channel_test
    typev_chan_thru_chan_test
    typev_select_test
    typev_select_ch_test
    typev_integration_test
    typev_concurrency_test
    typev_io_soak_test
)

if [ -z "$(ls "$BUILD_DIR"/typev_* 2>/dev/null)" ]; then
    echo "chaos-lane: no test binaries under $BUILD_DIR — build build-chaos first" >&2
    exit 2
fi

: > "$OUT"; : > "$WARN_LOG"
total_warn=0; total_badrc=0; inert=0; ran=0; missing=0
printf "%-32s %6s %9s %8s %10s\n" TEST RUNS WARNINGS BAD-EXIT YIELDS
for t in "${TESTS[@]}"; do
    bin="$BUILD_DIR/$t"
    if [ ! -x "$bin" ]; then
        echo "chaos-lane: MISSING binary: $t" >&2
        printf "%s\t0\tMISSING\n" "$t" >> "$OUT"
        missing=$((missing+1)); continue
    fi
    warn=0; badrc=0; yields=0
    for ((i=1; i<=REPEATS; i++)); do
        err="$(mktemp)"
        "${TIMEOUT_CMD[@]}" "$bin" >/dev/null 2>"$err"; rc=$?
        w=$(grep -c "WARNING: ThreadSanitizer" "$err" || true)
        y=$(sed -n 's/^chaos yields: \([0-9]*\)$/\1/p' "$err" | tail -1)
        yields=$((yields + ${y:-0}))
        if [ -n "${TV_CHAOS_DELAY_MS:-}" ] && [ "$rc" -eq 0 ] &&
           ! grep -Fxq "chaos delay: $TV_CHAOS_DELAY_MS ms" "$err"; then
            echo "chaos-lane: $t repeat $i missing requested delay ($TV_CHAOS_DELAY_MS ms)" >&2
            inert=$((inert+1))
        fi
        if [ "$w" -gt 0 ] || [ "$rc" -ne 0 ]; then
            { echo "════ $t repeat $i (rc=$rc)"; cat "$err"; } >> "$WARN_LOG"
        fi
        warn=$((warn+w))
        [ "$rc" -ne 0 ] && badrc=$((badrc+1))
        rm -f "$err"
    done
    [ "$yields" -eq 0 ] && [ "$badrc" -eq 0 ] && inert=$((inert+1))
    ran=$((ran+1)); total_warn=$((total_warn+warn)); total_badrc=$((total_badrc+badrc))
    printf "%-32s %6d %9d %8d %10d\n" "$t" "$REPEATS" "$warn" "$badrc" "$yields"
    printf "%s\t%d\t%d\t%d\t%d\n" "$t" "$REPEATS" "$warn" "$badrc" "$yields" >> "$OUT"
done

echo "----"
if [ "$ran" -eq 0 ]; then echo "chaos-lane: ran nothing"; exit 2; fi
if [ "$missing" -gt 0 ]; then echo "chaos-lane: $missing binaries missing"; exit 2; fi
if [ "$total_warn" -gt 0 ] || [ "$total_badrc" -gt 0 ]; then
    [ "$total_warn" -gt 0 ] && echo "chaos-lane: $total_warn ThreadSanitizer warnings — see $WARN_LOG"
    [ "$total_badrc" -gt 0 ] && echo "chaos-lane: $total_badrc non-zero exits (crash, abort or timeout) — see $WARN_LOG"
    exit 1
fi
if [ "$inert" -gt 0 ]; then
    echo "chaos-lane: $inert missing yield or requested delay checks — verify TV_CHAOS_HOOKS and TV_CHAOS_DELAY_MS"
    exit 2
fi
echo "chaos-lane: CLEAN — $ran tests × $REPEATS repeats, zero reports, hooks live → $OUT"
exit 0
