#!/usr/bin/env python3
"""Build and exercise the default and TV_TESTING VMs in separate Release trees."""

import json
import os
from pathlib import Path
import re
import subprocess
import sys
import tempfile


ROOT = Path(__file__).resolve().parents[2]
TESTS = ("typev_select_test", "typevgc_final_test", "typev_teardown_lsan_test", "typev_gc_stress_test")
ENV = dict(os.environ, TYPEC_STDLIB=str(ROOT / "stdlib"), TV_WORKERS="2")
ENV.pop("TYPEV", None)
SWITCHES = ("TV_GC_STRESS", "TVGC_VERIFY_RUN", "TV_PARANOID_ROOTS", "TV_VERIFY_TEARDOWN",
            "TV_PG_TRACE", "TV_SHARE_SAN", "TV_SHARE_SAN_DELAY_MS", "TV_SHARE_GUARD_STATS",
            "TV_SHARE_GUARD_PROBE", "TV_ASM_DIAG", "TV_DRAIN_STATS")
for switch in (*SWITCHES, "TV_NO_ASM"):
    ENV.pop(switch, None)


def run(*args, status=0, timeout=60, env=ENV):
    result = subprocess.run(args, cwd=ROOT, env=env, timeout=timeout,
                            stdout=subprocess.PIPE, stderr=subprocess.STDOUT,
                            encoding="utf-8", errors="replace")
    if result.returncode != status:
        raise SystemExit(f"{args[0]} exited {result.returncode}, expected {status}\n{result.stdout}")
    return result.stdout


