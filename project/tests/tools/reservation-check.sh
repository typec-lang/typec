#!/bin/bash
# The collector's two address reservations are checked at start-up: under an address-space
# limit too small for them, typev must name the failed mapping and exit 71 before any program
# runs. Linux only: macOS refuses to set RLIMIT_AS (`ulimit -v` fails) and Windows has no
# ulimit. A sanitizer build is skipped: its runtime needs terabytes of shadow address space.
#
#   tests/tools/reservation-check.sh [BIN_DIR]     BIN_DIR holds typev and typec (default build/bin)
set -u
ROOT=$(cd "$(dirname "$0")/../.." && pwd)
if [ $# -ge 1 ]; then
    TYPEV=$1/typev; TYPEC=$1/typec
else
    TYPEV=${TYPEV:-$ROOT/build/bin/typev}
    TYPEC=${TYPEC:-$ROOT/build/bin/typec}
fi

if [ "$(uname -s)" != "Linux" ]; then
    echo "reservation-check: skipped (needs Linux RLIMIT_AS semantics)"
    exit 0
fi
for lim in "$(ulimit -v)" "$(ulimit -d)"; do
    if [ "$lim" != unlimited ] && [ "$lim" -lt $((82 * 1024 * 1024)) ]; then
        echo "reservation-check: skipped (the shell already limits address space to $lim KB)"
        exit 0
    fi
done
[ -x "$TYPEV" ] || { echo "reservation-check: no typev at $TYPEV" >&2; exit 2; }
[ -x "$TYPEC" ] || { echo "reservation-check: no typec at $TYPEC" >&2; exit 2; }

TMP=$(mktemp -d)
trap 'rm -rf "$TMP"' EXIT
"$TYPEC" -c "$ROOT/tests/e2e/arith.tc" -o "$TMP/arith.tvbc" >/dev/null 2>&1 \
    || { echo "reservation-check: could not compile arith.tc" >&2; exit 2; }

probe=$( (ulimit -v $((32 * 1024 * 1024)); "$TYPEV" "$TMP/arith.tvbc" 2>&1 >/dev/null) )
if grep -q "Sanitizer" <<<"$probe"; then
    echo "reservation-check: skipped (a sanitizer runtime cannot start under an address-space limit)"
    exit 0
fi

PROGRAM_EXIT=$(sed -n 's|^//@exit \([0-9]*\).*|\1|p' "$ROOT/tests/e2e/arith.tc" | head -1)
[ -n "$PROGRAM_EXIT" ] || { echo "reservation-check: arith.tc has no //@exit line" >&2; exit 2; }

fail=0
# check NAME LIMIT_KB WANT_RC [+must-have-text | -must-not-have-text]...
check() {
    local name=$1 limit_kb=$2 want_rc=$3; shift 3
    local err rc
    err=$( (if [ "$limit_kb" != none ]; then ulimit -v "$limit_kb" || exit 99; fi
            "$TYPEV" "$TMP/arith.tvbc" 2>&1 >/dev/null); echo "rc=$?" )
    rc=${err##*rc=}
    if [ "$rc" != "$want_rc" ]; then
        echo "FAIL $name: exit $rc, want $want_rc"; echo "$err"; fail=1; return
    fi
    local rule
    for rule in "$@"; do
        local text=${rule:1}
        case $rule in
            +*) grep -qF -- "$text" <<<"$err" || { echo "FAIL $name: stderr lacks '$text'"; echo "$err"; fail=1; return; } ;;
            -*) grep -qF -- "$text" <<<"$err" && { echo "FAIL $name: stderr has '$text'"; echo "$err"; fail=1; return; } ;;
        esac
    done
    echo "ok   $name"
}

check "32 GiB: huge span refused, cage accepted" $((32 * 1024 * 1024)) 71 \
      "+cannot reserve the 65536 MiB huge span" "+cannot start without" "-arena cage"
check "8 GiB: both refused" $((8 * 1024 * 1024)) 71 \
      "+cannot reserve the 16384 MiB arena cage" "+cannot reserve the 65536 MiB huge span"
check "no limit: the program runs" none "$PROGRAM_EXIT" "-cannot reserve"

[ $fail = 0 ] && echo "reservation-check: passed"
exit $fail
