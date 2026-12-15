#!/usr/bin/env bash
# tests/tools/layered-suite.sh — run the layered executable corpus.
#
# The corpus is tests/layered/corpus/layer0..layer3 — ~5,700 programs, one directory each
# (module.json + src/main.tc [+ sibling modules]), graded from single-feature to whole-program.
# Pass criterion: a program PASSES iff it COMPILES and the VM EXITS 0.
#
# Output: tests/layered/results.tsv   name<TAB>layer<TAB>status<TAB>detail
#   status ∈ PASS | CFAIL (typec refused / errored) | RFAIL (VM non-zero / crash / timeout)
#   detail = first diagnostic line for CFAIL, "rc=N" (+ first stderr line) for RFAIL
# Then a summary and a signature histogram of the failures (first diagnostic code / VM message),
# which is what the triage works from — one signature is usually one bug.
#
# Usage: tests/tools/layered-suite.sh [layer0 layer1 layer2 layer3] [-- <name-substring>]
# Env:   TYPEV, TYPEC_STDLIB (defaults below), PAR (default nproc), TIMEOUT (default 15s),
#        LAYERED_ROOT (default tests/layered/corpus), OUT (default tests/layered/results.tsv)
set -u
ROOT="$(cd "$(dirname "$0")/../.." && pwd)"
# No binary defaults: a stale build/ tree next to a fresh build-release/ once made this
# lane silently test old binaries. Refuse rather than guess — pass both explicitly.
[ -n "${TYPEC:-}" ] || { echo "layered-suite: TYPEC is not set — pass TYPEC=<path>/typec explicitly (no default; stale trees have shadowed fresh ones)" >&2; exit 3; }
[ -n "${TYPEV:-}" ] || { echo "layered-suite: TYPEV is not set — pass TYPEV=<path>/typev explicitly (no default; stale trees have shadowed fresh ones)" >&2; exit 3; }
export TYPEV
export TYPEC_STDLIB="${TYPEC_STDLIB:-$ROOT/stdlib}"      # the submodule
LAYERED_ROOT="${LAYERED_ROOT:-$ROOT/tests/layered/corpus}"   # in-repo since the port
PAR="${PAR:-$(nproc 2>/dev/null || echo 8)}"
TIMEOUT="${TIMEOUT:-15}"
OUT="${OUT:-$ROOT/tests/layered/results.tsv}"
mkdir -p "$(dirname "$OUT")"

LAYERS=(); FILTER=""
while [ $# -gt 0 ]; do
  case "$1" in
    --) shift; FILTER="${1:-}"; break;;
    *)  LAYERS+=("$1");;
  esac; shift
