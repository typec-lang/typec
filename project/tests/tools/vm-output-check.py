#!/usr/bin/env python3
"""Verify guest stdout and runner status independently on each engine."""

import os
from pathlib import Path
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parents[2]
BIN = ROOT / "build" / "bin"
SUFFIX = ".exe" if os.name == "nt" else ""
TYPEC = os.environ.get("TYPEC", BIN / ("typec" + SUFFIX))
TYPEV = os.environ.get("TYPEV", BIN / ("typev" + SUFFIX))
PAYLOAD = b"A\0\xff\nB"


def main():
    env = os.environ.copy()
    env.setdefault("TYPEC_STDLIB", str(ROOT / "stdlib"))
    env.setdefault("TYPEC_BUILTINS", str(ROOT / "builtins"))
    with tempfile.TemporaryDirectory(prefix="typev-output-") as directory:
        bc = Path(directory) / "output.tvbc"
        subprocess.run([TYPEC, "-c", Path(__file__).with_name("vm-output.tc"), "-o", bc],
                       env=env, timeout=30, check=True)
        for engine in ("0", "1"):
            env["TV_NO_ASM"] = engine
            for launcher in ([TYPEV], [TYPEC, "--run"]):
                for mode, data, code in (("silent", b"", 0), ("binary", PAYLOAD, 0),
                                         ("return", PAYLOAD, 255), ("fault", PAYLOAD, 255),
                                         ("marker", b"typev: exit code 19", 0)):
                    run = subprocess.run([*launcher, bc, mode], env=env, timeout=15, capture_output=True)
                    if run.returncode != code or run.stdout != data:
                        raise AssertionError(f"TV_NO_ASM={engine} {mode}: {run!r}")
                    lines = run.stderr.splitlines()
                    if len(launcher) == 1:
                        expected = (b"typev: process crashed (exit code 255)" if mode == "fault"
                                    else f"typev: exit code {code}".encode())
                        reports = [s for s in lines if s.startswith((b"typev: exit code ", b"typev: process crashed"))]
                        if reports != [expected]:
                            raise AssertionError(f"{mode} expected {expected!r}: {lines!r}")
                    elif (b"typec: the program faulted (exit code 255)" in lines) != (mode == "fault"):
                        raise AssertionError(f"{mode} unexpected typec diagnostics: {lines!r}")
            fresh = Path(directory) / f"reused-{engine}"
            run = subprocess.run([TYPEV, bc, "reuse", fresh], env=env, timeout=15, capture_output=True)
            if (run.returncode != 42 or run.stdout or fresh.read_bytes() != b"guest"
                    or b"typev: exit code 42" not in run.stderr.splitlines()):
                raise AssertionError(f"status after closing stderr: {run!r}")
            print(f"TV_NO_ASM={engine} stdout and descriptor reuse passed")


if __name__ == "__main__":
    main()
