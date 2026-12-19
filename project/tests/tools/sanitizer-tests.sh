#!/bin/bash
# sanitizer-tests.sh [-all] [path...]: runs the programs marked `// @Sanitizer(SHARE-RACE)` under the
# sharing sanitizer; each must end with SHARE-RACE (exit 72). -all runs every program and prints what it gave.
cd "$(dirname "$0")/../.." || exit 2
BIN=${BIN:-build/bin}
source tests/tools/vm-diagnostics.sh || exit 2
vm_require_diagnostic "$BIN/typev" share-san || exit 2
export TYPEC_STDLIB=${TYPEC_STDLIB:-$PWD/stdlib}
ALL=0
[ "$1" = "-all" ] && { ALL=1; shift; }
[ $# -eq 0 ] && set -- tests/an/races
WORK=$(mktemp -d "${TMPDIR:-/tmp}/sanitizer-tests.XXXXXX")
trap 'rm -rf "$WORK"' EXIT

one() {
    f=$1; head=$(head -n 1 "$f")
    case "$head" in
        "// @Sanitizer(SHARE-RACE)"*) want=race ;;
        "// @Sanitizer(none"*) [ "$ALL" = 1 ] || { echo "neither $f"; return; }; want=none ;;
        *) [ "$ALL" = 1 ] || return 0; want=none ;;
    esac
    out="$WORK/$(echo "$f" | tr '/' '_').tvbc"
    if ! "$BIN/typec-dev" compile-an "$f" "$out" >/dev/null 2>&1; then echo "nocompile $f"; return; fi
    for plan in ":0" "1:0" "2:20" "4:20" ":20" "1:20" ":0" "1:0" "2:20" "4:20" ":20" "1:20" ":0" "1:0" "2:20" "4:20" ":20" "1:20"; do
        workers=${plan%%:*}; delay=${plan##*:}
        if [ -n "$workers" ]; then got=$(TV_WORKERS=$workers TV_SHARE_SAN=1 TV_SHARE_SAN_DELAY_MS=$delay timeout 20 "$BIN/typev" "$out" 2>&1); rc=$?
        else got=$(TV_SHARE_SAN=1 TV_SHARE_SAN_DELAY_MS=$delay timeout 20 "$BIN/typev" "$out" 2>&1); rc=$?; fi
        if [ $rc -eq 72 ] && echo "$got" | grep -q "^SHARE-RACE:"; then echo "race $f"; return; fi
    done
    [ "$want" = race ] && echo "FAIL $f" || echo "quiet $f"
}
export -f one
export BIN WORK ALL

for p in "$@"; do if [ -d "$p" ]; then ls "$p"/*.tc; else echo "$p"; fi; done | xargs -P 8 -I{} bash -c 'one "$1"' _ '{}' > "$WORK/results" || exit 2
sort -k2 "$WORK/results"
races=$(grep -c "^race " "$WORK/results"); fails=$(grep -c "^FAIL " "$WORK/results"); neither=$(grep -c "^neither " "$WORK/results")
nocompile=$(grep -c "^nocompile " "$WORK/results"); quiet=$(grep -c "^quiet " "$WORK/results")
if (( races + fails + quiet == 0 )); then echo "sanitizer-tests: no programs ran" >&2; exit 2; fi
echo "sanitizer-tests: SHARE-RACE $races, failed $fails, neither $neither, not compiled $nocompile, no race $quiet"
[ "$fails" -eq 0 ] && [ "$nocompile" -eq 0 -o "$ALL" = 1 ]
