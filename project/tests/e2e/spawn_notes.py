#!/usr/bin/env python3
"""Run from project/ with TYPEC set to the release compiler."""
import os
from pathlib import Path
import subprocess
from tempfile import TemporaryDirectory

E2E = Path("tests/e2e")
LAYER = Path("tests/layered/corpus/layer2")
CODE = "TCN34900"
TITLE = "this spawn takes the run-time sharing path"


def compile_file(path, *flags):
    result = subprocess.run([os.environ.get("TYPEC", "typec"), *flags, "-c", path, "-o", tmp / "test.tvbc"],
                            text=True, capture_output=True)
    assert result.returncode == 0, (path, result.stderr)
    return result.stderr


def expect(path, site, *parts):
    source = path / "src/main.tc" if path.is_dir() else path
    text = source.read_text()
    assert text.count(site) == 1, (path, site)
    before = text[:text.index(site) + site.index("spawn ")]
    line = before.count("\n") + 1
    column = len(before.rsplit("\n", 1)[-1]) + 1
    output = compile_file(path)
    prefix = f"{source.name}:{line}:{column}: {CODE}:"
    notes = [x for x in output.splitlines() if CODE in x]
    assert sum(prefix in x for x in notes) == 1, (prefix, output)
    block = output.split(prefix)[1].splitlines()[:3]
    assert TITLE in block[0] and "because:" in block[1], block
    if len(block) > 2 and not block[2].startswith("  to avoid:"):
        block.pop()
    for part in parts:
        assert part in "\n".join(block), (part, block)


