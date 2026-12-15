#!/usr/bin/env python3
"""opcode-drift.py — the compiler's explicit TV_* opcode numbers against BOTH VM sources.

    usage: opcode-drift.py <src/vm/tvbc.h> <src/vm/dispatch.h> <src/compiler/tc_emit.h>

Exit 0 only when all of this holds:
  * tvbc.h's positional enum numbers its opcodes 0..N-1 with no gap or duplicate, then
    TV_BC_COUNT = N; the only entry after it is CORRUPTION_255 = 255 (the free values have
    no names);
  * dispatch.h's computed-goto table has exactly 256 `&&L_NAME` labels;
  * the two agree position by position below N, and every position from N is L_CORRUPTION;
  * every `TV_NAME = N` in tc_emit.h names the opcode at position N — and there is at least one.
Anything else is a drift, printed by name, exit 1. The lane never guesses: an unparseable
entry is a failure, not a skip.
"""
import re, sys

def fail(msg):
    print("opcode-drift: FAIL — " + msg)
    sys.exit(1)

if len(sys.argv) != 4:
    fail("usage: opcode-drift.py tvbc.h dispatch.h tc_emit.h")
tvbc, dispatch, emit = (open(p, encoding="utf-8").read() for p in sys.argv[1:4])

# --- tvbc.h: the positional enum ------------------------------------------------------------
m = re.search(r'typedef\s+enum\s+\w*\s*\{(.*?)\}\s*tv_bc\s*;', tvbc, re.S)
if not m:
    fail("tvbc.h: `typedef enum ... { } tv_bc;` not found")
body = re.sub(r'/\*.*?\*/', '', m.group(1), flags=re.S)
body = re.sub(r'//[^\n]*', '', body)
byval, val = {}, 0
for ent in body.split(','):
    ent = ent.strip()
    if not ent:
        continue
    mm = re.fullmatch(r'([A-Za-z_]\w*)\s*(?:=\s*(\d+))?', ent)
    if not mm:
        fail("tvbc.h: cannot parse enum entry %r" % ent[:60])
    if mm.group(2) is not None:
        val = int(mm.group(2))
    if val in byval:
        fail("tvbc.h: value %d assigned twice (%s, %s)" % (val, byval[val], mm.group(1)))
    byval[val] = mm.group(1)
    val += 1
tvv = {n: v for v, n in byval.items()}
if "TV_BC_COUNT" not in tvv:
    fail("tvbc.h: no TV_BC_COUNT after the last opcode")
count = tvv["TV_BC_COUNT"]
if sorted(v for v in byval if v < count) != list(range(count)):
    fail("tvbc.h: the opcodes do not cover 0..%d without a gap" % (count - 1))
extra = sorted(n for v, n in byval.items() if v > count)
if extra != ["CORRUPTION_255"] or tvv["CORRUPTION_255"] != 255:
    fail("tvbc.h: after TV_BC_COUNT only CORRUPTION_255 = 255 may follow (found %s)" % extra)

# --- dispatch.h: the label table ------------------------------------------------------------
labs = re.findall(r'&&L_(\w+)', dispatch)
if len(labs) != 256:
    fail("dispatch.h: expected 256 `&&L_` labels, found %d" % len(labs))
drift = []
for v in range(256):
    tn, dn = byval.get(v, "(free)") if v < count else "(free)", labs[v]
    if v < count and tn != dn:
        drift.append("  position %3d: tvbc.h %-24s dispatch.h L_%s" % (v, tn, dn))
    if v >= count and dn != "CORRUPTION":
        drift.append("  position %3d: free value, but dispatch.h has L_%s" % (v, dn))
if drift:
    print("opcode-drift: tvbc.h and dispatch.h disagree:")
    print("\n".join(drift))
    fail("the VM's two opcode sources have drifted apart")

# --- tc_emit.h: the compiler's explicit values ----------------------------------------------
consts = re.findall(r'\bTV_([A-Z0-9_]+)\s*=\s*(\d+)', emit)
if not consts:
    fail("tc_emit.h: no `TV_NAME = N` constants found (parser broken?)")
bad = []
for name, v in consts:
    v = int(v)
    if name not in tvv or tvv[name] >= count:
        bad.append("  TV_%-24s = %3d  — no such opcode in tvbc.h" % (name, v))
    elif tvv[name] != v:
        bad.append("  TV_%-24s = %3d  — tvbc.h/dispatch.h say %d" % (name, v, tvv[name]))
if bad:
    print("opcode-drift: tc_emit.h disagrees with the VM:")
    print("\n".join(bad))
    fail("%d compiler constant(s) drifted" % len(bad))

print("opcode-drift: OK — tvbc.h %d opcodes, %d free / dispatch.h 256 agree; %d TV_* constants in tc_emit.h all match"
      % (count, 256 - count, len(consts)))
