#!/usr/bin/env bash
# tests/tools/tsan-lane.sh — the ThreadSanitizer lane: the VM's concurrency
# test set, repeated, with zero tolerance for reports.
#
# Needs the TSAN build:
#   cmake -B build-tsan -DCMAKE_BUILD_TYPE=RelWithDebInfo -DTHRD_SAN=ON -DTV_TESTING=ON
#   cmake --build build-tsan -j"$(nproc)"
# This script builds nothing itself; it refuses to run without the binaries.
#
# Contract: zero ThreadSanitizer reports at REPEATS repeats is the bar; a
# single run is not evidence. Any report anywhere → non-zero exit, with the
# full stderr of every offending run preserved in the results file's sibling
# warnings log.
#
# Env:  BUILD_DIR (default build-tsan/bin) · REPEATS (default 25)
#       OUT (default tests/layered/results-tsan.tsv — lane-specific, never
#       a file another lane writes)
set -u
ROOT="$(cd "$(dirname "$0")/../.." && pwd)"
BUILD_DIR="${BUILD_DIR:-$ROOT/build-tsan/bin}"
REPEATS="${REPEATS:-25}"
OUT="${OUT:-$ROOT/tests/layered/results-tsan.tsv}"
WARN_LOG="${OUT%.tsv}-warnings.log"
mkdir -p "$(dirname "$OUT")"

# The concurrency set. Grown, not shrunk: add tests when new concurrent
# surface lands (the JIT will bring some).
TESTS=(
    typev_concurrency_test
    typev_pid_gen_wrap_test
    foreign_sweep_guard
    foreign_sweep_sanitizer
    foreign_mark_guard
    foreign_mark_sanitizer
    typev_race_test
    typev_channel_test
    typev_chan_thru_chan_test
    typev_select_test
    typev_select_ch_test
    typev_integration_test
    typev_export_dir_test
    typev_p10_visibility_m1
    typev_p10_visibility_m2
    typev_p10_visibility_m3
    typev_io_pool_test
    typevgc_cage_race_test
    typev_globals_test
    typev_ffi_blocking_test
)

# Programs of tests/e2e run under the TSAN typev: compiled once by the TSAN typec, each run
# must give its //@exit code. For concurrent surface that is compiled code, not VM code.
PROGRAMS=(
    await_all_many.tc
    await_all_crashed_slots.tc
)

if [ -z "$(ls "$BUILD_DIR"/typev_* 2>/dev/null)" ]; then
    echo "tsan-lane: no TSAN test binaries under $BUILD_DIR — build build-tsan first" >&2
    exit 2
fi
source "$ROOT/tests/tools/vm-diagnostics.sh"
gc_stress_available "$BUILD_DIR/typev" || exit 2
vm_require_diagnostic "$BUILD_DIR/typev_adoption_queue_test" share-san || exit 2

: > "$OUT"; : > "$WARN_LOG"
total_warn=0; total_badrc=0; ran=0; missing=0
printf "%-32s %6s %9s %8s\n" TEST RUNS WARNINGS BAD-EXIT
for t in "${TESTS[@]}"; do
    bin="$BUILD_DIR/$t"
    run=("$bin")
    case "$t" in
        typev_p10_visibility_m1|typev_p10_visibility_m3)
            run=(env TV_GC_STRESS=1 "$bin") ;;
        foreign_sweep_*|foreign_mark_*)
            bin="$BUILD_DIR/typev_adoption_queue_test"
            san=0
            case "$t" in *_sanitizer) san=1 ;; esac
            flag=--foreign-sweep
            case "$t" in foreign_mark_*) flag=--foreign-mark ;; esac
            run=(env TV_SHARE_SAN="$san" "$bin" "$flag")
            ;;
    esac
    if [ ! -x "$bin" ]; then
        echo "tsan-lane: MISSING binary: $t" >&2
        printf "%s\t0\tMISSING\n" "$t" >> "$OUT"
        missing=$((missing+1)); continue
    fi
    warn=0; badrc=0
    for ((i=1; i<=REPEATS; i++)); do
        err="$(mktemp)"
        "${run[@]}" >/dev/null 2>"$err"; rc=$?
        w=$(grep -c "WARNING: ThreadSanitizer" "$err" || true)
        if [ "$w" -gt 0 ]; then
            warn=$((warn+w))
            { echo "════ $t repeat $i (rc=$rc)"; cat "$err"; } >> "$WARN_LOG"
        fi
        [ "$rc" -ne 0 ] && badrc=$((badrc+1))
        rm -f "$err"
    done
    ran=$((ran+1)); total_warn=$((total_warn+warn)); total_badrc=$((total_badrc+badrc))
    printf "%-32s %6d %9d %8d\n" "$t" "$REPEATS" "$warn" "$badrc"
    printf "%s\t%d\t%d\t%d\n" "$t" "$REPEATS" "$warn" "$badrc" >> "$OUT"
