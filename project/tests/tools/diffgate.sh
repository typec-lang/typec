#!/bin/bash
# diffgate.sh — the optimizer's DIFFERENTIAL GATE. A pass must not change what a
# program DOES. This compiles every program twice, with the optimizer OFF and ON,
# runs both, and requires the observable behaviour to be identical.
#
# WHAT THE PREVIOUS VERSION COULD NOT SEE (all four repaired here, all four found
# by reading it rather than running it — it printed PASS through every one):
#   1. its e2e and mt-check runs were piped to `tail -1`, so their exit status was
#      discarded and those four runs could not fail the gate;
#   2. both sides ran TV_NO_ASM=1, so the DynASM engine that ships was never
#      executed — an optimizer bug visible only under the native handlers passed;
#   3. it compared stdout only, never exit codes;
#   4. its corpus was tests/stress/programs, where 993 of 1014 programs print
#      nothing: 98% of the differential compared "" to "".
#
# THE ORACLE IS THE EXIT CODE, WITH STDOUT AS A SECOND WITNESS. Almost no corpus
# program prints, but every layered layer2 program is a self-checking TestUnit
# suite (exit 0 / 1) and every stress program carries //@exit. That is the
# observable a pass must preserve. Stdout is compared as well, for the few that
# do print — it is never the only thing compared.
#
# THREE RUNS PER PROGRAM PER SIDE, because the failure modes differ:
#   asm      the shipping DynASM engine (the default);
#   interp   TV_NO_ASM=1, the C interpreter;
#   gcstress TV_GC_STRESS=1 on the interpreter — a pass that shortens or moves a
#            live range can un-root a live object, and only a forced collection
#            between the store and the read makes that visible.
# Each box therefore gates its own architecture's engine; the arm64 box reruns
# this for its own handlers.
#
# A program whose OFF side is nondeterministic (two OFF runs disagree) is skipped
# and counted, never silently passed. A `//@check-error` program is one the
# compiler must REJECT; there the gate asks whether OFF and ON agree on rejecting
# it -- the first full-corpus run counted all 43 of them as compile failures.
# Programs run in parallel (PAR): a serial run measured 46 min wall for 2 min of
# CPU, all of it process spawn.
#
# Usage: tests/tools/diffgate.sh [passes]      (default: the default-enabled set)
#   TYPEC / TYPEV   binaries (no build/bin default — a stale tree once shadowed a fresh one)
#   SET             corpus dirs, space-separated; default: layered layer2 + stress
#   LIMIT           cap programs per corpus dir (0 = all)
#   PAR             parallel programs (default nproc); the cost is process spawn, not CPU
set -u
ROOT=$(cd "$(dirname "$0")/../.." && pwd)
PASSES=${1:-}
[ -n "${TYPEC:-}" ] || { echo "diffgate: TYPEC is not set — pass TYPEC=<path>/typec explicitly" >&2; exit 3; }
[ -n "${TYPEV:-}" ] || { echo "diffgate: TYPEV is not set — pass TYPEV=<path>/typev explicitly" >&2; exit 3; }
TYPECDEV="${TYPECDEV:-$(dirname "$TYPEC")/typec-dev}"
[ -x "$TYPEC" ]    || { echo "diffgate: no typec at $TYPEC" >&2; exit 3; }
[ -x "$TYPEV" ]    || { echo "diffgate: no typev at $TYPEV" >&2; exit 3; }
[ -x "$TYPECDEV" ] || { echo "diffgate: no typec-dev at $TYPECDEV" >&2; exit 3; }
source "$ROOT/tests/tools/vm-diagnostics.sh"
gc_stress_available "$TYPEV" || exit 3
export TYPEV
SET=${SET:-"$ROOT/tests/layered/corpus/layer2 $ROOT/tests/stress/programs"}
LIMIT=${LIMIT:-0}
PAR=${PAR:-$(nproc 2>/dev/null || echo 8)}
TMP=$(mktemp -d); trap 'rm -rf "$TMP"' EXIT
fail=0

