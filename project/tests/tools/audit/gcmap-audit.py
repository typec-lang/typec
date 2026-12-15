"""gcmap-audit.py — the two halves of gcmap-audit.sh.

    gcmap-audit.py --setters <typev.c> <vm_asm.c>   print the setter opcodes, one per line
    gcmap-audit.py <file.tvbc> <label>              audit one image (needs SETTERS=<file>)

A setter is an opcode whose handler sets `core->gc_saved_pc`, in its own body or through a
helper function that does (SERVE does it in `tv_op_serve`). Both engines' handlers count:
`TARGET(OP):` in typev.c and `case OP:` in vm_asm.c.

The audit reads the image only through `tvdisasm --gcmaps`: the opcode names come from its
table, indexed by tvbc.h's enum, and a word has a map when the disassembler finds one with
tv_gcmap_lookup — the VM's own lookup. No table here can drift from the VM's.
"""
import re, subprocess, sys, pathlib, os

ASSIGN = re.compile(r"gc_saved_pc\s*=(?!=)(?!\s*NULL\b)")
FUNC = re.compile(r"^[A-Za-z_][\w \t\*]*?\b(\w+)\s*\([^;{}]*\)\s*\{\s*$")
HANDLER = {"typev.c": r"\n    TARGET\((\w+)\):", "vm_asm.c": r"\n    case (\w+):"}


def functions(text):
    """Top-level C functions as (name, body): a header line at column 0, a body up to `}` at column 0."""
    out, name, body = [], None, []
    for ln in text.split("\n"):
        if name is None:
            m = FUNC.match(ln)
            if m and not ln.startswith(("if", "while", "for", "switch", "return")):
                name, body = m.group(1), []
        elif ln == "}":
            out.append((name, "\n".join(body))); name = None
        else:
            body.append(ln)
    return out


def setters(paths):
    handlers, others = [], []
    for p in paths:
        text = pathlib.Path(p).read_text()
        pat = HANDLER.get(os.path.basename(p))
        if pat is None:
            sys.exit(f"gcmap-audit: no handler pattern for {p}")
        n = 0
        for fname, body in functions(text):
            parts = re.split(pat, "\n" + body)
            if len(parts) > 11:                                  # a dispatch loop: its handlers count, not it
                handlers += [(parts[i], parts[i + 1]) for i in range(1, len(parts), 2)]
                n += len(parts) // 2
            else:
                others.append((fname, body))
        if n == 0:
            sys.exit(f"gcmap-audit: found no opcode handlers in {p}")
    helpers = {f for f, b in others if ASSIGN.search(b)}
    while True:                                                  # helpers of helpers
        more = {f for f, b in others if f not in helpers and any(re.search(rf"\b{h}\s*\(", b) for h in helpers)}
        if not more:
            break
        helpers |= more
    calls = re.compile(r"\b(?:%s)\s*\(" % "|".join(sorted(helpers))) if helpers else None
    return sorted({op for op, b in handlers if ASSIGN.search(b) or (calls and calls.search(b))})


def audit(tvbc, label):
    setter = set(pathlib.Path(os.environ["SETTERS"]).read_text().split())
    root = pathlib.Path(__file__).resolve().parents[3]
    t = os.environ.get("TVDISASM", str(root / "build" / "bin" / "tvdisasm"))
    if not os.path.exists(t):
        sys.exit(f"gcmap-audit: no tvdisasm at {t}")
    r = subprocess.run([t, tvbc, "--gcmaps"], capture_output=True, text=True)
    if r.returncode != 0 or "gcMaps=" not in r.stdout:
        sys.exit(f"gcmap-audit: tvdisasm --gcmaps failed on {tvbc}: {r.stderr.strip()}")
    miss, fi, last = {}, None, None                              # last = (fn, word, op) of a setter awaiting its map
    for ln in r.stdout.split("\n"):
        m = re.match(r"fn\[(\d+)\]", ln)
        if m:
            if last:
                miss.setdefault(last[0], []).append(last[1:]); last = None
            fi = int(m.group(1)); continue
        if "GC_MAP: [" in ln:
            last = None; continue
        m = re.match(r"\s+(\d+): ([A-Z_0-9]+)", ln)
        if m and fi is not None:
            if last:
                miss.setdefault(last[0], []).append(last[1:])
            last = (fi, int(m.group(1)), m.group(2)) if m.group(2) in setter else None
            continue
        if not ln.strip() and last:                              # end of a function's code
            miss.setdefault(last[0], []).append(last[1:]); last = None
    if last:
        miss.setdefault(last[0], []).append(last[1:])
    bad = 0
    for f in sorted(miss):
        bad += len(miss[f])
        print(f"  fn[{f}]: " + ", ".join(f"w{w}:{o}" for w, o in miss[f][:6]))
    print(f"{label}: {bad} setter word(s) with NO GC map")


if len(sys.argv) >= 2 and sys.argv[1] == "--setters":
    print("\n".join(setters(sys.argv[2:])))
elif len(sys.argv) == 3:
    audit(sys.argv[1], sys.argv[2])
else:
    sys.exit(__doc__)
