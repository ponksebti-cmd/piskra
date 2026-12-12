# Piskra

A tiny, fast-to-learn language that compiles to native code with an
LLVM-class backend (QBE). It borrows the Swift-style memory model —
value types are copied, reference types are tracked and released — while
keeping the syntax of a Ruby/Lua-style script language.

- **Easy** — small keyword set, `let`/`var`, simple control flow
- **Fast** — statically compiled to native code via QBE
- **Safe** — no null pointers, no manual `free`, bounds-checked arrays,
  refcounted reference types with compiler-inserted retain/release
- **Loveable** — short programs, clean errors, one-file examples
- **Compiled** — no interpreter, no runtime VM; output runs anywhere
  the target platform does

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
./piskra run examples/fizzbuzz.pis      # compile & run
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

| Area | Language |
|------|----------|
| Scalars | `Int` (i64), `Float` (f64), `Bool` |
| Reference types | `String`, `Array<T>`, `struct` (as values in a heap object) |
| Loops | `while`, `for` / `in`, `break`, `continue` |
| Control | `if` / `else if` / `else`, `return` |
| Strings | `"..."` literals, interpolation `"Hi, {name}!"`, `+` concat (auto-stringify for mixed operands), `len`, `str` |
| Arrays | literals `[a, b, c]`, `[0]` indexing, `push`, `pop`, `len`, `for x in arr` |
| Structs | `struct` definitions, field access/assignment, struct literals, methods via free functions |
| Functions | annotated params and returns, recursion |
| Conversions | `int(x)` / `float(x)` / `str(x)`; `int`/`float` literals |
| `main` | required, void or `Int` |

### Not in v1 (deliberate scope)

- Arrays of structs (`Array<Foo>`) — element type must be scalar/String/Bool
- Nested structs as struct fields (only Int/Float/Bool/String/Array fields)
- `let` on reference types is copied (deep copy via runtime helpers)
- `&&`/`||` evaluate both sides (no short-circuit)
- `break`/`continue` inside `if`/`else` still emits code for the rest of
  the loop body (correct, just slightly verbose)

## Language notes

- `let` bindings are immutable, `var` bindings are mutable.
- `Int` is a 64-bit signed integer. `/` truncates toward zero. Floats are IEEE-754 doubles.
- Strings are UTF-8, stored as `{ rc, len, bytes }`. Interpolation is
  `"{expr}"`; use `{{`/`}}` for literal braces.
- Arrays are dynamic (grow on `push`, bounds-checked on access).
  Elements may be `Int`, `Float`, `Bool`, `String`.
- Struct field **type annotations** are required; `struct` fields are
  stored in field order at 8-byte slots. Assigning a struct to another
  variable **deep-copies** it (String/Array fields retain).
- `main` must be `main()` and must not take arguments.
- Comments use `#`.
- `print(x)` accepts scalars and strings (not arrays/structs).

Example — `examples/fizzbuzz.pis`:

```pis
def main() {
    var i = 1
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

```
 .pis source
     │  lexer       — tokens
     │  parser      — AST
     │  typechecker — type info (let/var scopes, assignment mutability,
     │               type unification, missing-field checks)
     │  codegen     — QBE SSA (~100 lines of instructions per program)
     ▼
 piskra_program.ssa
     │  QBE         — .s assembly (x86-64)
     ▼
 cc            — link against runtime/piskra_runtime.c
     ▼
 binary        — runs natively
```

Data safety model:

- **Strings / Arrays / Structs** are heap objects with a refcount on the
  first 8 bytes. The compiler inserts `retain`/`release` (ARC) at
  bindings and scope exits. Arrays hold Int/Float/Bool/String slots.
- **Scalars** (Int/Float/Bool) are copied by value.
- **Borrowing**: idents read borrowed slots. **Owning**: a freshly-created
  value is adopted by the slot that binds it. A fresh temp that escapes
  the statement is released by the statement epilogue. This is how
  interpolated strings and concat survive — see `evalStringLit` for the
  canonical pattern.
- Bounding: `piskra_array_set/get` panic out-of-bounds; `piskra_release`
  in the runtime frees or retires strings/arrays/structs exactly once.
- `struct`-typed values are heap-allocated value objects; they are
  shallow-copied with deep copies of reference fields (String/Array).

Runtime entry points are plain C ABI (`piskra_*`) so QBE code can call
them from the generated assembly.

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
tests/cases/      28 tests: 20 end-to-end stdout cases, 8 error cases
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
