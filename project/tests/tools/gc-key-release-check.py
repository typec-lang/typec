#!/usr/bin/env python3
"""Exercise GC roots with the same HashSet at four different call depths."""
import os
from pathlib import Path
import re
import shutil
import struct
import subprocess
import tempfile

PROJECT = Path(__file__).resolve().parents[2]
PROGRAMS = PROJECT / "tests/gc/programs"
BIN = Path(os.environ.get("BUILD_DIR", PROJECT / "build/bin")).resolve()
TYPEC = Path(os.environ.get("TYPEC", BIN / "typec")).resolve()
TYPEV = Path(os.environ.get("TYPEV", BIN / "typev")).resolve()


def rewrite(text, old, new):
    if text.count(old) != 1:
        raise RuntimeError(f"expected exactly one {old!r} in fixture")
    return text.replace(old, new)


def set_source(text, mode):
    helpers = []
    if "hash" in mode:
        for name in ("key", "element"):
            text = rewrite(text, f"{name}.hash() %", f"this.keyHash({name}) %")
        helpers.append("    local fn keyHash(key: const T) -> uint { return key.hash() }")
    if "eq" in mode:
        text = rewrite(text, "this.keys[idx]!.eq(key)", "this.keyEq(this.keys[idx]!, key)")
        helpers.append("    local fn keyEq(a: const T, b: const T) -> bool { return a.eq(b) }")
    anchor = "    local fn findSlot("
    return rewrite(text, anchor, "".join(h + "\n\n" for h in helpers) + anchor)


def probe(root, env, source, name):
    bc = root / (name + ".tvbc")
    subprocess.run([TYPEC, "-c", source, "-o", bc], env=env, check=True, timeout=30)
    dis = subprocess.check_output([TYPEC.with_name("tvdisasm" + TYPEC.suffix), bc], text=True, timeout=10)
    count = len(re.findall(r"^fn\[", dis, re.M))
    for engine in ("0", "1"):
        for stress in ("0", "1", "2"):
            run = subprocess.run([TYPEV, bc], env={**env, "TV_NO_ASM": engine, "TV_GC_STRESS": stress},
                                 capture_output=True, timeout=60)
            if run.returncode != 42:
                raise RuntimeError(f"{name} interp={engine} stress={stress} exit {run.returncode}\n{run.stderr!r}")
    print(f"{name} passed in default and TV_NO_ASM=1 modes with three GC settings")
    return count, dis


def main():
    with tempfile.TemporaryDirectory() as tmp:
        root = Path(tmp)
        src = root / "src"
        shutil.copytree(PROJECT / "stdlib/src", src)
        env = dict(os.environ, TYPEC_STDLIB=str(src), TYPEC_BUILTINS=str(PROJECT / "builtins"))
        subprocess.run(["bash", "-c", 'source "$1"; gc_stress_available "$2" 1 && gc_stress_available "$2" 2',
                        "gc", PROJECT / "tests/tools/vm-diagnostics.sh", TYPEV], check=True)
        binding = src / "collections/set/hashset.tc"
        original = binding.read_text()
        release = PROGRAMS / "gc_hashset_release/main.tc"
        live = PROGRAMS / "gc_hashset_live/main.tc"
        collision = root / "collision.tc"
        source = rewrite(release.read_text(), "if mode == 0 {", """if mode == 0 {
        set.add(new Holder(5u, null))""")
        collision.write_text(rewrite(source, "    } else if mode == 1 {", """        if !set.remove(new Holder(5u, null)) { throw "lost peer" }
    } else if mode == 1 {"""))
        for mode, extra in (("direct", 0), ("hash", 1), ("eq", 1), ("hash-eq", 2)):
            binding.write_text(set_source(original, mode))
            count, _ = probe(root, env, release, mode)
            if mode == "direct":
                baseline = count
            if count != baseline + extra:
                raise RuntimeError(f"{mode} did not emit {extra} helper(s)")
            probe(root, env, collision, mode + "-collision")
            probe(root, env, live, mode + "-live")
        probe(root, env, PROGRAMS / "gc_hashmap_release/main.tc", "map")
        tail = root / "tail.tc"
        tail.write_text("""fn last(n: int, a: string, b: string) -> string {
    if n == 0 { return b }
    return last(n - 1, b, a)
}

fn main() -> int {
    let a = "live" + " argument"
    if last(10001, a, "other") == "live argument" { return 42 }
    return 1
}""")
        _, listing = probe(root, env, tail, "tail")
        match = re.search(r"params=3, returns=1, maxReg=(\d+), framesize=(\d+)", listing)
        if "TAILREC" not in listing or not match or int(match[2]) < int(match[1]) + 3 + 3:
            raise RuntimeError("frame does not reserve all three tail arguments")
        header = struct.pack("<BBBBI", 3, 1, 0, int(match[1]), int(match[2]))
        if (root / "tail.tvbc").read_bytes().count(header) != 1:
            raise RuntimeError("the loader had to repair the compiler's frame size")


if __name__ == "__main__":
    main()
