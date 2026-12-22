#!/usr/bin/env python3
"""Check replacement and failure preservation through the public Type-C API."""

import errno
import os
from pathlib import Path
import shutil
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parents[2]
TYPEC = os.environ.get("TYPEC", ROOT / "build" / "bin" / ("typec.exe" if os.name == "nt" else "typec"))
OLD = b"keep me until the move succeeds"
NEW = b"\xffnew\x00\n"


def check(directory, command, env):
    def rename(src, dst):
        proc = subprocess.run([*command, src, dst], cwd=directory, env=env,
                              stderr=subprocess.PIPE, timeout=15, check=True)
        line = proc.stderr.strip()
        if not line.startswith(b"rename "):
            raise AssertionError(f"missing rename result: {line!r}")
        code = int(line.split(maxsplit=1)[1])
        print(f"{src} -> {dst} returned {code}")
        return code

    src, dst = directory / "source", directory / "target"
    src.write_bytes(OLD)
    if rename(src.name, dst.name) or src.exists() or dst.read_bytes() != OLD:
        raise AssertionError("fresh rename failed")
    if rename(src.name, dst.name) != -errno.ENOENT or dst.read_bytes() != OLD:
        raise AssertionError("missing source affected destination")

    src.write_bytes(NEW)
    folder = directory / "folder"
    folder.mkdir()
    directory_error = rename(src.name, folder.name)
    if (directory_error >= 0 or (os.name == "posix" and directory_error != -errno.EISDIR)
            or not folder.is_dir() or src.read_bytes() != NEW):
        raise AssertionError("file replaced a directory or source was lost")
    if rename(folder.name, dst.name) >= 0 or not folder.is_dir() or dst.read_bytes() != OLD:
        raise AssertionError("incompatible source destroyed the destination")

    with dst.open("rb") as reader:
        result = rename(src.name, dst.name)
        if os.name == "nt":
            if result not in (-errno.EACCES, -errno.EBUSY) or src.read_bytes() != NEW or dst.read_bytes() != OLD:
                raise AssertionError("expected sharing violation with both paths intact")
        elif result or reader.read() != OLD:
            raise AssertionError("replacement changed a previously opened file")
    if os.name == "nt" and rename(src.name, dst.name):
        raise AssertionError("replacement failed after releasing the handle")
    if src.exists() or dst.read_bytes() != NEW:
        raise AssertionError("replacement lost bytes or left its source behind")

    a, b = directory / "東京.in", directory / "東京.out"
    a.write_bytes(NEW)
    b.write_bytes(OLD)
    if rename("unicode", "unicode") or a.exists() or b.read_bytes() != NEW:
        raise AssertionError("non-ASCII replacement failed")


def main():
    compiler = Path(shutil.which(str(TYPEC)) or TYPEC).resolve()
    env = os.environ.copy()
    for key, rel in (("TYPEC_STDLIB", "stdlib/src"), ("TYPEC_BUILTINS", "builtins")):
        env[key] = str(Path(env.get(key, ROOT / rel)).resolve())
    with tempfile.TemporaryDirectory(prefix="typec-rename-") as directory:
        root = Path(directory)
        bc = root / "probe.tvbc"
        subprocess.run([compiler, "-c", Path(__file__).with_name("rename.tc"), "-o", bc],
                       env=env, check=True, timeout=30)
        for engine in ("default", "interpreter"):
            work = root / engine
            work.mkdir()
            env["TV_NO_ASM"] = "1" if engine == "interpreter" else "0"
            check(work, [compiler, "--run", bc], env)
            print(f"rename {engine} passed")


if __name__ == "__main__":
    main()
