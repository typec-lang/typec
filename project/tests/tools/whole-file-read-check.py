#!/usr/bin/env python3
"""Exercise whole-file APIs with delayed, empty and failing input streams."""

import errno
import os
from pathlib import Path
import select
import subprocess
import sys
import tempfile
import threading

ROOT = Path(__file__).resolve().parents[2]
TYPEC = os.environ.get("TYPEC", ROOT / "build" / "bin" / ("typec.exe" if os.name == "nt" else "typec"))
PROBE = Path(__file__).with_name("whole-file-read.tc")
STDIN = Path("/dev/stdin")
TIMEOUT = 15


def stream(command, env, op, output, payload):
    output.write_bytes(b"not read")
    with subprocess.Popen([*command, op, STDIN, output], env=env, stdin=subprocess.PIPE,
                          stderr=subprocess.PIPE, bufsize=0) as child:
        timer = threading.Timer(TIMEOUT, child.kill)
        timer.start()
        try:
            if child.stderr.readline().strip() != b"ready":
                raise AssertionError(f"{op} did not reach the input operation")
            pos = 0
            while pos < len(payload):
                n = child.stdin.write(payload[pos:pos + 8191])
                if not n:
                    raise AssertionError("parent pipe write made no progress")
                pos += n
            child.stdin.close()
            if child.wait() != 0:
                raise AssertionError(f"{op} failed: {child.stderr.read()!r}")
        finally:
            timer.cancel()
            if child.poll() is None:
                child.kill()
    actual = output.read_bytes()
    if op == "tail":
        payload = payload[1:]
    if actual != payload:
        raise AssertionError(f"{op} returned {len(actual)} bytes, expected {len(payload)} exact bytes")


def error_after_prefix(command, env, output):
    terminal = sys.platform == "linux"
    r, w = os.openpty() if terminal else os.pipe()
    with os.fdopen(r, "rb", buffering=0) as src, os.fdopen(w, "wb", buffering=0) as dst:
        if dst.write(b"prefix") != 6:
            raise AssertionError("failed to queue the prefix")
        if terminal:
            # A hung-up Linux PTY yields EIO after its queued data on both I/O backends.
            if not select.select([r], [], [], TIMEOUT)[0]:
                raise AssertionError("terminal did not receive the prefix")
            dst.close()
            expected = errno.EIO
        else:
            os.set_blocking(r, False)
            expected = errno.EAGAIN
        p = subprocess.run([*command, "error", "-", output], stdin=src, env=env,
                           stderr=subprocess.PIPE, timeout=TIMEOUT, check=True)
        if p.stderr.splitlines() != [b"ready", f"error {-expected}".encode()]:
            raise AssertionError(f"missing read error after prefix: {p.stderr!r}")
        os.set_blocking(r, False)
        try:
            os.read(r, 1)
        except OSError as exc:
            if exc.errno != expected:
                raise
        else:
            raise AssertionError("reader failed before consuming the prefix")


def main():
    env = os.environ.copy()
    env.setdefault("TYPEC_STDLIB", str(ROOT / "stdlib"))
    env.setdefault("TYPEC_BUILTINS", str(ROOT / "builtins"))
    env.pop("TV_NO_ASM", None)
    with tempfile.TemporaryDirectory(prefix="typec-read-") as directory:
        root = Path(directory)
        bc = root / "probe.tvbc"
        subprocess.run([TYPEC, "-c", PROBE, "-o", bc], env=env, check=True, timeout=30)
        command = [TYPEC, "--run", bc]
        text = b"a" * 16383 + "🌕\0élève\r\n".encode() * 18000 + b"end"
        binary = bytes(range(256)) * 1024 + b"\x00tail"
        for engine in ("default", "interpreter"):
            if engine == "interpreter":
                env["TV_NO_ASM"] = "1"
            output = root / engine
            stream(command, env, "handle", output, text)
            stream(command, env, "handle", output, b"")
            stream(command, env, "tail", output, b"!rest\x00of-stream")
            for n in (16383, 16384, 16385, 32768):
                stream(command, env, "handle", output, b"x" * n)
            if os.name == "posix":
                error_after_prefix(command, env, output)
                if STDIN.exists() or STDIN.is_symlink():
                    for op, payload in (("bytes", binary), ("text", text)):
                        stream(command, env, op, output, payload)
                        stream(command, env, op, output, b"")
            version = Path("/proc/version")
            if sys.platform == "linux" and version.is_file() and version.stat().st_size == 0:
                expected = version.read_bytes()
                subprocess.run([*command, "bytes", version, output], env=env,
                               check=True, timeout=TIMEOUT, stderr=subprocess.PIPE)
                if not expected or output.read_bytes() != expected:
                    raise AssertionError("zero-size proc file did not return its contents")
            print(f"{engine} passed whole-file stream checks")


if __name__ == "__main__":
    main()
