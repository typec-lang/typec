#!/usr/bin/env bash
# Self-test of the checker harness (`typec-dev test`): each folder under conform-self/ is one
# case, shaped to pass or to fail, with its `expected` line: "missing: N unexpected: M exit: E".
# The case is run alone and its line-exact counts and exit status must equal that line.
set -u
here="$(cd "$(dirname "$0")" && pwd)"
build="${BUILD_DIR:-$here/../../build}"
dev="$build/bin/typec-dev"
cases="$here/conform-self"

if [ ! -x "$dev" ]; then
    echo "conform-self-check: cannot run, no typec-dev at $dev"
    exit 2
fi

ran=0
bad=0
for dir in "$cases"/*/; do
    [ -f "$dir/expected" ] || continue
    name="$(basename "$dir")"
    want="$(head -n 1 "$dir/expected")"
    out="$("$dev" test "${dir%/}" 2>&1)"
    status=$?
    counts="$(printf '%s\n' "$out" | sed -n 's/^line-exact: *missing: *\([0-9][0-9]*\) *unexpected errors: *\([0-9][0-9]*\).*/missing: \1 unexpected: \2/p')"
    if [ -z "$counts" ]; then
        got="no line-exact line, exit: $status"
    else
        got="$counts exit: $status"
    fi
    ran=$((ran + 1))
    if [ "$got" = "$want" ]; then
        echo "ok    $name  ($got)"
    else
        echo "FAIL  $name  want ($want)  got ($got)"
        bad=$((bad + 1))
    fi
done

if [ "$ran" -eq 0 ]; then
    echo "conform-self-check: cannot run, no case under $cases"
    exit 2
fi
echo "conform-self-check: $ran cases, $bad failed"
[ "$bad" -eq 0 ]
