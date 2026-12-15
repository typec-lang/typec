#!/usr/bin/env bash
# bench-ab.sh — the standard A/B benchmark run: two VMs, one bytecode, wall time
# AND peak RSS, reported per benchmark.
#
# Two things this exists to prevent, both of which have already happened:
#
#   Peak RSS is a first-class column, not an afterthought. A change that makes
#   the collector collect LESS runs faster and passes a timing gate more easily,
#   which is exactly backwards for a collector. Two of the remaining steps have
#   that failure mode, and nothing measured memory until now.
#
#   Per-benchmark medians are the verdict; the geomean is a summary line only.
#   A real 6.7% regression once passed a geomean gate reading 1.006.
#
# Benchmarks live OUTSIDE this repository, so BENCH_ROOT has no default: point it
# at the benchmarks tree (the directory holding compute/ and concurrency/). The
# path stays out of the repo deliberately.
#
# Protocol: ONE .tvbc per benchmark, compiled by the BASELINE tree's compiler and
# run by both VMs — otherwise the A/B measures the compiler too. hyperfine at
# -N -w 3 -r 5 (-r, not -m: -m is a floor with a default of 10).
#
# Usage:
#   BENCH_ROOT=<path> BASE_BUILD=<dir> STEP_BUILD=<dir> tests/tools/bench-ab.sh [name ...]
# Env:
#   RUNS=5            hyperfine -r value
#   RSS_REPEATS=3     peak-RSS samples per side (the max is reported)
#   ALT_PAIRS=12      alternating pairs for benchmarks in 'alt' mode
#   EXTRA_SET=...     extra benchmarks for this run, one 'name|subtree|mode|note'
#                     line each, appended to the standard set below
#   NOASM_CONTROL=1   ALSO run the same A/B with TV_NO_ASM=1. Required by the
#                     bench protocol for any change touching generated code: it
#                     shows whether a delta survives with the ASM interpreter
#                     disabled, i.e. whether it can be attributed to that change.
set -u
ROOT="$(cd "$(dirname "$0")/../.." && pwd)"

fail() { echo "bench-ab: $*" >&2; exit 2; }

[ -n "${BENCH_ROOT:-}" ] || fail "BENCH_ROOT is not set — point it at the benchmarks tree (holds compute/ and concurrency/); there is deliberately no default"
[ -d "$BENCH_ROOT" ]     || fail "BENCH_ROOT is not a directory: $BENCH_ROOT"
BASE_BUILD="${BASE_BUILD:-$ROOT/../typec-dev-base/build-release}"
STEP_BUILD="${STEP_BUILD:-$ROOT/build-release}"
[ -x "$BASE_BUILD/bin/typev" ] || fail "no baseline VM at $BASE_BUILD/bin/typev"
[ -x "$BASE_BUILD/bin/typec" ] || fail "no baseline compiler at $BASE_BUILD/bin/typec (the shared .tvbc must be built by the BASELINE tree)"
[ -x "$STEP_BUILD/bin/typev" ] || fail "no step VM at $STEP_BUILD/bin/typev"
command -v hyperfine >/dev/null || fail "hyperfine not on PATH"
[ -x /usr/bin/time ]           || fail "/usr/bin/time not found — needed for peak RSS"

RUNS="${RUNS:-5}"
RSS_REPEATS="${RSS_REPEATS:-3}"
WORK="$(mktemp -d)"; trap 'rm -rf "$WORK"' EXIT

