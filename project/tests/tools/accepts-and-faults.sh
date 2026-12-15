#!/bin/bash
# Accepted-but-faults: the one correctness instrument that needs NO oracle.
#
# Every other signal we own is differential — "we agree with the reference". This one is
# absolute: for every program typec ACCEPTS, run it; if the binary faults, the checker has a
# soundness bug, full stop. No comparison. It is also the only
# instrument here that keeps working after Langium loses codegen.
#
# The signal was going unused. Every corpus we have runs programs that are EXPECTED to work:
# layered and e2e assert an exit code, conformance only type-checks. A program we wrongly
# ACCEPT is therefore never executed by anything — which is exactly how a generic interface
# target that bypassed conformance wholesale reached a SIGSEGV and sat there for months.
#
#   tests/tools/accepts-and-faults.sh              compare against the committed baseline
#   tests/tools/accepts-and-faults.sh --update     accept the current output as the baseline
#   tests/tools/accepts-and-faults.sh DIR [DIR…]   sweep extra corpora as well
#
# Exit 0 when the current run matches the baseline, 1 with a diff when it does not.
#
set -u
set -o pipefail
ROOT=$(cd "$(dirname "$0")/../.." && pwd)
TYPEC=${TYPEC:-$ROOT/build/bin/typec}
TYPECDEV="${TYPECDEV:-$(dirname "$TYPEC")/typec-dev}"
TYPEV=${TYPEV:-$ROOT/build/bin/typev}
BASE=$ROOT/tests/accepts-and-faults-baseline.txt
PAR=${PAR:-$(nproc 2>/dev/null || echo 8)}
TIMEOUT=${TIMEOUT:-10}

[ -x "$TYPECDEV" ] || { echo "accepts-and-faults: no typec-dev at $TYPECDEV" >&2; exit 2; }
[ -x "$TYPEC" ]  || { echo "accepts-and-faults: no typec at $TYPEC" >&2; exit 2; }
[ -x "$TYPEV" ] || { echo "accepts-and-faults: no typev at $TYPEV" >&2; exit 2; }

UPDATE=0
DIRS=()
for a in "$@"; do
  case "$a" in
    --update) UPDATE=1;;
    *) DIRS+=("$a");;
  esac
