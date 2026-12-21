#!/usr/bin/env bash
# The terminal binding on redirected streams, on both engines: tty flags, the 80x24 size
# fallback, refused raw mode, cursor queries that write nothing, a zero-length read that
# consumes nothing, one byte then EOF, clamped multi-byte reads, timeout and EOF timeout.
# Cursor replies use a private pseudoterminal, never the terminal that runs this script.
set -u
here="$(cd "$(dirname "$0")/.." && pwd)"
build="${BUILD_DIR:-$here/../build}"
tmp="$(mktemp -d)"; trap 'rm -rf "$tmp"' EXIT
fail=0
"$build/bin/typec" -c "$here/tools/term-read.tc" -o "$tmp/term.tvbc" >/dev/null 2>&1 \
    || { echo "term-read-check: cannot compile term-read.tc"; exit 2; }
# check <name> <stdin command> <mode> <wanted stdout line>
check() {
    local name=$1 feed=$2 mode=$3 want=$4
    for engine in asm interp; do
        if [ "$engine" = interp ]; then export TV_NO_ASM=1; else unset TV_NO_ASM; fi
        eval "$feed" | "$build/bin/typev" "$tmp/term.tvbc" "$mode" >"$tmp/out" 2>"$tmp/err"
        local got
        got="$(grep -av '^typev: ' "$tmp/out")"
        if [ "$got" != "$want" ] || grep -q $'\x1b' "$tmp/out"; then
            echo "term-read-check: FAILED $name ($engine): got '$got', wanted '$want'"
            fail=1
        fi
    done
}
check "redirected info" "printf ''" info "tty=0,0 size=80x24 raw=-1,-1 cursor=0,0"
python3 "$here/tools/term-cursor-check.py" "$build/bin/typev" "$tmp/term.tvbc" 2>"$tmp/cursor.err" || fail=1
grep -v '^typev: loaded ' "$tmp/cursor.err" >&2 || true
check "zero-length read" "printf 'x'" zero "zero=0 next=120"
check "one byte then EOF" "printf 'a'" one "one=97 eof=-1"
check "clamped reads" "printf 'abcdef'" bytes "bytes=4 abcd rest=2 eof=-1"
python3 "$here/tools/term-timeout-check.py" "$build/bin/typev" "$tmp/term.tvbc" || fail=1
if [ $fail -eq 0 ]; then echo "term-read-check: OK"; fi
exit $fail