# The standard set. Column 2 is the subtree; column 3 is the measurement mode;
# column 4 is what the benchmark actually exercises — recorded because a headline
# number was once attributed to a barrier change on a benchmark whose class has
# no pointer fields, so the barrier sequence short-circuits before it runs.
#
# Mode "alt" measures by ALTERNATING base and step run-by-run instead of using
# hyperfine. hyperfine runs every sample of one binary and then every sample of
# the other, so a short benchmark whose cost is dominated by process scheduling
# picks up any drift between the two blocks as if it were a difference. Measured:
# gc_pressure_conc read 1.1030 under hyperfine and 0.9583 alternating, twelve
# pairs, on the same two binaries.
STANDARD_SET=$(cat <<'SET'
gc_alloc_churn|compute|hyperfine|alloc + sweep across three size classes
gc_live_set|compute|hyperfine|mark cost against a large retained live set
gc_barrier_storm|compute|hyperfine|old->young stores; the barrier-hot benchmark
gc_huge_blocks|compute|hyperfine|above-threshold blocks, rolling live set
gc_frag|compute|hyperfine|fragmentation and free-list reuse
gc_pressure_conc|concurrency|alt|50 concurrent collectors; the multi-process axis
gc_stateful|concurrency|alt|per-process retained state; too short to time, RSS is the signal
struct_access|compute|hyperfine|field stores through a struct
closure|compute|hyperfine|closure allocation
sort|compute|hyperfine|array-heavy
string|compute|hyperfine|string allocation and interning
class_alloc_in_loop_long|compute|hyperfine|alloc-per-iteration; NB no pointer fields, so it does NOT exercise the write barrier
SET
)
[ -n "${EXTRA_SET:-}" ] && STANDARD_SET="$STANDARD_SET"$'\n'"$EXTRA_SET"

# Peak RSS in MB: max over RSS_REPEATS samples. Peak is a maximum already, so the
# max of several runs is the honest summary rather than a mean.
peak_rss_mb() {
    local bin="$1" bc="$2" best=0 i out kb
    for ((i=0; i<RSS_REPEATS; i++)); do
        if [ "$(uname)" = "Darwin" ]; then
            out=$(/usr/bin/time -l "$bin" "$bc" 2>&1 >/dev/null) || return 1
            kb=$(echo "$out" | awk '/maximum resident set size/{print $1; exit}')   # bytes
        else
            out=$(/usr/bin/time -f 'maxrss_kb %M' "$bin" "$bc" 2>&1 >/dev/null) || return 1
            kb=$(echo "$out" | awk '/^maxrss_kb/{print $2*1024; exit}')            # GNU time reports KB
        fi
        [ -n "$kb" ] || return 1
        (( kb > best )) && best=$kb
    done
    awk -v b="$best" 'BEGIN{printf "%.1f", b/1048576}'
}

# Alternating A/B: one base run, one step run, repeated. Interleaving means any
# drift over the measurement window lands on BOTH sides instead of only the one
# that happened to run second. Prints "<base_ms> <step_ms> <ratio>".
alt_measure() {
    local basebin="$1" stepbin="$2" bc="$3" n="$4" i b s
    local bl="" sl=""
    for ((i=0; i<3; i++)); do "$basebin" "$bc" >/dev/null 2>&1; "$stepbin" "$bc" >/dev/null 2>&1; done
    for ((i=0; i<n; i++)); do
        b=$( { /usr/bin/time -p "$basebin" "$bc" >/dev/null; } 2>&1 | awk '/^real/{print $2}')
        s=$( { /usr/bin/time -p "$stepbin" "$bc" >/dev/null; } 2>&1 | awk '/^real/{print $2}')
        bl="$bl $b"; sl="$sl $s"
    done
    python3 -c '
import sys, statistics as st
b=[float(x) for x in sys.argv[1].split()]
s=[float(x) for x in sys.argv[2].split()]
mb, ms = st.median(b), st.median(s)
print("%.1f %.1f %.4f" % (mb*1000, ms*1000, (ms/mb if mb else 0)))
' "$bl" "$sl"
}

