#!/usr/bin/env bash
# tests/tools/pid-headroom.sh — Appendix C: 1,048,576 processes alive at once.
#
# main spawns PIDS children that all block awaiting one gate process, then asks every
# handle whether it is still running, releases the gate and awaits them all. The PID
# table must hold main, the gate and every child at once. A short table gives
# Crashed handles and a low live count. Memory-heavy at the full count — run it on the
# Linux box; PIDS=<n> shrinks it for a quick check of the script itself.
#
# Usage: TYPEC=<path> TYPEV=<path> [PIDS=1048576] tests/tools/pid-headroom.sh
set -u
[ -n "${TYPEC:-}" ] || { echo "pid-headroom: TYPEC is not set" >&2; exit 3; }
[ -n "${TYPEV:-}" ] || { echo "pid-headroom: TYPEV is not set" >&2; exit 3; }
[ -x "$TYPEC" ] || { echo "pid-headroom: no typec at $TYPEC" >&2; exit 3; }
[ -x "$TYPEV" ] || { echo "pid-headroom: no typev at $TYPEV" >&2; exit 3; }
PIDS="${PIDS:-1048576}"

TMP=$(mktemp -d); trap 'rm -rf "$TMP"' EXIT

cat > "$TMP/headroom.tc" <<EOF
from std.concurrent.primitives import ProcessStatus, ChannelStatus

fn gate(ch: channel<int>) -> int {
    let (v, st) = ch.recv()
    if st == ChannelStatus.Ok { return v }
    return 0
}

fn waiter(g: process<int>) -> int {
    let (v, st) = g.await()
    if st == ProcessStatus.Ok { return v }
    return 0
}

fn main() -> int {
    let n = ${PIDS}u
    let ch = channel<int>(1)
    let g = spawn gate(ch)
    let kids: process<int>[] = []
    let i = 0u
    while i < n {
        kids.push(spawn waiter(g))
        i = i + 1u
    }
    let alive = 0u
    i = 0u
    while i < n {
        let (r, st) = kids[i].tryAwait()
        if st == ProcessStatus.Running { alive = alive + 1u }
        i = i + 1u
    }
    ch.send(7)
    let done = 0u
    i = 0u
    while i < n {
        let (r, st) = kids[i].await()
        if st == ProcessStatus.Ok {
            if r == 7 { done = done + 1u }
        }
        i = i + 1u
    }
    if alive != n { return 1 }
    if done != n { return 2 }
    return 42
}
EOF

"$TYPEC" -c "$TMP/headroom.tc" -o "$TMP/headroom.tvb" >"$TMP/compile.log" 2>&1 || {
    echo "pid-headroom: compile failed"; cat "$TMP/compile.log"; exit 1; }
"$TYPEV" "$TMP/headroom.tvb" >"$TMP/run.log" 2>&1
rc=$?
if [ "$rc" -ne 42 ]; then
    echo "pid-headroom: FAIL — $PIDS children, exit $rc (42 = every child alive at once)"
    tail -5 "$TMP/run.log"
    exit 1
fi
echo "pid-headroom: ok — $PIDS children alive at once"
