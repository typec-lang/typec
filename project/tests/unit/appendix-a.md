# Appendix A: Diagnostics

Every error and warning a conforming implementation reports carries a code. Each code
belongs to exactly one rule of this specification, named in brackets where the rule is
stated.

A code is `TCE` for an error or `TCW` for a warning, followed by five digits: two for the
area, one per section of this specification, and three for the rule within it. Errors take
`001` to `799` and warnings `800` to `999`, so no two diagnostics share a number.
Codes `TCW05800` through `TCW05849` are reserved for function declaration style
warnings. A style warning leaves the meaning and validity of the program unchanged.

A diagnostic about a member of a declaration is placed at that member. A duplicate is
reported at the later declaration; the message may name the earlier one.

Each rule a program breaks is reported once, at its place. Two different rules broken by
one expression are two diagnostics: `p += 1` on a nullable parameter `p` that is not `mut`
is a permission error and a nullable-operand error. The same violation is not reported
twice.

A diagnostic that only follows from another is not reported. When an argument of a call is
an overloaded name that no context selects, and the call fails for that reason, the
ambiguity is reported [`call.ambiguous`] and no [`call.no-matching-overload`] is added for
the call. A mismatch that follows only from an error type (2.3) is not reported. An error
that does not depend on the first one is reported as usual.

The permission and sharing analysis (3.7, 3.10.2) judges a whole checked module, so its
diagnostics are given only for a module that has no other error; they appear once the
other errors are fixed. A write or a store that the types alone refuse, such as an
assignment through a `const` reference, is reported as usual.

| Area | Section |
|---|---|
| `01` | 2.1 Imports |
| `02` | 2.2 Namespace declarations |
| `03` | 2.3 Type declarations |
| `04` | 2.4 Global variables |
| `05` | 2.5 Function declarations |
| `06` | 2.6 Generics |
| `07` | 2.7 Extern declarations |
| `08` | 2.8 Struct prototypes |
| `09` | 2.9 Expressions |
| `10` | 2.9.9–2.9.11 Literals |
| `11` | 2.11 Patterns |
| `12` | Appendix B Lexical structure |
| `30` | 3 Type system |
| `31` | 3.1.11 Structs |
| `32` | 3.1.13 Enums |
| `33` | 3.1.17 Classes |
| `34` | 3.10 Concurrency |

## A.1 Imports

| Code | Rule | Meaning |
|---|---|---|
| `TCE01001` | `import.unknown-module` | No module matches an import path |
| `TCE01002` | `import.unknown-name` | An imported name is not declared by its module |
| `TCE01003` | `import.local-name` | An imported name is declared `local` in its module |
| `TCE01004` | `import.duplicate-name` | Two imports bind the same name |
| `TCE01005` | `import.shadowed` | A module declares a name it also imports |
| `TCE01006` | `import.self` | A module imports from itself |
| `TCE01007` | `import.index-named` | An import path names a folder's `index` module explicitly |
| `TCE01008` | `import.ambiguous-module` | A folder holds both `<name>.tc` and `<name>/index.tc` |
| `TCE01009` | `import.undeclared-dependency` | An import names a package not declared in `module.json` |
| `TCE01010` | `import.test-dependency` | A source file imports a package declared only under `testDependencies` |
| `TCE01011` | `module.reserved-std` | A project module, folder or package scope is named `std` |
| `TCE01012` | `import.ambiguous-path` | An import path names different modules at two lookup places |
| `TCW01800` | `import.unused` | An imported name is never used |

## A.2 Namespace declarations

| Code | Rule | Meaning |
|---|---|---|
| `TCE02001` | `decl.duplicate-name` | Two declarations in one scope share a name, other than overloads |
| `TCE02002` | `namespace.not-a-value` | A namespace or extern declaration is used as a value |
| `TCE02003` | `decl.used-before-declaration` | A local variable or nested function is used before its declaration, or a variable in its own initializer |

## A.3 Type declarations

