#!/usr/bin/env python3
"""The race hunter: makes Type-C programs from the race tests, asks the analysis over operations,
and runs every accepted program under the sharing sanitizer. A SHARE-RACE in an accepted program
is a bug of the analysis. README.md in this folder says how to read the report.

    hunter.py --minutes 60 [--out DIR] [--runs 4] [--jobs 4] [--seed 1] [--seeds DIR ...]
"""
import argparse
import hashlib
import json
import os
import random
import re
import subprocess
import sys
import threading
import time
from concurrent.futures import ThreadPoolExecutor

HERE = os.path.dirname(os.path.abspath(__file__))
PROJECT = os.path.normpath(os.path.join(HERE, "..", "..", ".."))
RACES = os.path.join(PROJECT, "tests", "an", "races")

TOP_FN = re.compile(r"^(c?fn)\s+([A-Za-z_]\w*)\s*(<[^>]*>)?\s*\(")
LET = re.compile(r"^(\s*)let\s+([A-Za-z_]\w*)\s*(:[^=]*)?=\s*(.+)$")
AWAIT = re.compile(r"\b([A-Za-z_]\w*)\.await\(\)")
SHARING = re.compile(r"\bspawn\b|\bshared\b|\bwhen\b|\bcoro\b|\bcfn\b|awaitAll")
WORDS = ("let ", "return", "yield", "break", "continue", "}", "else", "var ")


def braces(line):
    depth = 0
    in_str = False
    i = 0
    while i < len(line):
        c = line[i]
        if in_str:
            if c == "\\":
                i += 1
            elif c == '"':
                in_str = False
        elif c == '"':
            in_str = True
        elif c == "/" and line[i:i + 2] == "//":
            break
        elif c == "{":
            depth += 1
        elif c == "}":
            depth -= 1
        i += 1
    return depth


class Program:
    def __init__(self, text):
        self.lines = [re.sub(r"\s*///.*$", "", l) for l in text.split("\n")]
        self.extra = []
        self.n = 0

    def text(self):
        return "\n".join(self.lines + self.extra) + "\n"

    def fresh(self):
        self.n += 1
        return "__k%d" % self.n

    def bodies(self):
        out = []
        i = 0
        while i < len(self.lines):
            line = self.lines[i]
            if re.match(r"^\s*(c?fn)\b", line) and line.rstrip().endswith("{") and braces(line) == 1:
                stmts, j, start, depth = [], i + 1, None, 0
                while j < len(self.lines):
                    d = braces(self.lines[j])
                    if start is None:
                        if depth == 0 and d < 0:
                            break
                        if self.lines[j].strip() and not self.lines[j].strip().startswith("//"):
                            start = j
                    if start is not None:
                        depth += d
                        if depth <= 0:
                            if depth == 0:
                                stmts.append((start, j))
                                start = None
                            else:
                                break
                    j += 1
                out.append(stmts)
                i = j
            i += 1
        return [b for b in out if b]

    def top_fns(self):
        names = {}
        for l in self.lines:
            m = TOP_FN.match(l)
            if m:
                names[m.group(2)] = (m.group(1), m.group(3) is not None)
        return names

    def stmt_text(self, s):
        return "\n".join(self.lines[s[0]:s[1] + 1])

    def replace(self, s, new_lines):
        self.lines[s[0]:s[1] + 1] = new_lines


def indent_of(line):
    return line[:len(line) - len(line.lstrip())]


def plain(prog, s):
    first = prog.lines[s[0]].strip()
    if first.startswith(WORDS):
        return False
    t = prog.stmt_text(s)
    if re.search(r"\breturn\b|\byield\b|\bbreak\b|\bcontinue\b", t):
        return False
    if re.match(r"^[A-Za-z_]\w*\s*=[^=]", first):
        return False
    return True


def pick_plain(prog, r):
    cands = [s for b in prog.bodies() for s in b if plain(prog, s)]
    return r.choice(cands) if cands else None


