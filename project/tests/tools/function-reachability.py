#!/usr/bin/env python3
"""Exercise function reachability independently of the other optimizations."""

import json
import os
from pathlib import Path
import struct
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parents[2]
BIN = ROOT / "build" / "bin"
EXE = ".exe" if os.name == "nt" else ""
TYPEC = os.environ.get("TYPEC", BIN / ("typec" + EXE))
TYPEV = os.environ.get("TYPEV", BIN / ("typev" + EXE))
ABSENT = "typec_dce_missing_fixture"

COPY = """from std.fs.fs import Reader, Writer
from std.bytes import ByteBuffer
from std.common import unwrap
fn main() -> int {
    let source = new ByteBuffer("abcdef".bytes())
    let r: Reader = source
    let dest = new ByteBuffer()
    let w: Writer = dest
    let b = new byte[](8u, 0)
    let n = unwrap(r.read(b,8u))
    let m = unwrap(w.write(b,n))
    return if n == 6u && m == n && string(dest.toBytes()) == "abcdef" => 0 else 1
}"""
SEEDED = """from std.random import rngNewSeeded
fn main() -> int {
    let r = rngNewSeeded(123u)
    let s = rngNewSeeded(123u)
    return if r() == s() => 0 else 1
}"""

IMPORT = """extern io from "stdio" = {
    fn print_str(s: string) -> void
    fn println_str(s: string) -> void
}
fn initValue() -> int { io.println_str("initialized") return 7 }
let const startup: int = initValue()
fn answer() -> int = 42
fn dormant() -> int = unused()
fn unused() -> int = dormant()
"""
MISSING = """extern probe from "typec_dce_missing_fixture" = {
    fn missing() -> int
}

fn useNative() -> int = probe.missing()
fn main() -> int = 42"""


def read_image(image):
    """The compiler currently writes empty shape sets after the eight-byte FFI rows."""
    magic, version, _, strings, _, _, _, count, entry, _, _, nffi = struct.unpack_from("<I11H", image)
    assert magic == 0x54564243 and version == 6 and entry < count
    pool = []
    pos = 26
    for _ in range(strings):
        length, = struct.unpack_from("<I", image, pos)
        pos += 4
        pool.append(image[pos:pos + length])
        pos += length
    end = len(image) - 2 * (count + 1)
    assert not any(image[end:]) and pos <= end - nffi * 8
    rows = struct.iter_unpack("<HBBBBH", image[end - nffi * 8:end])
    return count, {(pool[lib].decode(), pool[method].decode(), ordinal)
                   for lib, ordinal, _, _, _, method in rows}


def stress_modes():
    p = subprocess.run([TYPEV, "--diagnostics"], env=dict(os.environ, TV_GC_STRESS="1"),
                       capture_output=True, timeout=30, check=True)
    diagnostics = (p.stdout + p.stderr).splitlines()
    if b"gc-stress=1" in diagnostics:
        return ("0", "1")
    assert b"gc-stress=unsupported" in diagnostics, diagnostics
    print("GC stress skipped on this production VM")
    return ("0",)


def run(args, env, code, output, missing):
    p = subprocess.run(args, env=env, capture_output=True, timeout=30)
    assert p.returncode == code and p.stdout.splitlines() == output, (args, p)
    assert (ABSENT.encode() in p.stderr) == missing, (args, p)


def check(src, out, code=0, output=None, missing_in=()):
    results = {}
    for passes in ("none", "dce", ""):
        env = dict(os.environ, TYPEC_OPT=passes, TYPEC_STDLIB=str(ROOT / "stdlib" / "src"),
                   TYPEC_BUILTINS=str(ROOT / "builtins"), TV_WORKERS="2")
        images = []
        for threads in ("1", "4"):
            env["TYPEC_THREADS"] = threads
            env["TYPEC_CODEGEN_THREADS"] = threads
            p = subprocess.run([TYPEC, "-c", src, "-o", out], env=env, capture_output=True, timeout=30)
            assert p.returncode == 0, (src, passes, p)
            images.append(out.read_bytes())
        assert images[0] == images[1], (src, passes, "nondeterministic bytecode")
        count, ffi = read_image(images[0])
        results[passes] = (count, ffi)
        references_missing = passes in missing_in
        assert any(lib == ABSENT for lib, _, _ in ffi) == references_missing, (src, passes, ffi)
        for engine in ("0", "1"):
            for stress in STRESS_MODES:
                mode = dict(env, TV_NO_ASM=engine, TV_GC_STRESS=stress)
                run([TYPEV, out], mode, code, output or [], references_missing)
        run([TYPEC, src], env, code, output or [], references_missing)
    return results


def main(tmp):
    out = tmp / "test.tvbc"
    for name, program, unwanted in [
            ("copy", COPY, {"stdfile", "stdfs"}),
            ("seeded", SEEDED, {"stdrandom", "stdcrypto"})]:
        src = tmp / (name + ".tc")
        src.write_text(program)
        result = check(src, out)
        full, ffi = result["none"]
        assert unwanted <= {lib for lib, _, _ in ffi}, (name, ffi)
        for mode in ("dce", ""):
            count, used = result[mode]
            assert count < full and used <= ffi, (name, mode, count, used)
            assert not unwanted & {lib for lib, _, _ in used}, (name, mode, used)
        print(name, full, "->", result[""][0], "functions")

    roots = ROOT / "tests" / "e2e" / "function_reachability.tc"
    for _, ffi in check(roots, out, 42).values():
        assert ("stdmath", "absi64", 3) in ffi, ffi

    native = {("stdmath", "absi32", 2)}
    for _, ffi in check(roots.with_name("ffi_namespace_shadow.tc"), out, 42).values():
        assert ffi == native, ffi
    result = check(roots.with_name("ffi_namespace_unused.tc"), out, 42)
    assert result["none"][1] == native, result
    for mode in ("dce", ""):
        assert not result[mode][1], result

    app = tmp / "app"
    dep = app / "deps/acme/startup"
    dep.mkdir(parents=True)
    (dep / "module.json").write_text(json.dumps({"name": "acme/startup"}))
    (dep / "index.tc").write_text(IMPORT)
    (app / "module.json").write_text(json.dumps({
        "name": "test/app", "source": "src", "dependencies": {"acme/startup": "1"},
        "compiler": {"entry": "main.tc"}}))
    (app / "src").mkdir()
    (app / "src/main.tc").write_text("from acme.startup import answer\nfn main() -> int = answer()\n")
    result = check(app, out, 42, [b"initialized"])
    assert result["none"][0] - result["dce"][0] == 2, result
    assert ("stdio", "println_str", 1) in result["dce"][1], result

    src = tmp / "missing.tc"
    src.write_text(MISSING.replace("= 42", "= useNative()"))
    check(src, out, 1, missing_in=("none", "dce", ""))
    src.write_text(MISSING)
    result = check(src, out, 42, missing_in=("none",))
    assert result["none"][0] == 2 and result["dce"] == (1, set()), result

    src.write_text(MISSING.replace("= 42", """{
    let make = cfn() -> int { yield 42 return 0 }
    let next = coro make
    return next()
}"""))
    result = check(src, out, 42, missing_in=("none",))
    assert result["none"][0] == 3 and result["dce"] == (2, set()), result


if __name__ == "__main__":
    if not __debug__:
        raise SystemExit("Run this test with Python assertions enabled")
    STRESS_MODES = stress_modes()
    with tempfile.TemporaryDirectory() as work:
        main(Path(work))
    print("function reachability checks passed")
