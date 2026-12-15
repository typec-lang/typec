#!/usr/bin/env bash
# Output and read_line keep the bytes after U+0000, on stdout and stderr, on both engines;
# a failed process prints its message and exits 6, on both engines.
set -u
here="$(cd "$(dirname "$0")/.." && pwd)"
build="${BUILD_DIR:-$here/../build}"
tmp="$(mktemp -d)"; trap 'rm -rf "$tmp"' EXIT
fail=0

"$build/bin/typec" -c "$here/e2e/ffi_nul_print.tc" -o "$tmp/print.tvbc" >/dev/null 2>&1 \
    || { echo "ffi-nul-check: cannot compile the print program"; exit 2; }
"$build/bin/typec" -c "$here/e2e/ffi_nul_env.tc" -o "$tmp/env.tvbc" >/dev/null 2>&1 \
    || { echo "ffi-nul-check: cannot compile the env program"; exit 2; }

"$build/bin/typec" -c "$here/tools/ffi-nul-read.tc" -o "$tmp/read.tvbc" >/dev/null 2>&1 \
    || { echo "ffi-nul-check: cannot compile the read program"; exit 2; }

want="$(printf 'a\0ba\0b\n' | od -An -tx1 | tr -d ' \n')"
for engine in asm interp; do
    if [ "$engine" = interp ]; then export TV_NO_ASM=1; else unset TV_NO_ASM; fi
    "$build/bin/typev" "$tmp/print.tvbc" >"$tmp/out" 2>"$tmp/err"
    got_out="$(grep -av '^typev: ' "$tmp/out" | od -An -tx1 | tr -d ' \n')"
    got_err="$(grep -av '^typev: ' "$tmp/err" | od -An -tx1 | tr -d ' \n')"
    if [ "$got_out" != "$want" ] || [ "$got_err" != "$want" ]; then
        echo "ffi-nul-check: FAILED $engine bytes: stdout=$got_out stderr=$got_err want=$want"
        fail=1
    fi
    "$build/bin/typev" "$tmp/env.tvbc" >"$tmp/out" 2>"$tmp/err"
    rc=$?
    if [ "$rc" -ne 6 ] || ! grep -q 'embedded NUL' "$tmp/err"; then
        echo "ffi-nul-check: FAILED $engine: exit $rc, stderr: $(cat "$tmp/err")"
        fail=1
    fi
    printf 'a\0b\r\n' | "$build/bin/typev" "$tmp/read.tvbc" >"$tmp/out" 2>&1
    rc=$?
    if [ "$rc" -ne 42 ]; then
        echo "ffi-nul-check: FAILED $engine read_line: exit $rc"
        fail=1
    fi
done
[ "$fail" -eq 0 ] && echo "ffi-nul-check: OK"
exit "$fail"
