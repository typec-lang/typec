#!/usr/bin/env python3
"""Exercise stdin through an open, empty nonblocking pipe as well as a real EOF."""

import errno
import os
from pathlib import Path
import select
import socket
import struct
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parents[2]
BIN = ROOT / "build" / "bin"
SUFFIX = ".exe" if os.name == "nt" else ""
TYPEC = os.environ.get("TYPEC", BIN / ("typec" + SUFFIX))
TYPEV = os.environ.get("TYPEV", BIN / ("typev" + SUFFIX))


def check(vm, label, expected, *, source=None, data=None, mode=None):
    run = subprocess.run([*vm, *([mode] if mode else [])], stdin=source, input=data,
                         capture_output=True, timeout=15)
    if run.returncode or run.stdout.replace(b"\r\n", b"\n") != expected:
        raise AssertionError(f"{label}: expected {expected!r}, got {run!r}")


def check_errors(vm):
    for prefix, before in [(b"", b""), (b"partial", b""), (b"ok\n" + b"x" * 600, b"[ok]2\n")]:
        for mode in (None, "simple", "raw-error"):
            if mode and before:
                continue
            reader, writer = os.pipe()
            try:
                os.set_blocking(reader, False)
                if os.write(writer, prefix) != len(prefix):
                    raise AssertionError("short fixture write")
                expected = b"" if mode == "simple" else before + f"err {-errno.EAGAIN}\n".encode()
                check(vm, f"nonblocking read after {len(prefix)} bytes", expected, source=reader, mode=mode)
            finally:
                os.close(reader)
                os.close(writer)


def check_retry(vm, prefix):
    reader, writer = socket.socketpair()
    control, ready = os.pipe()
    try:
        # A receive timeout forces EAGAIN on the lookahead after the last byte.
        reader.setsockopt(socket.SOL_SOCKET, socket.SO_RCVTIMEO, struct.pack("ll", 1, 0))
        writer.settimeout(15)
        with subprocess.Popen([*vm, "retry", str(control)], stdin=reader, stdout=subprocess.PIPE,
                              stderr=subprocess.PIPE, pass_fds=(control,)) as run:
            try:
                writer.sendall(prefix)
                if not select.select([run.stdout], [], [], 10)[0]:
                    raise AssertionError("no error acknowledgement")
                first = run.stdout.readline()
                writer.sendall(b"fresh\n")
                writer.shutdown(socket.SHUT_WR)
                os.write(ready, b"+")
                rest, err = run.communicate(timeout=10)
                if (run.returncode or first != f"err {-errno.EAGAIN}\n".encode()
                        or rest != b"[fresh]5\neof\n"):
                    raise AssertionError((first, rest, err))
            finally:
                if run.poll() is None:
                    run.kill()
    finally:
        os.close(control)
        os.close(ready)
        reader.close()
        writer.close()


def main():
    os.environ.setdefault("TYPEC_STDLIB", str(ROOT / "stdlib"))
    os.environ.setdefault("TYPEC_BUILTINS", str(ROOT / "builtins"))
    with tempfile.TemporaryDirectory(prefix="typec-readline-") as directory:
        bc = Path(directory) / "checked.tvbc"
        subprocess.run([TYPEC, "-c", Path(__file__).with_name("stdio-checked.tc"), "-o", bc],
                       timeout=30, check=True)
        for engine in ("0", "1"):
            os.environ["TV_NO_ASM"] = engine
            vm = [TYPEV, bc]
            check(vm, "empty input", b"eof\n", data=b"")
            check(vm, "lines", b"[one]3\n[]0\n[a\0b]3\n[last]4\neof\n", data=b"one\r\n\na\0b\nlast")
            with open(Path(directory) / "write-only", "wb") as write_only:
                check(vm, "unreadable descriptor", f"err {-errno.EBADF}\n".encode(), source=write_only)
            limit = 64 * 1024 * 1024
            if os.name == "posix":
                check_errors(vm)
                check_retry(vm, b"x" * limit)
                check_retry(vm, b"x" * limit + b"\r")
            check(vm, "split UTF-8", f"{limit - 1}\n3\n0\neof\n".encode(), mode="sizes",
                  data=b"x" * (limit - 1) + b"\xe2\x82\xac\r\n\n")
            print(f"TV_NO_ASM={engine} checked stdin passed ({os.name})")


if __name__ == "__main__":
    main()
