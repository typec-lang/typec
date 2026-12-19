# race-hunter

Looks for data races that the analysis over operations accepts. It makes small Type-C programs
from the race tests, asks the analysis, and runs every program it accepts under the sharing
sanitizer. A `SHARE-RACE` in an accepted
program is a bug of the analysis.

Use a VM built with `-DTV_TESTING=ON`. The hunter checks for `share-san=available`
with `typev --diagnostics` before making any programs.

```sh
python3 tests/tools/race-hunter/hunter.py --bin build-testing/bin --minutes 60 --out /some/scratch/hunt
```

| Option | Default | Meaning |
|---|---|---|
| `--minutes` | required | the time budget |
| `--out` | `./race-hunt` | the folder for `report.json`, `races/`, `hints/` and `crashes/` |
| `--bin` | `build/bin` of this project | where `typec-dev` and `typev` are; a copy keeps a hunt apart from rebuilds |
| `--runs` | 4 | sanitizer runs of each accepted program |
| `--refused-runs` | 1 | sanitizer runs of each refused program |
| `--timeout` | 20 | seconds for one run |
| `--jobs` | 4 | programs handled at once |
| `--seed` | 1 | the random seed |
| `--keep-hints` | 200 | how many refused programs that never hit are kept |
| `--seeds` | none | more folders of seed programs, added to `tests/an/races` |

`TYPEC_STDLIB` is set to this project's `stdlib` when it is not set, so binaries copied elsewhere
find the standard library.

## The generator

The seeds are the programs of `tests/an/races` (and of `--seeds`) that use `spawn`, `shared`,
`when`, `coro`, `cfn` or `awaitAll`. A program is a seed with one to three changes, each picked at
random:

| Change | What it does |
|---|---|
| `swap` | swaps two statements next to each other in a body |
| `lambda` | wraps a statement in a lambda that is called at once: `(fn() -> void { s })()` |
| `helper` | moves a statement into a lambda given to a new helper that calls it |
| `loop` | puts a statement into `foreach i in 0, 2 { s }` |
| `store` | after `let x = e`, keeps `x` in a new array (`[x]`) or struct (`{ v: x }`) and reads it back there everywhere below |
| `handle` | passes a handle that is awaited through a generic helper that gives it back |
| `fnvalue` | calls a named function through a function value: `let f = g` before the statement, `f(…)` in it |
| `twice` | repeats a statement that spawns |

A statement is a line of a body, or a block that starts on a line of the body and ends where its
braces close. `let`, `return`, `yield`, `break`, `continue` and assignments to a local are not
wrapped. The changes are made on the text, so many programs do not type check: those are dropped
and counted. Programs already made are dropped too.

## The runner

For each program:

1. `typec-dev an <file>`: a program that is not lowered did not type check (`not_typed`). A
   program with a `TCE` line is refused, otherwise it is accepted.
2. `typec-dev compile-an <file> <out.tvbc>`: the bytecode, without the errors of the present
   permission and sharing analysis, since it may refuse what the new one accepts; a type error
   stops it. A program
   that still does not compile is counted as `not_compiled` when it was accepted.
3. `typev <out.tvbc>` with `TV_SHARE_SAN=1`, `--runs` times for an accepted program and
   `--refused-runs` times for a refused one. The runs go through four plans in turn: default
   workers, one worker, two workers with a 20 ms late end (`TV_SHARE_SAN_DELAY_MS`), four
   workers with the same.

## The report

A line every minute, then `FINAL` and one `RACE` line for each race found:

| Count | Meaning |
|---|---|
| `made` | new programs made |
| `duplicate` | programs made before, dropped |
| `not_typed` | programs that did not type check, dropped |
| `accepted`, `refused` | the verdict of the analysis over operations |
| `not_compiled` | accepted programs that `compile-an` could not compile |
| `runs`, `timeouts` | sanitizer runs, and runs stopped at `--timeout` |
| `crashes` | runs that ended by a signal: the program is in `crashes/` with the signal and the plan on top; a fault of the VM, whatever the analysis said |
| `races` | accepted programs with a `SHARE-RACE`: each is in `races/`, with the line, the seed and the changes on top |
| `refused_hit` | refused programs with a `SHARE-RACE`: the refusal was right |
| `refused_never_hit` | refused programs with no `SHARE-RACE` in their runs: precision hints, the first `--keep-hints` kept in `hints/` |

`report.json` holds the counts and the races. The exit code is 1 when a race was found,
2 when the VM cannot confirm sanitizer support, no seed exists or no program ran,
and 0 otherwise.

A refused program that never hit is not a false refusal by itself: the sanitizer sees only the
writes a run makes, so a race that needs another schedule, or a write that never happens, leaves
no trace. Read it as a place to look.
