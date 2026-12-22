# Tests

Run these commands from `project`. For tests that force GC, build a testing VM.

```sh
cmake -S . -B build-testing -DTV_TESTING=ON
cmake --build build-testing
TV_GC_STRESS=1 build-testing/bin/typev --diagnostics
```

Look for `gc-stress=1`. The default production VM reports `gc-stress=unsupported`.
`TVGC_VERIFY=ON` and `ADDR_SAN=ON` builds also support stress. Dedicated stress
checks reject unsupported binaries. The mixed `vm` and `e2e` suites report skipped
stress checks and still run ordinary tests.

A **corpus** owns programs. An **instrument** owns none — it asks a different question of a corpus
someone else owns. Several instruments read `e2e/`.

## Corpora

| name | run it | what it is for |
|---|---|---|
| **e2e** | `typec-dev e2e tests/e2e` | Runtime tests check `//@exit N`. Add `//@fault` or `//@returns` to distinguish cases with the same code. Reruns use GC stress unless marked `//@nogc` or the VM lacks support. `TYPEV` overrides the sibling `typev`. Compile-error assertions never execute a VM. |
| **checker** | `typec-dev test tests/checker` | Files asserting *which diagnostic* the checker produces, by code and **exact line**; any error on a line no annotation claims fails the file. Nothing is executed — the assertion is the error message itself. |
| **lower** | `typec-dev ops-test tests/lower` | One program per row of the lowering tables, each with the expected text of its operations (`name.ops`). Nothing is run: the lowering step is compared line for line. `typec-dev ops-corpus tests stdlib benchmarks builtins` lowers everything else and must report 0 unhandled forms. See `lower/README.md`. |
| **an** | `typec-dev an-test tests/an` | Programs for the analysis over operations (permissions inside one process, and sharing with other processes), with the checker's annotations matched against what that analysis alone reports: one file per rule of the analysis and per decision in force, and the race programs of `an/races`. Nothing is run but the sanitizer tests (`tests/tools/sanitizer-tests.sh`). `typec-dev an-corpus <paths>` prints the totals, the time and the limits of the analysis over any corpus. See `an/README.md`. |
| **stress** | `bash tests/stress/run.sh` | 1,014 generated **multi-module** programs. The only corpus exercising imports, sibling modules and `module.json` at scale. Negatives carry `//@check-error` and must be refused by the checker. |
| **compiler-fuzz** | `bash tests/compiler-fuzz/run.sh N` | N generated single-file programs from a seed, kept only when they find something (`compiler-fuzz/seeds.txt`). The only rule: the checker refuses with a normal TCE code, or the program compiles with no internal error, runs with no fault, and gives the same bytecode at 1 and N threads. See `compiler-fuzz/README.md`. |
| **layered** | `bash tests/tools/layered-suite.sh` | 5,694 programs graded from single-feature to whole-program. Pass = compiles **and** the VM exits 0. The broadest coverage we have. |
| **unit** | `typec-unit` | 11 C suites over compiler internals no `.tc` program can reach — arena, interner, type relations, method colouring, struct layout. |
| **gc** | `TYPEC="$PWD/build-testing/bin/typec" TYPEV="$PWD/build-testing/bin/typev" bash tests/gc/run.sh` | Runs each collector program under the assembler, the C interpreter, full GC stress and incremental GC stress, then eight copies at once for three rounds. `SKIP_LOAD=1` skips the load rounds. |
| **GC key lifetime** | `BUILD_DIR=build-testing/bin python3 tests/tools/gc-key-release-check.py` | Exercises four HashSet call depths, collisions, retained handles, map removal and tail-call frame sizing on both engines in normal and both GC stress modes. |
| **Integer key probes** | `BUILD_DIR=build/bin python3 tests/tools/integer-key-check.py` | Measures successful probes in temporary map and set copies on both engines. Pass `--emit-benchmarks DIR` to build nine timing programs against the unchanged library in an empty directory. |
| **vm** | `bash tests/tools/vm-tests.sh` | The VM's own C test binaries: GC, scheduler, channels, IO, FFI, and the x86/arm64 assembly parity fuzzer. Tests listed in `DUAL_ENGINE_TESTS` run twice, the second time under `TV_NO_ASM=1`, because the default engine is the assembler and a difference between the two engines is otherwise invisible here. |
| **vm-nomi** | `BUILD_DIR=build-nomi/bin bash tests/tools/vm-tests.sh` | The same binaries built with `-DTV_USE_MIMALLOC=OFF` (needs the `build-nomi` config). The only lane that compiles `tv_malloc.h`'s fallback branch in a translation unit that calls the macros, and the only one where `leaks` and valgrind can see VM allocations at all. Under ten seconds end to end. |
| **switch** | `bash tests/tools/switch-lane.sh` | The VM built with `TV_USE_COMPUTED_GOTO=0` — the dispatch arm MSVC takes, since gcc, clang and icc all auto-select computed goto. The only lane that compiles it; it configures and builds its own tree, then runs the battery and the whole corpus through it. Nothing else builds this arm, and the last time anyone did it had 247 compile errors. |
| **tsan** | `bash tests/tools/tsan-lane.sh` | Configure `build-tsan` with `-DTHRD_SAN=ON -DTV_TESTING=ON` for the process visibility checks. The concurrency tests and selected e2e programs must finish 25 repeats with the expected exit codes and zero ThreadSanitizer reports. |
| **tsan-compiler** | `bash tests/tools/tsan-compiler-lane.sh` | ThreadSanitizer over `typec` (needs the `build-tsan` config): the biggest layered programs, `tools/tsan-compiler/` eight times each, and the conformance runner twice. A fixture exists for what the corpus lacks: an `impl` reused by enough classes to go parallel, so two lowering jobs walk the same method body (a default argument, lowered at every call site, is the other shared AST). Zero reports is the bar. |
| **chaos** | `bash tests/tools/chaos-lane.sh` | The scheduler's concurrency tests under ThreadSanitizer with `TV_CHAOS_HOOKS`, which yields the thread before every compare-and-swap on the process state word and on a queue's `top`, 25 repeats per test (needs the `build-chaos` config: `-DTHRD_SAN=ON -DTV_CHAOS_HOOKS=ON`). **Clean means zero reports, zero bad exits, and a non-zero yield count for every test.** Exit 0 clean, 1 findings (report, crash, abort, timeout), 2 cannot judge (missing binaries, or a test that exited cleanly without yielding: built without the hooks). Required for changes to `tv_ps_transitions.h`, `tv_packed_state.h`, `tv_scheduler.c` or `tv_channel.c`. |
| **asan-e2e** | `build-asan/bin/typec-dev e2e tests/e2e` (the `build-asan` config: `-DCMAKE_BUILD_TYPE=RelWithDebInfo -DADDR_SAN=ON`) | The e2e corpus under AddressSanitizer and UBSan, every program in one process, default `ASAN_OPTIONS`. **Clean means every program passes and no sanitizer line in the output.** One process works because a loaded FFI library is never unloaded. |
| **asan-msvc** | `cmake -B build-asan -DCMAKE_BUILD_TYPE=RelWithDebInfo -DADDR_SAN=ON`, then the VM test binaries from `build-asan/bin` | The Windows memory lane. **ASan only**: MSVC has no UBSan and no ThreadSanitizer at all, so `THRD_SAN` is refused there and races stay with the `tsan` lane. The ASan runtime DLL is copied into `bin/`, so binaries run outside a developer shell. Give each binary a deadline, since a failing `assert()` hangs on a dialog here. |