| Code | Rule | Meaning |
|---|---|---|
| `TCE03001` | `type.lowercase-name` | A class or interface name does not start with an uppercase letter |
| `TCE03002` | `type.infinite` | A type has no way to build a first value: each value would need one already |
| `TCE03003` | `type.alias-cycle` | A type declaration's definition comes back to its own name |
| `TCE03004` | `type.argument-count` | A generic type is written without one type argument per type parameter |
| `TCE03005` | `type.not-generic` | Type arguments are given to something that is not a generic type or function |
| `TCE03006` | `type.not-a-type` | A name that is not a type stands where a type is expected |
| `TCE03007` | `type.arbitrary-union` | An arbitrary value union is used outside the permitted string-union or bound contexts |
| `TCE03008` | `type.self-outside` | Self is used outside a class, interface or implementation |
| `TCE03009` | `type.nullable-void` | `void?` is written; `void` has no value, so it cannot be nullable |

## A.4 Global variables

| Code | Rule | Meaning |
|---|---|---|
| `TCE04001` | `global.not-const` | A global or namespace variable is not declared `let const` |
| `TCE04002` | `global.initializer-cycle` | A global's initializer depends on itself, directly or through other globals |
| `TCE04004` | `global.used-before-declaration` | An initializer reads a global of its module declared further down |
| `TCE04005` | `variable.missing-initializer` | A variable has no initializer |
| `TCE04006` | `variable.mixed-const` | A declaration of several names declares some `const` and some not |
| `TCE04007` | `destructure.misplaced-spread` | A spread in a destructuring is not last, or appears twice |
| `TCE04008` | `destructure.wrong-kind` | A destructuring takes apart a value of the wrong kind, or a nullable one |
| `TCW04800` | `variable.unused` | A local variable is never read |

Diagnostic codes `TCE04003` and `TCE04009` are reserved.

## A.5 Function declarations

| Code | Rule | Meaning |
|---|---|---|
| `TCE05001` | `function.duplicate-overload` | Two functions in one scope have the same name and parameter types |
| `TCE05002` | `function.no-common-result-type` | A function's returned or yielded values have no common type |
| `TCE05003` | `function.untyped-parameter` | A parameter has no type and the context gives none |
| `TCE05004` | `function.ambiguous-overload` | No call could tell two overloads apart |
| `TCE05005` | `function.generic-overload` | A generic function is overloaded |
| `TCE05006` | `function.duplicate-parameter` | Two parameters of one function share a name |
| `TCE05007` | `function.required-after-default` | A parameter without a default follows one with a default |
| `TCE05008` | `function.default-type-mismatch` | A default value does not fit its parameter's type |
| `TCE05009` | `function.default-references-local` | A default value refers to a parameter, a local variable or `this` |
| `TCE05010` | `function.missing-return` | A path through a function ends without returning a value |
| `TCE05011` | `coroutine.direct-call` | A coroutine function is called directly |
| `TCE05012` | `coroutine.yield-outside` | `yield` appears outside a coroutine |
| `TCE05013` | `main.invalid-result-type` | `main`'s result type is not `int`, `uint` or `void` |
| `TCE05014` | `main.duplicate` | A module declares more than one `main` |
| `TCE05015` | `main.invalid-parameters` | `main` takes parameters other than one `string[]` |
| `TCE05016` | `function.interface-default` | An interface method header declares a default value |
| `TCE05017` | `function.recursive-result-type` | A function that calls itself does not declare its result type |
| `TCE05018` | `tuple.misplaced-type` | A tuple type is used as ordinary storage rather than a function result or inferred multi-input yield result |
| `TCE05019` | `tuple.arity` | A tuple destructuring does not have one name per element |
| `TCE05020` | `tuple.not-destructured` | A tuple-producing call or multi-input yield is used without immediate destructuring |
| `TCE05021` | `tuple.nested` | A tuple type or value has a tuple element |
| `TCE05022` | `tuple.misplaced-value` | A tuple value appears outside a function's tail position |
| `TCE05023` | `function.missing-return-value` | A bare `return` in a function whose result type is not `void` |
| `TCE05024` | `coroutine.not-a-coroutine` | `coro` is applied to a regular function |
| `TCE05025` | `coroutine.missing-yield-value` | A bare `yield` in a coroutine whose result type is not `void` |
| `TCE05026` | `function.guard-unknown-parameter` | A type guard names something other than one of its function's parameters |
| `TCE05027` | `function.guard-not-narrowing` | A type guard's type is not assignable to its parameter's type |
| `TCE05028` | `function.captured-assignment` | A lambda or nested function assigns a variable of a function around it |
| `TCE05029` | `coroutine.no-yield` | A coroutine function's body has no `yield` |
| `TCE05030` | `coroutine.missing-return` | A path reaches the end of a coroutine's body without `return` |
| `TCE05031` | `function.never-returns` | A never function returns normally or can fall through |
| `TCE05032` | `function.rest-shape` | A rest group is empty, repeated or malformed |
| `TCE05033` | `function.rest-default` | A rest declaration has a default on a prefix/suffix parameter or group component |
| `TCE05034` | `function.rest-overload` | A rest declaration shares an overload name with another declaration |
| `TCE05035` | `function.rest-context` | A rest declaration occurs in a forbidden callable context or is used as a function value |
| `TCE05036` | `function.rest-spread` | A call attempts unsupported rest spreading or group forwarding |
| `TCE05037` | `function.incomplete-result-type` | A const-only result annotation appears where no body is available for inference |
| `TCE05038` | `function.constant-limit` | A function needs more constant slots than the implementation supports (Appendix C); reported at code emission, an editor need not reproduce it |
| `TCE05039` | `main.missing` | A program is built or run from an entry file that declares no `main`; reported when the program is built, an editor need not reproduce it |
| `TCW05800` | `style.flow-mark` | A flow mark follows a parameter name. Move it before the name or remove the redundant trailing mark |

