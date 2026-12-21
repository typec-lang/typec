#!/usr/bin/env python3
"""Check signed whole-second timestamps through the native binding and fs.stat."""

import errno
import os
from pathlib import Path
import subprocess
import tempfile


ROOT = Path(__file__).resolve().parents[2]
TYPEC = os.environ.get("TYPEC", ROOT / "build" / "bin" / ("typec.exe" if os.name == "nt" else "typec"))
PROBE = Path(__file__).with_name("stat-mtime.tc")


def prepare(path, seconds):
    target = seconds * 1_000_000_000
    atime = path.stat().st_atime_ns
    try:
        os.utime(path, ns=(atime, target))
    except (OSError, OverflowError) as error:
        ranges = (errno.EINVAL, errno.ERANGE, getattr(errno, "EOVERFLOW", -1))
        if isinstance(error, OSError) and error.errno not in ranges:
            raise
        return repr(error)
    actual = path.stat().st_mtime_ns
    if actual != target:
        return f"host stat returned {actual} ns"


def check(path, seconds):
    problem = prepare(path, seconds)
    if problem and seconds >= 0:
        raise SystemExit(f"Cannot set the fixture to {seconds} s: {problem}")
    if problem:
        print(f"Host cannot store {seconds} s ({problem}). Checking signed FileInfo separately.")
    args = [TYPEC, PROBE, str(seconds)]
    if not problem:
        args.append(path)
    expected = f"synthetic={seconds}" if problem else f"binding={seconds} public={seconds}"
    for mode in ("0", "1"):
        env = dict(os.environ, TYPEC_STDLIB=str(ROOT / "stdlib"),
                   TYPEC_BUILTINS=str(ROOT / "builtins"), TV_NO_ASM=mode)
        result = subprocess.run(args, env=env, capture_output=True, text=True, timeout=30)
        if result.returncode or result.stdout.splitlines() != [expected]:
            raise SystemExit(f"TV_NO_ASM={mode} expected {expected}, exit {result.returncode}\n"
                             f"{result.stdout}{result.stderr}")
        print(f"TV_NO_ASM={mode} {expected}")


if __name__ == "__main__":
    with tempfile.TemporaryDirectory(prefix="typec-stat-") as directory:
        fixture = Path(directory) / "sample"
        fixture.write_bytes(b"abc")
        for timestamp in (0, 1700000000, -123, -1):
            check(fixture, timestamp)
