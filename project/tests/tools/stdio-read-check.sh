#!/usr/bin/env bash
# read_line on redirected stdin, on both engines: LF, CRLF, a blank line, U+0000, Unicode,
# an unterminated final line and repeated end of input; stdout and stderr stay separate.
# Four processes reading one stdin at once each get whole lines. Runs the binding and std.io.
set -u
here="$(cd "$(dirname "$0")/.." && pwd)"
build="${BUILD_DIR:-$here/../build}"
tmp="$(mktemp -d)"; trap 'rm -rf "$tmp"' EXIT
fail=0
for prog in stdio-read io-read; do
    "$build/bin/typec" -c "$here/tools/$prog.tc" -o "$tmp/$prog.tvbc" >/dev/null 2>&1 \
        || { echo "stdio-read-check: cannot compile $prog.tc"; exit 2; }
done
hex() { grep -av '^typev: ' "$1" | od -An -tx1 | tr -d ' \n'; }
# check <name> <program> <stdin bytes (printf format)> <stdout (printf format)> <stderr text>
check() {
    local name=$1 prog=$2 input=$3 want_out want_err=$5
    want_out="$(printf "$4" | od -An -tx1 | tr -d ' \n')"
    for engine in asm interp; do
        if [ "$engine" = interp ]; then export TV_NO_ASM=1; else unset TV_NO_ASM; fi
        printf "$input" | "$build/bin/typev" "$tmp/$prog.tvbc" >"$tmp/out" 2>"$tmp/err"
        local got_out got_err
        got_out="$(hex "$tmp/out")"
        got_err="$(grep -av '^typev: ' "$tmp/err")"
        if [ "$got_out" != "$want_out" ] || [ "$got_err" != "$want_err" ]; then
            echo "stdio-read-check: FAILED $prog $name ($engine)"
            echo "  stdout $got_out, wanted $want_out"
            echo "  stderr '$got_err', wanted '$want_err'"
            fail=1
        fi
    done
}
for prog in stdio-read io-read; do
    check "mixed lines" $prog 'one\nCR\r\n\na\0b\n\303\274\303\261\nlast' \
        '[one]3\n[CR]2\n[]0\n[a\0b]3\n[\303\274\303\261]4\n[last]4\n' 'lines=6 eof'
    check "empty input" $prog '' '' 'lines=0 eof'
    check "one blank line" $prog '\n' '[]0\n' 'lines=1 eof'
    check "lone carriage return" $prog 'x\r' '[x\r]2\n' 'lines=1 eof'
done
"$build/bin/typec" -c "$here/tools/stdio-read-many.tc" -o "$tmp/many.tvbc" >/dev/null 2>&1 \
    || { echo "stdio-read-check: cannot compile stdio-read-many.tc"; exit 2; }
awk 'BEGIN { for (i = 0; i < 20000; i++) { s = "row-" i "-"; while (length(s) < 63) s = s "y"; print s "z" } }' > "$tmp/many.in"
for engine in asm interp; do
    if [ "$engine" = interp ]; then export TV_NO_ASM=1; else unset TV_NO_ASM; fi
    got="$("$build/bin/typev" "$tmp/many.tvbc" < "$tmp/many.in" 2>&1 | grep -av '^typev: ')"
    if [ "$got" != "read 20000" ]; then
        echo "stdio-read-check: FAILED concurrent readers ($engine): $got"
        fail=1
    fi
done
python3 "$here/tools/stdio-fragments.py" "$build/bin/typev" "$tmp" || fail=1
[ "$fail" -eq 0 ] && echo "stdio-read-check: OK"
exit "$fail"