## A.6 Generics

| Code | Rule | Meaning |
|---|---|---|
| `TCE06001` | `generic.duplicate-parameter` | Two type parameters of one declaration share a name |
| `TCE06002` | `generic.bound-not-satisfied` | A type argument does not satisfy its bound |
| `TCE06003` | `generic.missing-operator-constraint` | An operator is applied to a type parameter that does not declare it |
| `TCE06004` | `generic.operator-not-satisfied` | A type argument does not support an operator its constraint declares |
| `TCE06005` | `generic.argument-count` | An explicit type-argument list does not give one type per type parameter |
| `TCE06006` | `generic.unused-parameter` | A type parameter is not used: by a function's parameter or result types, or by a type's definition |
| `TCE06007` | `generic.cannot-infer` | A call leaves a type argument that neither its arguments nor its context determine |
| `TCE06008` | `generic.expanding-instantiation` | A generic function calls itself with type arguments that grow at each call |
| `TCE06009` | `generic.bound-cycle` | Type parameters' bounds refer to each other in a cycle |
| `TCE06010` | `generic.shadowed-type-name` | A type parameter hides a type name visible from an enclosing scope |
| `TCE06011` | `generic.parameter-limit` | A declaration has more type parameters than the implementation supports; the limit is the implementation's, not the language's |

## A.7 Extern declarations

| Code | Rule | Meaning |
|---|---|---|
| `TCE07001` | `extern.parameter-type` | An extern function's parameter has a type with no native representation |
| `TCE07002` | `extern.result-type` | An extern function's result has a type with no native representation |
| `TCE07003` | `extern.nullable-basic` | An extern function's parameter or result is a nullable basic type |
| `TCE07004` | `extern.missing-result-type` | An extern function does not declare its result type |
| `TCE07005` | `extern.default-value` | An extern function's parameter has a default value |

## A.8 Struct prototypes

| Code | Rule | Meaning |
|---|---|---|
| `TCE08001` | `prototype.not-a-struct` | A prototype targets a type that is not a struct |
| `TCE08002` | `prototype.duplicate` | A type name has more than one prototype |
| `TCE08003` | `prototype.generic` | A prototype declares type parameters of its own |
| `TCE08004` | `prototype.duplicate-method` | Two methods of one prototype share a name |
| `TCE08005` | `prototype.static-method` | A prototype declares a static method |
| `TCE08006` | `prototype.method-shadows-field` | A prototype method has the name of a field of its struct |
| `TCE08007` | `prototype.override` | A prototype method is declared `override` |