with TemporaryDirectory() as work:
    tmp = Path(work)
    cross = tmp / "cross"
    (cross / "src").mkdir(parents=True)
    (cross / "module.json").write_text('''{"name":"spawnnotes","version":"1.0.0","dependencies":{},"compiler":{"target":"runnable","entry":"main.tc"},"sourceFolder":"./src","source":"./src"}
''')
    (cross / "src/workers.tc").write_text('''fn count(xs: int[]) -> int = xs.length as int
fn wr(mut xs: int[]) -> int {
    xs.push(1)
    return 0
}
''')
    (cross / "src/main.tc").write_text('''from workers import count, wr
fn run(*f: fn(int[]) -> int, *xs: int[]) -> int {
    let extra: int[] = [0]
    let p = spawn f(xs)
    extra.push(1)
    let (_n, _st) = p.await()
    return 0
}
fn main() -> int {
    let _unused = wr
    return run(count, [1])
}
''')
    control = tmp / "control.tc"
    control.write_text('''fn pick(xs: int[], go: channel<int>) -> uint {
    return select { x << go => xs.length, _ => 1u }
}
fn read(xs: int[]) -> uint = xs.length
fn main() -> int {
    let xs = [1]
    let go = channel<int>(1u)
    let p = spawn pick(xs, go)
    go.send(1)
    let (_v, _s) = p.await()
    let h = spawn read(xs)
    let events = channel<uint>(1u)
    let _ = h.notify(events)
    let (_a, _b) = h.await()
    return 0
}
''')
    keep = tmp / "keep.tc"
    keep.write_text('''fn count(xs: int[]) -> uint = xs.length
fn consume(p: process<uint>) -> int = 0
fn main() -> int {
    let xs = [1]
    return consume(spawn count(xs))
}
''')

    helper = tmp / "helper.tc"
    helper.write_text("""fn count(xs: int[]) -> uint = xs.length
fn join(p: process<uint>) -> int {
    let (_a, _st) = p.await()
    return 0
}
fn main() -> int {
    let xs = [1]
    let p = spawn count(xs)
    let other = [2]
    let t = if xs.length > 0u => xs else other
    t.push(4)
    return join(p)
}
""")
    expect(helper, "spawn count(xs)", "a write may change shared data", "line 11")
    glob = tmp / "global.tc"
    glob.write_text("""fn reader(xs: int[]) -> uint = xs.length
let const xs: int[] = [1]
let const p = spawn reader(xs)

fn main() -> int {
    let (_v, _s) = p.await()
    return 0
}
""")
    expect(glob, "spawn reader(xs)", "stored in a global", "line 3")
    expect(E2E / "share_guard_result_reader_before.tc", "spawn maker(xs, go)", "starts another process", "line 19")
    branches = tmp / "branches.tc"
    branches.write_text("""type H = struct { p: process<uint> }
fn read(xs: int[]) -> uint = xs.length
fn choose(*xs: int[]) -> int {
    let branch = spawn read(xs)
    if xs.length == 1u {
        let (_n, _st) = branch.await()
    }
    return 0
}
fn store(*xs: int[]) -> int {
    let stored = spawn read(xs)
    let h: H = {p: stored}
    let (_n, _st) = h.p.await()
    return 0
}
fn captured(*xs: int[]) -> int {
    let p = spawn read(xs)
    let get = fn() -> process<uint> = p
    let (_n, _st) = get().await()
    return 0
}
fn main() -> int = choose([1]) + store([1]) + captured([1])
""")
    expect(branches, "let branch = spawn read(xs)", "branch may skip", "line 6")
    expect(branches, "let stored = spawn read(xs)", "stored in an object")
    expect(branches, "let p = spawn read(xs)", "captures the process handle")
    wide = tmp / "wide.tc"
    names = [f"read{i}" for i in range(25)]
    wide.write_text("".join(f"fn {name}(xs: int[]) -> uint = xs.length\n" for name in names) + """
fn start(*f: fn(int[]) -> uint, *xs: int[]) -> int {
    let h = spawn f(xs)
    let extra = [2]
    extra.push(3)
    let (_v, _s) = h.await()
    return 0
}
fn main() -> int {
    let workers = [""" + ", ".join(names) + """]
    return start(workers[0u], [1])
}
""")
    expect(wide, "spawn f(xs)", "too many possible targets")
    immediate = tmp / "immediate.tc"
    immediate.write_text(wide.read_text().replace("    let extra = [2]\n    extra.push(3)\n", ""))
    assert CODE not in compile_file(immediate)
    immediate.write_text(immediate.read_text().replace(
        "fn read24(xs: int[]) -> uint = xs.length",
        """fn read24(xs: int[]) -> uint {
    let sub = spawn read0([1])
    let (_n, _s) = sub.await()
    return xs.length
}"""))
    expect(immediate, "spawn f(xs)", "read24", "starts another process")
    expect(E2E / "spawn_call_operator_lambda.tc", "spawn (fn() -> int = c(13))()", "indirect call")
    assert CODE not in compile_file(E2E / "share_proof_two_targets.tc")
    expect(cross, "spawn f(xs)", "possible target `wr`", "workers.tc", "line 3")
    expect(control, "spawn pick(xs, go)", "select")
    expect(control, "spawn read(xs)", "notify")
    expect(keep, "spawn count(xs)", "consume")
    expect(E2E / "share_guard_grandchild.tc", "spawn leaf(xs, go)", "caller", "await")
    expect(E2E / "share_guard_grandchild.tc", "spawn mid(xs, go, started)", "starts", "process")
    expect(E2E / "share_proof_handle_given_on.tc", "spawn wrap(x)", "handle", "process")
    expect(E2E / "share_guard_result_reader_before.tc", "spawn reader(d, go)", "handle", "return")
    expect(E2E / "await_all_arrays.tc", "spawn sum(got[0u])", "handle", "local")
    expect(E2E / "await_all_arrays.tc", "spawn sum(got[1u])", "handle", "local")
    expect(E2E / "share_guard_push_stops.tc", "spawn reader(xs, go)", "line 16", "a write may change shared data", "to avoid: move the change after the blocking await")
    expect(E2E / "share_guard_store_class_stops.tc", "spawn reader(s, go)", "put", "line 22")
    expect(E2E / "share_guard_store_ffi_stops.tc", "spawn reader(item, go)", "store_note")
    expect(E2E / "shared_close_race.tc", "let p1 = spawn asker(s, deadline)", "shared")
    expect(E2E / "process_error_codes.tc", "spawn caster(new Cat())", "type test")
    expect(E2E / "await_many_failed.tc", "spawn killLater(k, 100u)", "kill")
    expect(LAYER / "pipe_workers_histogram_merge_class", "spawn worker(out, data, 0u", "channel")
    expect(LAYER / "pipe_closure_predicate_router", "spawn router(ch,", "function value", "read-only function directly")
    expect(LAYER / "mix_bigint_arithmetic", "spawn digitCountWorker(ch,", "digitCountWorker", "array operation")

    expect(E2E / "await_killed_awaiter.tc", "let b = spawn waitFor(p)", "loop", "process.awaitAll")
    expect(E2E / "await_killed_awaiter.tc", "let a = spawn waitFor(p)", "handle", "kill")
    expect(E2E / "share_guard_result_change_stops.tc", "spawn watch(c, ready, go)", "later write")
    expect(E2E / "shared_ask_full_mailbox.tc", "spawn pusher(s,", "another spawn")
    expect(E2E / "share_guard_push_mark_foreign.tc", "spawn mid(xs, go, ready)", "writes only")
    deps = E2E / "stdlib_concurrent.tc"
    assert CODE not in compile_file(deps)
    output = compile_file(deps, "--spawn-notes=dependencies")
    assert output.count("concurrent.tc:202:32: " + CODE) == 1, output
print("spawn note causes passed")
