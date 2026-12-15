#!/bin/bash
# Serializer <-> loader idempotence gate.
#
# For every program: compile it to a .tvbc, then load that file back and serialize the loaded
# structure straight out again (`typec-dev reserialize`). The two byte streams must be identical.
# This proves the serializer is the exact inverse of the loader for every construct kind the
# corpus contains — structs, classes, methods, coroutines, nullable/BNT, 64-bit constants, GC
# maps, and FFI. (FFI only round-trips because the loader retains each entry's lib-index/ordinal.)
#
# Env: TYPEC=<bin>/typec  TYPECDEV=<bin>/typec-dev  [E2E=<dir>]  [LAYERED=<corpus dir>]  [TIMEOUT=15]
#   LAYERED is opt-in (the multi-file corpus); needs a `timeout` shim on PATH on macOS.
set -u
: "${TYPEC:?set TYPEC to the typec binary}"
: "${TYPECDEV:?set TYPECDEV to the typec-dev binary}"
[ -x "$TYPEC" ]    || { echo "idem: no typec at $TYPEC"; exit 3; }
[ -x "$TYPECDEV" ] || { echo "idem: no typec-dev at $TYPECDEV"; exit 3; }
ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/../.." && pwd)"
E2E="${E2E:-$ROOT/tests/e2e}"
TMP="$(mktemp -d "${TMPDIR:-/tmp}/idem.XXXXXX")"
trap 'rm -rf "$TMP"' EXIT
checked=0; bad=0

check() {   # $1 = program (file or dir), $2 = label
  local prog="$1" name="$2"
  "$TYPEC" -c "$prog" -o "$TMP/a.tvbc" >/dev/null 2>&1 || return 0   # not compilable -> not our concern
  checked=$((checked+1))
  if ! "$TYPECDEV" reserialize "$TMP/a.tvbc" "$TMP/b.tvbc" >/dev/null 2>&1; then
    echo "  FAIL $name: reserialize error"; bad=$((bad+1)); return
  fi
  cmp -s "$TMP/a.tvbc" "$TMP/b.tvbc" || { echo "  FAIL $name: bytes differ (load->serialize != -c)"; bad=$((bad+1)); }
}

# e2e: the runnable single-file programs
for f in "$E2E"/*.tc; do
  grep -qE '//@exit[[:space:]]+[0-9]+' "$f" || continue
  check "$f" "$(basename "$f")"
done

# layered: opt-in multi-file corpus
if [ -n "${LAYERED:-}" ] && [ -d "$LAYERED" ]; then
  while IFS= read -r main; do
    prog=$(dirname "$(dirname "$main")")
    check "$prog" "$(basename "$prog")"
  done < <(find "$LAYERED" -name main.tc -path '*/src/*' | sort)
fi

echo "idempotence: $((checked-bad))/$checked byte-identical"
if [ "$checked" -eq 0 ]; then echo "idem: checked 0 programs — vacuous, refusing to pass"; exit 2; fi
if [ "$bad" -eq 0 ]; then echo "idem: PASS"; else echo "idem: FAIL"; fi
[ "$bad" -eq 0 ]