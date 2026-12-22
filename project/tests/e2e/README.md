# e2e

One `.tc` program per file, compiled to bytecode and **run on the VM**. A program passes when it
exits with the code its annotation names.

```
//@exit 42      required — the expected exit code
//@interp       force the C interpreter, even in a build with DynASM
//@nogc         skip the GC-stress re-run (for behaviour the VM cannot survive under stress)
//@both         run on the C interpreter too: the exit code must agree
//@nulltrap     the program ends by a null dereference in generated code; an AddressSanitizer
                build does not convert that fault (hard-null mode), so there every run
                of the program uses the C interpreter
```

Every program is independent: no shared state, no ordering, no fixtures. A program that
does not finish within 60 seconds is killed — its whole process group, so nothing survives
— and reported as `TIMEOUT` (or `GC-TIMEOUT` on the stress re-run); the suite continues.

Read by four instruments, each asking a different question of the same programs — `typec dev e2e`
(does it produce the right answer), `typec dev mt-check` (is the bytecode byte-identical at 16
threads), `gcmap-audit` (does every allocating opcode have a GC-map entry), and
`refactor-identity` (did a refactor change the output).
