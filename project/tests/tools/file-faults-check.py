#!/usr/bin/env python3
"""Use the real fs.tc with a test binding in a private stdlib copy."""

import os
from pathlib import Path
import shutil
import subprocess
import tempfile

TOOLS = Path(__file__).resolve().parent
PROJECT = TOOLS.parents[1]
TYPEC = os.environ.get("TYPEC", PROJECT / "build" / "bin" / ("typec.exe" if os.name == "nt" else "typec"))


def compile_probe(root, env):
    src = root / "src"
    shutil.copytree(PROJECT / "stdlib" / "src", src)
    binding = src / "_ffi" / "stdfile.tc"
    raw = binding.read_text(encoding="utf-8").replace("extern file from", "extern raw from")
    binding.with_name("file_raw.tc").write_text(raw, encoding="utf-8")
    shutil.copyfile(TOOLS / "file-faults.tc", binding)
    shutil.copyfile(TOOLS / "file-name-source.tc", binding.with_name("stdrandom.tc"))
    env["TYPEC_STDLIB"] = str(src)
    env.setdefault("TYPEC_BUILTINS", str(PROJECT / "builtins"))
    bc = root / "probe.tvbc"
    subprocess.run([TYPEC, "-c", TOOLS / "short-write.tc", "-o", bc], env=env, timeout=30, check=True)
    return [Path(shutil.which(str(TYPEC)) or TYPEC).resolve(), "--run", bc]


def check(command, path, env, mode):
    path.write_bytes(b"prefix")
    result = subprocess.run([*command, path], env={**env, "TYPEC_FILE_TEST": mode},
                            stderr=subprocess.PIPE, timeout=15, check=True)
    if mode in ("sync", "syncfail"):
        expected = [b"write 0 513", b"flushed"] * 4 + [b"sync"]
        if result.stderr.splitlines() != expected or path.read_bytes() != (bytes(range(256)) * 2 + b"\0") * 4:
            raise AssertionError(f"{mode} expected four flushes and one final sync: {result.stderr!r}")
        return
    if mode in ("readclose", "reuse"):
        if result.stderr.splitlines() != [b"close 0"] or path.read_bytes() != b"prefix":
            raise AssertionError(f"{mode} did not close the original descriptor exactly once")
        return
    size = {"empty": 0, "small": 17}.get(mode, 513)
    offset = 0
    expected = []
    while True:
        expected.append(f"write {offset} {size - offset}".encode())
        if mode in ("late", "lateclose", "zero") and offset:
            break
        limit = 1 + offset % 13 if mode == "uneven" else 1
        offset = size if mode in ("full", "writeclose") else min(size, offset + limit)
        if offset == size:
            break
    if mode in ("lateclose", "writeclose"):
        expected.append(b"close 0")
    if result.stderr.splitlines() != expected:
        raise AssertionError(f"{mode} did not retry the expected ranges: {result.stderr[:120]!r}")
    prefix = b"prefix" if mode == "uneven" else b""
    if path.read_bytes() != prefix + bytes(i % 256 for i in range(offset)):
        raise AssertionError(f"{mode} lost or replayed bytes")


def replacements(command, root, env):
    root.mkdir()
    folder = root / "東京"
    folder.mkdir()
    target = folder / "dest"
    target.write_bytes(b"old")

    def replace(mode, expected, name="unicode"):
        settings = {**env, "TYPEC_FILE_TEST": mode}
        proc = subprocess.run([*command, name, "replace"], cwd=root, env=settings,
                              stderr=subprocess.PIPE, timeout=15, check=True)
        lines = proc.stderr.decode().splitlines()
        if lines != expected:
            raise AssertionError(f"{mode} expected {expected}, got {lines[:10]}")

    write = "write 0 513"
    for mode, trace in (
        ("late", ["write 1 512", "result -28"]),
        ("writeclose", ["close 0", "result -5"]),
        ("lateclose", ["write 1 512", "close 0", "result -28"]),
        ("vanish", ["unlink 0", "result -2"]),
    ):
        replace(mode, [write, *trace])
        if target.read_bytes() != b"old" or set(folder.iterdir()) != {target}:
            raise AssertionError(f"{mode} lost the old file or left a staged one")

    before = set(root.iterdir())
    proc = subprocess.run([*command, "folder", "replace"], cwd=root, stderr=subprocess.PIPE,
                          env={**env, "TYPEC_FILE_TEST": "full"}, timeout=15, check=True)
    if not proc.stderr.startswith(b"write 0 513") or b"result -" not in proc.stderr:
        raise AssertionError(f"expected a failed rename to a directory: {proc.stderr!r}")
    if set(root.iterdir()) != before or target.read_bytes() != b"old":
        raise AssertionError("failed rename changed the old tree or left a temporary file")

    if os.name == "posix":
        target.chmod(0o644)
        os.link(target, root / "old-link")
    contents = bytes(range(256)) * 2 + b"\0"
    replace("full", [write, "result 0"])
    if target.read_bytes() != contents or set(folder.iterdir()) != {target}:
        raise AssertionError("incomplete replacement")
    if os.name == "posix":
        if target.stat().st_mode & 0o077 or (root / "old-link").read_bytes() != b"old":
            raise AssertionError("replacement reused permissions or mutated a hard link")
        link = root / "redirect"
        link.symlink_to(root / "old-link")
        replace("full", [write, "result 0"], link.name)
        if link.is_symlink() or link.read_bytes() != contents or (root / "old-link").read_bytes() != b"old":
            raise AssertionError("replacement followed a symlink")

    replace("noid", ["result -5"])
    if target.read_bytes() != contents or set(folder.iterdir()) != {target}:
        raise AssertionError("failed name generation touched the destination")

    occupied = [folder / f"dest.typec-fixed-012345-{i}" for i in range(8)]
    for name in occupied[:-1]:
        name.write_bytes(b"keep")
    target.write_bytes(b"old")
    replace("full", [write, "result 0"])
    if target.read_bytes() != contents or any(name.read_bytes() != b"keep" for name in occupied[:-1]):
        raise AssertionError("did not reach the last available name")
    occupied[-1].write_bytes(b"keep")
    replace("full", ["result -17"])
    if target.read_bytes() != contents or any(name.read_bytes() != b"keep" for name in occupied):
        raise AssertionError("exhausted exclusive creation must leave every path untouched")


def main():
    env = os.environ.copy()
    with tempfile.TemporaryDirectory(prefix="typec-writes-") as directory:
        root = Path(directory)
        command = compile_probe(root, env)
        for engine in ("default", "interpreter"):
            if engine == "interpreter":
                env["TV_NO_ASM"] = "1"
            else:
                env.pop("TV_NO_ASM", None)
            for mode in ("empty", "full", "small", "one", "uneven", "late", "zero",
                         "reuse", "readclose", "writeclose", "lateclose", "sync", "syncfail"):
                check(command, root / "out", env, mode)
            replacements(command, root / engine, env)
            print(f"{engine} passed write retries, buffer identity, checked close, sync and replacement")


if __name__ == "__main__":
    main()