## Instruments

| name | run it | what it is for |
|---|---|---|
| **spawn notes** | `python3 tests/e2e/spawn_notes.py` and `python3 tests/tools/spawn-notes.py` with `TYPEC` pointing to the compiler | Check sharing causes, cross-file targets, source coordinates, scope overrides and identical bytecode. |
| **share-guard-no-proofs** | `BUILD_DIR=build-testing/bin bash tests/tools/share-guard-no-proofs.sh` | Runs `share_guard_*.tc` with spawn and result proofs disabled on both engines with GC stress off and on. `TYPEV` can select a separate VM. |
| **mt-check** | `typec-dev mt-check tests/e2e` | Compares bytecode from serial and parallel compilation. Compile-error fixtures instead assert the same exact rejection in both modes, counted separately. |
| **accepts-and-faults** | `bash tests/tools/accepts-and-faults.sh` | Compiles and runs every program the checker **accepts**. A memory fault (`FAULT`), a compiler-emitted throw (`TRAP`), or a program `typec -c` cannot compile (`NOCOMPILE`, with the first error line) means the checker let through something it should not have. Needs no oracle — if we accepted it and it breaks, we were wrong. |
| **gcmap-audit** | `bash tests/tools/audit/gcmap-audit.sh` | Every safepoint instruction must carry a GC map at its own word, or the collector skips the whole frame and frees live objects. The bug it hunts is invisible at runtime outside `TV_GC_STRESS=1`. |
| **allocator-safepoints** | `bash tests/tools/audit/allocator-safepoints.sh` | The other half of the same invariant: every instruction that can *allocate* must be a safepoint. Follows the call graph out from the two functions that actually collect. `gcmap-audit` cannot ask this, because it derives its safepoint list from the instructions that already are one — which is how `PROC_GET_ERR` stayed invisible to it. |
| **gc-verify-sweep** | `TYPEC=build-testing/bin/typec bash tests/tools/gc-verify-sweep.sh` | Requires `gc-verify=available` from `typec --diagnostics`, then runs the layered corpus with `TVGC_VERIFY_RUN=1`. Reads **stderr** because @tvgc_verify_run reports violations without changing the exit code. The first run found 27 such programs, every one of which exits 0. About 70 seconds for the whole corpus on macOS and nearer fifteen minutes on Windows, where process creation dominates. |
| **mem-ownership** | `bash tests/tools/mem-ownership.sh` | The per-declaration checker arenas must have an owner that releases them. Catches a leak that only shows in something re-checking in a loop. With an ASan `typec` (`ASAN_TYPEC`, default `build-asan/bin/typec`) it also runs `typec --check` under LeakSanitizer on a clean program and on one with explained diagnostics, so the pool threads' caches and a dropped duplicate's detail stay freed. |
| **diffgate** | `TYPEC="$PWD/build-testing/bin/typec" TYPEV="$PWD/build-testing/bin/typev" bash tests/tools/diffgate.sh` | Compares program output and exit codes with optimisations off and on, including a GC stress run. |
| **function reachability** | `TYPEC="$PWD/build-testing/bin/typec" TYPEV="$PWD/build-testing/bin/typev" python3 tests/tools/function-reachability.py` | Compares emitted functions and native ordinals with optimizations disabled, only `dce` enabled, and the default set. Checks both engines, GC stress, deterministic output, module initialization and missing plugins. |
| **asm-push** | `TYPEC=build-testing/bin/typec bash tests/tools/asm-push-check.sh` | Build `typec` with `-DTV_TESTING=ON` or `-DTV_DEBUG_COUNTERS=ON` and the default DynASM interpreter. For 300,000 pushes into 8-byte, 1-byte and pointer arrays, `TV_ASM_DIAG=1` should count the growths and report 1 to 999 fallbacks. Exit 2 if the embedded VM lacks support or prints no census. |
| **inline-fallback** | `TYPEC=… TYPEV=… bash tests/tools/inline-fallback-check.sh` | The inline-await stack gate, both branches: a 400-deep fused chain inline, again with `TV_INLINE_STACK_FLOOR` forcing every await through the scheduler fallback, and again on a 176 KB stack where the old depth counter SIGSEGV'd. The fallback branch is unreachable by depth alone on an optimized build, so no other lane runs it. |
| **refactor-identity** | `bash tests/tools/refactor-identity.sh save` … `check` | Snapshot before a refactor, compare after. Bytecode byte-for-byte and diagnostics line-for-line. Proves a change altered nothing observable. |
| **stdjson-ordinal** | `bash tests/tools/stdjson-ordinal-check.sh` | FFI ordinals are positional across two hand-edited files: the extern block in `stdlib/src/_ffi/json.tc` and `k_methods[]` in `src/vm/ffi/ffi_stdjson.c`. Asserts name-for-name position equality — a transposition compiles, links, and calls the wrong native function with the wrong register layout. |
| **module-check-repeat** | `BUILD_DIR=… REPEAT=50 bash tests/tools/module-check-repeat.sh` | Module loading parses each frontier of files in parallel; a shared value filled lazily from those threads once made the stdlib root vanish in some runs, and messages printed from the jobs came out in thread order. Runs `--check` fifty times on a non-entry file of a layered module and on `tools/module-repeat/root.tc` (six unresolved imports): every run must give the same exit code and the same output. |
| **import-file-check** | `BUILD_DIR=… bash tests/tools/import-file-check.sh` | An unknown imported name is reported at the importing file: `tools/import-file/root.tc` imports `a.tc`, which imports a name `b.tc` does not declare; the `TCE01002` must name `a.tc:1:1`, not the root. |
| **benchmark-check** | `TYPEC=… bash tests/tools/benchmark-check.sh` | Every program under `benchmarks/` compiles with the current compiler: a folder with a `module.json` as a project, every other `.tc` (the `channel-arena/results/` programs the generators wrote) as a single file. Reports every program the compiler refuses and exits non-zero when there is one. |
| **stdlib** | `build/bin/typec test stdlib` | Runs public API suites from the standard library package. |
| **project-check** | `TYPEC=… bash tests/tools/project-check.sh` | `typec --check`, and `typec-dev check`, `check-mt` and `codegen`, on the projects in `tools/project-check/`, each case with the parallel and the serial loader: a folder checks its `module.json` entry (a type error exits 65, a clean folder 0); a bare relative entry run from the project folder finds `./module.json`, so `TCE01010` fires on a source file and not on a test file; an import the loader already reported gets no `TCE01002`; a test folder written `"tests/"` still classifies test files; `main(args: string[])` receives the arguments through `typec <file>`, `typec --run` and `typev`. Asserts exit codes and which diagnostics appear. |
| **conform-self** | `bash tests/tools/conform-self-check.sh` | The checker harness's own test: ten cases under `tools/conform-self/`, each shaped to pass or to fail, each with the `line-exact` counts and exit status `typec-dev test` must give. A broken case must be reported as broken, for the reason it was built for. |
| **ffi-blocking** | `bash tests/tools/ffi-blocking-check.sh` | Checks `TVFFI_SIG_FLAG_BLOCKING` on required methods and scans every `ffi_*.c` for blocking primitives in unflagged functions. Reviewed exceptions live in `ffi-blocking-allowlist.txt`. |
| **ffi-host** | `BUILD_DIR=… bash tests/tools/ffi-host-check.sh` | After a full build, check the plugin headers and bindings for direct GC and worker access, including object header fields and inline helpers that read them. Compare plugin imports against the VM archive with `nm -u` on macOS and `nm -D -u` on Linux, including stripped builds. |
| **ffi-alloc-pacing** | `BUILD_DIR=… bash tests/tools/ffi-alloc-pacing-check.sh` | Runs **ffi-host**, then drops eight million strings, 1.1 million UTF-32 arrays and three million blocking `readLine` results in separate processes on each engine. Uses 195 MB of temporary input. Checks retained arrays, line lengths and EOF. Requires exit 42 and peak RSS below `LIMIT_MB` (default 256 MiB) for each run. |
| **vm-output** | `python3 tests/tools/vm-output-check.py` | Both launchers preserve binary and empty stdout when returning or faulting. |
| **e2e-result** | `TYPEC=build/bin/typec-dev bash tests/tools/e2e-result-check.sh` | A fake VM varies status, signal and diagnostic channels independently on POSIX. |
| **ffi-nul** | `bash tests/tools/ffi-nul-check.sh` | U+0000 at the boundary, on both engines: `print` and `eprint` keep all the bytes, `read_line` keeps them on input, and a string passed to a NUL-terminated API exits 6 with the message. |
| **sleep-deadline** | `TYPEC=… TYPEV=… python3 tests/tools/sleep-deadline-check.py io_uring` | Select `io_uring`, `iocp`, `kqueue` or `epoll`. The VM must report that backend under `--diagnostics`. With `TV_WORKERS=0`, a 15 ms timer must beat each maximum duration. Both runs kill and await each sleeper and have a five-second timeout. `typev_io_integration_test` checks the arithmetic with a synthetic clock on every platform. |
| **file-descriptor** | `TYPEC=… python3 tests/tools/file-descriptor-check.py` | Both engines check inherited positions, native append, explicit offsets, aliases and closure. Pipes cover delayed binary data, a short final chunk, zero-length requests, EOF, invalid descriptors, a broken reader and rejected seeks. POSIX also passes a nonstandard descriptor. |
| **whole-file-read** | `TYPEC=… python3 tests/tools/whole-file-read-check.py` | Both engines read delayed and empty pipes through `File(0).readText()`. Where available, `/dev/stdin` covers `readBytes` and `readText`. Checks NUL, split UTF-8, chunk boundaries, repeated EOF, errors after a prefix on POSIX and zero-size `/proc/version` on Linux. |
| **subprocess-faults** | `TYPEC=… python3 tests/tools/subprocess-faults-check.py` | On both engines, separate configuration, launch, read and wait errors with colliding codes. Check first failure, exact prefixes, independent limits, closed pipes and a reaped child under a timeout. On POSIX, hold an unrelated child open during capture and check late writes from a descendant. Compare 2 MiB and 64 MiB peak memory on macOS and Linux. |
| **file-faults** | `TYPEC=… python3 tests/tools/file-faults-check.py` | Both engines inject short writes, zero progress and delayed failures in a private stdlib copy. Check buffer identity, retries, close, reuse and sync. Check replacement failures before publication, temporary files, Unicode parents and POSIX permissions and links. |
| **concurrent-append** | `TYPEC=… python3 tests/tools/concurrent-append-check.py` | Four processes observe the same EOF before another writer extends it. Verifies both engines, all four append APIs, each handle's position, ordinary overwrites, invalid paths and closed handles. |
| **rename** | `TYPEC=… python3 tests/tools/rename-check.py` | Both engines check fresh and existing files, Unicode names and failure preservation. An open reader keeps its old bytes on POSIX and blocks replacement without delete sharing on Windows. |
| **sparse-append** | `python3 tests/tools/sparse-append-check.py` | Both engines append bytes and text beyond 4 GiB via handles and whole-file helpers. Set `TYPEC` to select the compiler. Requires sparse files in the temporary directory and `fsutil` on Windows. |
| **stdio-read** | `bash tests/tools/stdio-read-check.sh` | Checks LF and CRLF, empty and unterminated lines, U+0000, Unicode, repeated EOF, 64 MiB fragments and four processes reading whole lines concurrently on both engines. |
| **stdio-checked** | `python3 tests/tools/stdio-checked.py` | Tests lines, EOF and split UTF-8. POSIX cases force EBADF and EAGAIN before or during a line and retry the same pipe with fresh data. |
| **stat-mtime** | `TYPEC=… python3 tests/tools/stat-mtime-check.py` | Both engines must return the exact signed Unix seconds from the native binding and `fs.stat`. Python checks the epoch, 1700000000, −123 and −1 independently. If the host rejects or clamps a negative time, the script reports it and checks `FileInfo` with that value separately. |
| **term-read** | `bash tests/tools/term-read-check.sh` | Both engines check redirected terminal flags, the 80x24 fallback, refused raw mode, silent cursor queries, empty and clamped reads, and EOF. A Python 3 driver uses private pipes for zero and expired waits (−2), EOF (−1), and delayed input with ordinary and wide timeouts through the maximum `uint`. Each timed reader has a three-second deadline. |
| **debug-print** | `bash tests/tools/debug-print-check.sh` | Both engines check debug output, silent successful assertions, log routing and severity filters. Reusing a `ConsoleReporter` must print only the current suite’s failures. |
| **random-faults** | `python3 tests/tools/random-faults-check.py` | In a temporary library copy, inject null for each random provider. Require exact call traces and typed errors for bytes, UUIDs and NanoIDs on both engines. |
| **tcp-connect** | `BUILD_DIR=…/bin python3 tests/tools/tcp-connect-check.py` | On macOS and Linux, require 240 real loopback refusals under a 64-descriptor limit on each engine. |
| **regex-reuse** | `TV_GC_STRESS=1 BUILD_DIR=…/bin python3 tests/tools/regex-reuse-check.py` | On macOS and Linux, build a temporary instrumented string plugin with the system engine and vendored TRE. Check both VM engines. Require 259 attempts, 258 successes, 258 releases and reclamation before exit under stress. |
| **ffi-ordinal** | `bash tests/tools/ffi-ordinal-check.sh` | The same gate for the two other positional plugins, `stdsocket` (`k_methods[]`) and `string` (`libstring_method_names[]`): extern-block order must equal the table's order, or a call lands on the wrong native function. |
| **atomic128-codegen** | `bash tests/tools/atomic128-codegen-check.sh` | The 128-bit atomic load and store on x86-64 compile to one 16-byte instruction each, with gcc and clang at `-mavx`, `-march=x86-64-v3` and `-march=native`; a split access tears the process state word. x86-64 only; skipped elsewhere. |
| **pid-headroom** | `TYPEC=… TYPEV=… [PIDS=1048576] bash tests/tools/pid-headroom.sh` | Appendix C: `PIDS` children blocked on one gate process, every handle still `Running`, then all released and awaited. The default count needs about 13 GB, so it is a tools-lane run, not CI; `PIDS` shrinks it. |

