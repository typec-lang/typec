# lower

One program per row of the lowering tables. Nothing is compiled
to bytecode and nothing is run: each test compares the operations the lowering step writes for
`name.tc` with the text in `name.ops`, line for line.

```
typec-dev ops-test tests/lower            every program against its .ops file
typec-dev ops-test tests/lower update     write the .ops files from the current output
typec-dev ops tests/lower/name.tc         print the operations of one program
```

The run exits non-zero when a program differs from its file, has no file, does not type check,
has a form the lowering reports as unhandled, or fails the lowering's own check
(`tc_ops_verify`); and when the folder holds no program. After `update`, read the diff: the
expected text is correct only when it is what the row says.

## Names

| Prefix | Table | Rows |
|---|---|---|
| `e` | 3.1 expressions | `e01` to `e87`, in the order of the table |
| `s` | 3.2 statements | `s01` to `s22` |
| `d` | 3.3 declarations | `d01` to `d13` |
| `p` | 3.4 patterns | `p01` to `p07` |
| `b` | 3.5 built-in methods | `b01` to `b15` |
| `x` | forms the tables do not tell apart | a union bound, `copy()`, a captured `this`, generic instances, a destructuring global, an iterable through an interface |
| `t` | the type data, one program per kind | `t01` value types and table entries, `t02` the bodies that answer an interface call, `t03` the function types that fit a run, `t04` globals that hold a function body, `t05` masks of 64 bits |
| `y` | findings of a review, one program each | names of a match arm and of every other scope, a program the permission analysis refuses (`y03`: it is lowered), `impl` bodies per adopting class, uses of a generic body with concrete types, steps and stores through a bound, a union bound, `foreach` over a join and a bound in a namespace, slots cleared by `null`, attribute stores of `new`, unique body names, the marks an analysis reads (`y15`: a part that takes a const value, a `let const` attribute, the `mut` parameters of a `RUN` and a `RESUME`; `y16`: a built-in method on a static attribute, a callee whose type is a bounded type parameter) |

A row marked "—" has a program too: its node gives no operation.

Rows with no program, because no program that type checks holds the form: an assignment to a
captured name (`e37`), and the `ERROR` node kinds.

## The text

A program that imports the standard library prints only its own bodies. A program whose first line is `// ops: types` has
its type data after its bodies (`typec-dev ops name.tc types`).

## The whole corpus

`typec-dev ops-corpus tests stdlib benchmarks builtins` lowers every `.tc` file and every
project folder under those paths that type checks, and prints the number of bodies, operations
and unhandled forms. It must print `0 unhandled`.
