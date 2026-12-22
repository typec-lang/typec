#!/usr/bin/env python3
"""Count native regex compilation and disposal in a temporary instrumented string plugin."""

import os
from pathlib import Path
import shutil
import subprocess
import sys
import tempfile

PROJECT = Path(__file__).resolve().parents[2]
BIN = Path(os.environ.get("BUILD_DIR", PROJECT / "build/bin")).resolve()
TYPEC = Path(os.environ.get("TYPEC", BIN / "typec")).resolve()
TYPEV = Path(os.environ.get("TYPEV", BIN / "typev")).resolve()
VM = PROJECT / "src/vm"
PROBE = r"""
#define _GNU_SOURCE
#include <stdio.h>
#include <stdlib.h>
#if defined(TV_VENDOR_REGEX)
#include "vendor/tre/tvre.h"
#else
#include <regex.h>
#endif

static int attempts, built, released, prior;
static void report(void) {
    fprintf(stderr, "regex-counts=%d/%d/%d/%d\n", attempts, built, released, prior);
}
static int count_compile(regex_t* re, const char* pattern, int flags) {
    if (attempts++ == 0) atexit(report);
    prior = released;
    int rc = regcomp(re, pattern, flags);
    if (rc == 0) ++built;
    return rc;
}
static void count_release(regex_t* re) {
    ++released;
    regfree(re);
}
#undef regcomp
#undef regfree
#define regcomp count_compile
#define regfree count_release
#include "ffi/ffi_libstring.c"
"""


def check(tmp, backend, env):
    ext = "dylib" if sys.platform == "darwin" else "so"
    lib = tmp / f"string/libstring.{ext}"
    cmd = [os.environ.get("CC", "cc"), "-std=gnu11", "-O2", "-fPIC",
           "-dynamiclib" if ext == "dylib" else "-shared", f"-I{VM}", f"-I{VM}/tcffi",
           "-DTV_IO_USE_EPOLL", tmp / "probe.c", "-o", lib]
    if backend == "tre":
        cmd += ["-DTV_VENDOR_REGEX", *(VM / "vendor/tre" / f for f in
                                      ["regcomp.c", "regexec.c", "tre-mem.c"])]
    subprocess.run(cmd, check=True, timeout=60)
    if backend == "tre":
        probe = tmp / "range.tc"
        probe.write_text(r"""from std.text import Regex
fn main() -> int {
    let r = Regex.compile("^[🙂-🙃]$")
    if r == null { return 1 }
    if r.matches("\u{F642}") || !r.matches("🙂") || !r.matches("🙃") { return 2 }
    return 0
}
""", encoding="utf-8")
        subprocess.run([TYPEC, "-c", probe, "-o", tmp / "range.tvbc"], env=env, check=True, timeout=30)
        subprocess.run([tmp / "typev", tmp / "range.tvbc"], env=env, cwd=tmp, check=True, timeout=30)
    for mode in ("default", "interpreter"):
        child = dict(env)
        if mode == "interpreter":
            child["TV_NO_ASM"] = "1"
        p = subprocess.run([tmp / "typev", tmp / "probe.tvbc"], env=child, cwd=tmp,
                           capture_output=True, text=True, timeout=30)
        # One retained, 256 temporary and one one-shot pattern, plus one invalid attempt.
        found = [s for s in p.stderr.splitlines() if s.startswith("regex-counts=259/258/258/")]
        if p.returncode != 42 or len(found) != 1:
            raise SystemExit(f"{backend} {mode} exited {p.returncode}: {p.stderr}")
        before_exit = int(found[0].split("/")[-1])
        if child.get("TV_GC_STRESS") == "1" and before_exit == 0:
            raise SystemExit(f"{backend} {mode}: stress did not reclaim a transient expression")
        print(f"{backend} {mode}: 259 attempts, 258 compiled, 258 released ({before_exit} before final compile)")


def main():
    env = dict(os.environ, TV_WORKERS="1", TYPEC_STDLIB=str(PROJECT / "stdlib/src"),
               TYPEC_BUILTINS=str(PROJECT / "builtins"))
    env.pop("TV_NO_ASM", None)
    if env.get("TV_GC_STRESS") == "1":
        state = subprocess.run([TYPEV, "--diagnostics"], env=env, capture_output=True,
                               text=True, timeout=10, check=True)
        if "gc-stress=1" not in (state.stdout + state.stderr).splitlines():
            raise SystemExit("TV_GC_STRESS=1 requires a testing VM")
    with tempfile.TemporaryDirectory() as work:
        tmp = Path(work)
        shutil.copy2(TYPEV, tmp / "typev")
        (tmp / "string").mkdir()
        (tmp / "probe.c").write_text(PROBE)
        subprocess.run([TYPEC, "-c", Path(__file__).with_name("regex-reuse.tc"),
                        "-o", tmp / "probe.tvbc"], env=env, check=True, timeout=30)
        for backend in ("posix", "tre"):
            check(tmp, backend, env)


if __name__ == "__main__":
    main()
