"""Exercise the real line limit through both stdin APIs and VM engines."""

import os
from pathlib import Path
import subprocess
import sys

vm, directory = sys.argv[1:]
limit = 64 * 1024 * 1024


def check(name, size, ending, *fragments, at_eof=False):
    prefix = b"a" * size
    lines = [prefix + fragments[0], *fragments[1:]]
    if not at_eof:
        ending += b"end\n"
        lines.append(b"end")
    expected = b"".join(b"[" + line + b"]%d\n" % len(line) for line in lines)
    for program in ("stdio-read", "io-read"):
        for engine in ("asm", "interp"):
            env = os.environ.copy()
            env.pop("TV_NO_ASM", None)
            if engine == "interp":
                env["TV_NO_ASM"] = "1"
            run = subprocess.run([vm, Path(directory) / (program + ".tvbc")],
                                 input=prefix + ending, capture_output=True,
                                 timeout=30, env=env)
            count = b"lines=%d eof" % len(lines)
            if (run.returncode or not run.stdout.startswith(expected)
                    or count not in run.stderr.splitlines()):
                sys.exit(f"{name} ({program}, {engine}) failed: "
                         f"{run.stdout[-100:]!r} {run.stderr[-200:]!r}")


check("LF", limit, b"\n", b"")
check("CRLF just below limit", limit - 1, b"\r\n", b"")
check("CRLF at limit", limit, b"\r\n", b"")
check("CRLF above limit", limit, b"x\r\n", b"", b"x")
check("real blank line", limit, b"\r\n\r\n", b"", b"")
check("literal CR", limit, b"\rX\n", b"", b"\rX")
check("CR before CRLF", limit, b"\r\r\n", b"", b"\r")
check("CR at EOF", limit, b"\r", b"", b"\r", at_eof=True)

for char in ("é", "€", "🌙"):
    encoded = char.encode()
    check(f"{char} intact", limit - len(encoded), encoded + b"\n", encoded)
    for split in range(1, len(encoded)):
        check(f"{char} after byte {split}", limit - split, encoded + b"\r\n", b"", encoded)

replacement = "\ufffd".encode()
check("truncated at EOF", limit - 1, b"\xe2\x82", b"", replacement, at_eof=True)
check("bad continuation", limit - 1, b"\xe2X\n", replacement, b"X")
check("stray continuation", limit, b"\x80\n", b"", replacement)
