#!/usr/bin/env bash
# gc-verify-sweep.sh — the heap verifier over the layered corpus.
# Reads stderr, not exit codes: tvgc_verify_run reports and returns void.
set -u

ROOT="$(cd "$(dirname "$0")/../.." && pwd)"
TYPEC="${TYPEC:-}"
[ -n "$TYPEC" ] || { echo "gc-verify-sweep: TYPEC is not set — pass TYPEC=<path>/typec explicitly (no default; stale trees have shadowed fresh ones)" >&2; exit 3; }
[ -x "$TYPEC" ] || { echo "gc-verify-sweep: not executable: $TYPEC" >&2; exit 3; }

# The report is a compiled-in literal. Without it this build cannot produce a
# violation at all, so a clean sweep would mean nothing.
grep -q "TVGC_VERIFY:" "$TYPEC" || {
    echo "gc-verify-sweep: $TYPEC carries no TVGC_VERIFY report — it cannot report a violation, so a clean run would be vacuous" >&2
    exit 2
}

CORPUS="${LAYERED_ROOT:-$ROOT/tests/layered/corpus}"
LAYERS="${LAYERS:-layer0 layer1 layer2 layer3}"
TIMEOUT_S="${TIMEOUT:-60}"
export TYPEC_STDLIB="${TYPEC_STDLIB:-$ROOT/stdlib}"
export TVGC_VERIFY_RUN=1

ERRF="$(mktemp)"
trap 'rm -f "$ERRF"' EXIT

echo "gc-verify-sweep: TYPEC=$TYPEC  layers=${LAYERS}  timeout=${TIMEOUT_S}s"

scanned=0
dirty=0
ran=0
for layer in $LAYERS; do
    dir="$CORPUS/$layer"
    [ -d "$dir" ] || { echo "gc-verify-sweep: no such layer: $dir" >&2; exit 3; }
    n=0
    for case_dir in "$dir"/*/; do
        [ -f "$case_dir/module.json" ] || continue
        n=$((n + 1))
        # A layer is thousands of programs; without this the run reads as hung.
        [ $((n % 500)) -eq 0 ] && echo "gc-verify-sweep: $layer — $n..."
        timeout -s KILL "$TIMEOUT_S" "$TYPEC" "$case_dir" >/dev/null 2>"$ERRF"
        [ $? -eq 0 ] && ran=$((ran + 1))
        if grep -q "TVGC_VERIFY:" "$ERRF"; then
            dirty=$((dirty + 1))
            echo "== $layer/$(basename "$case_dir")"
            grep -E "TVGC_VERIFY:|^[a-z-]+: " "$ERRF" | head -8
        fi
    done
    [ "$n" -gt 0 ] || { echo "gc-verify-sweep: $layer held no programs" >&2; exit 2; }
    echo "gc-verify-sweep: $layer — $n scanned"
    scanned=$((scanned + n))
done

[ "$scanned" -gt 0 ] || { echo "gc-verify-sweep: scanned nothing" >&2; exit 2; }
# No program ran, so no heap was ever built and no violation could have shown.
[ "$ran" -gt 0 ] || { echo "gc-verify-sweep: $scanned programs, none ran — nothing was inspected" >&2; exit 2; }

echo "gc-verify-sweep: $scanned programs, $ran ran, $dirty with violations"
[ "$dirty" -eq 0 ] || exit 1
