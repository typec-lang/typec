#!/usr/bin/env bash
# Build typev with -DTV_TESTING=ON -DTV_TEST_PUBLIC_PID_START=4294967295 and the default DynASM interpreter.
# BUILD_DIR=build/bin TYPEV=build-high/bin/typev bash tests/tools/share-guard-pid.sh
set -eu
ROOT="$(cd "$(dirname "$0")/../.." && pwd)"
BUILD_DIR="${BUILD_DIR:-$ROOT/build/bin}"
TYPEC="${TYPEC:-$BUILD_DIR/typec}"
TYPEV="${TYPEV:-$BUILD_DIR/typev}"
export TYPEC_STDLIB="$ROOT/stdlib"
unset TV_SHARE_SAN

die() { echo "share-guard-pid: $*" >&2; exit 1; }
for bin in "$TYPEC" "$TYPEV"; do
    [ -x "$bin" ] || die "missing executable $bin"
done
source "$ROOT/tests/tools/vm-diagnostics.sh"
vm_require_diagnostic "$TYPEV" asm-diag || exit 2
shopt -s nullglob
cases=("$ROOT"/tests/e2e/share_guard_*.tc)
[ "${#cases[@]}" -gt 0 ] || die "no share guard tests"

tmp="$(mktemp -d)"
trap 'rm -rf "$tmp"' EXIT
runner=("$TYPEV")
for timer in timeout gtimeout; do
    if command -v "$timer" >/dev/null; then runner=("$timer" 60 "$TYPEV"); break; fi
done

cat > "$tmp/crossing.tc" <<'TC'
from std.concurrent.primitives import ProcessStatus
fn child() -> uint { return process.pid() }
fn main() -> int {
    if process.pid() != 4294967295u { return 1 }
    let p = spawn child()
    let (own, status) = p.await()
    if status != ProcessStatus.Ok { return 2 }
    if own < 4294967296u || p.pid() != own { return 3 }
    return 42
}
TC

failed() { cat "$tmp/log" >&2; die "$name $*"; }
check() {
    local src="$1" want="$2" name="${1##*/}" interp rc
    "$TYPEC" -c "$src" -o "$tmp/test.tvbc" >"$tmp/log" 2>&1 || failed "compile"
    for interp in 0 1; do
        rc=0
        TV_ASM_DIAG=1 TV_NO_ASM=$interp "${runner[@]}" "$tmp/test.tvbc" >"$tmp/log" 2>&1 || rc=$?
        [ "$rc" -eq "$want" ] || failed "TV_NO_ASM=$interp expected $want, got $rc"
        if [ "$name" = crossing.tc ] && [ "$interp" -eq 0 ]; then
            grep -Fq '[ASM_DIAG] fallback total=' "$tmp/log" || failed "missing assembly engine"
        fi
        if [ "$want" -eq 73 ]; then
            vm_guard_refusal "$name" "$tmp/log" || failed "TV_NO_ASM=$interp missing guard refusal"
        fi
    done
    echo "  ok $name = $want"
}
check "$tmp/crossing.tc" 42
check "$ROOT/tests/e2e/freeze_two_awaiters.tc" 42
check "$ROOT/tests/e2e/shared_owner_fails.tc" 42
for src in "${cases[@]}"; do
    want="$(sed -n 's|^//@exit[[:space:]]\{1,\}\([0-9][0-9]*\)[[:space:]]*$|\1|p' "$src")"
    [[ "$want" =~ ^[0-9]+$ ]] || die "$src needs one //@exit"
    check "$src" "$want"
done
echo "share-guard-pid: crossed 2^32 and passed ${#cases[@]} programs on both engines"