def check_profile(build, testing):
    print(f"Building the {build.name} VM", flush=True)
    # CMake's file API reports flags and artifact paths for single- and multi-config builds.
    api = build / ".cmake/api/v1"
    (api / "query").mkdir(parents=True)
    (api / "query/codemodel-v2").touch()
    options = ["-DTV_TESTING=ON"] if testing else []
    run("cmake", "-S", ROOT, "-B", build, "-DCMAKE_BUILD_TYPE=Release", *options, timeout=None)
    run("cmake", "--build", build, "--config", "Release", "--parallel",
        os.environ.get("CMAKE_BUILD_PARALLEL_LEVEL") or "4", "--target",
        "typec", "typec-dev", "typev", *TESTS, timeout=None)

    reply = api / "reply"
    model = json.loads(next(reply.glob("codemodel-v2-*.json")).read_bytes())
    release = next(c for c in model["configurations"] if c["name"] == "Release")
    files = {t["name"]: reply / t["jsonFile"] for t in release["targets"]}
    paths = {}
    uring = sys.platform.startswith("linux")
    for name in ("typev_lib", "typec_cli", "typec", "typec-dev", "typev", "stdsocket", "tvffi_test_struct", *TESTS):
        target = json.loads(files[name].read_bytes())
        paths[name] = build / target["artifacts"][0]["path"]
        for group in target["compileGroups"]:
            flags = {d["define"] for d in group.get("defines", [])}
            for flag in ("TV_TESTING", "TVGC_VERIFY", "TV_GUARD_STATS", "TV_GUARD_PROBE"):
                if (flag in flags) != testing:
                    raise SystemExit(f"{build.name}/{name} has the wrong {flag} setting")
            if ("TV_IO_DRAIN_STATS" in flags) != (testing and uring):
                raise SystemExit(f"{build.name}/{name} has the wrong worker layout")
            if "TV_FOREIGN_REF_LAZY_INDEX" not in flags or flags & {"TV_DEBUG_COUNTERS", "TV_CHAOS_HOOKS"}:
                raise SystemExit(f"{build.name}/{name} has unexpected flags {flags}")

    # Check the archive too, since the linker can drop an unused counter formatter.
    for name in ("typev_lib", "typec", "typev"):
        binary = paths[name].read_bytes()
        for key in SWITCHES:
            # typec links the e2e harness, which sets this variable for its child.
            if name == "typec" and key == "TV_GC_STRESS":
                continue
            enabled = testing and (key != "TV_DRAIN_STATS" or uring)
            if (key.encode() in binary) != enabled:
                raise SystemExit(f"{paths[name]} has the wrong support for {key}")
        if not testing and b"TVDBG_CORE select_resume=" in binary:
            raise SystemExit(f"{paths[name]} includes select counters in production")
        if b"tvgc_dbg_scav" in binary:
            raise SystemExit(f"{paths[name]} includes scavenger statistics without TVGC_STAT")

    for mode in ("0", "1", "2"):
        for driver in ("typev", "typec"):
            output = run(paths[driver], "--diagnostics", env=dict(ENV, TV_GC_STRESS=mode))
            expected = "gc-stress=" + (mode if testing else "unsupported")
            if [s for s in output.splitlines() if s.startswith("gc-stress=")] != [expected]:
                raise SystemExit(f"{paths[driver]} expected {expected}, got {output}")
        run(paths["typev_gc_stress_test"], mode, status=0 if testing or mode == "0" else 2)

    for setting in ("0", "1"):
        walks = run(paths["typev_gc_stress_test"], "0", env=dict(ENV, TVGC_VERIFY_RUN=setting))
        expected = 5 if testing and setting == "1" else 0
        if f"Automatic heap walks: {expected}" not in walks.splitlines():
            raise SystemExit(f"unexpected automatic heap walks\n{walks}")

    run(paths["typec"], "tests/e2e/tuple_call_result_gc.tc", status=42,
        env=dict(ENV, TV_PARANOID_ROOTS="2", TV_GC_STRESS="1"))
    traces = run(paths["typec"], "tests/e2e/spawn_result_holds_channel.tc", status=42,
                 env=dict(ENV, TV_PG_TRACE="1", TV_ASM_DIAG="1", TV_SHARE_GUARD_STATS="1"))
    for marker in ("path=graft result_ptr=1", "[pg] adopt ", "[ASM_DIAG] fallback total=", "GUARD-STATS "):
        if (marker in traces) != testing:
            raise SystemExit(f"unexpected {marker} trace\n{traces}")

    push = run(paths["typec"], "tests/e2e/share_guard_push_stops.tc",
               status=72 if testing else 73, env=dict(ENV, TV_SHARE_SAN="1"))
    if ("SHARE-RACE:" if testing else "SHARE-GUARD:") not in push:
        raise SystemExit(f"unexpected sharing mode\n{push}")
    run(paths["typec"], "tests/e2e/select_drain_after_close.tc", status=42)
    image = build / "guard.tvbc"
    run(paths["typec"], "-c", "tests/e2e/share_guard_store_ffi_stops.tc", "-o", image)
    guard = run(paths["typev"], "-L", paths["tvffi_test_struct"].parent, image, status=73,
                env=dict(ENV, TV_SHARE_GUARD_PROBE="1"))
    if "SHARE-GUARD:" not in guard:
        raise SystemExit(f"missing share guard diagnostic\n{guard}")
    probes = [line for line in guard.splitlines() if line.startswith("SHARE-GUARD-PROBE:")]
    if probes != (["SHARE-GUARD-PROBE: the slot is unchanged"] if testing else []):
        raise SystemExit(f"unexpected guard store probe\n{guard}")
    if uring:
        drains = run(paths["typec"], "tests/tools/drain-stats.tc", timeout=20,
                     env=dict(ENV, TV_WORKERS="1", TV_DRAIN_STATS="1", TV_INLINE_DISPATCH="256"))
        report = re.search(r"^ds w=\d+ .*drains=[1-9].*cqes=[1-9].*inline_runs=[1-9]", drains, re.M)
        if bool(report) != testing:
            raise SystemExit(f"unexpected drain statistics\n{drains}")

    run(paths["typev_teardown_lsan_test"])
    run(paths["typev_teardown_lsan_test"], "live")
    final = run(paths["typevgc_final_test"])
    if ("refusal is clean" if testing else "TVGC_VERIFY is off") not in final:
        raise SystemExit(f"unexpected standalone collector checks\n{final}")
    counts = run(paths["typev_select_test"], env=dict(ENV, TV_NO_ASM="1"))
    if bool(re.search(r"select_wait_nonblocked=[1-9]", counts)) != testing:
        raise SystemExit(f"unexpected select counters\n{counts}")
    print(f"{build.name} VM checks passed", flush=True)
    return paths


with tempfile.TemporaryDirectory(prefix="typec-profiles-") as directory:
    production = check_profile(Path(directory) / "production", False)
    testing = check_profile(Path(directory) / "testing", True)
    fixture = Path(directory) / "e2e"
    fixture.mkdir()
    (fixture / "main.tc").write_text("//@exit 42\n//@both\nfn main() -> int = 42\n")
    for build, other in ((production, testing), (testing, production)):
        for override in (False, True):
            env = dict(ENV, TYPEV=str(other["typev"])) if override else ENV
            output = run(build["typec-dev"], "e2e", fixture, env=env)
            skipped = "skipping GC-stress reruns" in output
            if skipped != ((other if override else build) is production) or "1/1 passed" not in output:
                raise SystemExit(f"unexpected e2e GC stress selection\n{output}")