## A.9 Expressions

| Code | Rule | Meaning |
|---|---|---|
| `TCE09001` | `expr.mixed-coalesce` | `??` is mixed with `&&` or `\|\|` without parentheses |
| `TCE09002` | `expr.void-value` | The result of a `void` expression is used as a value |
| `TCE09003` | `expr.mixed-numeric-operands` | An operator's numeric operands have different types |
| `TCE09004` | `expr.bad-concatenation` | A string is joined with `+` to a value that has no text form |
| `TCE09005` | `expr.number-condition` | A number or an enum is used as a condition |
| `TCE09006` | `expr.nullable-basic-condition` | A nullable basic value, or a nullable type parameter, is used as a condition |
| `TCE09007` | `expr.bitwise-float` | A bitwise operator has a floating-point operand |
| `TCE09008` | `expr.incompatible-comparison` | `==` or `!=` compares values of unrelated types |
| `TCE09009` | `expr.brace-after-arrow` | A value after `=>`, or after an `if` expression's `else`, starts with `{` |
| `TCE09010` | `expr.no-common-type` | Two values that are combined into one have no common type |
| `TCE09011` | `member.unknown` | A member that does not exist is accessed |
| `TCE09012` | `member.instance-through-type` | An instance member is reached through a type's name |
| `TCE09013` | `member.method-value` | A method is used as a value instead of being called |
| `TCE09014` | `member.nullable-receiver` | `.` is used on a value that may be null |
| `TCE09015` | `member.static-through-value` | A static member is reached through an instance |
| `TCE09016` | `index.not-uint` | A built-in index is not a `uint`, or a reverse marker `-i` appears inside a slice `s[i, j]` (a slice takes two forward positions) |
| `TCE09017` | `index.too-many` | An index gives more indices than the indexed type takes: one for an array, two for a string, the operator method's parameters for a class |
| `TCE09018` | `index.immutable-string` | A string is written through an index |
| `TCE09019` | `expr.bad-operand` | An operator is given an operand of a kind it does not take |
| `TCE09020` | `expr.unsigned-negation` | Unary `-` is applied to a `uint` or a `byte` |
| `TCE09021` | `expr.nullable-operand` | A nullable value is an operand of an operator that needs its value |
| `TCE09022` | `call.not-callable` | A value that cannot be called is called |
| `TCE09023` | `call.argument-count` | A call passes too few or too many arguments, or an incomplete rest group |
| `TCE09024` | `call.nullable-callee` | A nullable function value is called with `()` |
| `TCE09025` | `new.no-matching-init` | No `init` overload matches the arguments of `new` |
| `TCE09026` | `new.not-a-class` | `new` names a type that is not a class |
| `TCE09027` | `cast.impossible` | A cast relates types that can never be related, or `as` is used for a cast that can fail |
| `TCE09028` | `call.ambiguous` | More than one overload matches a call equally well, or an overloaded function is used as a value without one overload matching its expected type |
| `TCE09029` | `index.ambiguous-reverse` | A reverse index has a binary operator at its top level without parentheses |
| `TCE09030` | `expr.no-serialization` | `#` is applied to a type that has no text form |
| `TCE09031` | `new.missing-type` | `new` does not name the class it creates |
| `TCE09032` | `call.no-overload-for-member` | No overload fits a type argument of a generic instance, or a member of a union bound |
| `TCE09033` | `expr.throw-not-string` | `throw` is given something other than a `string` |
| `TCE09034` | `call.uncalled-constructor` | A variant constructor with fields is used without being called |
| `TCE09036` | `expr.if-missing-else` | An `if` expression has no `else` |
| `TCE09037` | `do.missing-return` | A path through a `do` block ends without returning a value |
| `TCE09038` | `do.jump-out` | `break` or `continue` would leave a `do` block |
| `TCE09039` | `assign.not-a-target` | An assignment's target is not a variable, field or element |
| `TCE09040` | `assign.const` | An assignment writes a `const` local, a global, or a parameter not marked `mut` |
| `TCE09041` | `assign.immutable` | An assignment writes a `foreach` variable or a pattern binding |
| `TCE09045` | `loop.break-outside` | A break has no enclosing loop in the same function |
| `TCE09046` | `loop.continue-outside` | A continue has no enclosing loop in the same function |
| `TCE09047` | `call.no-matching-overload` | Arity-compatible overloads exist but none accepts all argument types and permissions |
| `TCE09048` | `for.invalid-initializer` | A for initializer is neither a local declaration nor an expression |
| `TCE09049` | `foreach.not-iterable` | A foreach subject lacks the required iterable contract |
TCE09050 is reserved.
| `TCE09051` | `foreach.zero-step` | An integer range step is statically zero |
| `TCE09052` | `operator.not-overloadable` | A non-overloadable logical AND/OR, equality, assignment or null-coalescing operator is declared as an overload or constraint |
| `TCE09053` | `operator.invalid-signature` | An operator method has invalid arity or result type |
| `TCE09054` | `member.read-only` | A read-only built-in property is assigned |
| `TCE09055` | `select.recv-not-receiver` | A select receive arm uses an endpoint without receive permission |
| `TCE09056` | `select.send-not-sender` | A select send arm uses an endpoint without send permission |
| `TCE09057` | `select.missing-default` | A select expression has no default result |
| `TCE09058` | `select.default-position` | A select default is not its final arm |
| `TCE09059` | `select.duplicate-default` | A select declares more than one default |
| `TCE09060` | `select.empty` | A select has no arms |
| `TCE09061` | `string.invalid-argument` | String construction receives neither a string, a number, a Boolean nor a byte array |
| `TCE09062` | `expr.this-outside` | `this` is used outside a method of a class, an implementation or a prototype |
| `TCW09800` | `expr.constant-condition` | A condition is decided by the expression alone |
| `TCW09801` | `expr.known-condition` | A condition is decided by the value a variable is known to hold |
| `TCW09802` | `expr.unnecessary-denull` | `!` is applied to a value that cannot be null |
| `TCW09803` | `expr.unnecessary-coalesce` | The left side of `??` cannot be null |
| `TCW09804` | `member.unnecessary-optional` | `?.` is used on a value that cannot be null |
| `TCW09805` | `call.unnecessary-optional` | `?()` is used on a function value that cannot be null |
| `TCW09806` | `is.decided` | An `is` test's answer follows from its operand's type alone, outside generic code |
| `TCW09807` | `cast.decided` | An `as?` cast's outcome follows from its operand's type alone, outside generic code |
TCW09808 is reserved.
| `TCW09809` | `expr.assignment-condition` | A condition assigns a constant, so its outcome is decided in advance |
| `TCW09810` | `expr.unused-value` | An expression without an effect stands as a statement, and its value is not used |

