#!/usr/bin/env python3
"""Check bounded capture and inject colliding errors with real child processes."""

import errno
import os
from pathlib import Path
import select
import shutil
import subprocess
import sys
import tempfile

TOOLS = Path(__file__).resolve().parent
PROJECT = TOOLS.parents[1]
TYPEC = os.environ.get("TYPEC", PROJECT / "build" / "bin" / ("typec.exe" if os.name == "nt" else "typec"))


def compile_probe(root, env):
    src = root / "src"
    shutil.copytree(PROJECT / "stdlib" / "src", src)
    shutil.copyfile(TOOLS / "subprocess-faults.tc", src / "_ffi" / "instrumented.tc")
    module = src / "subprocess" / "subprocess.tc"
    code = module.read_text(encoding="utf-8")
    for method in ("proc_kill", "proc_wait", "proc_read_output"):
        symbol = f"proc.{method}("
        if symbol not in code:
            raise RuntimeError(f"capture no longer calls {symbol}")
        code = code.replace(symbol, f"instrumented.{method}(")
    module.write_text("from std._ffi.instrumented import instrumented\n" + code, encoding="utf-8")
    env["TYPEC_STDLIB"] = str(src)
    bc = root / "capture.tvbc"
    subprocess.run([TYPEC, "-c", TOOLS / "subprocess-errors.tc", "-o", bc], env=env, timeout=30, check=True)
    return [Path(shutil.which(str(TYPEC)) or TYPEC).resolve(), "--run", bc]


def check(command, root, env, mode, code=-5, limited=False):
    child = r"import os, time; os.write(1, b'\x00\xff'); os.write(2, b'\x80'); "
    expected = ["closed", "reaped 7 0"]
    program = sys.executable
    if mode in ("read", "both"):
        # Closing the pipes first leaves a live child until the parent sends kill.
        child += "os.close(1); os.close(2); time.sleep(20)"
        expected = ["closed", "kill 0", "reaped 1 0" if os.name == "nt" else "reaped 9 1"]
    else:
        child += "raise SystemExit(7)"
    if mode in ("spawn", "configure"):
        program = root / "no-such-process.exe"
        expected = []
    args = [mode, program, child, str(code)]
    if limited:
        args.append("bounded")
    result = subprocess.run([*command, *args], cwd=root,
                            env={**env, "TYPEC_CAPTURE_FAULT": mode, "TYPEC_CAPTURE_CODE": str(code)},
                            capture_output=True, timeout=10)
    events = result.stderr.decode(errors="replace").splitlines()
    if result.returncode or result.stdout or events != expected:
        raise AssertionError((mode, result.returncode, result.stdout, events, expected))


PRODUCER = """
import sys
def emit(stream, size, offset):
    chunk = bytes((i + offset) % 256 for i in range(256)) * 256
    while size > 0:
        n = stream.write(chunk[:size])
        size -= n
    stream.flush()
out = (sys.stdout.buffer, {out}, 0)
err = (sys.stderr.buffer, {err}, 128)
for spec in ({order}):
    emit(*spec)
raise SystemExit(7)
"""

# Use a fresh observer for each run so earlier compiles cannot set the peak.
OBSERVER = """
import resource, subprocess, sys
p = subprocess.run(sys.argv[1:], timeout=30)
if p.returncode:
    raise SystemExit(p.returncode)
peak = resource.getrusage(resource.RUSAGE_CHILDREN).ru_maxrss
print(peak if sys.platform == 'darwin' else peak * 1024)
"""


def check_limits(command, root, env, limit, out, err, reverse, measure=False):
    script = PRODUCER.format(out=out, err=err, order="err, out" if reverse else "out, err")
    cmd = [*command, "limit", sys.executable, script, str(limit), str(out), str(err)]
    measured = measure and sys.platform in ("linux", "darwin")
    if measured:
        cmd = [sys.executable, "-c", OBSERVER, *cmd]
    p = subprocess.run(cmd, cwd=root, env={**env, "TYPEC_CAPTURE_FAULT": "limit"},
                       capture_output=True, timeout=35)
    if p.returncode or p.stderr.splitlines() != [b"closed", b"reaped 7 0"] or (p.stdout and not measured):
        raise AssertionError((limit, out, err, reverse, p.returncode, p.stdout, p.stderr))
    return int(p.stdout) if measured else None


