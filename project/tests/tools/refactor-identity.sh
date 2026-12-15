#!/bin/bash
# refactor-identity.sh — prove a REFACTOR changed nothing observable.
#
# Two snapshots, taken before the change and compared after:
#   bytecode    every tests/e2e program built to .tvbc and compared byte for byte. Catches what
#               diagnostics cannot — a lost mutation, a reordered emit, a dropped null bit.
#   diagnostics a check pass over e2e + checker + stress, compared line for line. Catches a rule
#               that stopped firing.
#
# Usage:
#   tests/tools/refactor-identity.sh save      # before you touch anything
#   ...refactor...
#   tests/tools/refactor-identity.sh check     # must print "identical" for both
#
# Snapshots live in .refactor-snap/ (git-ignored). SNAP=<dir> overrides.
set -u
ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/../.." && pwd)"
BIN="$ROOT/build/bin"
SNAP="${SNAP:-$ROOT/.refactor-snap}"
TYPEC="${TYPEC:-$BIN/typec}"
TYPECDEV="${TYPECDEV:-$BIN/typec-dev}"

[ -x "$TYPEC" ]    || { echo "refactor-identity: no typec at $TYPEC"; exit 2; }
[ -x "$TYPECDEV" ] || { echo "refactor-identity: no typec-dev at $TYPECDEV"; exit 2; }

emit_bytecode() {   # $1 = destination dir
    mkdir -p "$1"; rm -f "$1"/*.tvbc
    for f in "$ROOT"/tests/e2e/*.tc; do
        "$TYPEC" -c "$f" -o "$1/$(basename "$f" .tc).tvbc" >/dev/null 2>&1
    done
    # A snapshot of nothing compares equal to a snapshot of nothing.
    n=$(ls "$1"/*.tvbc 2>/dev/null | wc -l)
    [ "$n" -gt 0 ] || { echo "refactor-identity: emitted ZERO .tvbc — is the corpus there?"; exit 2; }
}

emit_diagnostics() {   # $1 = destination file
    {   for f in "$ROOT"/tests/e2e/*.tc "$ROOT"/tests/checker/*.tc; do
            echo "== $f"; "$TYPECDEV" check "$f" 2>&1
        done
        for d in "$ROOT"/tests/stress/programs/*/; do
            [ -f "$d/main.tc" ] || continue
            echo "== $d"; "$TYPECDEV" check "$d/main.tc" 2>&1
        done
        "$TYPECDEV" test "$ROOT/tests/checker" -v 2>&1
    } > "$1" 2>&1
    [ -s "$1" ] || { echo "refactor-identity: diagnostics snapshot is EMPTY"; exit 2; }
}

case "${1:-check}" in
save)
    emit_bytecode "$SNAP/bytecode"
    emit_diagnostics "$SNAP/diagnostics.txt"
    echo "refactor-identity: saved $(ls "$SNAP/bytecode" | wc -l) .tvbc + $(wc -l < "$SNAP/diagnostics.txt") diagnostic lines to $SNAP"
    ;;
check)
    [ -d "$SNAP/bytecode" ] || { echo "refactor-identity: no snapshot in $SNAP — run 'save' first"; exit 2; }
    emit_bytecode "$SNAP/bytecode.after"
    emit_diagnostics "$SNAP/diagnostics.after.txt"
    rc=0 n=0 m=0
    for f in "$SNAP"/bytecode/*.tvbc; do
        b=$(basename "$f"); m=$((m+1))
        cmp -s "$f" "$SNAP/bytecode.after/$b" || { n=$((n+1)); echo "  DIFF $b"; }
    done
    if [ "$n" -eq 0 ]; then echo "refactor-identity: bytecode identical ($m programs)"
    else                    echo "refactor-identity: BYTECODE DIFFERS in $n of $m"; rc=1; fi
    if cmp -s "$SNAP/diagnostics.txt" "$SNAP/diagnostics.after.txt"; then
        echo "refactor-identity: diagnostics identical ($(wc -l < "$SNAP/diagnostics.after.txt") lines)"
    else
        echo "refactor-identity: DIAGNOSTICS DIFFER"
        diff "$SNAP/diagnostics.txt" "$SNAP/diagnostics.after.txt" | head -40
        rc=1
    fi
    exit $rc
    ;;
*)  echo "usage: $0 [save|check]"; exit 2 ;;
esac
