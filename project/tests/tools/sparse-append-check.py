#!/usr/bin/env python3
"""Check file append offsets above 4 GiB without allocating a large file."""

import os
from pathlib import Path
import subprocess
import tempfile


ROOT = Path(__file__).resolve().parents[2]
TYPEC = os.environ.get("TYPEC", ROOT / "build" / "bin" / ("typec.exe" if os.name == "nt" else "typec"))
PROBE = Path(__file__).with_name("sparse-append.tc")
OFFSET = 1 << 32


def prepare(path):
    path.touch(exist_ok=False)
    if os.name == "nt":
        subprocess.run(["fsutil", "sparse", "setflag", path], check=True)
    with path.open("r+b", buffering=0) as stream:
        stream.write(b"prefix")
        if os.name != "nt":
            stream.seek(1 << 20)
            stream.write(b".")
            if path.stat().st_blocks * 512 >= 1 << 20:
                raise SystemExit("Temporary filesystem does not support sparse files")
        stream.seek(OFFSET)
        stream.write(b"abc")


env = os.environ.copy()
env.setdefault("TYPEC_STDLIB", str(ROOT / "stdlib"))
env.setdefault("TYPEC_BUILTINS", str(ROOT / "builtins"))
env.pop("TV_NO_ASM", None)
for engine in ("default", "interpreter"):
    if engine == "interpreter":
        env["TV_NO_ASM"] = "1"
    with tempfile.TemporaryDirectory(prefix="typec-sparse-") as directory:
        path = Path(directory) / "append.bin"
        prepare(path)
        subprocess.run([TYPEC, PROBE, path], env=env, check=True, timeout=30)
        with path.open("rb") as stream:
            prefix = stream.read(6)
            stream.seek(OFFSET)
            tail = stream.read(8)
        if prefix != b"prefix" or tail != b"abcZQ!+" or path.stat().st_size != OFFSET + 7:
            raise SystemExit(f"{engine} failed with prefix {prefix!r} and tail {tail!r}")
        print(f"{engine} preserved the prefix and appended at offset {OFFSET + 3}")