run_set() {
    local label="$1" extra_env="$2"
    shift 2   # remaining args are benchmark-name filters, if any
    echo
    echo "=============================================================================="
    echo "bench-ab: $label"
    echo "  base: $BASE_BUILD/bin/typev"
    echo "  step: $STEP_BUILD/bin/typev"
    echo "=============================================================================="
    printf '%-26s %9s %9s %8s %9s %9s %8s  %s\n' benchmark base_ms step_ms ratio base_MB step_MB rss how
    printf '%-26s %9s %9s %8s %9s %9s %8s  %s\n' -------------------------- --------- --------- -------- --------- --------- -------- ---

    local ratios="" rss_ratios="" worst="" worst_r=0 any=0
    while IFS='|' read -r name subtree mode note; do
        [ -z "$name" ] && continue
        if [ $# -gt 0 ]; then
            local want=0 a
            for a in "$@"; do [ "$a" = "$name" ] && want=1; done
            [ $want -eq 1 ] || continue
        fi
        local dir="$BENCH_ROOT/$subtree/$name/typec"
        [ -f "$dir/module.json" ] || { echo "bench-ab: no module.json at $dir" >&2; return 1; }
        local bc="$WORK/$name.tvbc"
        "$BASE_BUILD/bin/typec" -c "$dir" -o "$bc" >/dev/null 2>&1 && [ -s "$bc" ] \
            || { echo "bench-ab: baseline compiler failed on $name" >&2; return 1; }

        local base_ms step_ms ratio
        if [ "$mode" = "alt" ]; then
            read -r base_ms step_ms ratio < <(env $extra_env bash -c \
                "$(declare -f alt_measure); alt_measure '$BASE_BUILD/bin/typev' '$STEP_BUILD/bin/typev' '$bc' ${ALT_PAIRS:-12}") \
                || { echo "bench-ab: alternating measurement failed on $name" >&2; return 1; }
        else
            local json="$WORK/$name.json"
            env $extra_env hyperfine -N -w 3 -r "$RUNS" --export-json "$json" \
                -n base "$BASE_BUILD/bin/typev $bc" \
                -n step "$STEP_BUILD/bin/typev $bc" >/dev/null 2>&1 \
                || { echo "bench-ab: hyperfine failed on $name" >&2; return 1; }
            read -r base_ms step_ms ratio < <(python3 -c '
import json,sys
d=json.load(open(sys.argv[1]))
m={b["command"]:sorted(b["times"])[len(b["times"])//2] for b in d["results"]}
print("%.1f %.1f %.4f" % (m["base"]*1000, m["step"]*1000, m["step"]/m["base"]))
' "$json")
        fi
        local base_mb step_mb rss_ratio
        base_mb=$(env $extra_env bash -c "$(declare -f peak_rss_mb); RSS_REPEATS=$RSS_REPEATS peak_rss_mb '$BASE_BUILD/bin/typev' '$bc'") || return 1
        step_mb=$(env $extra_env bash -c "$(declare -f peak_rss_mb); RSS_REPEATS=$RSS_REPEATS peak_rss_mb '$STEP_BUILD/bin/typev' '$bc'") || return 1
        rss_ratio=$(awk -v a="$base_mb" -v b="$step_mb" 'BEGIN{ if (a>0) printf "%.4f", b/a; else print "n/a" }')

        printf '%-26s %9s %9s %8s %9s %9s %8s  %s\n' "$name" "$base_ms" "$step_ms" "$ratio" "$base_mb" "$step_mb" "$rss_ratio" "$mode"
        ratios="$ratios $ratio"; rss_ratios="$rss_ratios $rss_ratio"; any=1
        awk -v r="$ratio" -v w="$worst_r" 'BEGIN{exit !(r>w)}' && { worst_r=$ratio; worst=$name; }
    done <<< "$STANDARD_SET"

    [ $any -eq 1 ] || { echo "bench-ab: no benchmarks matched" >&2; return 1; }

    python3 - "$ratios" "$rss_ratios" "$worst" "$worst_r" <<'PY'
import sys, math
def geo(v):
    v=[float(x) for x in v.split() if x not in ("n/a","")]
    return math.exp(sum(math.log(x) for x in v)/len(v)) if v else float("nan")
print()
print(f"  geomean time {geo(sys.argv[1]):.4f}   geomean peak RSS {geo(sys.argv[2]):.4f}   (SUMMARY ONLY)")
print(f"  VERDICT is per-benchmark: worst time ratio {float(sys.argv[4]):.4f} on {sys.argv[3]}")
print("  A per-benchmark ratio above ~1.03 goes back out or gets explained,")
print("  and a peak-RSS ratio above ~1.05 does too — a collector that collects")
print("  less looks faster.")
PY
}

run_set "wall time + peak RSS (ASM interpreter ON)" "" "$@" || exit 1

if [ -n "${NOASM_CONTROL:-}" ]; then
    run_set "CONTROL: same two binaries with TV_NO_ASM=1" "TV_NO_ASM=1" "$@" || exit 1
    echo
    echo "  The control disables the ASM interpreter. A delta that persists here"
    echo "  cannot be attributed to a change in generated code."
fi
