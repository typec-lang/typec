#!/usr/bin/env bash
# tests/tools/spawn-handle-check.sh — which spawns allocate a handle object.
#
# PROC_START's bit 0 tells the VM to allocate no handle. The compiler sets it only for a spawn
# whose handle no instruction reads. spawn_handle_unused.tc must have the bit on every spawn;
# spawn_handle_rooted_until_exit.tc reads each handle once and must have it on none.
#
# Usage: BUILD_DIR=build/bin bash tests/tools/spawn-handle-check.sh
set -eu
ROOT="$(cd "$(dirname "$0")/../.." && pwd)"
BUILD_DIR="${BUILD_DIR:-$ROOT/build/bin}"
TYPEC="$BUILD_DIR/typec"
DISASM="$BUILD_DIR/tvdisasm"
export TYPEC_STDLIB="$ROOT/stdlib"
for bin in "$TYPEC" "$DISASM"; do
    [ -x "$bin" ] || { echo "spawn-handle: missing executable $bin" >&2; exit 3; }
done
tmp="$(mktemp -d)"
trap 'rm -f "$tmp"/*.tvbc "$tmp"/*.txt; rmdir "$tmp"' EXIT

check() {
    local name="$1" want="$2" src="$ROOT/tests/e2e/$1.tc"
    [ -f "$src" ] || { echo "spawn-handle: missing $src" >&2; exit 3; }
    "$TYPEC" --no-style-warnings -c "$src" -o "$tmp/$name.tvbc" >/dev/null 2>&1 ||
        { echo "FAIL $name did not compile" >&2; exit 1; }
    "$DISASM" "$tmp/$name.tvbc" > "$tmp/$name.txt" 2>&1
    local seen=0 d
    for d in $(sed -n 's/.*PROC_START .* d=\([0-9][0-9]*\).*/\1/p' "$tmp/$name.txt"); do
        seen=$((seen + 1))
        [ $((d & 1)) -eq "$want" ] ||
            { echo "FAIL $name PROC_START d=$d: bit 0 is not $want" >&2; exit 1; }
    done
    [ "$seen" -gt 0 ] || { echo "FAIL $name has no PROC_START in its disassembly" >&2; exit 1; }
    echo "  ok $name: $seen spawn(s), bit 0 = $want"
}

check spawn_handle_unused 1
check spawn_handle_rooted_until_exit 0
echo "spawn-handle: passed"
