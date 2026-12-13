# Piskra

Piskra is a small compiled language with two native compilation paths: a
statically inferred brace syntax and a Lua-style dynamic syntax, both lowered
through QBE to native code. Dynamic programs link against a tagged-value C runtime.

- **Easy** — scripts need no `main`, declarations, or written type annotations
- **Dynamic** — values can change type; lists, maps, functions, and closures are runtime values
- **Compiled** — both paths produce native executables; there is no bytecode VM

## Quickstart

Requires a C compiler (`cc`/`clang`) and a C++17 toolchain (`g++` or `clang++`).

```sh
make                 # builds QBE (first time only, needs network) + piskra
./piskra run examples/hello.pis
```

Expected output:

```
Hello, Piskra!
```

### macOS

No Xcode IDE is required; use the Command Line Tools compiler already on the
system:

```sh
export SDKROOT="$(xcrun --sdk macosx --show-sdk-path)"
export CC="$(xcrun --find clang)"
export CXX="$(xcrun --find clang++)"
make
./piskra run examples/grade.pis
```

The first `make` downloads and builds the pinned QBE backend, so it needs a
network connection. On Apple silicon, Piskra uses QBE's ARM64 code generator,
rewrites its global-address relocations to Mach-O page/GOT forms, and links an
ARM64 executable. Intel Macs use QBE's x86-64 Mach-O target.

### Build from scratch

```sh
make           # = make piskra
make qbe       # just the QBE backend (downloads a pinned QBE and builds it)
make test      # builds the compiler and runs the test suite
make clean
```

`make piskra` compiles the frontend (`src/`) but re-builds QBE if missing.

`./piskra` is the driver. It looks for the QBE binary in this order:
`$QBE_BIN` → `.qbe-build/qbe/qbe` (built by `tools/make_qbe.sh`) →
`qbe` on your PATH.

## Usage

```sh
./piskra run examples/grade.pis         # Lua-style dynamic script
./piskra run examples/fizzbuzz.pis      # legacy brace-style program
./piskra compile examples/hello.pis     # compile to hello.out
./piskra compile -o main examples/hello.pis
./piskra check examples/hello.pis       # parse + typecheck only
./piskra help
```

Compiling intermediates:

```sh
./piskra compile examples/hello.pis --ssa out.ssa --keep-ssa   # keep .ssa and .s
```

## Features

| Area | Dynamic Lua-style syntax |
|------|--------------------------|
| Values | numbers, strings, booleans, `nil`, lists, maps, functions |
| Variables | types may change at runtime: `x = 5; x = "hi"` |
| Functions | first-class functions, closures, arrow functions, variadics, extension methods with receiver references |
| Lists | heterogeneous lists, 1-based indexing, mutation methods, nested/filtering list comprehensions |
| Maps | dynamic-key maps, dot/bracket access, key/value iteration, dictionary comprehensions |
| Iteration | `range()` and nested comprehension clauses with filters and pair unpacking |
| Concurrency | native-thread `spawn`, `parallel`, and `await` |
| Blocks | `function`, `if ... then`, `for ... do`, `end`; `and`, `or`, `not`; `--` comments |
| Calls | parentheses for normal calls; `print value` and `print key, value` are also accepted |

The original statically inferred brace syntax remains available and compiles through QBE. Lua-style scripts use tagged dynamic values, a scoped environment, native function pointers/closures, and dynamically typed lists/maps.

### Reproducible integer-loop benchmark

The `benchmarks/` directory contains equivalent dynamic Piskra, static Piskra, C, and Python integer-loop programs. Compile the Piskra programs and C counterpart before timing; the reported runtime comparison excludes compilation:

```sh
./piskra compile benchmarks/integer_loop_dynamic.pis -o /tmp/piskra-dynamic
./piskra compile benchmarks/integer_loop_static.pis -o /tmp/piskra-static
cc -O2 benchmarks/integer_loop.c -o /tmp/integer-loop-c

time /tmp/piskra-dynamic
time /tmp/piskra-static
time /tmp/integer-loop-c
time python3 benchmarks/integer_loop.py
```

All implementations should print `998489507`. Results vary by hardware and are only a microbenchmark; use it to catch regressions in integer-heavy dynamic code, not as a general language ranking.

### Dynamic examples

```pis
x = 5
x = "hi"

say = print
print = function(value)
    say("message: " + value)
end

items = [10, "Ali", nil]
items.insert(1, true)
items.remove("Ali")
print items.count
```

