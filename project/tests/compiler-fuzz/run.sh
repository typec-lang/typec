#!/bin/bash
# Compiler fuzz run: generate N programs and hold each to the oracle (see README.md).
#
#   tests/compiler-fuzz/run.sh N              seeds 1..N
#   SEED=500 tests/compiler-fuzz/run.sh N     seeds 500..500+N-1
#   SIZE=20 tests/compiler-fuzz/run.sh N      one size for every program (default: 1 + seed % 24)
#   BIN=/other/build/bin tests/compiler-fuzz/run.sh N   another compiler build
#   OUT=/some/dir tests/compiler-fuzz/run.sh N          keep the programs there
#   tests/compiler-fuzz/run.sh --seeds FILE   only the seeds in FILE ("seed size" per line)
#
# Prints one line per finding (class, seed, size, file, reason), then the counts.
# Exit 0 with no finding, 1 with findings, 2 when it could not judge.
set -u
set -o pipefail
HERE=$(cd "$(dirname "$0")" && pwd)
ROOT=$(cd "$HERE/../.." && pwd)
BIN=${BIN:-$ROOT/build/bin}
TYPEC=$BIN/typec
TYPECDEV=$BIN/typec-dev
TYPEV=$BIN/typev
PAR=${PAR:-$(nproc 2>/dev/null || sysctl -n hw.ncpu 2>/dev/null || echo 8)}
TIMEOUT=${TIMEOUT:-20}
PY=${PYTHON:-python3}
LIMITS='TCE05038'   # implementation limits reported by `typec -c`, not by the checker

for b in "$TYPEC" "$TYPECDEV" "$TYPEV"; do
  [ -x "$b" ] || { echo "compiler-fuzz: no $(basename "$b") at $b" >&2; exit 2; }
done
command -v "$PY" >/dev/null || { echo "compiler-fuzz: no $PY" >&2; exit 2; }
if command -v timeout >/dev/null; then TO=timeout
elif command -v gtimeout >/dev/null; then TO=gtimeout
else echo "compiler-fuzz: no timeout command (coreutils)" >&2; exit 2; fi

LIST=$(mktemp "${TMPDIR:-/tmp}/cfuzz-list.XXXXXX") || exit 2
if [ "${1:-}" = "--seeds" ]; then
  [ -f "${2:-}" ] || { echo "compiler-fuzz: no seed file '${2:-}'" >&2; exit 2; }
  grep -vE '^[[:space:]]*(#|$)' "$2" | awk '{ print $1, $2 }' > "$LIST"
else
  N=${1:-}
  case "$N" in ''|*[!0-9]*) echo "usage: run.sh N | run.sh --seeds FILE" >&2; exit 64;; esac
  S=${SEED:-1}
  awk -v s="$S" -v n="$N" -v z="${SIZE:-}" 'BEGIN { for (i = s; i < s + n; i++) print i, (z == "" ? 1 + i % 24 : z) }' > "$LIST"
fi
TOTAL=$(wc -l < "$LIST" | tr -d ' ')
[ "$TOTAL" -gt 0 ] || { echo "compiler-fuzz: no seeds" >&2; rm -f "$LIST"; exit 2; }

if [ -n "${OUT:-}" ]; then mkdir -p "$OUT/ok" || exit 2; KEEP=1
else OUT=$(mktemp -d "${TMPDIR:-/tmp}/cfuzz.XXXXXX") || exit 2; mkdir -p "$OUT/ok"; KEEP=0; fi
RES=$OUT/results.txt
: > "$RES"

