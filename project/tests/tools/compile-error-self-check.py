#!/usr/bin/env python3
"""Test actual codegen rejection separately from controlled harness failures."""

import argparse
import os
from pathlib import Path
import shutil
import subprocess
import tempfile


ROOT = Path(__file__).resolve().parents[2]
SUFFIX = ".exe" if os.name == "nt" else ""
parser = argparse.ArgumentParser(description=__doc__)
parser.add_argument("--typec-dev", type=Path, default=Path(os.environ.get(
    "TYPECDEV", str(ROOT / "build" / "bin" / ("typec-dev" + SUFFIX)))))
parser.add_argument("--child", type=Path)
args = parser.parse_args()
compiler = args.typec_dev.resolve()
child = (args.child or compiler.parent / ("typec_compile_error_child" + SUFFIX)).resolve()
for executable in (compiler, child):
    if not executable.is_file():
        parser.error(f"missing executable: {executable}; build typec-dev and typec_compile_error_child")

env = dict(os.environ)
env.setdefault("TYPEC_STDLIB", str(ROOT / "stdlib"))
passed = 0


def check(label, command, expected, case_env, diagnostic=None):
    global passed
    try:
        result = subprocess.run(command, cwd=ROOT, env=case_env, text=True,
                                stdout=subprocess.PIPE, stderr=subprocess.STDOUT, timeout=75)
    except (OSError, subprocess.TimeoutExpired) as error:
        raise SystemExit(f"FAIL {label}: {error}") from error
    if result.returncode != expected or (diagnostic and diagnostic not in result.stdout):
        raise SystemExit(f"FAIL {label}: expected exit {expected}, got {result.returncode}\n{result.stdout}")
    passed += 1
    print(f"ok {label}", flush=True)


fixture = ROOT / "tests" / "e2e" / "union_bound_overload_ambiguous.tc"
check("actual compiler: checker accepts ambiguous instance", [str(compiler), "check", str(fixture)], 0, env)
check("actual compiler: lowering rejects with exact TCE028", [str(compiler), "expect-compile-error", str(fixture)], 0, env)

with tempfile.TemporaryDirectory(prefix="typec-compile-errors-") as temporary:
    scratch = Path(temporary)
    driver = scratch / ("expect-driver" + SUFFIX)
    probe = scratch / ("typec-dev" + SUFFIX)
    shutil.copy2(compiler, driver)
    shutil.copy2(child, probe)
    for library in compiler.parent.glob("*.dll"):
        shutil.copy2(library, scratch / library.name)
    source = scratch / "case.tc"

    def scenario(label, mode, expected, header="//@compile-error TCE028 8", diagnostic=None):
        source.write_text(header + "\nfn main() -> int = 0\n", encoding="utf-8")
        case_env = dict(env, TC_COMPILE_ERROR_CASE=mode)
        check("harness: " + label, [str(driver), "expect-compile-error", str(source)],
              expected, case_env, diagnostic)

    scenario("duplicate matching diagnostics", "valid-028", 0)
    scenario("CRLF phase and diagnostic records", "crlf", 0)
    scenario("TCE021 protocol matching, not a language-negative", "valid-021", 0,
             "//@compile-error TCE021 8")
    scenario("wrong diagnostic code", "valid-021", 1)
    for mode in ("wrong-line", "unlocated", "overflow-line", "internal", "checker", "image",
                 "success", "modules", "zero-errors", "missing-error", "extra-error", "empty-errors",
                 "bad-report", "extra-report", "stderr-junk", "nonzero", "crash"):
        scenario(mode, mode, 1)

    malformed = {
        "absent annotation": "// no compile expectation",
        "missing code": "//@compile-error",
        "missing line": "//@compile-error TCE028",
        "zero line": "//@compile-error TCE028 0",
        "negative line": "//@compile-error TCE028 -8",
        "overflow line": "//@compile-error TCE028 4294967296",
        "invalid code": "//@compile-error TCE 8",
        "internal code": "//@compile-error TCE900 8",
        "malformed prefix": "//@compile-errorXYZ TCE028 8",
        "trailing junk": "//@compile-error TCE028 8 extra",
        "misplaced annotation": "// first line\n//@compile-error TCE028 8",
        "duplicate annotation": "//@compile-error TCE028 8\n//@compile-error TCE028 8",
        "conflicting exit": "//@compile-error TCE028 8\n//@exit 0",
        "conflicting checker expectation": "//@compile-error TCE028 8\n//@check-error",
    }
    for label, header in malformed.items():
        scenario(label, "valid-028", 1, header, "expected first-line")

    probe.unlink()
    scenario("missing child executable", "valid-028", 1, diagnostic="cannot spawn compiler probe")
    shutil.copy2(child, probe)
    scenario("timeout after valid-looking diagnostics", "timeout", 1, diagnostic="timed out")

print(f"compile-error-self-check: {passed} checks passed (2 actual compiler checks; the rest test the harness)")
