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

## Benchmarks

`benchmarks/` has a dynamic integer-loop example. `benchmarks/performance/` adds comparable scalar-loop, function-call, list, map, and string workloads in Piskra, C, and Python. Run the suite after `make`:

```sh
python3 benchmarks/performance/run.py --runs 7
```

The runner compiles before timing, checks that all three programs print identical output, and reports median wall time across process runs (including startup and output, excluding compilation). These are focused microbenchmarks, not a general language ranking. The map's C comparison is a minimal one-entry struct lookup rather than a general-purpose hash map; the C function case deliberately keeps the helper call out-of-line. Results vary by machine.

On the x86-64 sandbox (Debian 12.2 C compiler, CPython 3.11.2; seven runs), the latest medians were:

| Workload | Piskra | C `-O2` | CPython | Output |
| --- | ---: | ---: | ---: | ---: |
| 5M integer recurrence | 27.46 ms | 14.26 ms | 392.87 ms | `992237507` |
| 300K helper calls + arithmetic | 1.65 ms | 1.05 ms | 28.61 ms | `14399202` |
| Build/sum 60K integer list | 3.42 ms | 1.01 ms | 10.25 ms | `2878839` |
| 500K one-key map reads | 3.41 ms | 0.86 ms | 31.26 ms | `3500000` |
| 6K repeated string appends | 0.91 ms | 0.85 ms | 8.01 ms | `6000` |

Relative to the initial unoptimized measurements of these same local workloads, the targeted function-call, list, map, and string paths improved substantially (roughly 390x, 12x, 66x, and 12x respectively). The scalar recurrence is essentially unchanged and remains about 1.9x slower than C. Lists are still about 3.5x slower than the C array workload; map comparison is intentionally unusually favorable to C and Piskra remains about 3.9x slower there. String appends are now near this C implementation. These results do not mean the language is generally “close to C”: dynamic dispatch, broader map/list usage, allocation-heavy code, and cases that cannot safely use the specialization paths can still be much slower.

## Architecture

```
.pis → lexer/parser → dynamic AST → dynamic QBE IL → native assembly + tagged-value runtime
```

QBE lowers the program to native machine code. Dynamic values and environments are represented by the runtime; eligible integer locals use a conservative native representation, falling back to tagged values whenever an optimization could be observable.