Diagnostic codes `TCE09035` and `TCE09042`–`TCE09044` are reserved.

## A.10 Literals

| Code | Rule | Meaning |
|---|---|---|
| `TCE10001` | `literal.bad-suffix` | A numeric literal has a suffix other than `u`, `i` or `f` |
| `TCE10002` | `literal.out-of-range` | A literal's value does not fit the type it takes |
| `TCE10003` | `literal.unterminated-string` | A string literal runs past the end of its line |
| `TCE10004` | `literal.unknown-escape` | A string has a backslash followed by no valid escape |
| `TCE10005` | `literal.bad-unicode-escape` | A `\u{…}` escape does not name a Unicode scalar value |
| `TCE10006` | `literal.bad-separator` | An underscore in a numeric literal does not stand between two digits |
| `TCE10007` | `literal.no-common-element-type` | An array literal's elements have no common type |
| `TCE10008` | `literal.untyped-empty-array` | An empty array literal has no type from its context |
| `TCE10009` | `literal.bad-spread` | A spread's source is not an array (in an array literal) or a struct (in a struct literal) |
| `TCE10010` | `literal.unnamed-field` | A struct literal item is neither `name: value` nor a bare name |
| `TCE10011` | `literal.duplicate-field` | A struct literal gives a field twice |
| `TCE10012` | `literal.spread-override-type` | A field after a spread changes the copied field's type |
| `TCE10013` | `literal.empty-struct` | `{}` is written as a struct literal |
| `TCE10014` | `literal.unknown-field` | A struct literal written against a target type gives a field the target does not have |
| `TCE10015` | `literal.ambiguous` | A literal without a suffix could take more than one numeric type from its context |
| `TCE10016` | `literal.missing-field` | A struct literal written against a target type leaves out one of its fields |
| `TCE10017` | `literal.bad-digit` | A numeric literal holds a digit its base does not have, or a prefix without digits |

