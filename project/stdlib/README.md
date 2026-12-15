# Type-C Standard Library

The standard library for Type-C, written in Type-C. Whatever needs C sits behind an FFI
declaration in `_ffi/`.

This repo is the single copy of the library. It is consumed as a git submodule by the `typec`
compiler and by the Langium LSP, so both see the same code.

## Layout

```
module.json          the library manifest — name "std", target "library"
_validate.tc         the manifest entry: imports everything, so the whole
                     library is compiled as one unit
_ffi/                Type-C declarations of functions implemented in C
collections/         list, map, queue, set, stack — each in its own folder
concurrent/          message passing and channel helpers
fs/                  filesystem and path
net/                 sockets
subprocess/          spawning OS processes
testing/             assertions and test reporting
*.tc                 everything else, one file per module
```

## Terminology

**Module** — one `.tc` file. There is no separate declaration of what a module is; the file
is the module.

**Import path** — mirrors the path from this repo's root, with `std.` standing in for the root
and each dot a directory. The path names the file all the way down:

```
from std.io import println                      ->  io.tc
from std.fs.path import path                    ->  fs/path.tc
from std.collections.list.arraylist import *    ->  collections/list/arraylist.tc
```

**`index.tc`** — a directory's default module, used when the directory is imported by name.
Nothing here defines one yet, which is why a few modules repeat their directory: `std.net.net`,
`std.concurrent.concurrent`.

**FFI plugin** — a shared library the VM loads at runtime. `_ffi/` holds the Type-C side: an
`extern` block naming the plugin and declaring its functions. The block is the ABI contract —
declaration order is call order, so the two sides must agree.

```
extern io from "stdio" = {
    fn print_str(s: string) -> void
    ...
}
```

**Contract + default** — the shape most of the library takes. A concept is published as an
`interface`, and one or two `class` implementations ship alongside it. Functions here accept
the interface, so a caller's own type can be passed instead.
