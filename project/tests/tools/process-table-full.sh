#!/usr/bin/env bash
# Build typev with -DTV_TESTING=ON -DTV_TEST_SMALL_PID_TABLE=ON (main plus two children).
# BUILD_DIR=build-small/bin bash tests/tools/process-table-full.sh
set -eu
ROOT="$(cd "$(dirname "$0")/../.." && pwd)"
BUILD_DIR="${BUILD_DIR:-$ROOT/build-small/bin}"
source "$ROOT/tests/tools/vm-diagnostics.sh"
gc_stress_available "$BUILD_DIR/typev" || exit 2
vm_require_diagnostic "$BUILD_DIR/typev" asm-diag || exit 2
export TYPEC_STDLIB="$ROOT/stdlib"
tmp="$(mktemp -d)"
trap 'rm -rf "$tmp"' EXIT
cat > "$tmp/full.tc" <<'TC'
from std.concurrent.primitives import ProcessStatus, ChannelStatus, exitOf

fn hold(gate: channel<int>) -> int {
    let (n, st) = gate.recv()
    if st != ChannelStatus.Ok { throw "gate closed" }
    return n
}
fn work(n: int, xs: int[], gate: channel<int>, opt: int?) -> int {
    gate.send(n)
    return xs[0u] + (opt ?? 0)
}
fn cell() -> int[] = [1]
fn answer() -> int = 42

fn main() -> int {
    let gate = channel<int>(2u)
    let a = spawn hold(gate)
    let b = spawn hold(gate)
    let xs = [41]
    let p = spawn work(99, xs, gate, 1)
    if p.pid() != 0u { return 1 }
    p.kill(7u)
    let (_r, st) = p.tryAwait()
    if st != ProcessStatus.Crashed { return 2 }
    xs.push(2)
    let (code, msg) = p.getError()
    if code != 18u || (msg ?? "") != "process table full" { return 3 }
    let tx = channel<uint>(1u)
    if p.notify(tx) != 0u { return 4 }
    let (v, s) = tx.tryRecv()
    if s != ChannelStatus.Ok { return 5 }
    let e = exitOf(v)
    if e.pid != 0u || !e.crashed || e.code != 18u { return 6 }
    let (_values, states) = process.awaitAll([p])
    if states[0u] != ProcessStatus.Crashed { return 7 }
    let (_x, sx) = (spawn work(99, xs, gate, null)).await()
    if sx != ProcessStatus.Crashed { return 8 }
    let f = fn(i: uint) -> int = xs[i]
    let q = spawn f(0u)
    let (_y, sy) = q.await()
    if sy != ProcessStatus.Crashed { return 9 }
    let owner = shared spawn cell()
    let (_z, sz) = owner.p.await()
    if sz != ProcessStatus.Crashed { return 10 }

    gate.send(1)
    gate.send(1)
    let (ra, sa) = a.await()
    let (rb, sb) = b.await()
    if sa != ProcessStatus.Ok || sb != ProcessStatus.Ok { return 11 }
    if ra != 1 || rb != 1 { return 12 }
    // Completion can wake an awaiter just before the worker recycles the slot.
    let i = 0
    while i < 10000 {
        let next = spawn answer()
        if next.pid() != 0u {
            p.kill(8u)
            let (n, sn) = next.await()
            if sn != ProcessStatus.Ok || n != 42 { return 13 }
            let (_old, so) = p.await()
            if so != ProcessStatus.Crashed { return 14 }
            return 42
        }
        i += 1
    }
    return 15
}
TC
"$BUILD_DIR/typec" -c "$tmp/full.tc" -o "$tmp/full.tvbc"
runner=("$BUILD_DIR/typev")
for timer in timeout gtimeout; do
    if command -v "$timer" >/dev/null; then runner=("$timer" 30 "$BUILD_DIR/typev"); break; fi
done
for interp in 0 1; do
    for stress in 0 1; do
        rc=0
        TV_ASM_DIAG=1 TV_NO_ASM=$interp TV_GC_STRESS=$stress "${runner[@]}" "$tmp/full.tvbc" >"$tmp/log" 2>&1 || rc=$?
        echo "TV_NO_ASM=$interp TV_GC_STRESS=$stress exit=$rc"
        if [ "$rc" -ne 42 ]; then cat "$tmp/log" >&2; exit 1; fi
        if [ "$interp" -eq 0 ]; then grep -Fq '[ASM_DIAG] fallback total=' "$tmp/log"; fi
    done
done