def m_swap(prog, r):
    bodies = [b for b in prog.bodies() if len(b) >= 2]
    if not bodies:
        return False
    b = r.choice(bodies)
    k = r.randrange(len(b) - 1)
    a, c = b[k], b[k + 1]
    if "return" in prog.stmt_text(c) or "return" in prog.stmt_text(a):
        return False
    la = prog.lines[a[0]:a[1] + 1]
    lc = prog.lines[c[0]:c[1] + 1]
    prog.lines[a[0]:c[1] + 1] = lc + la
    return True


def m_lambda(prog, r):
    s = pick_plain(prog, r)
    if not s:
        return False
    ind = indent_of(prog.lines[s[0]])
    body = [ind + "    " + l.strip() for l in prog.lines[s[0]:s[1] + 1]]
    prog.replace(s, [ind + "(fn() -> void {"] + body + [ind + "})()"])
    return True


def m_helper(prog, r):
    s = pick_plain(prog, r)
    if not s:
        return False
    h = prog.fresh()
    ind = indent_of(prog.lines[s[0]])
    body = [ind + "    " + l.strip() for l in prog.lines[s[0]:s[1] + 1]]
    prog.replace(s, [ind + "%s(fn() -> void {" % h] + body + [ind + "})"])
    prog.extra.append("fn %s(f: fn() -> void) -> void { f() }" % h)
    return True


def m_loop(prog, r):
    s = pick_plain(prog, r)
    if not s:
        return False
    i = prog.fresh()
    ind = indent_of(prog.lines[s[0]])
    body = [ind + "    " + l.strip() for l in prog.lines[s[0]:s[1] + 1]]
    prog.replace(s, [ind + "foreach %s in 0, 2 {" % i] + body + [ind + "}"])
    return True


def m_store(prog, r):
    cands = []
    for b in prog.bodies():
        for k, s in enumerate(b):
            if s[0] == s[1]:
                m = LET.match(prog.lines[s[0]])
                if m and not m.group(4).rstrip().endswith("{"):
                    cands.append((b, k, m))
    if not cands:
        return False
    b, k, m = r.choice(cands)
    name = m.group(2)
    box = prog.fresh()
    as_field = r.random() < 0.5
    read = "%s.v" % box if as_field else "%s[0u]" % box
    make = "{ v: %s }" % name if as_field else "[%s]" % name
    last = b[-1][1]
    pat = re.compile(r"(?<![\w.])%s\b(?!\s*:)" % re.escape(name))
    for j in range(b[k][1] + 1, last + 1):
        prog.lines[j] = pat.sub(read, prog.lines[j])
    ind = indent_of(prog.lines[b[k][0]])
    prog.lines.insert(b[k][1] + 1, ind + "let %s = %s" % (box, make))
    return True


def m_handle(prog, r):
    cands = [j for j, l in enumerate(prog.lines) if AWAIT.search(l)]
    if not cands:
        return False
    j = r.choice(cands)
    h = prog.fresh()
    prog.lines[j] = AWAIT.sub(lambda m: "%s(%s).await()" % (h, m.group(1)), prog.lines[j], count=1)
    prog.extra.append("fn %s<T>(q: process<T>) -> process<T> = q" % h)
    return True


def m_fnvalue(prog, r):
    fns = {n for n, (kind, generic) in prog.top_fns().items() if kind == "fn" and not generic and n != "main"}
    cands = []
    for b in prog.bodies():
        for s in b:
            first = prog.lines[s[0]]
            for n in fns:
                if re.search(r"(?<![\w.])%s\(" % re.escape(n), first) and not first.strip().startswith("return"):
                    cands.append((s, n))
    if not cands:
        return False
    s, n = r.choice(cands)
    v = prog.fresh()
    ind = indent_of(prog.lines[s[0]])
    prog.lines[s[0]] = re.sub(r"(?<![\w.])%s\(" % re.escape(n), v + "(", prog.lines[s[0]], count=1)
    prog.lines.insert(s[0], ind + "let %s = %s" % (v, n))
    return True


def m_twice(prog, r):
    s = pick_plain(prog, r)
    if not s or "spawn" not in prog.stmt_text(s):
        return False
    prog.lines[s[1] + 1:s[1] + 1] = prog.lines[s[0]:s[1] + 1]
    return True


