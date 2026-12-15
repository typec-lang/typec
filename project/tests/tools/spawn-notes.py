#!/usr/bin/env python3
"""Run from project/ with TYPEC=build/bin/typec python3 tests/tools/spawn-notes.py."""
import json
import os
from pathlib import Path
import re
import subprocess
import tempfile

project = Path(__file__).resolve().parents[2]
compiler = os.environ.get("TYPEC", str(project / "build/bin/typec"))
env = dict(os.environ)
env.setdefault("TYPEC_STDLIB", str(project / "stdlib"))
root_site = "src/main.tc:5:13"
dep_site = "deps/acme/math/index.tc:10:13"


def run(*args, expected=(), status=0):
    proc = subprocess.run([compiler, *args], env=env, capture_output=True, text=True)
    if proc.returncode != status or re.search(r"\bTC[WE]\d+:", proc.stderr):
        raise SystemExit(f"{args} returned {proc.returncode}\n{proc.stderr}")
    sites = [line.split(": TCN34900: note: ")[0].replace("\\", "/")
             for line in proc.stderr.splitlines() if "TCN34900" in line]
    if len(sites) != len(expected) or not all(any(s.endswith(k) for s in sites) for k in expected):
        raise SystemExit(f"{args} expected {expected}, got {sites}\n{proc.stderr}")


with tempfile.TemporaryDirectory() as tmp:
    app = Path(tmp)
    src = app / "src"
    src.mkdir()
    dep = app / "deps/acme/math"
    dep.mkdir(parents=True)
    (dep / "module.json").write_text(json.dumps({
        "name": "acme/math", "diagnostics": {"spawnSharing": False}
    }))
    (dep / "index.tc").write_text("""from std.concurrent.primitives import ProcessStatus
fn number() -> int = 0
fn calc(xs: int[]) -> int {
    let q = spawn number()
    let (a, st) = q.await()
    if st != ProcessStatus.Ok { return 7 }
    return a + xs[0u]
}
fn work(*xs: int[]) -> int {
    let p = spawn calc(xs)
    let base = xs[0u]
    let (a, st) = p.await()
    if st != ProcessStatus.Ok { return 7 }
    return a - base
}
""")
    (src / "main.tc").write_text("""from std.concurrent.primitives import ProcessStatus
from acme.math import calc, work
fn main() -> int {
    let xs = [1]
    let p = spawn calc(xs)
    let base = work(xs)
    let (a, st) = p.await()
    if st != ProcessStatus.Ok { return 7 }
    return a - 1 + base
}
""")
    manifest = {"name": "test/app", "source": "src", "dependencies": {"acme/math": "1"},
                "compiler": {"entry": "main.tc"}}
    config = app / "module.json"
    config.write_text(json.dumps(manifest))
    output = app / "out.tvbc"
    build = ("-c", app, "-o", output)
    run(*build, expected=(root_site,))
    original = output.read_bytes()
    run(app, expected=(root_site,))
    run("--spawn-notes=all", "--check", app)
    run("--spawn-notes=dependencies", *build, expected=(dep_site,))
    run("--spawn-notes=bad", *build, status=64)
    manifest["diagnostics"] = {"spawnSharing": False}
    config.write_text(json.dumps(manifest))
    run(*build)
    run("--no-style-warnings", "--spawn-notes=all", *build, expected=(root_site, dep_site))
    manifest["diagnostics"]["dependencySpawnSharing"] = True
    config.write_text(json.dumps(manifest))
    run(*build, expected=(dep_site,))
    run("--spawn-notes=module", *build, expected=(root_site,))
    run("--spawn-notes=none", "--no-style-warnings", *build)
    if output.read_bytes() != original:
        raise SystemExit("spawn notes changed the bytecode")
    (src / "main.tc").write_text("""from std.concurrent.primitives import ProcessStatus
fn read(xs: int[]) -> int = xs[0u]
fn main() -> int {
    let xs = [1]
    let p = spawn read(xs)
    let base = xs[0u]
    let (a, st) = p.await()
    if st != ProcessStatus.Ok { return 7 }
    return a - base
}
""")
    run("--spawn-notes=all", *build)
print("spawn notes passed")
