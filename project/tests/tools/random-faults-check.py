#!/usr/bin/env python3
"""Force each random provider to fail in a temporary copy of the library."""

import os
from pathlib import Path
import shutil
import subprocess
import tempfile

tools = Path(__file__).resolve().parent
project = tools.parents[1]
typec = os.environ.get("TYPEC", project / "build" / "bin" / ("typec.exe" if os.name == "nt" else "typec"))
expected = ["bytes 31", "bytes 16", "bytes 16", "default", "size 7",
            "custom 2 8", "custom 3 2", "custom 3 2"]

with tempfile.TemporaryDirectory() as work:
    src = Path(work) / "src"
    shutil.copytree(project / "stdlib" / "src", src)
    shutil.copyfile(tools / "random-faults.tc", src / "_ffi" / "faults.tc")
    module = src / "random.tc"
    code = module.read_text(encoding="utf-8")
    imports = {"stdcrypto import crypto": "byteSource as crypto", "stdrandom import rng": "rng"}
    for binding, fake in imports.items():
        name = f"from std._ffi.{binding}"
        if code.count(name) != 1:
            raise RuntimeError(f"expected a single import of {binding}")
        code = code.replace(name, "from std._ffi.faults import " + fake)
    module.write_text(code, encoding="utf-8")
    env = dict(os.environ, TYPEC_STDLIB=str(src))
    env.setdefault("TYPEC_BUILTINS", str(project / "builtins"))
    bc = Path(work) / "failure.tvbc"
    subprocess.run([typec, "-c", tools / "random-errors.tc", "-o", bc], env=env, timeout=30, check=True)
    for mode in ("default", "interpreter"):
        env.pop("TV_NO_ASM", None)
        if mode == "interpreter":
            env["TV_NO_ASM"] = "1"
        p = subprocess.run([typec, "--run", bc], env=env, text=True, capture_output=True, timeout=30)
        if p.returncode != 42 or p.stderr.splitlines() != expected or p.stdout:
            raise SystemExit(f"{mode} exit {p.returncode}, stdout {p.stdout!r}, stderr {p.stderr!r}")
        print(f"{mode} verified {len(expected)} injected failures, input errors and deterministic draws")
