#!/usr/bin/env python3
"""Exercise the private Windows directory check without accessing any drive or share."""

import os
from pathlib import Path
import subprocess
import tempfile


ROOT = Path(__file__).resolve().parents[2]
TYPEC = os.environ.get("TYPEC", ROOT / "build" / "bin" / ("typec.exe" if os.name == "nt" else "typec"))
PROBE = r'''
fn main() -> uint {
    foreach b in 32u, 127u {
        let c = string([b as byte])
        let letter = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz".contains(c)
        foreach sep in ["/", "\\"] {
            if isRooted(c + ":" + sep, true) != letter { throw "bad drive " + c }
        }
    }
    foreach p in ["C:/x", "z:\\folder", "\\\\server\\share", "//host/share/path",
                  "\\\\host\\C$\\", "\\\\server/share", "\\\\hôte\\données", "\\\\s\\x"] {
        if !isRooted(p, true) { throw "rejected " + p }
    }
    foreach p in ["", "/", "\\", "D:", "D:tmp", "é:/x", "1:/x", "?:/x", "\\\\",
                  "\\\\server", "\\\\server\\", "\\\\server\\\\share", "\\\\\\share",
                  "//server", "//server/", "///host/share", "\\\\..\\share", "\\\\host\\.",
                  "\\\\host\\..\\dir", "\\\\?\\C:\\x", "\\\\.\\pipe\\p", "//?/UNC/s/x"] {
        if isRooted(p, true) { throw "accepted " + p }
    }
    if !isRooted("/", false) || isRooted("C:/x", false) { throw "POSIX roots" }
    return 0u
}
'''

env = os.environ.copy()
env.setdefault("TYPEC_STDLIB", str(ROOT / "stdlib"))
env.setdefault("TYPEC_BUILTINS", str(ROOT / "builtins"))
with tempfile.TemporaryDirectory(prefix="typec-roots-") as directory:
    probe = Path(directory) / "roots.tc"
    source = ROOT / "stdlib" / "src" / "sys.tc"
    probe.write_text(source.read_text(encoding="utf-8") + PROBE, encoding="utf-8")
    env.pop("TV_NO_ASM", None)
    for engine in ("default", "interpreter"):
        if engine == "interpreter":
            env["TV_NO_ASM"] = "1"
        subprocess.run([TYPEC, probe], env=env, check=True, timeout=30)
        print(f"{engine} passed lexical root checks")
