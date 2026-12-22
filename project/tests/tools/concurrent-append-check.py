#!/usr/bin/env python3
"""Check native placement independently of the order of competing writers."""

from collections import Counter
from contextlib import ExitStack
import os
from pathlib import Path
import subprocess
import tempfile
import threading

ROOT = Path(__file__).resolve().parents[2]
TYPEC = os.environ.get("TYPEC", ROOT / "build" / "bin" / ("typec.exe" if os.name == "nt" else "typec"))
PROBE = Path(__file__).with_name("concurrent-append.tc")
WRITERS = 4


def check(command, path, env):
    path.write_bytes(b"prefix\n")
    subprocess.run([*command, path, "ordinary"], env=env, timeout=15, check=True)
    prefix = b"pXefix\n"
    if path.read_bytes() != prefix:
        raise AssertionError("ordinary write ignored its seek or a failed append changed the file")

    with ExitStack() as stack:
        children = []
        try:
            for writer in range(WRITERS):
                child = stack.enter_context(subprocess.Popen(
                    [*command, path, str(writer)], stdin=subprocess.PIPE, stderr=subprocess.PIPE,
                    env=env, bufsize=0))
                children.append(child)
                timer = threading.Timer(30, child.kill)
                stack.callback(timer.cancel)
                timer.start()
            for phase in range(2):
                for child in children:
                    ready = child.stderr.readline().strip()
                    if ready != f"ready {len(prefix)}".encode():
                        raise AssertionError(f"writers disagree about EOF: {ready!r}")
                with path.open("ab", buffering=0) as other:
                    other.write(b"barrier\n")
                prefix += b"barrier\n"
                for child in children:
                    child.stdin.write(b"go\n")
                positions = [child.stderr.readline().split() for child in children]
                contents = path.read_bytes()
                if not contents.startswith(prefix):
                    raise AssertionError("a writer used a stale offset")
                records = contents[len(prefix):].splitlines(keepends=True)
                expected = Counter(f"{w}-{phase}-{i}-{op}\n".encode() for w in range(WRITERS)
                                   for i in range(32) for op in "ABCD")
                if Counter(records) != expected:
                    raise AssertionError(f"phase {phase} lost, duplicated or split a record")
                for writer, position in enumerate(positions):
                    last = f"{writer}-{phase}-31-B\n".encode()
                    end = contents.index(last, len(prefix)) + len(last)
                    if position != [b"position", str(end).encode()]:
                        raise AssertionError(f"writer {writer} reported {position!r}, expected {end}")
                prefix = contents
                if phase == 0:
                    for child in children:
                        child.stdin.write(b"next\n")
            for child in children:
                if child.wait() != 0:
                    raise AssertionError(f"writer exited with {child.returncode}: {child.stderr.read()!r}")
            if path.read_bytes() != prefix:
                raise AssertionError("a closed handle appended data")
        finally:
            for child in children:
                if child.poll() is None:
                    child.kill()


def main():
    env = os.environ.copy()
    env.setdefault("TYPEC_STDLIB", str(ROOT / "stdlib"))
    env.setdefault("TYPEC_BUILTINS", str(ROOT / "builtins"))
    env.setdefault("TV_WORKERS", "2")
    with tempfile.TemporaryDirectory(prefix="typec-writers-") as directory:
        root = Path(directory)
        bc = root / "probe.tvbc"
        subprocess.run([TYPEC, "-c", PROBE, "-o", bc], env=env, timeout=30, check=True)
        for engine in ("default", "interpreter"):
            if engine == "interpreter":
                env["TV_NO_ASM"] = "1"
            else:
                env.pop("TV_NO_ASM", None)
            check([TYPEC, "--run", bc], root / "out", env)
            print(f"{engine} preserved both barriers and all {WRITERS * 2 * 32 * 4} records")


if __name__ == "__main__":
    main()
