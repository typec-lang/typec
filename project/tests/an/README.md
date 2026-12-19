# an

Programs for the analysis over operations:
stage A, permissions inside one process, and stage B, sharing with other processes. `an-test`
compiles nothing to bytecode and runs nothing; the sanitizer tests of `races/` run (*Race
programs*).

The annotations are those of `tests/checker` (`/// @Error(code)`, `/// @NoError`), matched
line-exact by the same runner. The difference is who reports: each program is type-checked,
lowered to operations, and judged by the analysis alone. The diagnostics of the type checker are
not matched here. `tests/checker` holds the same codes as the compiler gives them, with the type
rules.

```
typec-dev an-test tests/an          every program against its annotations
typec-dev an-test tests/an v        list every missing and unexpected diagnostic
typec-dev an tests/an/name.tc       print what the analysis reports for one program
typec-dev an tests/an/name.tc facts print the facts of every body
```

A program must type check apart from the rules this analysis decides, or it is not lowered: the
runner then matches the checker's own records and the file fails.

## Names

| Prefix | Holds |
|---|---|
| `r21` to `r28`, `r212` | one file per rule of section 2 that stage A implements (NEW, COPY, READ, WRITE, STORE, CALL, MAKEFN, RUN, PUBLISH): at least one refused and one accepted program each |
| `d04`, `d07`, `d09`, `d10`, `d13`, `d14`, `d15` | one file per decision in force of section 6 |
| `p-…` | one finding each: captures that hold a parameter, needs of a pure method, each limit, storage the body filled, a parameter kept in a new object, one diagnostic for one refused store, code after a `return`; copies of parts at depth and on two paths, a const value kept through a callback, runs of function values deep below a parameter, globals that may hold several functions or one in a field, the results under each limit, a grouped `mut` bit, an iterator that makes new objects, rings of recursive functions, a write through a callback's result, a pure event bus |
| `t-…` | rules that read the type data of the lowering: the classes that fit an interface, the type of an unknown result, possible targets by function type, the publish of a function value whose writes are not known, read-only pointer handles, a const value that holds no object, a function held by a global, a const function value of unknown body, `foreach` over an iterable, masks of 64 bits |
| `s24` to `s213` | one file per rule of section 2 that stage B implements (the shared checks of WRITE, STORE, CALL step 5 and the sharing needs, RUN, SPAWN, AWAIT, AWAITALL, coroutines, PUBLISH, OWNER, SEND): refused and accepted programs |
| `d05-d08-sharing` | decisions 5, 6, 7 and 8 for sharing |
| `races/` | race programs, refused when the race is certain and otherwise sanitizer tests, and safe programs, each accepted unless a named rule refuses it (*Race programs* below) |
| `accepted-ordinary` | a program with no diagnostic: the false-positive guard |

`d13` covers const array arguments for parameters without `mut`, including the refusal when
an element would escape into mutable-reference storage. Slices, spreads and literals of const
values also fit an unmarked formal with the same underlying element type; the checker cases
`const-elements-unmarked.tc` and `const-elements-kept.tc` cover those call and retention rules.

## Race programs

`races/` holds programs that start processes. In each group, a name with `-safe-` is a safe
program, `-n-` the safe neighbour of the race of the same name, `-perf-` a chain or a group that
measures time, and `-run` a race written to show the race when it runs under the sharing sanitizer.

