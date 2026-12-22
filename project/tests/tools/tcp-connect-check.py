#!/usr/bin/env python3
"""Exercise real TCP refusals under a low descriptor ceiling on both engines."""

import errno
import os
from pathlib import Path
import socket
import subprocess
import sys
import tempfile

if sys.platform not in ("darwin", "linux"):
    sys.exit("tcp-connect-check requires a POSIX descriptor limit and errno values")

import resource

project = Path(__file__).resolve().parents[2]
bin_dir = Path(os.environ.get("BUILD_DIR", project / "build" / "bin"))
env = dict(os.environ, TV_WORKERS="2", TYPEC_STDLIB=str(project / "stdlib" / "src"))
env.setdefault("TYPEC_BUILTINS", str(project / "builtins"))

with tempfile.TemporaryDirectory() as work:
    src = Path(__file__).with_name("tcp-refused.tc")
    bc = Path(work) / "refused.tvbc"
    subprocess.run([bin_dir / "typec", "-c", src, "-o", bc], env=env, check=True, timeout=30)
    _, hard = resource.getrlimit(resource.RLIMIT_NOFILE)
    resource.setrlimit(resource.RLIMIT_NOFILE, (64, hard))
    for mode in ("default", "interpreter"):
        env.pop("TV_NO_ASM", None)
        if mode == "interpreter":
            env["TV_NO_ASM"] = "1"
        # A connected client's port is occupied without listening. A socket
        # held by bind alone can leave a new SYN unanswered on macOS.
        with socket.socket() as listener, socket.socket() as client:
            listener.bind(("127.0.0.1", 0))
            listener.listen(1)
            client.connect(listener.getsockname())
            peer, _ = listener.accept()
            with peer:
                port = client.getsockname()[1]
                cmd = [bin_dir / "typev", bc, str(port), str(errno.ECONNREFUSED)]
                run = subprocess.run(cmd, env=env, timeout=30)
        if run.returncode != 42:
            sys.exit(f"{mode} expected 240 refusals, got exit {run.returncode}")
        print(f"{mode} received 240 ECONNREFUSED results under a 64-descriptor limit")
