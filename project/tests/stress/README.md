# stress

~1,000 generated programs, each a **directory of several `.tc` files importing each other**:

```
programs/var_001_traffic_fsm/
    main.tc          the entry — must import from the program's own library files
    traffic.tc       a sibling module
```

That shape is the point. `e2e` is single hand-written files, `inline` never runs anything, and
`layered` is the reference's corpus — so multi-module compilation at scale is only exercised here:
import resolution, cross-module name binding, the merged namespace, and whole-program layout.

Like the other corpora, the assertion lives in the file — on the **first line of `main.tc`**:

```
//@check-error     this program MUST be rejected; compiling it cleanly is a failure
<anything else>    this program must compile, run, and exit 0
```

So the summary has two passing outcomes:

| | count | |
|---|---|---|
| `OK` | 971 | compiled, ran, exited 0 |
| `OK-REJECTED` | 43 | marked `//@check-error` and duly rejected |
| `ACCEPTS-INVALID` | — | marked `//@check-error` and compiled anyway — a failure |

It is green today and is a regression net rather than an active bug-finder. Run it after any
change to what the compiler accepts.

```
bash tests/stress/run.sh              # the full sweep
bash tests/stress/run.sh <substring>  # a filtered run, written to results-filtered.tsv
```

`results/` is generated and gitignored.