## A.11 Patterns

| Code | Rule | Meaning |
|---|---|---|
| `TCE11001` | `match.not-exhaustive` | A match expression does not cover every value of the matched type |
| `TCE11002` | `pattern.constructor-arity` | A parenthesized constructor pattern does not supply one pattern per parameter |
| `TCE11003` | `pattern.type-mismatch` | A pattern cannot match its subject type |
| `TCE11004` | `pattern.duplicate-binding` | A pattern binds a name more than once |
| `TCE11005` | `pattern.bad-rest` | A rest pattern is repeated, misplaced or has an invalid binding |
| `TCE11006` | `pattern.duplicate-field` | A struct pattern lists a field more than once |
| `TCE11007` | `pattern.alternative-bindings` | Alternative patterns bind different names, types or permissions |
| `TCW11801` | `match.unreachable-arm` | A match arm is fully covered by earlier unguarded arms |
| `TCW11800` | `match.statement-not-exhaustive` | A match statement does not cover every value of the matched type |

## A.12 Type system

TCE30005 is reserved.

| Code | Rule | Meaning |
|---|---|---|
| `TCE30001` | `type.mismatch` | A value does not fit the type its place requires (see 3.3, 3.5 and 3.7) |
| `TCE30002` | `mutability.const-write` | A write violates const access or goes through a parameter not marked `mut`, or a call cannot establish required receiver nonmutation, including unavailable effect evidence |
| `TCE30003` | `mutability.const-argument` | A const reference is passed to a mut parameter whose type requires mutable referent access |
| `TCE30004` | `mutability.const-escape` | A const reference may become accessible as mutable |
| `TCE30006` | `flow.uninitialized` | A location is read without definite initialization |
| `TCE30008` | `opaque.anonymous` | An opaque definition appears outside a complete named type declaration |
| `TCE30009` | `variant.empty` | A variant declares no constructors |
| `TCE30010` | `variant.duplicate-constructor` | A variant constructor name is repeated |
| `TCE30011` | `variant.duplicate-field` | A constructor payload field name is repeated |
| `TCE30012` | `interface.self-call` | An interface call requires a Self parameter while the receiver's concrete implementing type is hidden |

| `TCE30013` | `interface.invalid-supertype` | An interface declares a supertype that is not an interface |
| `TCE30014` | `interface.inheritance-cycle` | Interface inheritance contains a direct or indirect cycle |
| `TCE30015` | `type.redundant-nullable` | An explicit nullable annotation is applied to a type already known to be nullable |
| `TCE30016` | `type.const-basic` | `const` is written on a type whose values are copied, not held by reference |
| `TCE30017` | `type.redundant-const` | `const` is applied to a type that is already const |
| `TCE30018` | `type.const-in-test` | `const` is written in an `is`, `as?` or pattern type, which test run-time shape only |
| `TCE30019` | `mutability.outward-flow` | A reference flows out without a declared `*` permission or is retained in hidden storage |
| `TCE30020` | `mutability.freshness` | A result declared `new` cannot be established as a fresh, unpublished reference |

| `TCW30800` | `flow.unreachable` | A statement has no reachable incoming control-flow path |
| `TCW30801` | `flow.infinite-loop` | An obvious always-true loop has no reachable control-flow exit |
| `TCW30802` | `mutability.indirect-write` | An object received through a parameter not marked `mut` is written by another route during the call, and the overlap is established |

