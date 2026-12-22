#!/usr/bin/env python3
"""Compare integer mappings through the public custom-key contract on both engines."""
import argparse
import os
from pathlib import Path
import shutil
import subprocess
import tempfile

PROJECT = Path(__file__).resolve().parents[2]
BIN = Path(os.environ.get("BUILD_DIR", PROJECT / "build/bin")).resolve()
TYPEC = Path(os.environ.get("TYPEC", BIN / "typec")).resolve()
TYPEV = Path(os.environ.get("TYPEV", BIN / "typev")).resolve()
SOURCE = PROJECT / "stdlib/src"
HASHES = {
    "direct": "return this.bits",
    "fold": """let a = this.bits ^ (this.bits >> 32u)
        let b = a ^ (a >> 16u)
        return b ^ (b >> 8u)""",
    "multiply": """let a = this.bits ^ (this.bits >> 32u)
        let b = a * 0x9E3779B97F4A7C15u
        return (b >> 32u) | (b << 32u)""",
    "constant": "return 0u",
}


def instrument(lib):
    # A hit in a linear probe visits each slot from home through the result, once.
    for name, param in (("map", "K"), ("set", "T")):
        path = lib / f"collections/{name}/hash{name}.tc"
        code = path.read_text()
        start = f"    local fn findSlot(key: const {param}) -> uint {{"
        if code.count(start) != 1 or "idx = (idx + 1u) % this.capacity" not in code:
            raise RuntimeError(f"recheck the probing policy in {path}")
        method = f"""    fn hitProbes(key: const {param}) -> uint {{
        let home = key.hash() % this.capacity
        return 1u + (this.findSlot(key) + this.capacity - home) % this.capacity
    }}

"""
        path.write_text(code.replace(start, method + start))


def variant(source, name):
    if source.count("return this.bits\n") != 1:
        raise RuntimeError("expected one hash selection site")
    return source.replace("return this.bits\n", HASHES[name] + "\n")


def emit_benchmarks(source, directory):
    directory.mkdir(parents=True, exist_ok=True)
    if any(directory.iterdir()):
        raise ValueError(f"choose an empty benchmark directory: {directory}")
    # Timed builds use the untouched library and skip probe counting.
    prefix = source[:source.index("fn exercise(")].replace("from std.io import println\n", "")
    cases = (("dense", 1, 512), ("aligned", 1024, 12), ("dispersed", 0xBF58476D1CE4E5B9, 512))
    for case, step, repeats in cases:
        for name in ("direct", "fold", "multiply"):
            path = directory / f"{case}-{name}.tc"
            entry = f"fn main() -> int = measure({step}u, {repeats}u)\n"
            path.write_text(variant(prefix, name) + entry)
            subprocess.run([TYPEC, "-c", path, "-o", path.with_suffix(".tvbc")], check=True,
                           env=dict(os.environ, TYPEC_STDLIB=str(SOURCE)))


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--emit-benchmarks", type=Path, help="write separate programs to a scratch directory")
    args = parser.parse_args()
    source = Path(__file__).with_name("integer-key.tc.in").read_text()
    if args.emit_benchmarks:
        emit_benchmarks(source, args.emit_benchmarks)
        return
    with tempfile.TemporaryDirectory() as tmp:
        root = Path(tmp)
        lib = root / "src"
        shutil.copytree(SOURCE, lib)
        instrument(lib)
        env = dict(os.environ, TYPEC_STDLIB=str(lib))
        for name in HASHES:
            src = root / f"{name}.tc"
            bc = src.with_suffix(".tvbc")
            src.write_text(variant(source, name))
            subprocess.run([TYPEC, "-c", src, "-o", bc], env=env, check=True)
            reference = None
            for engine in ("0", "1"):
                data = subprocess.check_output([TYPEV, bc], text=True, timeout=30,
                                               env=dict(env, TV_NO_ASM=engine))
                if reference is not None and data != reference:
                    raise RuntimeError(f"{name}: engines disagree")
                reference = data
            expected = {"limits", "dense", "stride24", "aligned", "high32", "high48",
                        "dispersed", "grow", "shuffled"}
            for line in reference.splitlines():
                case, count, total, worst = line.split()
                expected.remove(case)
                count, total, worst = int(count), int(total), int(worst)
                if count != (7 if case == "limits" else 768) or not count <= total <= count * worst:
                    raise AssertionError((name, line))
                if name == "constant" or (name == "direct" and case == "aligned"):
                    if total != count * (count + 1) // 2 or worst != count:
                        raise AssertionError((name, line))
                if name == "multiply" and case in ("aligned", "high32", "high48"):
                    if total > 2 * count or worst > 8:
                        raise AssertionError((name, line))
                print(f"{name:9} {case:10} mean={total / count:6.2f} worst={worst:3}")
            if expected:
                raise RuntimeError(f"missing cases: {sorted(expected)}")


if __name__ == "__main__":
    main()
