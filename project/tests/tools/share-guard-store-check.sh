#!/usr/bin/env bash
# A reference store the share guard refuses must leave the object as it was. With
# TV_SHARE_GUARD_PROBE=1 the guard prints, at the refusal, whether the slot already holds the
# new value. Each program stores a reference that differs from the one in the slot, in both
# engines. Usage: share-guard-store-check.sh [build dir]
set -u
ROOT="$(cd "$(dirname "$0")/../.." && pwd)"
BUILD="${1:-$ROOT/build}"
TYPEC="$BUILD/bin/typec"
[ -x "$TYPEC" ] || { echo "share-guard-store-check: no $TYPEC" >&2; exit 2; }
unset TV_SHARE_SAN
source "$ROOT/tests/tools/vm-diagnostics.sh" || exit 2
vm_require_diagnostic "$TYPEC" guard-probe || exit 2
TMP="$(mktemp -d)"; trap 'rm -r "$TMP"' EXIT
fail=0
for name in share_guard_store_stops share_guard_store_array_stops share_guard_store_class_stops share_guard_store_ffi_stops; do
  src="$ROOT/tests/e2e/$name.tc"
  if ! TYPEC_STDLIB="$ROOT/stdlib" "$TYPEC" -c "$src" -o "$TMP/$name.tvbc" >/dev/null 2>&1; then
    echo "share-guard-store-check: $name did not compile" >&2; fail=1; continue
  fi
  for interp in 0 1; do
    out="$(TV_NO_ASM=$interp TV_SHARE_GUARD_PROBE=1 "$TYPEC" --run "$TMP/$name.tvbc" 2>&1)"; rc=$?
    probe="$(printf '%s\n' "$out" | tr -d '\r' | grep '^SHARE-GUARD-PROBE:')"
    if [ "$rc" -ne 73 ] || [ "$probe" != 'SHARE-GUARD-PROBE: the slot is unchanged' ]; then
      echo "share-guard-store-check: $name (TV_NO_ASM=$interp): exit $rc" >&2
      printf '%s\n' "$out" | sed 's/^/    /' >&2
      fail=1
    fi
  done
done
[ "$fail" -eq 0 ] && echo "share-guard-store-check: 8 refused stores, each slot unchanged"
exit "$fail"