DESCENDANT = """
import os, time
parent = os.getpid()
if os.fork():
    os.write(1, b'early')
    os._exit(7)
while os.getppid() == parent:
    time.sleep(0.001)
os.write(1, b'late')
os.write(2, b'tail')
os._exit(0)
"""


def check_overlap(command, root, env, rounds=32):
    # The long child cannot exit until we see both its ready byte and the short capture.
    with subprocess.Popen([*command, str(rounds), sys.executable, DESCENDANT], cwd=root,
                          env={**env, "TV_WORKERS": "2"}, stdin=subprocess.PIPE,
                          stdout=subprocess.PIPE, stderr=subprocess.PIPE, bufsize=0) as p:
        try:
            for i in range(rounds):
                pair = b""
                for _ in range(2):
                    if not select.select([p.stdout], [], [], 10)[0]:
                        raise AssertionError(("blocked concurrent capture", i, pair))
                    pair += p.stdout.read(1)
                if pair not in (b"RS", b"SR"):
                    raise AssertionError(("unexpected child output", i, pair))
                p.stdin.write(b"go\n")
            out, err = p.communicate(timeout=10)
            if p.returncode or out or err != b"E" * rounds:
                raise AssertionError(("inherited streams or descendant output", p.returncode, out, err))
        finally:
            if p.poll() is None:
                p.kill()


def main():
    with tempfile.TemporaryDirectory() as tmp:
        root = Path(tmp)
        env = os.environ.copy()
        env.pop("TV_NO_ASM", None)
        env["TYPEC_STDLIB"] = str(PROJECT / "stdlib" / "src")
        env.setdefault("TYPEC_BUILTINS", str(PROJECT / "builtins"))
        if os.name == "posix":
            bc = root / "overlap.tvbc"
            subprocess.run([TYPEC, "-c", TOOLS / "subprocess-overlap.tc", "-o", bc], env=env, timeout=30, check=True)
        command = compile_probe(root, env)
        for engine in ("default", "interpreter"):
            if engine == "interpreter":
                env["TV_NO_ASM"] = "1"
            if os.name == "posix":
                check_overlap([command[0], "--run", bc], root, env)
                print(f"{engine}: independent captures, inherited streams and late descendant writes passed")
            for mode in ("ok", "configure", "spawn", "wait", "read", "both"):
                check(command, root, env, mode)
            check(command, root, env, "read", -errno.EBADF)
            check(command, root, env, "wait", -8)
            for mode in ("read", "wait", "both"):
                check(command, root, env, mode, limited=True)
            print(f"{engine}: subprocess stages, code collisions, cleanup and precedence passed")
            for reverse in (False, True):
                for case in [(0, 0, 0), (0, 1, 1), (8192, 8192, 8192), (8193, 8194, 8193),
                             (8193, 8193, 8194), (65535, 32767, 65535), (4097, 3, 262144),
                             (4097, 262144, 3), (8193, 262144, 262144)]:
                    check_limits(command, root, env, *case, reverse)
            mib = 1024 * 1024
            small = check_limits(command, root, env, 8193, mib, mib, False, measure=True)
            large = check_limits(command, root, env, 8193, 32 * mib, 32 * mib, True, measure=True)
            if small is not None:
                print(f"{engine}: peak KiB for 2 MiB / 64 MiB total: {small // 1024} / {large // 1024}")
                if large - small >= 16 * mib:
                    raise AssertionError(f"capture memory grew by {(large - small) // mib} MiB")
            print(f"{engine}: prefixes, truncation, both pipe orders and reaping passed")


if __name__ == "__main__":
    main()
