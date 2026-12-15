# unit

C suites over the parts of the compiler no `.tc` program can reach — the arena allocator, the
type interner, `module.json` parsing, method colouring, diagnostic explain — and instruction
selection's firing predicate (`test_isel`): which `const ; cmp` pairs the emitter fuses into one
`_RI` word and which it must refuse, read straight off the emitted words. The VM half of that
claim (fused ≡ unfused on both engines) is `src/vm/test/test_isel_equiv.c`.

`tc_unit.h` is the harness: a suite is a `void(void)` using `T_ASSERT` / `T_ASSERT_EQ_I` /
`T_ASSERT_EQ_S`, and `unit_main.c` lists them. A failed assertion names its `file:line` and keeps
going — one broken invariant should not hide the rest of the report.

`test_diag_table` holds `tc_diag_table.h` equal to Appendix A: it reads `$TYPEC_SPEC`, else the specification
beside the checkout, else the copy in `appendix-a.md`. Refresh that copy when the appendix changes.

Built as the `typec-unit` binary; run it directly, from anywhere. It needs no compiler binary,
no VM and no stdlib — it links the compiler library and calls the internals.

It writes nothing except in `test_manifest`, which cannot avoid it: `tc_manifest_load` walks the
real filesystem looking for a `module.json`, so there is nothing to test without one on disk.

Those fixtures go to `<build>/unit-scratch/manifest-<pid>/` — inside the build tree, so already
gitignored; pinned at compile time via `TC_UNIT_SCRATCH`, so never relative to the working
directory; per-pid, so concurrent runs cannot collide — and removed when the suite ends. The
relative-path cases move the working directory into the fixture (its root, `src/`, a sibling
folder, its parent) for a few calls and move it back, since a relative path such as
`src/main.tc` is read from there.

Note what this suite does **not** cover: it tests the manifest READER, its walk-up and the `TCE01010`
classification predicates, not project loading. `resolve_entry` — folder → `module.json` → entry
file, the path `typec <dir>` and `typec --check <dir>` take — is covered by
`tests/tools/project-check.sh`, which runs the real binary.
