<p align="center"><img src="favicon.webp" alt="Type-C logo" width="128"></p>

# Type-C

Type-C is a programming language. This repository holds the Type-C compiler, the Type-V virtual
machine and their tests. The [standard library](https://github.com/typec-lang/stdlib)
is a Git submodule pinned to the version used by the compiler.

## Build

You need Git, CMake and a C11 compiler. From the repository root, initialize the
standard library before building. Run the first command again when the pin changes.

```sh
git submodule update --init -- project/stdlib
cmake -S project -B project/build -DCMAKE_BUILD_TYPE=Release
cmake --build project/build -j
```

The binaries are in `project/build/bin` (`typec`, `typev`).

## Tests

See `project/tests/README.md`.

## License

The Type-C compiler and the Type-V virtual machine are free and open source under the GNU Lesser
General Public License v2.1 or later (LGPL-2.1-or-later). The standard library (`project/stdlib`)
has an extra exception: programs compiled with it can be distributed under any terms. See
`LICENSE`.

Libraries under `project/src/vm/vendor` and `project/src/vm/dynasm` keep their own licenses.
