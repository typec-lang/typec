# runfirst

Corpus gates for the run-first compile pipeline — the compiler builds the VM-ready
`tv_loaded_program` directly, the VM runs it with no serialize/deserialize round trip, and
`.tvbc` is an on-demand serialization of that structure.

| | |
|---|---|
| `roundtrip.sh` | For every program, `typec <file>` (compile-and-run, direct structure handoff), `typec -c` + `typev` (serialize then load+run), and the expected exit must all agree — both VM engines. Catches any divergence between the directly-built structure and the serialize/load path. `TYPEC`/`TYPEV` required; `LAYERED=<corpus>` opt-in for the full set. |
| `serialize-idempotence.sh` | For every program, `typec -c` produces a `.tvbc`, then `typec-dev reserialize` loads it and serializes the loaded structure straight back out; the two byte streams must be identical. Proves the serializer is the exact inverse of the loader for every construct kind — structs, classes, methods, coroutines, nullable/BNT, 64-bit constants, GC maps, and FFI. `TYPEC`/`TYPECDEV` required; `LAYERED=<corpus>` opt-in. |

These read the corpora in `../e2e` and (opt-in) `../layered`; they own no test data.