TCE30007 is reserved.

## A.13 Structs

| Code | Rule | Meaning |
|---|---|---|
| `TCE31001` | `struct.duplicate-join-field` | Both sides of a struct join have a field of the same name |
| `TCE31002` | `struct.override-not-subtype` | An overriding field's type is not a subtype of the field it overrides |
| `TCE31003` | `struct.override-unknown-field` | An override names a field the left side of the join does not have |
| `TCE31004` | `type.bad-join` | A join combines anything other than two structs or two interfaces |
| `TCE31005` | `struct.empty` | A struct type has no fields |
| `TCE31006` | `struct.duplicate-field` | A struct type declares a field name twice |
| `TCE31007` | `struct.field-limit` | A struct type, struct join or struct literal has more fields than the implementation supports (Appendix C) |

## A.14 Enums

| Code | Rule | Meaning |
|---|---|---|
| `TCE32001` | `enum.decreasing-value` | An enum case's value is not higher than every case before it |
| `TCE32002` | `enum.value-out-of-range` | An enum case's value does not fit the enum's backing type |
| `TCE32003` | `enum.empty` | An enum has no cases |
| `TCE32004` | `enum.duplicate-case` | An enum repeats a case name |
| `TCE32005` | `enum.invalid-backing-type` | An enum's backing type is not `int`, `uint` or `byte`, or an alias of one of them |

## A.15 Classes

| Code | Rule | Meaning |
|---|---|---|
| `TCE33001` | `class.uninitialized-field` | A non-nullable instance field is not initialized on every successful initialization path |
| `TCE33002` | `class.used-before-assigned` | A field is read before it is definitely initialized |
| `TCE33003` | `class.escape-before-initialized` | An instance may escape before its required fields are definitely initialized |
| `TCE33004` | `class.this-in-initializer` | An instance-field declaration initializer accesses the instance under construction |
| `TCE33005` | `class.untyped-field` | A class field has neither a type annotation nor a declaration initializer |
| `TCE33006` | `class.duplicate-member` | Class member declarations have conflicting names or duplicate method signatures |
| `TCE33007` | `class.bare-member` | A member is accessed without an explicit receiver or class qualifier |
| `TCE33008` | `class.static-instance-access` | Static code uses this or accesses an instance member without an instance receiver |
| `TCE33009` | `class.static-type-parameter` | Static code refers to an enclosing class type parameter |
| `TCE33010` | `class.local-member` | Code outside a class accesses one of its local members |
| `TCE33011` | `class.mutable-static` | A static field exposes unrestricted mutable ordinary state instead of const data or a shared handle |
| `TCE33012` | `class.static-used-before-initialized` | Static initialization reads an attribute before it is definitely initialized |
| `TCE33013` | `class.uninitialized-static` | A static field lacks initialization on a successful static-initialization path |
| `TCE33014` | `class.direct-init-call` | An init method is called directly instead of through new |
| `TCE33015` | `class.bad-init` | An init declaration is static, independently generic, or returns a value |
| `TCE33016` | `class.anonymous` | A class declaration appears outside the complete definition of a named type |
| `TCE33017` | `class.invalid-supertype` | A class lists a non-interface supertype |
| `TCE33018` | `impl.const-binding` | A writable implementation attribute is bound to a read-only host field |
| `TCE33019` | `impl.storage-kind` | An implementation attribute and its host field differ in static or instance storage kind |
| `TCE33020` | `impl.unknown-member` | An implementation accesses a host member outside its declared requirements and provided methods |
| `TCE33021` | `impl.not-a-type` | An implementation descriptor is used as a value type or an independent static qualifier outside its bodies |
| `TCE33022` | `impl.not-an-impl` | An adoption names something other than an implementation |
| `TCE33023` | `impl.generic-method` | An implementation method declares its own type parameters |
| `TCE33024` | `impl.init` | An implementation declares init |
| `TCE33026` | `class.override-mismatch` | An override does not satisfy the replaced method contract |
| `TCE33027` | `class.override-nothing` | An override has no adopted method with the matching parameter signature |
| `TCE33028` | `class.instantiated-static` | A generic class static member is qualified with class instance type arguments |
| `TCE33029` | `impl.unsatisfied-requirement` | A class adopts an `impl` and does not satisfy an interface the `impl` requires |
| `TCE33030` | `impl.requirement-not-interface` | An `impl` names a requirement that is not an interface |
| `TCE33031` | `impl.binding-count` | `impl X(a, b)` binds a different number of fields than the `impl` declares; the message gives both counts |
| `TCE33032` | `class.coroutine-method` | A method is declared with `cfn`; methods are declared with `fn`, there are no coroutine methods |
| `TCW33800` | `class.unconditional-recursion` | Every path through an `init` creates a new instance of its own class |

