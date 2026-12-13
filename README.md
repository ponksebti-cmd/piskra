# Piskra

Piskra is a small **dynamically typed** language compiled to native code. It has one language model: values keep their runtime types, variables may be rebound to values of other types, and collections can hold mixed values. The compiler lowers programs through QBE and links a tagged-value C runtime; there is no interpreter or selectable static mode.

## Quickstart

Requires a C compiler (`cc`/`clang`) and a C++17 toolchain (`g++` or `clang++`).

```sh
make                 # builds QBE (first time only) + piskra
./piskra run examples/hello.pis
make test
```

The first `make` downloads and builds the pinned QBE backend, so it needs a network connection. QBE targets x86-64 and ARM64; on Apple silicon Piskra also handles QBE's Mach-O global-address relocations.

`./piskra` finds QBE via `$QBE_BIN`, `.qbe-build/qbe/qbe`, or `PATH`.

## Usage

```sh
./piskra run examples/grade.pis
./piskra compile examples/hello.pis -o hello
./piskra check examples/hello.pis  # syntax check
./piskra help
```

`compile` accepts `--ssa <file> --keep-ssa` to preserve QBE intermediate files. `check` validates parsing only; runtime name and type behavior is dynamic.

## Language features

- Numbers, strings, booleans, `nil`, heterogeneous 1-based lists, dynamic-key maps, and first-class functions/closures.
- Bare assignment (no `let` or `var`): `value = 5; value = "five"`.
- Functions, arrow functions, variadic arguments, and extension methods with by-reference receivers. Normal function arguments are copied; extension receivers alias the original value.
- `range()`, list/dictionary comprehensions, nested clauses, filters, and pair unpacking.
- Native-thread `spawn`, `parallel`, and `await`.
- Lua-style `function`, `if ... then`, `for ... do`, `end`, `and`, `or`, `not`, and `--` comments. Brace blocks are also accepted.
- ARM64 and x86-64 native code generation through QBE.

```pis
x = 5
x = "hi"

scale = (n) => n * 2
squares = [scale(n) for n in range(8) if n % 2 == 0]
print(squares[1], squares[2])

user = {name: "Ali", city: "Algiers"}
print(user.name)
```

Lists are 1-based; `insert(0, value)` inserts at the front. Maps iterate in insertion order. Assigning `nil` is allowed; calling a non-function produces a runtime error. `type(value)` reports the runtime type and `globals()` returns a live global map view.

Normal function arguments are deep-copied by default, including nested lists and maps. Extension methods declared with a leading dot pass their receiver by reference. Simple integer-only locals that cannot escape through closures or reflection may use native integer slots internally; this optimization does not change dynamic value semantics.

Dynamic values, environments, and closures are currently retained until process exit to avoid reference cycles. List buffers and removed map entries are released when replaced or removed, but discarded values may accumulate in long-running processes until tracing collection is added.

## Benchmark

`benchmarks/` includes a dynamic integer-loop workload, plus equivalent C and Python programs. Compile before timing; the comparison excludes compilation and is a microbenchmark, not a general language ranking. All versions print `998489507`.

```sh
./piskra compile benchmarks/integer_loop_dynamic.pis -o /tmp/piskra-dynamic
cc -O2 benchmarks/integer_loop.c -o /tmp/integer-loop-c
time /tmp/piskra-dynamic
time /tmp/integer-loop-c
time python3 benchmarks/integer_loop.py
```

## Architecture

```
.pis → lexer/parser → dynamic AST → dynamic QBE IL → native assembly + tagged-value runtime
```

QBE lowers the program to native machine code. Dynamic values and environments are represented by the runtime; eligible integer locals use a conservative native representation, falling back to tagged values whenever an optimization could be observable.