| Prefix | Holds |
|---|---|
| `t623-` | a function value or a helper that writes data a child reads, five forms, with their controls |
| `t617r-`, `t617r2-` | writes through parameters, captures, helpers and function values while a child runs, and safe programs of the same shapes |
| `r121-` | data races through coroutine instances, functions that make function values or iterables, a lambda that gives a lambda or spawns over its parameter, and an owner's `when` holder, each with a `-safe` neighbour |
| `t630er-` | children, awaits, helpers and function values near a process, with safe programs and neighbours |
| `lim-` | a body that reaches the object limit and a recursive group that does not settle, each giving shared data, with a neighbour that writes other data; a limit gives no error |
| `t630gr-` | coroutine instances and what they keep, results of runs, owner processes, loop rounds and limits; the neighbour of the nesting race `t630gr-co-nest11` is a chain under the limit, `t630gr-n-co-nest10` |
| `t630g-` | a function value that keeps and spawns, or a parameter's function value, given to a class method declared without a body (`open`: an empty body, which runs neither) or run by a parameter (`local`), and a made object around a run's result |
| `t630hr-` | the arguments of a run in a need, a child's run of a function value from outside, an owner's payload kept by a handle across a loop round, the needs of a body in the owner; the neighbours of `t630hr-d5-local` and `t630hr-e1-need-run-args` are `t630hr-safe-s3-child-reads-fn` and `t630hr-safe-s2-callee-disjoint`; `t630hr-c1r2` is also refused by the parameter rule |
| `t630h-` | one race for each limit and form combined with a process: nesting, depth of reads, loop rounds, a union bound, a static attribute, an interface method answered by a class method declared without a body, each with a spawn, a coroutine and an owner |
| `t630ir-` | a nested function or `cfn` that calls itself by its own name with its arguments swapped, the needs of a function value run by code that is not seen, an await of a handle read from an array that one spawn filled in two rounds |
| `t630i-` | a function value run inside its own run with other arguments, the result of an older child of a spawn, handles read from storage after the spawn ran again |
| `t630jr-` | an owner's payload reaching a process, an owner that writes a frozen final value, a run of a payload's function value in a helper's `when`, a parameter given to a child in a loop round, a global as an owner's value |
| `t630j-` | an array of an earlier round not awaited, an array that escapes, and an owner that writes its own value after `s.p` was read (accepted) |
| `t630kr-` | a frozen final value written by another owner, and data another process can read that enters an owner's data, refused where the owner then certainly writes it: a result another child reads, a function value, a helper, a child, an argument of the `shared spawn` moved inside the payload, another owner's frozen value, a captured handle whose result the parent can still read, a handle given back whose result is the payload, an owner value read through a handle of unknown content |
| `t630lr-` | a function value or coroutine instance stored into an owner's data by a body walked after the body that runs it, judged where it is stored; the owner's payload as an argument of a run of a function value from outside; a handle made by a callee in a loop that stands for two owners; nested `when` bodies of two parameter handles, a captured shared handle having no result (`-safe-`) |
| `t630mr-` | an owner whose initializer gives back another owner's frozen value, written by the new owner (the skip of the owner's own frozen value holds only for the handle whose `.p` was read); a function value received from a channel or an inbox, or read out of a received struct, run on shared data |
| `t630or-` | an operator under a constraint whose chosen type's operator spawns or runs a callback that writes shared data, called through a generic body with no checked copy: a namespace path, a nested generic function, a static method through a generic class name, a method of an `impl` on a generic class, a unary operator of a prototype on a generic struct (decision 10, refused at the call that chooses the type); a global or static owner whose initializer starts a reader of the owner's value, also in a field of a global, or of what a callback of that value writes (the initializer's record never ends); an owner of a global writing another global owner's frozen value; and the safe forms: a pure operator, a nested generic used with numbers, an initializer whose reader reads other data, a callback with no reader, a watcher given `s.p` of a static or a local owner while the owner writes its own value |
| `t630qr-` | an initializer that starts a reader of an owner's value, and a body that meets that value without reading the global: through a helper, a function value, a coroutine yield or parameter, a static method, a capture, a parameter that holds a global struct, a global that holds another global's handle in a field, an element or a chain of globals, a part of another global, and a child's result; the neighbours (`-n-`) start a reader of other data. The safe forms (`-safe-`) write an owner's value held three, four and five fields deep in a global (an owner's value is no global's own data) |
| `t633-` | a write of what a function value of a capture gave back, inside a lambda that runs a callback; a writer and a spawner run through a lambda in either order; a callback that writes and then spawns, run in a loop. A program that returns a const global through a result that is not const is not here: it is a type error (`TCE30004`), and `typec-dev compile-an` stops on it as the compiler does |
| `t630tr-` | a part of an argument that a callee's run of a function value fills before the callee writes it (`b01` a field, `b02` an element, `b04` a coroutine, `b07` the result, `m1` a helper that configures a table), a box the callee made itself and gave to such a run, in the parent (`b08`) and in a child (`b03`), a write through the result of code that is not known (`c03` a union bound, `c04` a global function value, `c06` the same in a child), and a deep write of an interface's `mut` argument below its first level (`d1`); each with its `-n-` neighbour. The safe forms (`-safe-`): a watcher given `s.p` by its own owner's `when` body, and helpers that spawn a function-value parameter and await it, alone or with `process.awaitAll` (an `int` result holds no object). The `-perf-` programs are chains of function values that run the one before three times, applied and asked for their effects |
| `t636r-` | programs of a review, each run six times with no `SHARE-RACE`: polling a child with `tryAwait` and waiting for a `notify` message before a write, a const global, a static attribute and another owner's frozen final value held by the owner's data and given to a process, an owner that keeps data a running child reads and does not write it; and the refused `t636r-k02-owner-keeps-then-spawn`, a `when` body that keeps a job in the owner's data and then spawns a reader of it (`TCE34015`) |

The analysis reports a sharing error only when it is certain. Every `/// @Error` of a race
program is such an error. A race program it does not refuse for certain is a **sanitizer test**:
its first line says what the sharing sanitizer shows when it runs.

| First line | Means |
|---|---|
| `// @Sanitizer(SHARE-RACE)` | compiled with `typec-dev compile-an` and run with `TV_SHARE_SAN=1`, it ends with `SHARE-RACE` (exit code 72) |
| `// @Sanitizer(none: reason)` | a race the sanitizer cannot show, with the reason; also programs that are no race once errors are only certain |

Use a VM built with `-DTV_TESTING=ON`. The runner checks for `share-san=available`
with `typev --diagnostics` before compiling any program.

```sh
BIN=build-testing/bin bash tests/tools/sanitizer-tests.sh
BIN=build-testing/bin bash tests/tools/sanitizer-tests.sh -all tests/an/races
```

The first command runs marked programs. The second runs every program and prints
what each gave.

The runner tries each program with the default workers, one worker, two and four, and the
sanitizer delay at 0 and 20 ms (`TV_SHARE_SAN_DELAY_MS`), up to three times through that list,
until one run ends with `SHARE-RACE`: some races show in a third of the runs only. A
marked program that never does, or does not compile, fails the run. Refused programs that show
their race carry the mark too.

The reasons of `none`:

| Reason | Programs |
|---|---|
| not a race at run time: the program awaits what it shares, or no other process reads the data | `t623-control-2-disjoint`, `t630er-e7`, `t630er-e9`, `t630j-aw2`, `t630jr-j5b-parallelmap`, `t630kr-a4-frozen-enters`, `t630kr-a5-handle-to-owner`, `t630kr-k9-reader-awaited` |
| the race needs a timing the sanitizer does not make: the other process ends or has not read the data when the write runs | `t617r2-j3`, `t630er-e6`, `t630er-h1`, `t630er-h2`, `t630er-h3`, `t630er-o1`, `t630er-o1b`, `t630er-o2`, `t630er-o3`, `t630i-h2`, `t630kr-a1-helper-moves-arg`, `t630kr-a2-direct-moves-arg`, `t630kr-a8-helper-puts-result`, `t630kr-a9-child-puts-result`, `t630kr-k10-fnvalue-writer`, `t630kr-k12-giveback-after`, `t630kr-k12b-giveback-nostore`, `t630kr-k13-poster-reads`, `t630kr-k9-early-writer`, `t630lr-o23-own-final-loop`, `t630lr-o27-own-final-loop-keeps` |
| the racing code does not run: a condition is false, or nothing calls it | `t630er-w7`, `t630er-x3`, `t630g-open-iface`, `t630g-open-keep`, `t630h-iface-coro`, `t630h-iface-spawn`, `t630kr-k14-blob-chain`, `t630tr-d1-deep-write-depth` |

Refused programs the sanitizer does not show, certain by reading: `t630er-e2` and `t630er-e4` (a
child that is never awaited reads the array the parent then writes; it ends at once, before the
write), `t630er-w7` (a write of an owner's final value after `tryAwait` found it ended; the owner is
never closed, so the write does not run), and the payload rule (`TCE34015`, spec §3.10.4: a `when`
body gives part of the owner's payload to a process) in `t630h-iface-owner`,
`t636r-k02-owner-keeps-then-spawn` and the neighbours `t630gr-n-ow-spawn-two-bodies`,
`t630gr-n-ow-helper-body`, `t630gr-n-ow-when-expr-handle`, `t630hr-n-i1-owner-need` and
`t630hr-n-i2-owner-direct`. `t630ir-safe-s25-child-owns-coro` is
refused (a child that resumes a coroutine instance writes it) and the sanitizer shows
that race.

## The whole corpus

`typec-dev an-corpus tests/checker tests/e2e stdlib benchmarks builtins tests/layered` lowers and
judges every program with no other error and prints the totals, the time and the counters of the
limits.