## Expected codegen errors

A single-file program that passes parsing and checking but must be rejected during
lowering can carry this exact first-line annotation:

```type-c
//@compile-error TCE09019 8
```

The final number is the exact positive source line reported by the diagnostic.
The code and line must match every emitted error, and matching records must account
for every codegen error. Repeated identical diagnostics are allowed. Missing locations,
internal errors, another code or line, checker rejection, image-build failure, successful
compilation, crashes and timeouts all fail the assertion. Malformed, misplaced, duplicate
or conflicting annotations fail too; they are not skipped.

Run one assertion with `typec-dev expect-compile-error file.tc`. It starts an isolated
compiler child, checks its compilation phase and exit status, and gives the child a
60-second deadline. It does not execute the resulting program.

The current annotation is restricted to one loaded source file because raw codegen
diagnostics do not identify source paths. For free-function overload errors the line
currently identifies the call inside the generic body; this does not assert the spec's
separate requirement to identify the call creating the instance. Diagnostics without
source lines cannot be asserted with this format.

- `e2e` counts these assertions separately from programs executed in the VM.
- `mt-check` verifies the assertion under serial and parallel codegen, separately from
  bytecode comparisons.
- `accepts-and-faults.sh` checks the assertion before its ordinary checker filter. A
  failed expectation is a hard failure, including under `--update`; it cannot become
  an accepted baseline entry.