MUTATIONS = [("swap", m_swap), ("lambda", m_lambda), ("helper", m_helper), ("loop", m_loop),
             ("store", m_store), ("handle", m_handle), ("fnvalue", m_fnvalue), ("twice", m_twice)]


def mutate(text, r):
    for _ in range(20):
        prog = Program(text)
        done = []
        for _ in range(r.choice((1, 1, 2, 2, 3))):
            name, fn = r.choice(MUTATIONS)
            try:
                if fn(prog, r):
                    done.append(name)
            except (IndexError, ValueError):
                pass
        if done:
            return prog.text(), done
    return None, []


class Hunter:
    def __init__(self, a):
        self.a = a
        self.bin = a.bin
        self.out = a.out
        self.lock = threading.Lock()
        self.stats = dict(made=0, duplicate=0, not_typed=0, accepted=0, refused=0, not_compiled=0,
                          runs=0, timeouts=0, crashes=0, races=0, refused_hit=0, refused_never_hit=0)
        self.seen = set()
        self.found = []
        for d in ("work", "races", "hints", "crashes"):
            os.makedirs(os.path.join(self.out, d), exist_ok=True)
        seeds = []
        for d in [RACES] + list(a.seeds):
            for f in sorted(os.listdir(d)):
                if f.endswith(".tc"):
                    t = open(os.path.join(d, f)).read()
                    if SHARING.search(t):
                        seeds.append((f, t))
        self.seeds = seeds

    def sh(self, args, timeout, env=None):
        e = dict(os.environ)
        e.setdefault("TYPEC_STDLIB", os.path.join(PROJECT, "stdlib"))
        if env:
            e.update(env)
        try:
            p = subprocess.run(args, stdout=subprocess.PIPE, stderr=subprocess.STDOUT, timeout=timeout,
                               env=e, stdin=subprocess.DEVNULL)
            return p.returncode, p.stdout.decode("utf-8", "replace")
        except subprocess.TimeoutExpired as t:
            out = t.output.decode("utf-8", "replace") if t.output else ""
            return None, out

    def runs(self, tvbc, n, keep):
        plans = [("", "0"), ("1", "0"), ("2", "20"), ("4", "20")]
        for k in range(n):
            workers, delay = plans[k % len(plans)]
            env = {"TV_SHARE_SAN": "1", "TV_SHARE_SAN_DELAY_MS": delay}
            if workers:
                env["TV_WORKERS"] = workers
            rc, out = self.sh([os.path.join(self.bin, "typev"), tvbc], self.a.timeout, env)
            with self.lock:
                self.stats["runs"] += 1
                if rc is None:
                    self.stats["timeouts"] += 1
                elif rc < 0:
                    self.stats["crashes"] += 1
            if rc is not None and rc < 0:
                with open(os.path.join(self.out, "crashes", os.path.basename(tvbc)[:-5] + ".tc"), "w") as f:
                    f.write("// signal %d, TV_WORKERS=%s TV_SHARE_SAN_DELAY_MS=%s\n" % (-rc, workers or "default", delay) + keep)
            for line in out.splitlines():
                if line.startswith("SHARE-RACE:"):
                    return line
        return None

    def one(self, r):
        seed_name, seed = r.choice(self.seeds)
        text, done = mutate(seed, r)
        if not text:
            return
        key = hashlib.sha1(text.encode()).hexdigest()[:12]
        with self.lock:
            if key in self.seen:
                self.stats["duplicate"] += 1
                return
            self.seen.add(key)
            self.stats["made"] += 1
        head = "// hunter: from %s, %s\n" % (seed_name, " ".join(done))
        path = os.path.join(self.out, "work", key + ".tc")
        with open(path, "w") as f:
            f.write(head + text)
        rc, out = self.sh([os.path.join(self.bin, "typec-dev"), "an", path], 60)
        if rc is None or "is not lowered" in out or rc != 0:
            with self.lock:
                self.stats["not_typed"] += 1
            os.remove(path)
            return
        refused = [l for l in out.splitlines() if re.search(r":\d+:\d+: TCE\d+", l)]
        with self.lock:
            self.stats["refused" if refused else "accepted"] += 1
        tvbc = path[:-3] + ".tvbc"
        rc, cout = self.sh([os.path.join(self.bin, "typec-dev"), "compile-an", path, tvbc], 120)
        if rc != 0:
            with self.lock:
                if not refused:
                    self.stats["not_compiled"] += 1
            os.remove(path)
            return
        hit = self.runs(tvbc, self.a.runs if not refused else self.a.refused_runs, head + text)
        os.remove(tvbc)
        if not refused and hit:
            with self.lock:
                self.stats["races"] += 1
                self.found.append((key, seed_name, done, hit))
            with open(os.path.join(self.out, "races", key + ".tc"), "w") as f:
                f.write("// " + hit + "\n// analysis: accepted\n" + head + text)
        elif refused and hit:
            with self.lock:
                self.stats["refused_hit"] += 1
        elif refused:
            with self.lock:
                self.stats["refused_never_hit"] += 1
                keep = self.stats["refused_never_hit"] <= self.a.keep_hints
            if keep:
                with open(os.path.join(self.out, "hints", key + ".tc"), "w") as f:
                    f.write("// refused, never hit in %d runs\n// %s\n" % (self.a.refused_runs, refused[0]) + head + text)
        os.remove(path)

    def report(self, final):
        s = dict(self.stats)
        s["seeds"] = len(self.seeds)
        line = " ".join("%s=%d" % kv for kv in s.items())
        print(("FINAL " if final else "") + line, flush=True)
        if final:
            with open(os.path.join(self.out, "report.json"), "w") as f:
                json.dump(dict(stats=s, races=[dict(program=k, seed=sd, mutations=m, hit=h) for k, sd, m, h in self.found]), f, indent=1)

    def hunt(self):
        end = time.time() + self.a.minutes * 60
        nxt = time.time() + 60
        master = random.Random(self.a.seed)

        def worker(wseed):
            r = random.Random(wseed)
            while time.time() < end:
                self.one(r)

        with ThreadPoolExecutor(self.a.jobs) as ex:
            futs = [ex.submit(worker, master.randrange(1 << 30)) for _ in range(self.a.jobs)]
            while any(not f.done() for f in futs):
                time.sleep(1)
                if time.time() >= nxt:
                    nxt += 60
                    self.report(False)
            for f in futs:
                f.result()
        self.report(True)
        for k, sd, m, h in self.found:
            print("RACE %s (from %s, %s): %s" % (k, sd, " ".join(m), h))
        if not self.stats["runs"]:
            print("hunter: no program was run", file=sys.stderr)
            return 2
        return 1 if self.found else 0


