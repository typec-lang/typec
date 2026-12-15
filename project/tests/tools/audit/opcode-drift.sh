#!/usr/bin/env bash
# opcode-drift.sh — the compiler's opcode numbers against BOTH VM sources.
#
# typev's opcode numbers are positional: `tvbc.h`'s enum and `dispatch.h`'s computed-goto
# table are kept in lockstep by hand, and the compiler carries its own explicit copy in
# `tc_emit.h`. A renumber on the VM side that misses one of the three assembles, loads and
# runs — with the wrong instruction. It has happened once already ("+2 shift for every
# opcode >= 107"). Instruction selection adds ~40 constants the compiler had
# never referenced, so this lane runs before anything emits them.
#
#   usage: bash tests/tools/audit/opcode-drift.sh
#
# Static only: reads the three headers, never builds or runs anything. Under a second.
set -u
ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/../../.." && pwd)"
exec python3 "$ROOT/tests/tools/audit/opcode-drift.py" \
    "$ROOT/src/vm/tvbc.h" "$ROOT/src/vm/dispatch.h" "$ROOT/src/compiler/tc_emit.h"