# ---- 1. the two harnesses that have their own oracle: their EXIT STATUS gates ----
# (before: `| tail -1` threw the status away)
run_gated() {   # label, then the command
    local label=$1; shift
    "$@" > "$TMP/h.log" 2>&1; local rc=$?
    echo "== $label: $(tail -1 "$TMP/h.log")  (rc=$rc)"
    [ "$rc" -eq 0 ] || { echo "   diffgate: $label FAILED"; fail=1; }
}
run_gated "e2e OFF" env TYPEC_OPT=none          "$TYPECDEV" e2e      "$ROOT/tests/e2e"
run_gated "e2e ON"  env TYPEC_OPT="${PASSES:-}" "$TYPECDEV" e2e      "$ROOT/tests/e2e"
run_gated "mt OFF"  env TYPEC_OPT=none          "$TYPECDEV" mt-check "$ROOT/tests/e2e"
run_gated "mt ON"   env TYPEC_OPT="${PASSES:-}" "$TYPECDEV" mt-check "$ROOT/tests/e2e"

# ---- 2. the behavioural differential: exit code + stdout, three engines ----
# run <tvbc> <mode> <dir>  →  prints "<rc>|<sha of stdout>"
# Each program executes from ITS OWN directory — the same contract
# tests/stress/run.sh keeps (`cd "$d"` before typev). Without it every
# program ran from the gate's launch cwd, PAR-wide at once, and the
# fs-touching ffi programs collided on shared fixture paths: on the first
# arm64 run ffi_008_dir_nested_walk read off=42 / on=15 purely from a
# neighbour stomping its tree mid-walk (alone in its own dir it is 42/42
# on every engine, both sides, deterministically). The OFF-nondeterminism
# guard only catches that when the two OFF runs happen to disagree.
run() {
    local bc=$1 mode=$2 dir=$3 out rc
    # The fs dir-tests build ./<prog>_scratch in their cwd; a lane that crashed
    # or timed out leaves the tree and poisons every later lane of the same
    # program (the double-OFF check below then reads it as nondeterminism).
    # Lanes of one program are sequential within check_one, so this is safe.
    rm -rf "$dir"/*_scratch 2>/dev/null
    case $mode in
        asm)      out=$(cd "$dir" && timeout 30 "$TYPEV" "$bc" 2>/dev/null); rc=$? ;;
        interp)   out=$(cd "$dir" && TV_NO_ASM=1 timeout 30 "$TYPEV" "$bc" 2>/dev/null); rc=$? ;;
        gcstress) out=$(cd "$dir" && TV_NO_ASM=1 TV_GC_STRESS=1 timeout 120 "$TYPEV" "$bc" 2>/dev/null); rc=$? ;;
    esac
    printf '%s|%s' "$rc" "$(printf '%s' "$out" | grep -v '^typev:' | sha256sum | cut -c1-16)"
}

echo "== behavioural differential (OFF vs ON), exit code + stdout, asm / interp / gcstress  (PAR=$PAR)"
# One program per invocation, results as a one-line verdict file so the parallel
# runs never interleave. A negative program (`//@check-error`) is one the compiler
# must REJECT: the gate's question there is whether OFF and ON agree on rejecting
# it, not whether it compiles.
check_one() {
    local d=$1 src name a b tag
    src="$d/src/main.tc"; [ -f "$src" ] || src="$d/main.tc"
    name=$(basename "$d"); a="$TMP/$name.off.tvbc"; b="$TMP/$name.on.tvbc"
    local head1; head1=$(head -1 "$src")
    local negative=0; [ "${head1#//@check-error}" != "$head1" ] && negative=1
    TYPEC_OPT=none          "$TYPEC" -c "$src" -o "$a" >/dev/null 2>&1; local ra=$?
    TYPEC_OPT="${PASSES:-}" "$TYPEC" -c "$src" -o "$b" >/dev/null 2>&1; local rb=$?
    if [ "$negative" -eq 1 ]; then
        if [ "$ra" -ne 0 ] && [ "$rb" -ne 0 ]; then echo "OK rejected-both" > "$TMP/v.$name"
        else echo "DIFF negative program: OFF rc=$ra ON rc=$rb (one side accepted a program that must be rejected)" > "$TMP/v.$name"; fi
        return
    fi
    if [ "$ra" -ne 0 ] || [ ! -f "$a" ]; then echo "CFAIL OFF compile fail" > "$TMP/v.$name"; return; fi
    if [ "$rb" -ne 0 ] || [ ! -f "$b" ]; then echo "CFAIL ON compile fail"  > "$TMP/v.$name"; return; fi
    # byte-identical OFF/ON is proof of identical behaviour: no execution needed
    if cmp -s "$a" "$b"; then echo "OK byte-identical" > "$TMP/v.$name"; rm -f "$a" "$b"; return; fi
    local mode oa oa2 ob
    for mode in asm interp gcstress; do
        oa=$(run "$a" $mode "$d"); oa2=$(run "$a" $mode "$d")
        # Both OFF results go in the verdict: a program that FAILS and leaves a scratch tree behind
        # makes its second run fail differently (exit 1 on the leftover), and "nondeterministic"
        # alone read as flakiness when it was a real forced-GC failure (ffi_002/007/009, 2026-08-28).
        if [ "$oa" != "$oa2" ]; then echo "SKIP [$mode] nondeterministic OFF side: run1=${oa%%|*}/${oa##*|} run2=${oa2%%|*}/${oa2##*|}" > "$TMP/v.$name"; rm -f "$a" "$b"; return; fi
        ob=$(run "$b" $mode "$d")
        if [ "$oa" != "$ob" ]; then
            echo "DIFF [$mode] BEHAVIOUR DIFF off=${oa%%|*}/${oa##*|} on=${ob%%|*}/${ob##*|}" > "$TMP/v.$name"; rm -f "$a" "$b"; return
        fi
    done
    echo "OK behaviour-identical on 3 engines" > "$TMP/v.$name"; rm -f "$a" "$b"
}
export -f check_one run; export TYPEC TYPEV TMP PASSES

dirs=()
for corpus in $SET; do
    count=0
    for d in "$corpus"/*/; do
        { [ -f "$d/src/main.tc" ] || [ -f "$d/main.tc" ]; } || continue
        [ "$LIMIT" -gt 0 ] && [ "$count" -ge "$LIMIT" ] && break
        count=$((count+1)); dirs+=("$d")
    done
done
n_total=${#dirs[@]}
printf '%s\0' "${dirs[@]}" | xargs -0 -n1 -P "$PAR" bash -c 'check_one "$1"' _

n_ok=0; n_skip=0; n_cfail=0; n_diff=0
for v in "$TMP"/v.*; do
    [ -f "$v" ] || continue
    name=${v##*/v.}; verdict=$(cat "$v")
    case "$verdict" in
        OK*)    n_ok=$((n_ok+1));;
        SKIP*)  n_skip=$((n_skip+1));  echo "  $name: ${verdict#SKIP }";;
        CFAIL*) n_cfail=$((n_cfail+1)); echo "  $name: ${verdict#CFAIL }"; fail=1;;
        DIFF*)  n_diff=$((n_diff+1));  echo "  $name: ${verdict#DIFF }"; fail=1;;
    esac
done
echo "  $n_total programs: $n_ok identical, $n_diff differ, $n_cfail compile-fail, $n_skip skipped (nondeterministic)"
# An instrument that cannot do its job must exit non-zero.
[ "$n_total" -gt 0 ] || { echo "  diffgate: compared NOTHING — corpus empty"; fail=1; }
[ "$n_ok" -gt 0 ]    || { echo "  diffgate: nothing passed — every program failed or was skipped"; fail=1; }
[ $fail -eq 0 ] && echo "DIFFGATE: PASS" || echo "DIFFGATE: FAIL"
exit $fail
