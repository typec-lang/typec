#!/usr/bin/env python3
"""Verify raw mode transitions on a fresh POSIX terminal for each VM engine."""

import os
from pathlib import Path
import select
import subprocess
import termios


ROOT = Path(__file__).resolve().parents[2]
COMPILER = os.environ.get("TYPEC", ROOT / "build/bin/typec")


def check(engine):
    env = dict(os.environ, TYPEC_STDLIB=str(ROOT / "stdlib"),
               TYPEC_BUILTINS=str(ROOT / "builtins"), TV_NO_ASM=engine)
    master, slave = os.openpty()
    try:
        original = termios.tcgetattr(slave)
        with subprocess.Popen([COMPILER, Path(__file__).with_name("term-mode.tc")],
                              stdin=slave, stdout=subprocess.PIPE, env=env, bufsize=0) as child:
            try:
                for step, expected in enumerate((0, 0, 0, -1)):
                    if not select.select([child.stdout], [], [], 5)[0]:
                        raise SystemExit(f"terminal step {step} timed out")
                    line = child.stdout.readline()
                    if line.strip() != str(expected).encode():
                        raise SystemExit(f"terminal step {step}: expected {expected}, got {line!r}")
                    mode = termios.tcgetattr(slave)
                    if step < 2:
                        if mode[3] & (termios.ICANON | termios.ECHO):
                            raise SystemExit("terminal remained in cooked mode")
                        os.write(master, b"A")
                    elif mode != original:
                        raise SystemExit(f"terminal settings changed at step {step}")
                    elif step == 2:
                        os.write(master, b"A\n")
                if child.wait(timeout=5):
                    raise SystemExit(f"terminal child exited {child.returncode}")
            finally:
                if child.poll() is None:
                    child.kill()
    finally:
        os.close(slave)
        os.close(master)
    print(f"TV_NO_ASM={engine} verified 0, 0, 0, -1 and exact terminal restoration")


if __name__ == "__main__":
    for engine in ("0", "1"):
        check(engine)