- `stress/run.sh` reports `OK-COMPILE-REJECTED` or `COMPILE-EXPECTATION-FAIL` and skips
  ordinary compilation and VM execution for the assertion.

The ambiguous union-bound overload fixture exercises a real TCE09028 compiler rejection.
The harness self-check separately uses a controlled native child to test matching TCE09032
records, malformed expectations, phase/count mismatches, crashes, timeout cleanup and
other failures. That protocol test is **not** a source-language TCE09032 regression. No
legitimate checker-clean TCE09032 source-negative is currently pinned; a valid program's
codegen bug must not be turned into an expected rejection to fill that gap.

```sh
cmake --build build --target typec-dev typec_compile_error_child
python3 tests/tools/compile-error-self-check.py --typec-dev build/bin/typec-dev
```

The self-check includes a deliberate 60-second timeout. New compiler-negative fixtures
must express a required language rejection, independently of the harness protocol tests.

## Three rules

**An instrument that cannot do its job must exit non-zero.** Eight of these once reported success
while inspecting nothing — an empty glob, a moved tree, an unexported variable, a build failure
counted as a diagnosis. Each printed a green line. When you touch one, check it still reports a
non-zero count of whatever it counts.

**A guard must touch the thing it guards.** The `getError` test read the error *code* and never the
message, and stayed green for months beside a null-pointer bug in the message.

**Show a measurement can come out positive before trusting it negative.** The rule above is about
the instruments in this directory; this one is about the throwaway harness written to answer one
question, which does not error — it hands back the clear result. A `strings` that is not installed
matches nothing. A `Start-Process` whose `ExitCode` is never populated finds no failures. A build
that quietly ignored the flag is the same build measured twice. Run the case that must fail, or a
known-bad control, and see the harness say so; only then is a clean sweep worth reporting.
`gc-verify-sweep` is the worked example: its subject cannot move an exit code at all, so it
refuses a run in which no program actually ran rather than calling that clean.

Anything needing the other Type-C implementation is not a test and does not belong in this repository.
