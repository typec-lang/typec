# tools

Runners and instruments. An **instrument** asserts a property of the compiler rather than of any
one program, so most own no test data — they read a corpus from `../e2e`, `../checker`,
`../stress` or `../layered`. Everything here runs on this repository alone.

Use `-DTV_TESTING=ON` for GC stress and the sharing sanitizer.
`vm-diagnostics.sh` checks the chosen VM with
`--diagnostics` before `layered-stress.sh`, `share-owner.sh`, `process-table-full.sh`,
`share-guard-no-proofs.sh`, `diffgate.sh`, `tsan-lane.sh` and `../gc/run.sh`.
`vm-tests.sh` also supports production builds and reports skipped stress checks.
`--stress` adds the separate I/O soak test.

Run `BIN=build-testing/bin bash tests/tools/sanitizer-tests.sh` for the race tests.
The runner and the race hunter require `share-san=available` from the chosen VM.
`share-owner.sh` and `tsan-lane.sh` also check the native adoption test they run
with `TV_SHARE_SAN=1`.

| | |
|---|---|
| `layered-suite.sh` | the 5,694-program corpus, compiled and run |
| `layered-stress.sh` | the same corpus on the sanitizer VM, collection forced per allocation — the GC-liveness acceptance lane |
| `lsan-lane.sh` | the VM test binaries under LeakSanitizer on a mimalloc-off ASan tree, with `lsan.supp` naming the one deliberate class — the leak lane |
| `keep-local-lane.sh` | the VM built with `TV_PLACED_KEEP_LOCAL`, which is off by default, then the whole C battery on that tree — the only lane that compiles and runs the code behind the define |
| `vm-profiles.py` | Run `python3 tests/tools/vm-profiles.py` to build and check the default and `TV_TESTING` Release profiles in temporary directories. Checks both VM drivers, e2e VM selection, GC stress on fresh and recycled heaps, the FFI share guard, select counters, process teardown and the standalone collector. |
| `vm-tests.sh` | The VM's native tests cover GC, scheduler, channels, IO, FFI and x86/arm64 ASM parity. The kqueue test is macOS-only. |
| `tsan-lane.sh` | the VM concurrency set under ThreadSanitizer, 25 repeats per test — zero reports is the bar; a single run is not evidence |
| `tsan-compiler-lane.sh` | the COMPILER under ThreadSanitizer — it checks and lowers one job per decl on many threads, and nothing covered that. It found the two-locks-one-arena bug that miscompiled a class field about 1 run in 400; `mt-check` was green throughout, because one run per program cannot see a rare race. Phase 2 runs the conformance runner (`typec-dev test`) under TSan: the CLI loader entered from every pool thread, a shape no single compile takes — it was racing its registries and manifest (a glibc heap abort) while 200 compiles read CLEAN |
| `layered-barrier.sh` | the corpus on the sanitizer VM with the ASM interpreter ON and pacing NORMAL — the only configuration in which the incremental write barrier actually executes. Both other sanitized lanes measured **zero** barrier arm executions. Refuses to start if `TV_NO_ASM` or `TV_GC_STRESS` is set |
| `bench-ab.sh` | the standard A/B benchmark run: two VMs, one bytecode compiled by the baseline compiler, reporting wall time **and peak RSS** per benchmark. Needs `BENCH_ROOT` (benchmarks live outside this repo; there is no default). `EXTRA_SET` appends benchmarks to the standard set for one run, one `name|subtree|mode|note` line each |
| `accepts-and-faults.sh` | runs every program we ACCEPT; a fault is a soundness bug on its own terms |
| `race-hunter/hunter.py` | makes programs from the race tests, and runs those the analysis over operations accepts under the sharing sanitizer (`TV_SHARE_SAN`); a `SHARE-RACE` there is a bug of the analysis. One command with a time budget; its README has the report. Exits 2 when it has no seed or ran nothing |
| `share-guard-no-proofs.sh` | Compiles each `share_guard_*.tc` through `typec-dev compile-no-spawn-proofs` and checks proof counts, exit codes and guard refusals. Use `BUILD_DIR` for the binary directory and `TYPEV` to try a separate VM. |
| `sanitizer-tests.sh` | the race programs of `tests/an/races` marked `// @Sanitizer(SHARE-RACE)` on their first line: each is compiled with `typec-dev compile-an` and run under the sharing sanitizer with several worker counts and delays until it ends with `SHARE-RACE` (exit 72); one that never does, or does not compile, fails. `-all` runs every program and prints what each gave (`../an/README.md`) |
| `audit/gcmap-audit.sh` | every SAFEPOINT opcode has a GC-map entry at its own word — miss one and the collector skips a whole frame |
| `audit/opcode-drift.sh` | the compiler's explicit `TV_*` opcode numbers against BOTH VM sources — `tvbc.h`'s positional enum and `dispatch.h`'s label table — position by position. Opcodes are an ABI kept in lockstep by hand, and a renumber that misses one copy assembles, loads and runs the wrong instruction (it happened once: "+2 shift for every opcode >= 107"). Static, under a second; 221 constants today |
| `isel-coverage.sh` | instruction selection's other blind spot: a table row nothing ever selects looks like coverage, and a predicate that refuses everything is invisible to `diffgate` (OFF and ON agree perfectly when ON does nothing). Compiles the corpus with every selectable switch on (`PASSES`, default `fold,layout,coalesce,isel,forloop` -- a row must be able to fire before it is default-on) and `TYPEC_DEBUG_ISEL=1`, sums the per-opcode counts, fails on any zero row or compile failure. Needs `TYPEC` explicitly |
| `audit/allocator-safepoints.sh` | the other half: every opcode that can ALLOCATE is a safepoint. Static, instant. gcmap-audit cannot ask this — it derives its safepoint list from the opcodes that already are one. Follows direct calls from the collector's pacing entry AND a call through the FFI plugin pointer (`FFI_CALL_D` allocated with no anchor on any engine). Was dark from the cutover to 2026-08-28: a stale seed made it refuse with exit 2, and nothing checked |
| `gc-verify-sweep.sh` | Runs the heap verifier over the layered corpus. Set `TYPEC` to a testing compiler. The runner requires `gc-verify=available` from its embedded VM, checks stderr for violations and fails if no program ran. |
| `mem-ownership.sh` | compiler arenas still have an owner at exit |
| `conform-self-check.sh` | the checker harness against itself: each case under `conform-self/` must give its `expected` line-exact counts and exit status (cases and rules in `../checker/README.md`) |
| `e2e-result-check.sh` | runs `typec-dev e2e` with a fake VM to check printed results, child exit codes and signals, including GC stress and interpreter runs. Set `TYPEC` to the `typec-dev` binary or use `BUILD_DIR` |
| `refactor-identity.sh` | a refactor must not change the emitted bytecode or the diagnostics |
| `diffgate.sh` | the optimizer gate: a pass must not change what a program DOES. Compiles every program OFF and ON, runs both on the DynASM engine, the interpreter, and the interpreter under forced GC, and requires exit code + stdout to agree. The oracle is the **exit code** — almost no corpus program prints, but every layer2 program is a self-checking TestUnit suite. Its previous version discarded the e2e/mt-check exit status behind `tail -1`, never ran the shipping engine, compared stdout only, and used a corpus where 98% of programs print nothing; it printed PASS through a compiler that turned `if true` into `if false`. Needs `TYPEC`/`TYPEV` explicitly, no defaults. The ON switch set is the first argument (`diffgate.sh fold,layout,coalesce,isel`); unset, it is the compiler's default set — so a pass not yet in `default_mask()` is gated only when named |

`audit/` holds the two GC-map checks and the opcode-drift check. `gcmap-audit.sh` compiles the corpus and needs its Python
helper and `tvdisasm`: the helper derives the setter opcodes from the handlers in `typev.c` and `vm_asm.c`, and reads opcode
names and map entries from `tvdisasm --gcmaps` — the image itself, through `tvbc.h`'s enum and the VM's map lookup.
`allocator-safepoints.sh` reads only the VM sources — no build, no corpus, under a second.

Anything that needs the *other* Type-C implementation is not a test and does not live here.

**An instrument that cannot do its job must say so.** Eight of these reported success while
inspecting nothing: an empty glob, a moved source tree, an unexported variable, a swallowed
error, a build failure counted as a diagnosis. Where that happened the tool now exits non-zero.
Do not add one that can pass vacuously — and when you touch one, check it still reports a
non-zero count of whatever it counts.
