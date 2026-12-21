#!/usr/bin/env python3
"""Answer both POSIX cursor queries on a fresh pseudoterminal for each case."""

import os
import select
import subprocess
import sys
import time


if os.name != "posix":
    raise SystemExit(0)

vm, program = sys.argv[1:]
cases = [
    ((b"\x1b[34;6R",), b"34,6"),
    ((b"\x1b[3", b"4;", b"6", b"R"), b"34,6"),
    ((b"\x1b[4294967295;4294967295R",), b"4294967295,4294967295"),
    ((b"\x1b[;6R",), b"0,0"),
    ((b"\x1b[34;R",), b"0,0"),
    ((b"\x1b[34;fooR",), b"0,0"),
    ((b"\x1b[34;6xR",), b"0,0"),
    ((b"\x1b[34;6\x00R",), b"0,0"),
    ((b"\x1b[0;6R",), b"0,0"),
    ((b"\x1b[34;0R",), b"0,0"),
    ((b"\x1b[4294967296;6R",), b"0,0"),
    ((b"\x1b[34;4294967297R",), b"0,0"),
    ((b"\x1b[34;6",), b"0,0"),
    ((b"\x1b[34;" + b"0" * 25 + b"6",), b"0,0"),
    ((), b"0,0"),
]


def read_until(master, marker, deadline):
    data = b""
    while marker not in data:
        remaining = deadline - time.monotonic()
        if remaining <= 0 or not select.select([master], [], [], remaining)[0]:
            raise TimeoutError(f"waiting for {marker!r}, received {data!r}")
        data += os.read(master, 4096)
    return data


def query(chunks, env):
    master, slave = os.openpty()
    try:
        with subprocess.Popen([vm, program, "cursor"], env=env, stdin=slave, stdout=slave) as child:
            deadline = time.monotonic() + 3
            try:
                for _ in range(2):
                    read_until(master, b"\x1b[6n", deadline)
                    for i, chunk in enumerate(chunks):
                        if i:
                            time.sleep(0.005)
                        os.write(master, chunk)
                result = read_until(master, b"\n", deadline)
                if child.wait(timeout=deadline - time.monotonic()) != 0:
                    raise SystemExit(f"cursor probe exited with {child.returncode}")
                return result.splitlines()[0]
            finally:
                if child.poll() is None:
                    child.kill()
    finally:
        os.close(master)
        os.close(slave)


env = os.environ.copy()
env.pop("TV_NO_ASM", None)
failed = False
for engine in ("default", "interpreter"):
    if engine == "interpreter":
        env["TV_NO_ASM"] = "1"
    for chunks, expected in cases:
        got = query(chunks, env)
        if got != b"cursor=" + expected:
            print(f"{engine} reply {chunks!r} gave {got!r}, wanted {expected!r}")
            failed = True
if failed:
    raise SystemExit(1)
print(f"term-cursor-check: OK ({len(cases)} replies on both engines)")