done

for p in "${PROGRAMS[@]}"; do
    src="$ROOT/tests/e2e/$p"
    want="$(sed -n 's|^//@exit \([0-9][0-9]*\).*|\1|p' "$src" 2>/dev/null | head -1)"
    bc="$(mktemp)"
    if [ ! -x "$BUILD_DIR/typec" ] || [ ! -x "$BUILD_DIR/typev" ] || [ -z "$want" ] ||
       ! "$BUILD_DIR/typec" -c "$src" -o "$bc" >/dev/null 2>&1; then
        echo "tsan-lane: MISSING program: $p" >&2
        printf "%s\t0\tMISSING\n" "$p" >> "$OUT"
        missing=$((missing+1)); rm -f "$bc"; continue
    fi
    warn=0; badrc=0
    for ((i=1; i<=REPEATS; i++)); do
        err="$(mktemp)"
        "$BUILD_DIR/typev" "$bc" >/dev/null 2>"$err"; rc=$?
        w=$(grep -c "WARNING: ThreadSanitizer" "$err" || true)
        if [ "$w" -gt 0 ]; then
            warn=$((warn+w))
            { echo "════ $p repeat $i (rc=$rc)"; cat "$err"; } >> "$WARN_LOG"
        fi
        [ "$rc" -ne "$want" ] && badrc=$((badrc+1))
        rm -f "$err"
    done
    rm -f "$bc"
    ran=$((ran+1)); total_warn=$((total_warn+warn)); total_badrc=$((total_badrc+badrc))
    printf "%-32s %6d %9d %8d\n" "$p" "$REPEATS" "$warn" "$badrc"
    printf "%s\t%d\t%d\t%d\n" "$p" "$REPEATS" "$warn" "$badrc" >> "$OUT"
done

echo "----"
# An instrument that cannot do its job must exit non-zero: no binaries run,
# or any binary missing, is a lane failure — not a green line.
if [ "$ran" -eq 0 ]; then echo "tsan-lane: ran nothing"; exit 2; fi
if [ "$missing" -gt 0 ]; then echo "tsan-lane: $missing binaries missing"; exit 2; fi
# A crash is a lane failure even with zero TSan reports: a plain SIGABRT
# (assertion, non-race bug) doesn't print "WARNING: ThreadSanitizer" and
# was previously invisible to this check — a 100%-reproducible abort once
# reported CLEAN here because total_warn alone doesn't see exit codes.
if [ "$total_warn" -eq 0 ] && [ "$total_badrc" -eq 0 ]; then
    echo "tsan-lane: CLEAN — $ran tests and programs × $REPEATS repeats, zero reports → $OUT"
    exit 0
else
    [ "$total_warn" -gt 0 ] && echo "tsan-lane: $total_warn ThreadSanitizer warnings — see $WARN_LOG"
    [ "$total_badrc" -gt 0 ] && echo "tsan-lane: $total_badrc non-zero exits (crash/abort, not necessarily a TSan report) — see $OUT for per-test counts"
    exit 1
fi
