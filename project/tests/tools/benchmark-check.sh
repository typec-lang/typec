#!/usr/bin/env bash
# Every benchmark program compiles with the current compiler, so an API or rule change cannot
# leave them rotting: each folder under project/benchmarks with a module.json is compiled as a
# project, every other *.tc as a single file (the results/ programs the generators wrote).
#   TYPEC=project/build/bin/typec bash project/tests/tools/benchmark-check.sh
set -u
here=$(cd "$(dirname "$0")" && pwd)
typec=${TYPEC:-$here/../../build/bin/typec}
[ -x "$typec" ] || { echo "benchmark-check: no typec at $typec"; exit 2; }
typec=$(cd "$(dirname "$typec")" && pwd)/$(basename "$typec")
bench=$(cd "$here/../../benchmarks" && pwd)
tmp=$(mktemp -d)
pass=0; fail=0
check() {        # check <what> <typec args...>
    local what=$1; shift
    local out rc
    out=$(TYPEC_STDLIB="$bench/../stdlib" timeout 120 "$typec" "$@" -o "$tmp/out.tvbc" 2>&1); rc=$?
    if [ "$rc" = 0 ]; then pass=$((pass+1))
    else fail=$((fail+1)); echo "  FAIL $what (exit $rc)"; echo "$out" | grep -v TCW | head -3 | sed 's/^/       /'; fi
}
projects=$(find "$bench" -name module.json | sort)
for m in $projects; do check "${m%/module.json}" -c "$(dirname "$m")"; done
while IFS= read -r f; do
    skip=0
    for m in $projects; do case "$f" in "$(dirname "$m")"/*) skip=1;; esac; done
    [ "$skip" = 1 ] || check "$f" -c "$f"
done < <(find "$bench" -name '*.tc' | sort)
rm -rf "$tmp"
echo "benchmark-check: $pass/$((pass+fail)) programs compile"
[ "$pass" -gt 0 ] && [ "$fail" -eq 0 ]
