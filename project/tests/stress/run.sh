#!/bin/bash
# Stress-corpus harness: build + run + classify every program.
# Usage: tests/stress/run.sh [filter-substring]
# Output: tests/stress/results/results.tsv  (name<TAB>status<TAB>detail)
set -u
ROOT=$(cd "$(dirname "$0")/../.." && pwd)
TYPEC=${TYPEC:-$ROOT/build/bin/typec}
TYPECDEV=${TYPECDEV:-$(dirname "$TYPEC")/typec-dev}
export TYPEV=${TYPEV:-$ROOT/build/bin/typev}
export TYPEC_STDLIB=${TYPEC_STDLIB:-$ROOT/stdlib}
PROGS=$ROOT/tests/stress/programs
FILTER=${1:-}
# A filtered run must NOT clobber the full sweep's results — that file is the campaign
# baseline every fix is diffed against. Filtered runs get their own scratch file.
if [ -n "$FILTER" ]; then OUT=$ROOT/tests/stress/results/results-filtered.tsv
else OUT=$ROOT/tests/stress/results/results.tsv; fi
mkdir -p "$(dirname "$OUT")"   # generated, gitignored — the runner owns creating it
: > "$OUT"
n_ok=0; n_fail=0
tmp=$(mktemp -d) || exit 2
trap 'rm -rf "$tmp"' EXIT
for d in "$PROGS"/*/; do
    name=$(basename "$d")
    [ -n "$FILTER" ] && case "$name" in *"$FILTER"*) ;; *) continue;; esac
    main=$d/main.tc
    [ -f "$main" ] || { echo -e "$name\tNO-MAIN\t" >> "$OUT"; n_fail=$((n_fail+1)); continue; }
    head1=$(head -1 "$main")
    tvbc=$d/.out.tvbc
    if grep -q '//@compile-error' "$main"; then
        diagnostic=$("$TYPECDEV" expect-compile-error "$main" 2>&1); crc=$?
        if [ "$crc" -eq 0 ]; then
            echo -e "$name\tOK-COMPILE-REJECTED\t" >> "$OUT"; n_ok=$((n_ok+1))
        else
            detail=$(printf '%s\n' "$diagnostic" | head -1 | tr '\t' ' ')
            echo -e "$name\tCOMPILE-EXPECTATION-FAIL\t$detail" >> "$OUT"; n_fail=$((n_fail+1))
        fi
        rm -f "$tvbc"; continue
    fi
    blog=$("$TYPEC" -c "$main" -o "$tvbc" 2>&1); brc=$?
    if [ "${head1#//@check-error}" != "$head1" ]; then          # negative program
        # A negative must be rejected by the CHECKER. Accepting ANY non-zero build as a pass
        # counts an IR-validation failure — an internal error, not a diagnosis — as success,
        # which is how neg_024 sat green while demonstrating an accepts-invalid bug.
        "$TYPEC" --check "$main" >/dev/null 2>&1; crc=$?
        if [ $crc -ne 0 ]; then echo -e "$name\tOK-REJECTED\t" >> "$OUT"; n_ok=$((n_ok+1))
        elif [ $brc -ne 0 ]; then
            detail=$(echo "$blog" | grep -E "VALIDATION|error" | head -1 | tr '\n\t' '  ')
            echo -e "$name\tCHECKER-MISSED\t$detail" >> "$OUT"; n_fail=$((n_fail+1))
        else echo -e "$name\tACCEPTS-INVALID\tcompiled cleanly" >> "$OUT"; n_fail=$((n_fail+1)); fi
        rm -f "$tvbc"; continue
    fi
    want=$(echo "$head1" | sed -n 's|^//@exit \([0-9]*\).*|\1|p')
    if [ -z "$want" ]; then echo -e "$name\tNO-EXIT-MARKER\t" >> "$OUT"; n_fail=$((n_fail+1)); continue; fi
    # The fs dir-tests build their tree under ./<prog>_scratch and cannot
    # tolerate a leftover from a crashed earlier run (mkdir fails, the program
    # exits red, and the leftover poisons every run after — bit three sessions).
    # Clean at START, not just at end; crash-time state is exactly what end-time
    # cleanup never sees.
    rm -rf "$d"/*_scratch 2>/dev/null
    if [ $brc -ne 0 ] || [ ! -f "$tvbc" ]; then
        detail=$(echo "$blog" | grep -E "TCE|TCW|VALIDATION|error" | head -2 | tr '\n' ' ' | tr '\t' ' ')
        if echo "$blog" | grep -q "VALIDATION"; then echo -e "$name\tIR-INVALID\t$detail" >> "$OUT"
        elif echo "$blog" | grep -q "parse error"; then echo -e "$name\tPARSE-FAIL\t$detail" >> "$OUT"
        elif echo "$blog" | grep -qE "check error|TCE"; then echo -e "$name\tCHECK-FAIL\t$detail" >> "$OUT"
        else echo -e "$name\tBUILD-FAIL\t$detail" >> "$OUT"; fi
        n_fail=$((n_fail+1)); continue
    fi
    (cd "$d" && TV_NO_ASM=1 timeout "${STRESS_TIMEOUT:-20}" "$TYPEV" "$tvbc") >"$tmp/stdout" 2>"$tmp/stderr"; rc=$?
    got=$(LC_ALL=C sed -En 's/.*typev: (process crashed \(exit code |exit code )([0-9]+)\)?[[:space:]]*$/\2/p' "$tmp/stderr" | tail -1)
    if [ $rc -eq 124 ]; then echo -e "$name\tHANG\t" >> "$OUT"; n_fail=$((n_fail+1))
    elif [ $rc -eq 139 ] || grep -qi "segmentation" "$tmp/stderr"; then echo -e "$name\tSEGV\t" >> "$OUT"; n_fail=$((n_fail+1))
    elif [ -z "$got" ]; then
        detail=$(tail -2 "$tmp/stderr" | tr '\n' ' ' | tr '\t' ' '); echo -e "$name\tVMERR\t$detail" >> "$OUT"; n_fail=$((n_fail+1))
    else
        if [ "$got" != "$want" ] || [ "$rc" != "$want" ]; then echo -e "$name\tWRONG-EXIT\tgot $got status $rc want $want" >> "$OUT"; n_fail=$((n_fail+1))
        elif [ -f "$d/expect.out" ] && ! cmp -s "$tmp/stdout" "$d/expect.out"; then
            echo -e "$name\tWRONG-OUT\t" >> "$OUT"; n_fail=$((n_fail+1))
        else echo -e "$name\tOK\t" >> "$OUT"; n_ok=$((n_ok+1)); fi
    fi
    rm -f "$tvbc"
done
echo "stress: $n_ok ok, $n_fail not-ok  ($OUT)"
awk -F'\t' '{print $2}' "$OUT" | sort | uniq -c | sort -rn
# A gate that cannot go red is not a gate: a not-ok program must show in $?.
# (algo_084 sat red behind an rc=0 exit for a full merge cycle this way.)
[ "$n_fail" -eq 0 ] || exit 1
exit 0