# One program. Prints exactly one line: CLASS seed size file reason.
#   REFUSED   checker refused it with TCE codes, none of them TCE900,     (fine)
#             or `typec -c` refused it with a limit code only it checks (LIMITS)
#   OK        compiled, and ran clean                                    (fine)
#   CHECK-INTERNAL  the checker refused it with TCE900 or with no TCE code
#   CHECK-CRASH     the checker died on a signal or timed out
#   NOCOMPILE  checker clean, `typec -c` failed (TCE900, IR VALIDATION FAILED, any error)
#   COMPILE-CRASH   `typec -c` died on a signal or timed out
#   FAULT     the program hit a memory fault, or typev died on a signal
#   TRAP      the program ended on an uncaught exception (generated programs never throw)
#   HANG      the program did not end in time
one() {
  seed=$1; size=$2
  f=$OUT/p$seed.tc
  "$PY" "$HERE/gen.py" "$seed" "$size" > "$f" 2>"$f.gen" || { echo "GEN-FAIL $seed $size $f $(tail -1 "$f.gen")"; return; }
  rm -f "$f.gen"
  out=$("$TO" "$TIMEOUT" "$TYPECDEV" check "$f" 2>&1); code=$?
  if [ "$code" -eq 124 ] || [ "$code" -ge 128 ]; then
    echo "CHECK-CRASH $seed $size $f exit $code"; return
  fi
  if ! printf '%s\n' "$out" | grep -qE '^check: 0 error'; then
    codes=$(printf '%s\n' "$out" | grep -oE ': TCE[0-9]+:' | tr -d ': ' | sort -u | tr '\n' ' ')
    if [ -z "$codes" ]; then echo "CHECK-INTERNAL $seed $size $f no TCE code: $(printf '%s\n' "$out" | head -1)"; return; fi
    case " $codes" in *" TCE900 "*) echo "CHECK-INTERNAL $seed $size $f $(printf '%s\n' "$out" | grep -m1 TCE900)"; return;; esac
    echo "REFUSED $seed $size $f $codes"; rm -f "$f"; return
  fi
  bc=$OUT/p$seed.tvbc
  cout=$("$TO" "$TIMEOUT" "$TYPEC" -c "$f" -o "$bc" 2>&1); ccode=$?
  if [ "$ccode" -eq 124 ] || [ "$ccode" -ge 128 ]; then
    echo "COMPILE-CRASH $seed $size $f exit $ccode"; rm -f "$bc"; return
  fi
  bad=$(printf '%s\n' "$cout" | grep -m1 -E 'TCE900|IR VALIDATION FAILED')
  if [ "$ccode" -ne 0 ] && [ -z "$bad" ]; then
    lim=$(printf '%s\n' "$cout" | grep -oE "^($LIMITS):" | tr -d ':' | sort -u | tr '\n' ' ')
    if [ -n "$lim" ]; then echo "REFUSED $seed $size $f $lim"; rm -f "$f" "$bc"; return; fi
  fi
  if [ "$ccode" -ne 0 ] || [ -n "$bad" ]; then
    [ -n "$bad" ] || bad=$(printf '%s\n' "$cout" | grep -m1 -E 'TCE[0-9]|error' || echo "exit $ccode")
    echo "NOCOMPILE $seed $size $f $bad"; rm -f "$bc"; return
  fi
  rout=$("$TO" "$TIMEOUT" "$TYPEV" "$bc" 2>&1); rcode=$?
  rm -f "$bc"
  if [ "$rcode" -eq 124 ]; then echo "HANG $seed $size $f"; return; fi
  if printf '%s\n' "$rout" | grep -qiE 'illegal access|null dereference|segmentation|bus error|stack overflow|process crashed'; then
    echo "FAULT $seed $size $f $(printf '%s\n' "$rout" | grep -m1 -iE 'illegal|null|segm|bus|stack|crashed')"; return
  fi
  if [ "$rcode" -ge 128 ] && ! printf '%s\n' "$rout" | grep -q 'typev: exit code'; then
    echo "FAULT $seed $size $f typev died, exit $rcode"; return
  fi
  if printf '%s\n' "$rout" | grep -qi 'uncaught exception'; then
    echo "TRAP $seed $size $f $(printf '%s\n' "$rout" | grep -m1 -i 'uncaught')"; return
  fi
  mv "$f" "$OUT/ok/"
  echo "OK $seed $size $OUT/ok/p$seed.tc"
}
export -f one
export OUT HERE PY TO TIMEOUT TYPEC TYPECDEV TYPEV LIMITS

xargs -P "$PAR" -L 1 bash -c 'one "$@"' _ < "$LIST" >> "$RES"
rm -f "$LIST"

# mt-check: the accepted programs give byte-identical bytecode at 1 and N threads.
nok=$(grep -c '^OK ' "$RES" || true)
if [ "$nok" -gt 0 ]; then
  mt=$("$TYPECDEV" mt-check "$OUT/ok" 2>&1); mcode=$?
  printf '%s\n' "$mt" | awk '/^  (DIFF|FAIL) / { print $2 }' | while read -r name; do
    s=${name#p}; s=${s%.tc}
    z=$(awk -v s="$s" '$1 == "OK" && $2 == s { print $3 }' "$RES")
    echo "MT-DIFF $s $z $OUT/ok/$name"
  done >> "$RES"
  if ! printf '%s\n' "$mt" | grep -q 'byte-identical' || { [ "$mcode" -ne 0 ] && ! grep -q '^MT-DIFF ' "$RES"; }; then
    echo "compiler-fuzz: mt-check could not judge:" >&2; printf '%s\n' "$mt" >&2; exit 2
  fi
  echo "compiler-fuzz: $(printf '%s\n' "$mt" | grep -m1 'byte-identical')"
  # Programs that passed everything are not kept.
  keep=$(awk '$1 == "MT-DIFF" { print $4 }' "$RES")
  for f in "$OUT"/ok/*.tc; do
    case " $keep " in *" $f "*) ;; *) rm -f "$f";; esac
  done
fi

findings=$(grep -vE '^(OK|REFUSED) ' "$RES")
nref=$(grep -c '^REFUSED ' "$RES" || true)
[ -n "$findings" ] && printf '%s\n' "$findings"
nfind=$(printf '%s' "$findings" | grep -c . || true)
judged=$((nok + nref + $(grep -cvE '^(OK|REFUSED|MT-DIFF) ' "$RES" || true)))
echo "compiler-fuzz: $TOTAL programs: $nok compiled and ran, $nref refused, $nfind finding(s)"
[ "$judged" -eq "$TOTAL" ] || { echo "compiler-fuzz: judged $judged of $TOTAL programs" >&2; exit 2; }
if [ "$nfind" -gt 0 ]; then
  echo "compiler-fuzz: programs kept in $OUT"
  exit 1
fi
[ "$KEEP" = 1 ] || rm -rf "$OUT"
exit 0