def main():
    p = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    p.add_argument("--minutes", type=float, required=True, help="time budget")
    p.add_argument("--out", default=os.path.join(os.getcwd(), "race-hunt"), help="folder for the report, races and hints")
    p.add_argument("--bin", default=os.path.join(PROJECT, "build", "bin"), help="folder with typec-dev and typev")
    p.add_argument("--runs", type=int, default=4, help="sanitizer runs of an accepted program")
    p.add_argument("--refused-runs", type=int, default=1, help="sanitizer runs of a refused program")
    p.add_argument("--timeout", type=float, default=20, help="seconds for one run")
    p.add_argument("--jobs", type=int, default=4, help="programs handled at once")
    p.add_argument("--seed", type=int, default=1, help="random seed")
    p.add_argument("--keep-hints", type=int, default=200, help="refused programs that never hit to keep")
    p.add_argument("--seeds", nargs="*", default=[], help="more folders of seed programs")
    args = p.parse_args()
    vm = os.path.join(args.bin, "typev")
    try:
        probe = subprocess.run([vm, "--diagnostics"], stdout=subprocess.PIPE, timeout=30)
    except (OSError, subprocess.TimeoutExpired) as e:
        p.error(f"cannot run {vm} --diagnostics: {e}")
    modes = [line for line in probe.stdout.splitlines() if line.startswith(b"share-san=")]
    if probe.returncode or modes != [b"share-san=available"]:
        p.error(f"{vm} did not confirm sharing sanitizer support (build with -DTV_TESTING=ON)")
    h = Hunter(args)
    if not h.seeds:
        print("hunter: no seed program found", file=sys.stderr)
        sys.exit(2)
    sys.exit(h.hunt())


if __name__ == "__main__":
    main()
