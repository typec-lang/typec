"""Drive the POSIX timeout binding through a private pipe with an external deadline."""

import os
import select
import subprocess
import sys
import time

vm, program = sys.argv[1:]


def check(ms, action, expected, env):
    with subprocess.Popen([vm, program, "timeout", str(ms)], env=env, bufsize=0,
                          stdin=subprocess.PIPE, stdout=subprocess.PIPE,
                          stderr=subprocess.PIPE) as proc:
        deadline = time.monotonic() + 3
        output = b""
        ready = b"ready=%d" % ms
        try:
            while ready + b"\n" not in output:
                wait = max(0, deadline - time.monotonic())
                if not select.select([proc.stdout], [], [], wait)[0]:
                    raise TimeoutError("no ready marker")
                chunk = proc.stdout.read(1024)
                if not chunk:
                    break
                output += chunk
            if action == "eof":
                proc.stdin.close()
            elif action == "delayed":
                time.sleep(0.04)
                try:
                    proc.stdin.write(b"A")
                except BrokenPipeError:
                    pass
            proc.wait(timeout=max(0, deadline - time.monotonic()))
        finally:
            if proc.poll() is None:
                proc.kill()
        output += proc.stdout.read()
        lines = [line for line in output.splitlines() if not line.startswith(b"typev: ")]
        if proc.returncode or lines != [ready, b"timeout=%d" % expected]:
            raise RuntimeError(f"exit {proc.returncode}, got {lines!r}, expected {expected}, "
                               f"stderr {proc.stderr.read()[-200:]!r}")


failed = False
passed = 0
for engine in ("asm", "interp"):
    env = os.environ.copy()
    env.pop("TV_NO_ASM", None)
    if engine == "interp":
        env["TV_NO_ASM"] = "1"
    cases = [(0, "quiet", -2), (50, "quiet", -2), (500, "eof", -1)]
    cases += [(ms, "delayed", 65) for ms in (500, 2**31, 2**32, 2**64 - 1)]
    for ms, action, expected in cases:
        try:
            check(ms, action, expected, env)
            passed += 1
        except (OSError, RuntimeError, subprocess.TimeoutExpired) as error:
            print(f"term timeout {ms} ms ({engine}, {action}) failed: {error}", file=sys.stderr)
            failed = True
print(f"term-timeout-check: {passed} cases passed")
sys.exit(failed or not passed)