TCE33025 is reserved.

## A.16 Concurrency

| Code | Rule | Meaning |
|---|---|---|
| `TCE34001` | `process.mut-parameter` | A spawned function has a `mut` parameter |
| `TCE34008` | `process.spawn-method` | `spawn` takes a method call |
| `TCE34009` | `sharing.shared-write` | A write is established to change data that another running process may read or a frozen value, or a global would hold a coroutine instance or a function value that writes what it captured (2.4, 3.10.1) |
| `TCE34010` | `sharing.unproved-safety` | Not reported: the compiler reports a sharing error only where it establishes it (3.10.1) |
| `TCE34011` | `shared.not-a-handle` | A `when` target is not a shared handle |
| `TCE34012` | `shared.invalid-capture` | A `when` body captures a value of a prohibited kind |
| `TCE34013` | `shared.invalid-result` | A `when` expression returns a value of a prohibited kind |
| `TCE34014` | `shared.body-may-wait` | An owner body may wait for another process, directly or through a call |
| `TCE34015` | `shared.payload-escape` | An owner's mutable payload escapes its owner, as the type rules show or the compiler establishes (3.10.1, 3.10.4) |
| `TCE34016` | `inbox.invalid-use` | An inbox receive end is copied, captured, stored, sent, or used after transfer |
| `TCE34017` | `inbox.not-destructured` | An inbox creation is not destructured where it occurs |
| `TCE34018` | `inbox.live-receiver` | A receive end may be used by another process before its claimed receiver ends |
| `TCE34019` | `concurrency.unchecked-result` | An operation result is used without proving its associated Ok status |
| `TCW34800` | `concurrency.unchecked-element` | An element of the results of `process.awaitAll` is read where the status at the same index is not established to be Ok |
TCE34020 is reserved.
| `TCE34021` | `process.invalid-entry` | A spawn entry has a prohibited function kind or tuple result |
| `TCE34022` | `channel.not-lightweight` | A value that is not lightweight (3.10.3) is passed to `send`, `trySend` or a select send |
| `TCE34023` | `builder.ineligible-capture` | A message builder captures an outer value that is not lightweight; the message names the capture |
| `TCE34024` | `builder.unproved-safety` | The compiler cannot establish that a message builder's result keeps no reference outside the message; the message names the call or operation it could not follow |
| `TCE34025` | `builder.outside-reference` | A message builder's result is shown to keep a reference outside the message, or to let message storage escape to the sender |
| `TCE34026` | `builder.invalid-target` | The target of a message builder is not the `send` operation of a channel or sender |


## A.17 Lexical structure

| Code | Rule | Meaning |
|---|---|---|
| `TCE12001` | `lex.invalid-utf8` | Source text contains invalid UTF-8 |
| `TCE12002` | `lex.unexpected-character` | A source character cannot begin a token |
| `TCE12003` | `lex.unterminated-comment` | A block comment has no closing delimiter |
| `TCE12004` | `syntax.split-operator` | A required adjacent operator is split by whitespace/comments |
| `TCE12005` | `syntax.semicolon` | A semicolon is used outside a for header |
| `TCE12006` | `syntax.invalid-source` | Source does not match the grammar or has trailing malformed tokens |
| `TCE12007` | `syntax.nesting-depth` | A declaration nests expressions, statements or types deeper than the implementation supports (Appendix C); the declaration is dropped and parsing continues |

