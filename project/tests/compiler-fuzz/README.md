# compiler-fuzz

Generated, deliberately strange programs held to one rule. The programs do not need to mean
anything and are not kept: `e2e`, `checker` and `layered` hold the meaningful tests.

## The rule

For every generated program:

1. `typec-dev check` refuses it with TCE codes, none of them `TCE900`, or `typec -c` refuses it
   with an implementation limit only code generation checks (`TCE05038`, constant slots), **or**
2. `typec -c` compiles it with no `TCE900`, no `IR VALIDATION FAILED`, no error and no crash, and
   `typev` runs it with no fault, no uncaught exception and no hang;
3. the programs that compiled give byte-identical bytecode at 1 and N threads (`typec-dev mt-check`).

It finds the "checker says yes, the next stage breaks" defects, with no expected values. It does
not find wrong values or a wrong checker verdict on a program that still compiles; those need
hand-written tests.

## Run it

```sh
bash tests/compiler-fuzz/run.sh 1000                 # seeds 1..1000
SEED=5000 bash tests/compiler-fuzz/run.sh 1000       # seeds 5000..5999
bash tests/compiler-fuzz/run.sh --seeds tests/compiler-fuzz/seeds.txt
python3 tests/compiler-fuzz/gen.py 42 12             # print the program for seed 42, size 12
```

| variable | meaning | default |
|---|---|---|
| `SIZE` | one size for every program | `1 + seed % 24` |
| `BIN` | folder with `typec`, `typec-dev`, `typev` | `build/bin` |
| `OUT` | folder for the programs and `results.txt` | a new temporary folder |
| `PAR` | programs at once | number of cores |
| `TIMEOUT` | seconds for each check, compile and run | 20 |
| `ROUND` | `1` writes the first round's programs only (see below) | both rounds |

Needs Python 3 (standard library only) and `timeout` (coreutils; `gtimeout` works too).
About 7 minutes for 10,000 programs on a 14-core Mac. Exit 0 with no finding, 1 with
findings, 2 when it could not judge (missing binary, no `timeout`, mt-check printed nothing).

## What a finding looks like

One line per finding: class, seed, size, the program, the reason. The program is kept in `OUT`.

| class | meaning |
|---|---|
| `CHECK-INTERNAL` | the checker refused with `TCE900`, or with no TCE code |
| `CHECK-CRASH` | the checker died on a signal (`exit 139`) or did not finish (`exit 124`) |
| `NOCOMPILE` | checker clean, `typec -c` failed: `TCE900`, `IR VALIDATION FAILED` or any error |
| `COMPILE-CRASH` | `typec -c` died on a signal or did not finish |
| `FAULT` | memory fault, VM crash or stack overflow at run time |
| `TRAP` | an uncaught exception (generated programs never throw or force-unwrap) |
| `HANG` | the program did not end in time |
| `MT-DIFF` | bytecode differs between 1 and N threads |

Shrink the program by hand to a small repro, open a ticket with the repro and the seed, and
add the seed with its size to `seeds.txt` (`seed size  # what`). Fixed findings then go
into `checker` or `e2e` as normal tests. The first block of `seeds.txt` was found by the first
round alone: replay it with `ROUND=1`.

## The generator

`gen.py SEED SIZE` writes one program. The same seed and size always give the same program.
It builds typed expressions from a small model of the language: `int`, `uint`, `f64`, `bool`,
`string`, a string enum, an enum, a class with an operator, and around them generic structs,
generic classes, nullables, arrays, a generic variant, function types and generated classes.

Shapes: nested generics (up to 50 levels, built and taken apart again), generic functions
made by abstracting part of a type into `T`, nullable chains (`?.`, `??`, narrowing in a
`do`), union and operator constraints (`T: int | f64`, `T || (T + T) -> T`), overloads chosen
by argument kind and through a union-bound generic, string enum and enum matches, `match`
and `do` expressions, loops, tuple returns, nested functions used as values, classes with
two `init`s, calls in `init` and branches that assign, lambdas called directly and through
`apply`, generic methods.

The second round adds, between the first round's statements and drawing from its own random
stream (so `ROUND=1` gives the first round's program for the same seed):

- processes: `spawn` of functions and lambdas, `await`, `tryAwait`, `kill`, `getError`,
  `notify` with `exitOf`, `pid`, `process.pid()` and `process.yield()`, handles in arrays and
  awaited by another process, children still running when `main` returns;
- channels in one process (`send`, `trySend`, `recv`, `tryRecv`, both `select` forms with send
  and receive arms, endpoint views, `close`), channels between main and a child that closes
  them, `with ch.send` builders, inboxes whose receive end moves into a child;
- `shared spawn` with `when` statements and expressions, scalar captures, `close` and the
  owner's `.p.await()`;
- coroutines: `cfn` and `coro cfn` lambdas with 0 to 2 parameters, two-way `yield`, endless
  ones, `alive`, draining to the end, `foreach` over an instance, generic `cfn`;
- strings: `s[i]`, `s[-i]`, `s[i, j]`, methods, `#`, string unions, `foreach` over a string;
- permissions: `let const`, `mut` parameters, `const` views and arrays, struct copies by
  spread, arrays of references, an argument kept by `new`, `local` globals, functions and types;
- operators of a class (`+ - * [] []= [-] () ++ < #`), the same through interfaces, an interface
  join and a bounded generic, struct joins with an `@` override;
- line breaks (B.4): after `=` or a binary operator, before `.`, and a line starting with `(`
  or `++` that begins a new statement; destructuring with rests and struct literals with spreads.

One seed in four is in broken mode: a few sites are written wrong on purpose (unknown field,
valueless `do`, wrong literal type, bare generic name, missing return, extra argument,
non-exhaustive match, unassigned attribute, write to a captured variable; in the second round
also an unchecked result, a select expression without default, a heavy builder capture, an
inbox used after its move, a direct `cfn` call, `spawn` without a call, a `mut` spawned
parameter, writes through `let const` or a const view), so the refusal path is held to the
rule as well.

The generator avoids what is valid but fails at run time on purpose (no `throw`, no `!`, no
division, every indexed array is non-empty, no class built inside its own `init`), so every
fault is a finding. The same goes for waiting: a blocking `send` or `recv` happens only when
the generator knows a message or a buffer slot is there, or a child is on the other end and
closes it; coroutines are called no more often than they yield, a `when` expression never
follows `close`, and the owner is awaited only after `close`. Generated programs open no
sockets and start no system processes.
