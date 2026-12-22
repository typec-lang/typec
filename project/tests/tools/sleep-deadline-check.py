#!/usr/bin/env python3
"""Run the long sleep race on an explicitly selected VM backend."""

import argparse
import os
from pathlib import Path
import subprocess
import tempfile


ROOT = Path(__file__).resolve().parents[2]


def run(*args, env, timeout=5, status=0):
    try:
        result = subprocess.run(args, env=env, timeout=timeout, encoding="utf-8",
                                errors="replace", capture_output=True)
    except subprocess.TimeoutExpired:
        raise SystemExit(f"{args[0]} timed out after {timeout} seconds")
    except OSError as error:
        raise SystemExit(str(error))
    if result.returncode != status:
        raise SystemExit(f"{args[0]} exited {result.returncode}, expected {status}\n{result.stdout}\n{result.stderr}")
    return result


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("backend", choices=("io_uring", "iocp", "kqueue", "epoll"))
    args = parser.parse_args()
    compiler, vm = os.environ.get("TYPEC"), os.environ.get("TYPEV")
    if not compiler or not vm:
        parser.error("set TYPEC and TYPEV to the compiler and VM to test")

    # Keep both sleeps on the same worker so they share a timer queue.
    env = dict(os.environ, TYPEC_STDLIB=str(ROOT / "stdlib"),
               TYPEC_BUILTINS=str(ROOT / "builtins"), TV_WORKERS="0")
    diagnostics = run(vm, "--diagnostics", env=env)
    actual = [line for line in diagnostics.stdout.splitlines() if line.startswith("io-backend=")]
    if actual != [f"io-backend={args.backend}"]:
        parser.error(f"expected io-backend={args.backend}, got {actual}")
    print(actual[0], flush=True)

    with tempfile.TemporaryDirectory() as scratch:
        bytecode = Path(scratch) / "sleep_long.tvbc"
        run(compiler, "-c", ROOT / "tests/e2e/sleep_long.tc", "-o", bytecode, env=env, timeout=30)
        for engine in ("0", "1"):
            result = run(vm, bytecode, env=dict(env, TV_NO_ASM=engine), status=42)
            if "typev: exit code 42" not in result.stderr.splitlines():
                raise SystemExit(f"missing VM result in {result.stderr}")
            print(f"TV_NO_ASM={engine} passed")


if __name__ == "__main__":
    main()
