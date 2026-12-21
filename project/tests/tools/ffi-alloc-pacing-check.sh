#!/usr/bin/env bash
# Measure each workload in a fresh process so one kind of allocation cannot pace another.
set -eu
here="$(cd "$(dirname "$0")/.." && pwd)"
build="${BUILD_DIR:-$here/../build}"
limit_mb="${LIMIT_MB:-256}"
[ "$limit_mb" -gt 0 ] 2>/dev/null || { echo "ffi-alloc-pacing-check: invalid LIMIT_MB"; exit 2; }
tmp="$(mktemp -d)"; trap 'rm -rf "$tmp"' EXIT
fail=0

BUILD_DIR="$build" bash "$here/tools/ffi-host-check.sh"

for fixture in ffi-alloc-pacing ffi-array-pacing ffi-readline-pacing; do
    "$build/bin/typec" -c "$here/tools/$fixture.tc" -o "$tmp/$fixture.tvbc" \
        || { echo "ffi-alloc-pacing-check: cannot compile $fixture"; exit 2; }
    input=/dev/null
    if [ "$fixture" = ffi-readline-pacing ]; then
        input="$tmp/lines"
        python3 - "$input" <<'PY'
import sys
with open(sys.argv[1], "wb") as stream:
    block = (b"A" * 64 + b"\n") * 3000
    for _ in range(1000):
        stream.write(block)
PY
    fi
    for engine in default interp; do
        if [ "$engine" = interp ]; then export TV_NO_ASM=1; else unset TV_NO_ASM; fi
        out="$(python3 - "$build/bin/typev" "$tmp/$fixture.tvbc" "$input" <<'PY'
import resource, subprocess, sys
with open(sys.argv[3], "rb") as source:
    rc = subprocess.run(sys.argv[1:3], stdin=source, stdout=subprocess.DEVNULL, timeout=240).returncode
peak = resource.getrusage(resource.RUSAGE_CHILDREN).ru_maxrss
print(rc, peak // 1024 if sys.platform != 'darwin' else peak // (1024 * 1024))
PY
)"
        rc="${out%% *}"; mb="${out##* }"
        if [ "$rc" != 42 ]; then
            echo "ffi-alloc-pacing-check: FAILED $fixture $engine: exit $rc"
            fail=1
        elif [ "$mb" -ge "$limit_mb" ]; then
            echo "ffi-alloc-pacing-check: FAILED $fixture $engine: peak $mb MiB, limit $limit_mb MiB"
            fail=1
        else
            echo "$fixture $engine peak $mb MiB"
        fi
    done
done
[ "$fail" -eq 0 ] && echo "ffi-alloc-pacing-check: OK"
exit "$fail"
