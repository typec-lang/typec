#!/bin/bash
# tests/gc/run.sh — the dedicated GC stress corpus. Every program is
# self-verifying (//@exit 42, distinct exit per failed invariant) and runs
# in four modes and an optional load round. Build typev with -DTV_TESTING=ON.
#
#   asm       the shipping DynASM engine       (lea-vs-ldr class)
#   interp    TV_NO_ASM=1                      (engine-independent classes)
#   gcstress  TV_NO_ASM=1 TV_GC_STRESS=1       (collect per allocation:
#             born-black windows, missed barriers, unrooted intermediates)
#   gcstep    TV_NO_ASM=1 TV_GC_STRESS=2       (one step per allocation)
#   load      W copies of the asm binary at once (the load class:
#             machine load lands collections inside windows single runs miss)
#
# Built on the harness lessons this repo paid for: the exit code is the
# oracle and the runner's own exit reflects failures (a gate that cannot go
# red is not a gate); every program executes from ITS OWN directory; no
# default binaries (stale trees have shadowed fresh ones).
#
# Usage: TYPEC=<path> TYPEV=<path> tests/gc/run.sh [filter]
#   LOAD_W       copies per load round (default 8)
#   LOAD_ROUNDS  load rounds per program (default 3)
#   SKIP_LOAD=1  skip the load mode (quick runs)
set -u
ROOT=$(cd "$(dirname "$0")/../.." && pwd)
[ -n "${TYPEC:-}" ] || { echo "gc-suite: TYPEC is not set — pass TYPEC=<path>/typec explicitly" >&2; exit 3; }
[ -n "${TYPEV:-}" ] || { echo "gc-suite: TYPEV is not set — pass TYPEV=<path>/typev explicitly" >&2; exit 3; }
[ -x "$TYPEC" ] || { echo "gc-suite: no typec at $TYPEC" >&2; exit 3; }
[ -x "$TYPEV" ] || { echo "gc-suite: no typev at $TYPEV" >&2; exit 3; }
source "$ROOT/tests/tools/vm-diagnostics.sh"
gc_stress_available "$TYPEV" 1 && gc_stress_available "$TYPEV" 2 || exit 3
PROGS=$ROOT/tests/gc/programs
FILTER=${1:-}
LOAD_W=${LOAD_W:-8}
LOAD_ROUNDS=${LOAD_ROUNDS:-3}
TMP=$(mktemp -d); trap 'rm -rf "$TMP"' EXIT

n_ok=0; n_fail=0
for d in "$PROGS"/*/; do
    name=$(basename "$d")
    [ -n "$FILTER" ] && case "$name" in *"$FILTER"*) ;; *) continue;; esac
    src="$d/main.tc"
    [ -f "$src" ] || continue
    want=$(head -1 "$src" | sed -n 's|^//@exit \([0-9]*\).*|\1|p')
    [ -n "$want" ] || { echo "FAIL $name: no //@exit marker"; n_fail=$((n_fail+1)); continue; }
    bc="$TMP/$name.tvbc"
    if ! "$TYPEC" -c "$src" -o "$bc" >"$TMP/cc.log" 2>&1; then
        echo "FAIL $name [compile]"; sed -n 1,3p "$TMP/cc.log"; n_fail=$((n_fail+1)); continue
    fi
    bad=""
    for mode in asm interp gcstress gcstep; do
        case $mode in
            asm)      out=$(cd "$d" && timeout 60 "$TYPEV" "$bc" 2>&1); rc=$? ;;
            interp)   out=$(cd "$d" && TV_NO_ASM=1 timeout 60 "$TYPEV" "$bc" 2>&1); rc=$? ;;
            gcstress) out=$(cd "$d" && TV_NO_ASM=1 TV_GC_STRESS=1 timeout 600 "$TYPEV" "$bc" 2>&1); rc=$? ;;
            # gcstep: one incremental cycle STEP per allocation. gcstress
            # completes every cycle BEFORE the allocation exists, so nothing is
            # ever born mid-phase under it -- the born-black bug class is
            # structurally invisible there and near-deterministic here.
            gcstep)   out=$(cd "$d" && TV_NO_ASM=1 TV_GC_STRESS=2 timeout 600 "$TYPEV" "$bc" 2>&1); rc=$? ;;
        esac
        if [ "$rc" != "$want" ]; then
            bad="$bad $mode=$rc"
        fi
    done
    if [ -z "$bad" ] && [ "${SKIP_LOAD:-0}" != "1" ]; then
        lf=0
        for r in $(seq 1 "$LOAD_ROUNDS"); do
            for w in $(seq 1 "$LOAD_W"); do
                ( cd "$d" && timeout 120 "$TYPEV" "$bc" >/dev/null 2>&1; echo $? > "$TMP/l.$w" ) &
            done
            wait
            for w in $(seq 1 "$LOAD_W"); do
                [ "$(cat "$TMP/l.$w")" = "$want" ] || lf=$((lf+1))
            done
        done
        [ "$lf" -eq 0 ] || bad="$bad load=$lf/$((LOAD_W*LOAD_ROUNDS))"
    fi
    if [ -z "$bad" ]; then
        echo "ok   $name"; n_ok=$((n_ok+1))
    else
        echo "FAIL $name:$bad (want $want)"; n_fail=$((n_fail+1))
    fi
done
echo "gc-suite: $n_ok ok, $n_fail failed"
[ "$n_fail" -eq 0 ] || exit 1
exit 0