done
# Default sweep: every corpus in the tree. Negatives first — a program a corpus declares
# INVALID that we accept anyway is the highest-yield input there is.
if [ ${#DIRS[@]} -eq 0 ]; then
  DIRS=("$ROOT/tests/checker" "$ROOT/tests/e2e" "$ROOT/tests/stress/programs")
fi
for d in "${DIRS[@]}"; do
  [ -d "$d" ] || { echo "accepts-and-faults: no corpus at $d" >&2; exit 2; }
done

# One program: type-check it; if ACCEPTED, compile and run it, and classify how it died.
#
#   FAULT  a memory fault — illegal access, null dereference, SIGSEGV. The type system let a
#          program reach an invalid address. Always a soundness bug.
#   TRAP   an uncaught exception in a program whose source contains no `throw`, so the throw
#          was COMPILER-emitted (our own "Null dereference" / "Invalid variant cast" guards).
#          The failure is caught safely, which is the design working — but the program still
#          did something invalid at runtime that the checker permitted.
#   THROW  an uncaught exception in a program that does `throw`. A legitimate outcome; not
#          reported, because a test may deliberately throw.
#   NOCOMPILE  the checker accepted the program but `typec -c` did not produce bytecode
#          (codegen error, TCE900, IR validation failure, compiler crash or timeout). The
#          checker let through a program the rest of the compiler cannot handle. The first
#          error line follows the path so the report says why.
#
# Compile-error annotations are assertions, checked before baseline comparison.
# Otherwise only FAULT, TRAP and NOCOMPILE are emitted. Any exit code, including
# non-zero — is a program running normally and is none of this tool's business.
#
# NOTE: a fault ends typev with its small exit code. A harness that reads the exit code alone records a crash
# as "the program returned that code" and sees nothing. Classify on the OUTPUT.
scan_one() {
  f="$1"
  rel=${f#"$ROOT"/}
  if grep -q '//@compile-error' "$f"; then
    cout=$("$TYPECDEV" expect-compile-error "$f" 2>&1); ccode=$?
    if [ "$ccode" -eq 0 ]; then
      echo "EXPECTED-COMPILE $rel"
    else
      why=$(printf '%s\n' "$cout" | head -1)
      echo "COMPILE-EXPECTATION $rel — ${why:-exit $ccode}"
    fi
    return 0
  fi
  # A file with no `fn main` is a TYPE-CHECK FIXTURE, not a program: type-checking it IS the
  # whole test. Running one anyway executes whatever landed at function 0 with garbage
  # arguments, which faults essentially every time — the first version of this tool reported
  # 41 "soundness bugs", 38 of which were this. Requiring an entry point is what makes the
  # remaining signal mean something.
  grep -qE '^[[:space:]]*fn[[:space:]]+main[[:space:]]*\(' "$f" || return 0
  "$TYPECDEV" check "$f" 2>/dev/null | grep -qE '^check: 0 error' || return 0   # rejected: not our business
  # The X's must end the template: BSD mktemp (macOS) takes `anf.XXXXXX.tvbc` literally, so
  # every call after the first fails and no program is compiled. typec does not need the suffix.
  bc=$(mktemp "${TMPDIR:-/tmp}/anf.XXXXXX") || { echo "NOCOMPILE $rel — mktemp failed"; return 0; }
  cout=$(timeout "$TIMEOUT" "$TYPEC" -c "$f" -o "$bc" 2>&1); ccode=$?
  if [ "$ccode" -ne 0 ]; then
    rm -f "$bc"
    if [ "$ccode" -eq 124 ]; then why="timeout"
    elif [ "$ccode" -ge 128 ]; then why="compiler died on signal $((ccode - 128))"
    else why=$(echo "$cout" | grep -m1 -E 'TCE[0-9]|FAILED|error' | sed -E "s|^[^:]*$(basename "$f"):[0-9]+:[0-9]+: ||")
    fi
    echo "NOCOMPILE $rel — ${why:-exit $ccode}"
    return 0
  fi
  out=$(timeout "$TIMEOUT" "$TYPEV" "$bc" 2>&1); code=$?
  rm -f "$bc"
  if echo "$out" | grep -qiE 'illegal access|null dereference|segmentation|bus error|stack overflow'; then
    echo "FAULT $rel"
  elif [ "$code" -ge 128 ] && ! echo "$out" | grep -q 'typev: exit code'; then
    # The VM itself died on a signal. Guarded on the absence of a normal exit line because
    # `typev: exit code 130` is the PROGRAM returning 130 — a legitimate value that a naive
    # `code >= 128` test reports as a crash.
    echo "FAULT $rel"
  elif echo "$out" | grep -qi 'uncaught exception' && grep -qE '//@check-error|@Error\(' "$f"; then
    # An uncaught throw is only evidence when the program should not have COMPILED at all,
    # i.e. it is a declared NEGATIVE. A valid program may trap on purpose — force-unwrapping
    # null exercises the checked-denull trap, and that trap firing is the language working.
    grep -q 'throw' "$f" || echo "TRAP  $rel"
  fi
}
export -f scan_one
export TYPEC TYPECDEV TYPEV ROOT TIMEOUT

cur=$(mktemp) || exit 2
raw=$(mktemp) || { rm -f "$cur"; exit 2; }
trap 'rm -f "$cur" "$raw"' EXIT
find "${DIRS[@]}" -name '*.tc' -type f -print0 \
  | xargs -0 -P "$PAR" -I{} bash -c 'scan_one "$@"' _ {} \
  | LC_ALL=C sort > "$raw" || { echo "accepts-and-faults: corpus capture failed" >&2; exit 2; }
expected=$(awk '/^EXPECTED-COMPILE / { n++ } END { print n+0 }' "$raw") || exit 2
awk '!/^EXPECTED-COMPILE /' "$raw" > "$cur" || exit 2
if grep -q '^COMPILE-EXPECTATION ' "$cur"; then
  echo "accepts-and-faults: compile-error assertion failed; baseline unchanged" >&2
  grep '^COMPILE-EXPECTATION ' "$cur" >&2
  exit 1
fi
if [ "$expected" -gt 0 ]; then
  echo "accepts-and-faults: $expected expected codegen rejection(s) checked, not executed"
fi

nf=$(grep -c '^FAULT' "$cur" || true); nt=$(grep -c '^TRAP' "$cur" || true)
nc=$(grep -c '^NOCOMPILE' "$cur" || true)

if [ "$UPDATE" = "1" ]; then
  { echo "# accepted-but-faults — programs typec ACCEPTS whose binary then misbehaves."
    echo "# FAULT = memory fault (always a soundness bug). TRAP = compiler-emitted throw in a"
    echo "# program with no \`throw\` of its own. NOCOMPILE = checker clean, but \`typec -c\`"
    echo "# produced no bytecode. This file must reach ZERO; a new line is a regression the"
    echo "# moment it appears."
    echo "# faults=$nf traps=$nt nocompile=$nc"
    cat "$cur"
  } > "$BASE"
  echo "accepts-and-faults: baseline updated — $nf fault(s), $nt trap(s), $nc nocompile -> $BASE"
  exit 0
fi

[ -f "$BASE" ] || { echo "accepts-and-faults: no baseline at $BASE — run with --update" >&2; exit 2; }

dif=$(mktemp) || exit 2
trap 'rm -f "$cur" "$raw" "$dif"' EXIT
if diff -u <(grep -v '^#' "$BASE") "$cur" > "$dif" 2>&1; then
  echo "accepts-and-faults: MATCHES baseline ($nf fault(s), $nt trap(s), $nc nocompile)"
  exit 0
fi
echo "accepts-and-faults: DIFFERS from baseline"
echo "  '-' lines disappeared (a fix)"
echo "  '+' lines appeared    (a program we accept now misbehaves — a soundness regression)"
cat "$dif"
exit 1
