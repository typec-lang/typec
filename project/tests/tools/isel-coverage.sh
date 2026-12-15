#!/usr/bin/env bash
# isel-coverage.sh — every immediate-form row the compiler CAN select actually fires over the
# corpus.
#
# Two failure modes diffgate cannot see: a table row nothing ever selects (dead weight that
# looks like coverage), and a predicate that refuses everything (OFF and ON then agree
# perfectly, because ON does nothing). This lane compiles every corpus program with isel on
# and TYPEC_DEBUG_ISEL=1, sums the per-opcode counts the emitter prints, and fails on any
# zero row, on any compile failure, or on an empty corpus.
#
#   usage: TYPEC=<path>/typec bash tests/tools/isel-coverage.sh
#   SET     corpus dirs, space-separated (default: layered layer2 + stress — as diffgate)
#   PASSES  the ON switch set (default fold,layout,coalesce,isel)
#   LIMIT   cap programs per corpus dir (0 = all)      PAR   parallel compiles (default nproc)
set -u
ROOT=$(cd "$(dirname "$0")/../.." && pwd)
[ -n "${TYPEC:-}" ] || { echo "isel-coverage: TYPEC is not set — pass TYPEC=<path>/typec explicitly" >&2; exit 3; }
[ -x "$TYPEC" ]    || { echo "isel-coverage: no typec at $TYPEC" >&2; exit 3; }
SET=${SET:-"$ROOT/tests/layered/corpus/layer2 $ROOT/tests/stress/programs"}
PASSES=${PASSES:-fold,layout,coalesce,isel,forloop}   # every selectable row, whether or not it is default-on yet
LIMIT=${LIMIT:-0}
PAR=${PAR:-$(nproc 2>/dev/null || echo 8)}
TMP=$(mktemp -d); trap 'rm -rf "$TMP"' EXIT

dirs=()
for corpus in $SET; do
    n=0
    for d in "$corpus"/*/; do
        d=${d%/}; src="$d/src/main.tc"; [ -f "$src" ] || src="$d/main.tc"; [ -f "$src" ] || continue
        head1=$(head -1 "$src"); [ "${head1#//@check-error}" != "$head1" ] && continue   # negatives never compile
        dirs+=("$d"); n=$((n + 1))
        [ "$LIMIT" -gt 0 ] && [ "$n" -ge "$LIMIT" ] && break
    done
done
[ ${#dirs[@]} -gt 0 ] || { echo "isel-coverage: no programs under $SET" >&2; exit 2; }

one() {
    local d=$1 src name
    src="$d/src/main.tc"; [ -f "$src" ] || src="$d/main.tc"; name=$(basename "$d")
    if TYPEC_OPT="$PASSES" TYPEC_DEBUG_ISEL=1 "$TYPEC" -c "$src" -o "$TMP/$name.tvbc" >/dev/null 2>"$TMP/$name.err"; then
        /usr/bin/grep '^\[isel\]' "$TMP/$name.err" > "$TMP/$name.isel" || echo "$name" > "$TMP/$name.noreport"
    else
        echo "$name" > "$TMP/$name.cfail"
    fi
    rm -f "$TMP/$name.tvbc" "$TMP/$name.err"
}
export -f one; export TYPEC TMP PASSES
printf '%s\0' "${dirs[@]}" | xargs -0 -n1 -P "$PAR" bash -c 'one "$1"' _

cfail=$(ls "$TMP"/*.cfail 2>/dev/null | wc -l); noreport=$(ls "$TMP"/*.noreport 2>/dev/null | wc -l)
reports=$(ls "$TMP"/*.isel 2>/dev/null | wc -l)
echo "== isel coverage over ${#dirs[@]} programs (PASSES=$PASSES): $reports reports, $cfail compile failures, $noreport without a report"
[ "$cfail" -gt 0 ] && { echo "   compile failures:"; cat "$TMP"/*.cfail | head -10 | sed 's/^/     /'; }
fail=0
[ "$cfail" -gt 0 ] && fail=1
[ "$noreport" -gt 0 ] && fail=1
[ "$reports" -gt 0 ] || fail=1
# sum NAME=n over the fired section (before '|') and the refused section (after it)
cat "$TMP"/*.isel 2>/dev/null | awk '
    { side = 0
      for (i = 2; i <= NF; i++) {
          if ($i == "|") { side++; continue }
          if ($i == "refused:" || $i == "swapped:") continue
          split($i, kv, "="); if (side == 0) fired[kv[1]] += kv[2]; else if (side == 1) refused[kv[1]] += kv[2]; else swapped[kv[1]] += kv[2]
      } }
    END {
      zero = 0; printf "   fired:  "; for (k in fired) { printf "%s=%d ", k, fired[k]; if (fired[k] == 0) { zero++; zeros = zeros " " k } } printf "\n"
      printf "   refused:"; for (k in refused) printf " %s=%d", k, refused[k]; printf "\n"
      printf "   swapped:"; for (k in swapped) printf " %s=%d", k, swapped[k]; printf "   (constant taken from the LEFT of a commutative op)\n"
      if (zero > 0) { printf "   ROWS THAT NEVER FIRED:%s\n", zeros; exit 1 }
      if (length(fired) == 0) { print "   no rows parsed"; exit 1 }
    }' || fail=1
if [ "$fail" -eq 0 ]; then echo "ISEL-COVERAGE: PASS"; else echo "ISEL-COVERAGE: FAIL"; exit 1; fi
