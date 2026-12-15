# checker

Compiler-only checks: **nothing here is compiled to bytecode and nothing is run.** The VM is not
involved at all — every assertion is about what the checker SAYS.

One `.tc` file per rule, asserting **what the checker says** rather than what the program does.

```
/// @Error(TCE09005)    the next code line must report this error code
x = 1   //@Error(TCE09005)   …or the line it trails
/// @Warn(TCW09800)     likewise, at warning severity
/// @NoWarn             the target line must report no warning; @NoWarn(TCW30802): none with that code
//@Type(x): bool      the named binding must infer to this type
/// @NoError          documents a clean section (see "Unexpected errors")
```

**Matching is line-exact.** An annotation on a line of its own targets the next line that holds
code (comment and blank lines are skipped, so several annotations can stack above one line). An
annotation after code on the same line targets that line. The error must be reported **on the
target line**, with the named code; a bare `@Error` accepts any error code there.

**Unexpected errors fail the file.** In a file with at least one `@Error`, every error the checker
reports must sit on a line some `@Error` targets. So a `@NoError` function inside such a file is
really checked: an error there is reported as unexpected. Warnings without an annotation are
allowed, except on a line a `@NoWarn` targets: a warning there is counted as unexpected.

The errors of permissions and sharing (`TCE30002`, `TCE30004`, `TCE34009`, `TCE34015`, and
`TCE30001` for a method that answers a `pure` interface method) come from the analysis over
operations, which runs only on a program with no other error: a test that has both kinds of error
is two files, one for the type errors (`name-types.tc`) and one for the permissions
(`name-permissions.tc`). A line whose expectation that analysis does not meet carries the reason
after its annotation (`/// @NoError // not certain: …`). The indirect-write warning `TCW30802`
(spec §3.7) is given only where the analysis proves the overlap; a line where it cannot carries
`@NoWarn(TCW30802) // not established: …` with its own cause.
A write of what a parameter without `mut` gave is `TCE30002` by every route; a line that is refused
though its program is correct carries `@Error(TCE30002) // refused though correct: …`.

A file with no `@Error` is a **false-positive guard** — it must check with zero errors, forever, and
it is how a new rule is caught over-firing on valid code. Only the file's own errors count: an error
in a file it imports belongs to that file's own test.

An annotation is read anywhere in a line, comments included, one per line: a prose comment that
mentions `@Error` is an annotation.

Run with `typec-dev test tests/checker` (add any extra argument, e.g. `v`, to list every missing
and unexpected diagnostic). The run exits non-zero when any count is off. Also read by
`accepts-and-faults`.

## Self-test of the harness

`bash tests/tools/conform-self-check.sh` checks the matcher itself. Each folder under
`tests/tools/conform-self/` is one case, run alone with `typec-dev test <folder>`; its `expected`
file holds the summary it must give, `missing: N unexpected: M exit: E`. The script exits non-zero
when any case differs, and with 2 when it finds no `typec-dev` or no case.

| case | expected | what it pins |
|---|---|---|
| `wrong-line` | missing 1, unexpected 1, exit 1 | an `@Error` one line above its error |
| `extra-error` | missing 0, unexpected 1, exit 1 | an error no annotation claims |
| `noerror-mixed` | missing 0, unexpected 1, exit 1 | an error inside a `@NoError` function of a file with an `@Error` |
| `stacked` | 0, 0, exit 0 | annotations stacked above one line, with a comment and a blank line between them |
| `trailing` | 0, 0, exit 0 | an annotation after code targets its own line |
| `multiline-above` | missing 1, unexpected 1, exit 1 | an annotation above a multi-line statement does not reach an error on a continuation line |
| `multiline-trailing` | 0, 0, exit 0 | the same error, claimed by an annotation trailing the continuation line |
| `warn-and-error` | 0, 0, exit 0 | `@Warn` and `@Error` stacked on one line that reports both |
| `warnings-only` | 0, 0, exit 0 | a file with no annotation whose only diagnostic is a warning is clean |
| `nowarn-clean` | 0, 0, exit 0 | `@NoWarn` on a line with no warning, beside a warning on another line |
| `nowarn-violated` | missing 0, unexpected 1, exit 1 | a warning on a line `@NoWarn` targets |
| `imported-error` | 0, 0, exit 0 | an error in an imported file counts neither as unexpected nor as a false positive in the importing files |

The folder is outside `tests/checker`, so the corpus run does not read it.
