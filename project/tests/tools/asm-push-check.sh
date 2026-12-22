#!/usr/bin/env bash
# tests/tools/asm-push-check.sh — ARRAY_PUSH runs in the assembly interpreter.
#
# A push into an array that has room is a native handler; only a push that grows the array,
# a push into an array with a null bitmap and a push on a null array go to the C fallback.
# The program pushes 300,000 values into three arrays (8-byte, 1-byte, pointers) and allocates
# nothing else in the loop, so both backends run the loop in assembly: the
# count of all fallbacks of the run must stay near the number of growths, far under 1,000.
#
# Build typec with -DTV_TESTING=ON and the default DynASM interpreter.
# Usage: TYPEC=<path> tests/tools/asm-push-check.sh
set -u
[ -n "${TYPEC:-}" ] || { echo "asm-push: TYPEC is not set" >&2; exit 3; }
[ -x "$TYPEC" ] || { echo "asm-push: no typec at $TYPEC" >&2; exit 3; }
ROOT="$(cd "$(dirname "$0")/../.." && pwd)"
source "$ROOT/tests/tools/vm-diagnostics.sh" || exit 2
vm_require_diagnostic "$TYPEC" asm-diag || exit 2
TMP=$(mktemp -d); trap 'rm -rf "$TMP"' EXIT

cat > "$TMP/push.tc" <<'TC'
fn main() -> int {
    let xs: int[] = []
    let bs: byte[] = []
    let ps: int[][] = []
    let i = 0
    while i < 100000 {
        xs.push(i)
        bs.push(1 as byte)
        ps.push(xs)
        i = i + 1
    }
    return (xs[99999] + ps[99999][5u] + (bs[7u] as int) + (xs.length as int)) % 251
}
TC
"$TYPEC" -c "$TMP/push.tc" -o "$TMP/push.tvbc" >/dev/null 2>&1 || { echo "asm-push: compile failed" >&2; exit 1; }

out=$(TV_ASM_DIAG=1 "$TYPEC" --run "$TMP/push.tvbc" 2>&1); rc=$?
[ "$rc" = 209 ] || { echo "FAIL asm-push: exit $rc (want 209)"; exit 1; }
echo "$out" | grep -q "\[ASM_DIAG\] fallback total=" || { echo "asm-push: no fallback census (not the assembly interpreter?)" >&2; exit 2; }
count=$(echo "$out" | sed -n 's/.*\[ASM_DIAG\] fallback total=\([0-9]*\).*/\1/p' | tail -1)
[ -n "$count" ] || { echo "asm-push: the census has no total" >&2; exit 2; }
if [ "$count" -gt 0 ] && [ "$count" -lt 1000 ]; then echo "ok   asm-push  ($count fallbacks in all for 300000 pushes)"; exit 0; fi
echo "FAIL asm-push: $count fallbacks in all for 300000 pushes"; exit 1
