#!/usr/bin/env bash
# allocator-safepoints.sh — the OTHER half of the GC-map invariant.
#
#   gcmap-audit.sh asks:  does every safepoint have a GC map?
#   this asks:            is every instruction that can ALLOCATE a safepoint?
#
# They are not the same question, and the second one cannot be asked by the first: gcmap-audit
# derives its list of safepoints FROM the handlers that already set `gc_saved_pc`, so a handler
# that allocates without setting it never enters the list and is never examined. That is exactly
# what PROC_GET_ERR was — it allocated a string, set no safepoint, and the compiler had been
# emitting a correct map word for it that nothing ever read.
#
# Why it matters: a collection during an un-safepointed allocation makes tv_gcmap_lookup answer
# from the PREVIOUS safepoint's pc, so the collector reads a map describing a different set of
# live registers — or none at all, in which case it skips the whole frame and frees everything
# the function holds. Silent, and reproducible only if a collection happens to land there.
#
#   usage: bash tests/tools/audit/allocator-safepoints.sh
#
# Static only: it reads the VM sources, never builds or runs anything.
#
# Two ways this lane has been wrong, both fixed 2026-08-28:
#   - its seed named the OLD collector's entry points (tv_gc_start/tv_gc_step), which nothing
#     has called since the cutover. The closure collapsed to the seed, the lane refused with
#     exit 2 -- and nothing in the battery checked that exit code, so it was dark for weeks.
#   - it followed DIRECT calls only. A handler that invokes a PLUGIN through the FFI table's
#     function pointer (`e->fn(core, &R[a])`) reaches the allocator through code this file
#     cannot see; FFI_CALL_D allocated (a substring returns a new string) with no safepoint
#     on any engine, and a collection inside the plugin mapped the frame at the previous
#     safepoint's pc. A call through a plugin pointer now counts as reaching a collection.
# Exit 0 clean, 1 on a finding, 2 if it cannot do its job.
set -u
ROOT="$(cd "$(dirname "$0")/../../.." && pwd)"
VMDIR="${VMDIR:-$ROOT/src/vm}"
[ -d "$VMDIR" ] || { echo "allocator-safepoints: no VM sources at $VMDIR" >&2; exit 2; }

python3 - "$VMDIR" <<'PY'
import re, sys, pathlib

def refuse(msg):
    """Cannot do the job — exit 2, never 0. sys.exit(str) would exit 1 and read as a finding."""
    print(msg, file=sys.stderr)
    sys.exit(2)

vmdir = pathlib.Path(sys.argv[1])
srcs = [p for p in list(vmdir.glob("*.c")) + list(vmdir.glob("*.h")) if "vendor" not in str(p)]
if not srcs:
    refuse("allocator-safepoints: no .c/.h under the VM directory")

# ---- 1. carve out every top-level function body, by brace depth ----
FUNC = re.compile(r"^[A-Za-z_][A-Za-z0-9_ \*]*\b(\w+)\s*\([^;]*\)\s*\{", re.M)
bodies = {}
for p in srcs:
    t = p.read_text(errors="ignore")
    for m in FUNC.finditer(t):
        name, i, d = m.group(1), m.end() - 1, 0
        for j in range(i, len(t)):
            if t[j] == "{": d += 1
            elif t[j] == "}":
                d -= 1
                if d == 0:
                    bodies[name] = bodies.get(name, "") + t[i:j]
                    break

CALL = re.compile(r"\b([a-z_][a-z0-9_]*)\s*\(")
callees = {f: set(CALL.findall(b)) & set(bodies) for f, b in bodies.items()}

# ---- 2. what can reach a collection? ----
SEED = {"tvgc_pace_for", "tvgc_collect_now"}  # every priced allocation paces; pacing may collect
SAFE = {"tv_gc_alloc_nogc"}                   # allocates WITHOUT collecting, by contract
missing_seed = SEED - set(bodies)
if missing_seed:
    refuse(f"allocator-safepoints: seed function(s) not found in the VM sources: "
           f"{', '.join(sorted(missing_seed))} — the collector was renamed and this audit is "
           f"now blind. Fix the seed before trusting a clean run.")

canc = set(SEED)
changed = True
while changed:
    changed = False
    for f, cs in callees.items():
        if f in canc or f in SAFE:
            continue
        if cs & canc:
            canc.add(f); changed = True

# A floor, not a proof: if the closure collapses to the seed alone something broke in the
# parsing and every handler would look innocent.
if len(canc) < 5:
    refuse(f"allocator-safepoints: the can-collect closure is {len(canc)} function(s) — "
           f"implausibly small, the call graph did not parse. Refusing to report a clean run.")

# ---- 3. every handler that reaches one must be a safepoint ----
# A call through the FFI table's function pointer runs plugin code this graph cannot see;
# plugins allocate through the VM API, so the call reaches a collection by contract.
PLUGIN = re.compile(r"->\s*fn\s*\(")
def scan(path, splitter, label):
    text = pathlib.Path(path).read_text(errors="ignore")
    parts = re.split(splitter, text)
    if len(parts) < 3:
        refuse(f"allocator-safepoints: found no {label} handlers in {path}")
    rows = []
    for i in range(1, len(parts), 2):
        name, body = parts[i], parts[i + 1]
        hits = sorted(set(CALL.findall(body)) & canc)
        if PLUGIN.search(body):
            hits.append("a plugin function pointer (e->fn)")
        if hits:
            rows.append((name, "gc_saved_pc" in body, hits))
    return rows

interp = scan(vmdir / "typev.c", r"\n    TARGET\((\w+)\):", "interpreter")
asm_t  = pathlib.Path(vmdir / "vm_asm.c").read_text(errors="ignore")
asm_t  = asm_t[asm_t.index("static int asm_fallback_exec"):]
asm    = []
parts  = re.split(r"\n    case (\w+):", asm_t)
for i in range(1, len(parts), 2):
    name, body = parts[i], parts[i + 1]
    hits = sorted(set(CALL.findall(body)) & canc)
    if PLUGIN.search(body):
        hits.append("a plugin function pointer (e->fn)")
    if hits:
        asm.append((name, "gc_saved_pc" in body, hits))
if not asm:
    refuse("allocator-safepoints: found no allocating cases in asm_fallback_exec")

bad = [(w, r) for w, rows in (("interpreter", interp), ("asm-path", asm)) for r in rows if not r[1]]
print(f"allocator-safepoints: {len(canc)} function(s) can reach a collection")
print(f"  interpreter : {len(interp)} handler(s) allocate, "
      f"{sum(1 for r in interp if r[1])} are safepoints")
print(f"  asm-path    : {len(asm)} case(s) allocate, "
      f"{sum(1 for r in asm if r[1])} are safepoints")
for where, (name, _, hits) in bad:
    print(f"  MISSING SAFEPOINT  [{where}] {name}  reaches a collection via {', '.join(hits[:3])}")
print(f"allocator-safepoints: {len(bad)} allocating handler(s) with no safepoint")
sys.exit(1 if bad else 0)
PY
