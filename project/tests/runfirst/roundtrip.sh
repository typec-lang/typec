#!/bin/bash
# Run-first corpus gate — exercises the whole run-first pipeline end to end.
#
# For every program, three exit codes must agree:
#   1. `typec <file>`             compile-and-run: the compiler-built tv_loaded_program is
#                                 handed straight to the VM (no serialize/deserialize).
#   2. `typec -c <file>` + typev  serialize the structure to .tvbc, then load and run it.
#   3. the expected exit          //@exit N (e2e) or 0 (layered self-checking suites).
# Run under both VM engines (DynASM and the C interpreter). A disagreement means the direct
# build path and the serialize/load path diverge, or one of them is wrong. Exit codes are
# 8-bit, so values are compared mod 256.
#
# Env: TYPEC=<bin>/typec  TYPEV=<bin>/typev  [E2E=<dir>]  [LAYERED=<corpus dir>]  [TIMEOUT=15]
#   LAYERED is opt-in (the 5713-program corpus); needs a `timeout` shim on PATH on macOS.
set -u
: "${TYPEC:?set TYPEC to the typec binary}"
: "${TYPEV:?set TYPEV to the typev binary}"
[ -x "$TYPEC" ] || { echo "runfirst: no typec at $TYPEC"; exit 3; }
[ -x "$TYPEV" ] || { echo "runfirst: no typev at $TYPEV"; exit 3; }
ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/../.." && pwd)"
E2E="${E2E:-$ROOT/tests/e2e}"
TMP="$(mktemp -d "${TMPDIR:-/tmp}/runfirst.XXXXXX")"
trap 'rm -rf "$TMP"' EXIT
fail=0; checked=0

wrap() { echo $(( ${1:-0} & 255 )); }

e2e_engine() {   # $1 label, $2 env prefix
  local eng="$1" pre="$2" n=0 bad=0 f exp want d s
  for f in "$E2E"/*.tc; do
    exp=$(grep -m1 -oE '//@exit[[:space:]]+[0-9]+' "$f" | grep -oE '[0-9]+$') || true
    [ -n "${exp:-}" ] || continue
    want=$(wrap "$exp")
    env $pre "$TYPEC" "$f" >/dev/null 2>&1; d=$?
    if ! "$TYPEC" -c "$f" -o "$TMP/x.tvbc" >/dev/null 2>&1; then
      echo "  FAIL[$eng] $(basename "$f"): -c failed"; bad=$((bad+1)); n=$((n+1)); continue
    fi
    env $pre "$TYPEV" "$TMP/x.tvbc" >/dev/null 2>&1; s=$?
    n=$((n+1))
    if [ "$d" != "$want" ] || [ "$s" != "$want" ]; then
      echo "  FAIL[$eng] $(basename "$f"): direct=$d serialized=$s want=$want"; bad=$((bad+1))
    fi
  done
  echo "e2e[$eng]: $((n-bad))/$n ok"
  checked=$((checked+n)); [ "$bad" = 0 ] || fail=1
}

layered_engine() {   # $1 label, $2 env prefix
  [ -n "${LAYERED:-}" ] && [ -d "$LAYERED" ] || return 0
  local eng="$1" pre="$2" n=0 bad=0 main prog d
  while IFS= read -r main; do
    prog=$(dirname "$(dirname "$main")")
    d=1
    env $pre timeout -s KILL "${TIMEOUT:-15}" "$TYPEC" "$prog" </dev/null >/dev/null 2>&1; d=$?
    n=$((n+1))
    [ "$d" = 0 ] || { echo "  FAIL layered[$eng] $(basename "$prog"): direct exit=$d"; bad=$((bad+1)); }
  done < <(find "$LAYERED" -name main.tc -path '*/src/*' | sort)
  echo "layered[$eng]: $((n-bad))/$n ok"
  checked=$((checked+n)); [ "$bad" = 0 ] || fail=1
}

e2e_engine asm ""
e2e_engine interp "TV_NO_ASM=1"
layered_engine asm ""
layered_engine interp "TV_NO_ASM=1"

if [ "$checked" -eq 0 ]; then echo "runfirst: checked 0 programs — vacuous, refusing to pass"; exit 2; fi
if [ "$fail" -eq 0 ]; then echo "runfirst: PASS ($checked runs)"; else echo "runfirst: FAIL"; fi
exit $fail
