#!/usr/bin/env bash
# tests/tools/inline-fallback-check.sh — the inline-await stack gate, both branches.
#
# PROC_RUN_AWAIT runs a fused spawn+await child by C recursion, gated by a
# remaining-stack check against tv_worker.stack_limit. This lane exists because
# on a roomy optimized build the gate almost never fires (one level costs under
# a kilobyte against megabytes of stack), so nothing in the ordinary corpora
# reaches the scheduler-fallback branch — the exact hole found once
# already, when the cap was a depth counter and the deepest test sat at 60.
#
# Three runs of one 400-deep chain:
#   inline    default          — deep nesting completes on the inline path
#   fallback  TV_INLINE_STACK_FLOOR=1000000000
#                              — floor above any stack: every await must take
#                                the scheduler branch and still finish
#   squeezed  ulimit -s 176    — the stack that SIGSEGV'd under the depth
#                                counter; the gate must trip mid-chain instead
#                                (skipped where ulimit cannot shrink the stack)
#
# Usage: TYPEC=<path> TYPEV=<path> tests/tools/inline-fallback-check.sh
set -u
ROOT="$(cd "$(dirname "$0")/../.." && pwd)"
[ -n "${TYPEC:-}" ] || { echo "inline-fallback: TYPEC is not set" >&2; exit 3; }
[ -n "${TYPEV:-}" ] || { echo "inline-fallback: TYPEV is not set" >&2; exit 3; }
[ -x "$TYPEC" ] || { echo "inline-fallback: no typec at $TYPEC" >&2; exit 3; }
[ -x "$TYPEV" ] || { echo "inline-fallback: no typev at $TYPEV" >&2; exit 3; }

TMP=$(mktemp -d); trap 'rm -rf "$TMP"' EXIT

cat > "$TMP/chain.tc" <<'EOF'
fn chain(n: uint) -> uint {
    if n == 0u {
        return 0u
    }
    let p = spawn chain(n - 1u)
    let (r, status) = p.await()
    return r + 1u
}
fn main() -> uint {
    let (a, sa) = (spawn chain(400u)).await()
    if a == 400u {
        return 42u
    }
    return 1u
}
EOF
"$TYPEC" -c "$TMP/chain.tc" -o "$TMP/chain.tvbc" >/dev/null 2>&1 \
    || { echo "inline-fallback: compile failed" >&2; exit 1; }

fail=0

"$TYPEV" "$TMP/chain.tvbc" >/dev/null 2>&1; rc=$?
[ "$rc" = 42 ] && echo "ok   inline    (rc=42)" \
    || { echo "FAIL inline    rc=$rc (want 42)"; fail=1; }

TV_INLINE_STACK_FLOOR=1000000000 "$TYPEV" "$TMP/chain.tvbc" >/dev/null 2>&1; rc=$?
[ "$rc" = 42 ] && echo "ok   fallback  (rc=42, every await via scheduler)" \
    || { echo "FAIL fallback  rc=$rc (want 42)"; fail=1; }

if ( ulimit -s 176 ) 2>/dev/null; then
    ( ulimit -s 176; exec "$TYPEV" "$TMP/chain.tvbc" ) >/dev/null 2>&1; rc=$?
    [ "$rc" = 42 ] && echo "ok   squeezed  (rc=42 at 176 KB, pre-gate SIGSEGV)" \
        || { echo "FAIL squeezed  rc=$rc (want 42)"; fail=1; }
else
    echo "skip squeezed  (ulimit cannot shrink the stack here)"
fi

[ "$fail" = 0 ] && echo "inline-fallback: OK"
exit $fail