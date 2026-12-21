#!/usr/bin/env bash
# debugPrint writes exactly "[debug] label: value\n" to stderr and nothing to stdout,
# assertions that hold print nothing, and ConsoleSink sends Debug and Info to stdout and Warn
# and Error to stderr with their prefixes, dropping what the threshold filters, on both engines.
set -u
here="$(cd "$(dirname "$0")/.." && pwd)"
build="${BUILD_DIR:-$here/../build}"
tmp="$(mktemp -d)"; trap 'rm -rf "$tmp"' EXIT
fail=0
"$build/bin/typec" -c "$here/tools/debug-print.tc" -o "$tmp/debug.tvbc" >/dev/null 2>&1 \
    || { echo "debug-print-check: cannot compile debug-print.tc"; exit 2; }
want_out="$(printf 'out\n[DEBUG] d\n[INFO] i\n' | od -An -tx1 | tr -d ' \n')"
want_err="$(printf '[debug] count: 3\n[debug] : \303\251\n[WARN] w\n[ERROR] e\n[WARN] computed\n' | od -An -tx1 | tr -d ' \n')"
for engine in asm interp; do
    if [ "$engine" = interp ]; then export TV_NO_ASM=1; else unset TV_NO_ASM; fi
    "$build/bin/typev" "$tmp/debug.tvbc" >"$tmp/out" 2>"$tmp/err" </dev/null
    got_out="$(grep -av '^typev: ' "$tmp/out" | od -An -tx1 | tr -d ' \n')"
    got_err="$(grep -av '^typev: ' "$tmp/err" | od -An -tx1 | tr -d ' \n')"
    if [ "$got_out" != "$want_out" ] || [ "$got_err" != "$want_err" ]; then
        echo "debug-print-check: FAILED $engine: stdout=$got_out stderr=$got_err"
        fail=1
    fi
done
if [ $fail -eq 0 ]; then echo "debug-print-check: OK"; fi
exit $fail
