#!/usr/bin/env python3
"""Check descriptor contents and the shared OS position after a Type-C child exits."""

import os
from pathlib import Path
import subprocess
import tempfile
import threading

ROOT = Path(__file__).resolve().parents[2]
TYPEC = os.environ.get("TYPEC", ROOT / "build" / "bin" / ("typec.exe" if os.name == "nt" else "typec"))
PROBE = Path(__file__).with_name("file-descriptor.tc")


def inherited_file(path, mode):
    if os.name != "nt" or mode != "ab":
        return path.open(mode, buffering=0)

    import ctypes
    import msvcrt
    from ctypes import wintypes

    create = ctypes.WinDLL("kernel32", use_last_error=True).CreateFileW
    create.argtypes = [wintypes.LPCWSTR, wintypes.DWORD, wintypes.DWORD, wintypes.LPVOID,
                       wintypes.DWORD, wintypes.DWORD, wintypes.HANDLE]
    create.restype = wintypes.HANDLE
    append_data, generic_read = 0x4, 0x80000000
    share_read_write, open_existing = 3, 3
    handle = create(str(path), append_data | generic_read, share_read_write,
                    None, open_existing, 0, None)
    if handle == wintypes.HANDLE(-1).value:
        raise ctypes.WinError(ctypes.get_last_error())
    try:
        fd = msvcrt.open_osfhandle(handle, os.O_WRONLY | os.O_BINARY)
    except OSError:
        ctypes.windll.kernel32.CloseHandle(wintypes.HANDLE(handle))
        raise
    return os.fdopen(fd, "wb", buffering=0)


def check_files(run, path):
    positional_end = 2 if os.name == "nt" else 3
    for op, mode, expected, end in [
        ("write", "ab", b"helloAB", 7),
        ("text", "ab", b"helloAB", 7),
        ("write", "r+b", b"heABo", 4),
        ("text", "r+b", b"heABo", 4),
        ("seek", "r+b", b"hABlo", 3),
        ("read", "rb", b"hello", 4),
        ("alias", "r+b", b"helZo", 4),
        ("failed", "rb", b"hello", 2),
        ("at", "r+b", b"ABllo", positional_end),
        ("readAt", "rb", b"hello", positional_end),
    ]:
        path.write_bytes(b"hello")
        with inherited_file(path, mode) as f:
            f.seek(3 if op in ("at", "readAt") else 2)
            if op == "alias":
                run(op, 1, stdin=f, stdout=f)
            elif mode == "rb":
                run(op, 0, stdin=f)
            else:
                run(op, 1, stdout=f)
            actual = path.read_bytes(), f.tell()
            if actual != (expected, end):
                raise AssertionError(f"{op} {mode} returned {actual!r}, expected {(expected, end)!r}")
    if os.name == "posix":
        path.write_bytes(b"hello")
        with path.open("rb", buffering=0) as f:
            f.seek(2)
            run("read", f.fileno(), pass_fds=(f.fileno(),))
            if f.tell() != 4:
                raise AssertionError(f"extra descriptor ended at {f.tell()}")


def check_pipes(run, command, env):
    data = b"\x00\xff\r\nX\x80Y"
    for payload in (b"", data):
        child = run("pipe", 0, input=payload, stdout=subprocess.PIPE, stderr=subprocess.PIPE)
        if child.stdout != payload:
            raise AssertionError(f"pipe transferred {child.stdout!r} instead of {payload!r}")

    with subprocess.Popen(command + ["pipe", "0"], env=env, stdin=subprocess.PIPE,
                          stdout=subprocess.PIPE, stderr=subprocess.PIPE) as child:
        watchdog = threading.Timer(15, child.kill)
        watchdog.start()
        try:
            if child.stderr.readline().strip() != b"ready":
                raise AssertionError("child did not finish its zero-byte requests")
            for part in (data[:4], data[4:]):
                child.stdin.write(part)
                child.stdin.flush()
                if child.stdout.read(len(part)) != part:
                    raise AssertionError("short or corrupted pipe transfer")
            child.stdin.close()
            if child.stdout.read() or child.wait() != 0:
                raise AssertionError("pipe did not end cleanly")
        finally:
            watchdog.cancel()
            if child.poll() is None:
                child.kill()

    if os.name == "posix":
        r, w = os.pipe()
        with os.fdopen(r, "rb") as src:
            with os.fdopen(w, "wb") as dst:
                dst.write(data)
            child = run("pipe", r, pass_fds=(r,), stdin=subprocess.DEVNULL,
                        stdout=subprocess.PIPE, stderr=subprocess.PIPE)
            if child.stdout != data:
                raise AssertionError(f"pipe on fd {r} transferred {child.stdout!r}")

    r, w = os.pipe()
    os.close(r)
    with os.fdopen(w, "wb") as dst:
        run("broken", 1, stdout=dst)
    run("invalid", -1)
    run("invalid", 1 << 32)


def main():
    env = os.environ.copy()
    env.setdefault("TYPEC_STDLIB", str(ROOT / "stdlib"))
    env.setdefault("TYPEC_BUILTINS", str(ROOT / "builtins"))
    env.pop("TV_NO_ASM", None)
    with tempfile.TemporaryDirectory(prefix="typec-file-") as directory:
        root = Path(directory)
        bc = root / "probe.tvbc"
        subprocess.run([TYPEC, "-c", PROBE, "-o", bc], env=env, check=True, timeout=30)
        for engine in ("default", "interpreter"):
            if engine == "interpreter":
                env["TV_NO_ASM"] = "1"

            def run(op, fd, **kwargs):
                return subprocess.run([TYPEC, "--run", bc, op, str(fd)], env=env,
                                      check=True, timeout=15, **kwargs)

            check_files(run, root / "sample")
            check_pipes(run, [TYPEC, "--run", bc], env)
            print(f"{engine} passed inherited file and pipe checks")


if __name__ == "__main__":
    main()