- Lists are 1-based; `insert(0, value)` inserts at the front.
- Maps accept dynamic keys (except `nil`); `for key, value in map` iterates in insertion order.
- Assigning `nil` to a variable or function is allowed. Calling `nil` is a runtime error.
- `type(value)` returns a type name, and `globals()` returns a live map view of the global variables; indexing or assigning through the view reads or updates those globals.
- Python-style list and dictionary comprehensions support nested `for` clauses, multiple `if` filters, and pair unpacking, for example `[n * n for n in range(10) if n % 2 == 0]` and `{name: score * 2 for name, score in scores if score > 0}`. `range()` accepts one to three arguments with Python's exclusive-stop behavior. Comprehension targets stay scoped to the expression.
- Simple integer-only locals that are not exposed through closures or `globals()` can use native integer slots and arithmetic in dynamic mode; other values retain the general tagged runtime path.
- Normal function arguments are deep-copied by default, including nested lists and maps. Extension methods declared with a leading dot (for example `function .addSymbol(self, symbol) { self += symbol }`) pass their receiver by reference so mutations affect the original value.
- Dynamic blocks accept `{ ... }` for functions, `if`/`else`, and loops; the existing `then`/`do`/`end` form remains supported. Both `let` and `var` declarations are removed; use bare assignments such as `x = value`. Arrow functions (`x => x + 1`, `(x, y) => x + y`) and variadic functions (`function welcome(...)`) are supported.
- `spawn call(...)` and `parallel call(...)` launch native threads and return task handles; `await task` waits for and returns the result. Async calls copy their arguments.
- Dynamic values, environments, and closures remain process-lifetime allocations and are reclaimed at exit; this avoids refcount cycles between maps and closures. List backing buffers are released when they grow or shrink, empty lists drop their storage, and removed map entries release their internal key and node. Thus discarded values can still accumulate in long-running programs until tracing collection is added.
- Brace-style legacy programs retain their existing statically checked type system and QBE code generation.

Example — `examples/fizzbuzz.pis`:

```pis
def main() {
    i = 1
    while i <= 30 {
        if i % 15 == 0 {
            print("FizzBuzz")
        } else if i % 3 == 0 {
            print("Fizz")
        } else if i % 5 == 0 {
            print("Buzz")
        } else {
            print(i)
        }
        i = i + 1
    }
    return 0
}
```

## How it works

Both frontends parse to the same AST. Brace-style programs go through the
static checker and ownership-aware QBE backend. Lua-style programs lower to QBE
IL and call into the tagged-value C runtime:

```
.pis → lexer/parser → AST
                    ├─ legacy brace syntax → typechecker → QBE IL → assembly → native binary
                    └─ Lua syntax/dynamic values → QBE IL → assembly + PValue runtime → native binary
```

Dynamic values are tagged at runtime; environments hold mutable name/value
bindings, lists and maps hold `PValue*`, and function values hold native
function pointers plus captured environments. This supports changing types,
heterogeneous collections, first-class functions, and closures without an
interpreter loop. The current arena retains allocations until process exit.

The legacy backend retains its original typed model: scalars are copied by
value, reference types use compiler-inserted retain/release, and QBE calls the
plain C ABI in `runtime/piskra_runtime.c`.

## Repository layout

```
src/lexer.*       tokens (numbers, strings with interpolation, hex)
src/parser.*      recursive-descent parser → AST
src/typecheck.*   scope tracking, assignment mutability, type unification
src/codegen.*     QBE SSA emission (ownership-aware)
src/main.cpp      piskra CLI (compile / run / check / help)
runtime/          C reference runtime (refcounting, strings, arrays,
                  structs, printing, conversions)
examples/         runnable examples (hello, fizzbuzz, fibonacci, ...)
tests/cases/      end-to-end stdout and compiler-error cases
tools/make_qbe.sh QBE build recipe (pinned commit)
tests/run_tests.sh  self-contained test runner
```

## Testing

```sh
make test
```

Runs every `tests/cases/*.pis` case:

- cases with a `.stdout` file: the program must run and print exactly
  what the `.stdout` file contains
- cases with a `.error` file: `piskra check` must report an error
  containing the `.error` line

## License

See `LICENSE` (QBE's upstream is BSD-2-Clause, see `tools/make_qbe.sh`).
