#!/usr/bin/env bash
# BUILD_DIR=build-testing/bin bash tests/tools/share-owner.sh [--bench]
set -eu
root="$(cd "$(dirname "$0")/../.." && pwd)"
bin=${BUILD_DIR:-"$root/build/bin"}
source "$root/tests/tools/vm-diagnostics.sh"
gc_stress_available "$bin/typev" || exit 2
vm_require_diagnostic "$bin/typev" share-san || exit 2
vm_require_diagnostic "$bin/typev_adoption_queue_test" share-san || exit 2
export TYPEC_STDLIB="$root/stdlib" TV_WORKERS=1
unset TV_SHARE_SAN_DELAY_MS
src="$root/tests/e2e/shared_owner_reuse.tc"
tmp=$(mktemp -d)
trap 'rm -rf "$tmp"' EXIT

# Move the push before close. Only this version bypasses static race analysis.
sed '/xs.push(7)/d; /last.close()/i\
    xs.push(7)
' "$src" >"$tmp/live.tc"
"$bin/typec-dev" compile-an "$tmp/live.tc" "$tmp/live.tvbc"
"$bin/typec-dev" compile-no-spawn-proofs "$src" "$tmp/after.tvbc"

for mode in guard-asm guard-c sanitizer; do
    export TV_SHARE_SAN=0 TV_NO_ASM=0
    want=73
    case "$mode" in
        guard-c) TV_NO_ASM=1 ;;
        sanitizer) TV_SHARE_SAN=1; want=72 ;;
    esac
    if [ "$mode" != guard-c ]; then
        "$bin/typev_adoption_queue_test" >"$tmp/adopt" || { cat "$tmp/adopt"; exit 1; }
    fi
    for stress in 0 1; do
        TV_GC_STRESS=$stress "$bin/typev" "$tmp/after.tvbc"
        rc=0
        TV_GC_STRESS=$stress "$bin/typev" "$tmp/live.tvbc" >"$tmp/log" 2>&1 || rc=$?
        if [ "$rc" -ne "$want" ] || ! grep -q 'while process .* may read it' "$tmp/log"; then
            cat "$tmp/log" >&2
            echo "$mode stress=$stress expected live reader exit $want, got $rc" >&2
            exit 1
        fi
    done
    echo "$mode passed"
done

[ "${1:-}" = --bench ] || exit 0
export TV_NO_ASM=0 TV_GC_STRESS=0
args=()
for n in 4096 16384 65536; do
    sed "s/while i < 4096/while i < $n/" "$src" >"$tmp/$n.tc"
    grep -Fq "while i < $n {" "$tmp/$n.tc" || { echo "owner count missing" >&2; exit 1; }
    "$bin/typec-dev" compile-no-spawn-proofs "$tmp/$n.tc" "$tmp/$n.tvbc"
    args+=(-n "$n" "\"$bin/typev\" \"$tmp/$n.tvbc\"")
done
for san in 0 1; do
    report=$(mktemp /tmp/share-owner.XXXXXXXX)
    TV_SHARE_SAN=$san hyperfine -N -w 3 -r 5 --export-json "$report" "${args[@]}"
    echo "TV_SHARE_SAN=$san, JSON in $report"
    python3 - "$report" <<'PY'
import json, sys
with open(sys.argv[1]) as f:
    for r in json.load(f)["results"]:
        n = int(r["command"])
        print(f"{n:6} prior owners, {1e6*r['mean']/(n+1):.3f} us per shared spawn including close and await")
PY
done