done
[ ${#LAYERS[@]} -eq 0 ] && LAYERS=(layer0 layer1 layer2 layer3)
[ -x "$TYPEC" ]  || { echo "typec not found: $TYPEC"; exit 3; }
[ -x "$TYPEV" ] || { echo "typev not found: $TYPEV"; exit 3; }
# Print what actually runs, with mtimes — stale-binary runs must be visible in the log.
echo "layered-suite: TYPEC=$TYPEC ($(date -r "$TYPEC" '+%F %T' 2>/dev/null || stat -c %y "$TYPEC" 2>/dev/null))"
echo "layered-suite: TYPEV=$TYPEV ($(date -r "$TYPEV" '+%F %T' 2>/dev/null || stat -c %y "$TYPEV" 2>/dev/null))"

# single-instance lock (as the reference runner): two concurrent sweeps thrash the box.
LOCK=${TMPDIR:-/tmp}/typec-layered.lock
if ! mkdir "$LOCK" 2>/dev/null; then
  opid="$(cat "$LOCK/pid" 2>/dev/null)"
  if [ -n "$opid" ] && kill -0 "$opid" 2>/dev/null; then echo "another layered run is active (pid $opid); rm -rf $LOCK to override"; exit 2; fi
  rm -rf "$LOCK"; mkdir "$LOCK" || exit 2
fi
echo $$ > "$LOCK/pid"
WORK="$(mktemp -d)"
trap 'rm -rf "$LOCK" "$WORK"' EXIT
# Failing programs' stderr is preserved here (wiped at the start of each run).
FAILLOGS="${FAILLOGS:-$(dirname "$OUT")/failed-logs}"
rm -rf "$FAILLOGS"; mkdir -p "$FAILLOGS"

dirs=()
for L in "${LAYERS[@]}"; do
  for d in "$LAYERED_ROOT/$L"/*/; do
    [ -f "$d/module.json" ] || continue
    [ -n "$FILTER" ] && case "$(basename "$d")" in *"$FILTER"*) ;; *) continue;; esac
    dirs+=("$d")
  done
done
TOTAL=${#dirs[@]}
# An empty corpus is a misconfiguration, not a pass: with LAYERED_ROOT pointing
# nowhere this printed TOTAL=0 PASS=0 and exited 0 — a gate that cannot go red.
# (Same disease already cured in vm-tests.sh, stress/run.sh, diffgate, tests/gc.)
if [ "$TOTAL" -eq 0 ]; then
  echo "layered-suite: 0 programs found under $LAYERED_ROOT (${LAYERS[*]}${FILTER:+, filter '$FILTER'}) — refusing to pass an empty run" >&2
  exit 3
fi
echo "layered-suite: $TOTAL programs across ${LAYERS[*]}  (PAR=$PAR, TIMEOUT=${TIMEOUT}s, VM=$(basename "$(dirname "$(dirname "$TYPEV")")"))"

check() {
  local d="$1" tag layer main bc log rc first
  tag="$(basename "$d")"; layer="$(basename "$(dirname "$d")")"
  main="$d/src/main.tc"
  bc="$WORK/$tag.tvbc"; log="$WORK/$tag.log"
  [ -f "$main" ] || { printf '%s\t%s\tCFAIL\tno src/main.tc\n' "$tag" "$layer" > "$WORK/r.$tag"; return; }
  if ! "$TYPEC" -c "$main" -o "$bc" >"$log" 2>&1 || [ ! -f "$bc" ]; then
    first="$(grep -m1 -E 'TCE|TCW|VALIDATION|error' "$log" | sed 's/\t/ /g' | cut -c1-200)"
    printf '%s\t%s\tCFAIL\t%s\n' "$tag" "$layer" "${first:-$(head -c 200 "$log" | tr '\n\t' '  ')}" > "$WORK/r.$tag"; return
  fi
  timeout -s KILL "$TIMEOUT" "$TYPEV" "$bc" >"$log" 2>&1; rc=$?
  if [ "$rc" -eq 0 ]; then printf '%s\t%s\tPASS\t\n' "$tag" "$layer" > "$WORK/r.$tag"
  else
    # classify: signal (SEGV/FPE/ABRT) > VM error line > test-framework assertion > plain non-zero
    case "$rc" in
      137) first="TIMEOUT ${TIMEOUT}s";;
      139|136|134)
           # Name the signal AND carry its first diagnostic line. These cases used
           # to return the bare signal name, short-circuiting before the log was
           # read — so every abort in this lane's history was recorded blind, and
           # the log was deleted straight after. A verifier abort, an assert and a
           # sanitizer report all landed as an indistinguishable "SIGABRT".
           case "$rc" in 139) sig=SIGSEGV;; 136) sig=SIGFPE;; *) sig=SIGABRT;; esac
           msg="$(sed 's/\x1b\[[0-9;]*m//g' "$log" | grep -m1 -E \
                 '\[tvgc verify:|[Aa]ssertion|assert|ERROR: (Address|Leak)Sanitizer|WARNING: ThreadSanitizer|GC BUG|^typev: ' \
                 | sed 's/\t/ /g' | cut -c1-160)"
           first="$sig${msg:+ — $msg}";;
      *)   first="$(sed 's/\x1b\[[0-9;]*m//g' "$log" | grep -m1 -E '^typev: (illegal|index|uncaught|process crashed|error)|Expected .* but got|assert|FAIL' | sed 's/\t/ /g' | cut -c1-200)"
           [ -z "$first" ] && first="exit $rc";;
    esac
    printf '%s\t%s\tRFAIL\trc=%s %s\n' "$tag" "$layer" "$rc" "$first" > "$WORK/r.$tag"
    # Keep the evidence. A run-failure that only survives as one truncated line
    # cannot be diagnosed after the fact — and rare ones do not reproduce on demand.
    cp "$log" "$FAILLOGS/$tag.log" 2>/dev/null
  fi
  rm -f "$bc" "$log"
}
export -f check; export WORK TYPEC TYPEV TIMEOUT FAILLOGS
printf '%s\0' "${dirs[@]}" | xargs -0 -n1 -P "$PAR" bash -c 'check "$1"' _

{ printf '# layered-suite %s  layers=%s  total=%s\n' "$(date +%F)" "${LAYERS[*]}" "$TOTAL"
  cat "$WORK"/r.* 2>/dev/null | sort; } > "$OUT"
pass=$(grep -c $'\tPASS\t' "$OUT"); cfail=$(grep -c $'\tCFAIL\t' "$OUT"); rfail=$(grep -c $'\tRFAIL\t' "$OUT")
echo "================================"
echo "layered-suite: TOTAL=$TOTAL PASS=$pass FAIL=$((cfail+rfail)) (compile-fail=$cfail run-fail=$rfail)  → $OUT"
if [ $((cfail+rfail)) -gt 0 ]; then
  echo "layered-suite: failing programs' stderr kept in $FAILLOGS"
  echo "--- failure signatures (first diagnostic / VM message) ---"
  awk -F'\t' '$3!="PASS" && $1 !~ /^#/ {
      sig=$4; gsub(/[0-9]+:[0-9]+:/, "L:C:", sig); gsub(/rc=[0-9]+ /, "", sig);
      sub(/^[^:]*\/[^:]*\.tc:L:C: /, "", sig);   # strip path
      gsub(/'"'"'[^'"'"']*'"'"'/, "'"'"'…'"'"'", sig);              # strip quoted names
      print $3 " | " substr(sig,1,110) }' "$OUT" | sort | uniq -c | sort -rn | head -40
fi
# Expected divergences (tests/layered/divergences.tsv): programs the corpus accepts but the spec
# rejects — typec refuses them on purpose. Success = the failure set is EXACTLY that list.
DIV="$ROOT/tests/layered/divergences.tsv"
if [ -f "$DIV" ]; then
  awk -F'\t' '$3!="PASS" && $1 !~ /^#/ {print $1}' "$OUT" | LC_ALL=C sort > "$WORK/failed.txt"
  awk -F'\t' '$1 !~ /^#/ {print $1}' "$OUT" | LC_ALL=C sort > "$WORK/ran.txt"
  awk -F'\t' '$1 !~ /^#/ && NF>0 {print $1}' "$DIV" | LC_ALL=C sort | LC_ALL=C comm -12 - "$WORK/ran.txt" > "$WORK/expected.txt"   # only those in this run
  if diff -q "$WORK/failed.txt" "$WORK/expected.txt" >/dev/null; then
    echo "layered-suite: failures == the $(wc -l < "$WORK/expected.txt") recorded spec divergences (tests/layered/divergences.tsv) — OK"
    exit 0
  fi
  echo "layered-suite: DELTA vs tests/layered/divergences.tsv:"
  diff "$WORK/expected.txt" "$WORK/failed.txt" | sed 's/^</  no longer failing (remove from divergences?): /; s/^>/  NEW failure: /' | grep -v '^---\|^[0-9]'
  exit 1
fi
[ $((cfail+rfail)) -eq 0 ]
