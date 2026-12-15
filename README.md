# Piskra

Piskra is a small **dynamically typed** language compiled to native code. It has one language model: values keep their runtime types, variables may be rebound to values of other types, and collections can hold mixed values. The compiler lowers programs through QBE and links a tagged-value C runtime; there is no interpreter or selectable static mode.

## Quickstart

Requires a C compiler (`cc`/`clang`) and a C++17 toolchain (`g++` or `clang++`).

```sh
make                 # builds QBE (first time only) + piskra
./piskra run examples/hello.pis
make test
```

The first `make` downloads and builds the pinned QBE backend, so it needs a network connection. The pinned QBE is patched locally (`tools/qbe-const-div.patch`, applied by `tools/make_qbe.sh`) to strength-reduce constant division and remainder in the amd64 instruction selector. QBE targets x86-64 and ARM64; on Apple silicon Piskra also handles QBE's Mach-O global-address relocations.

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
- Brace-delimited blocks for functions and control flow, plus `and`, `or`, `not`, and `--` comments. Blocks must use `{ ... }`; `then`/`do`/`end` block syntax is not supported.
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

## Standard library

Builtins are free functions — `sort(xs)`, not `xs.sort()` — and multi-word names are lowerCamelCase (`indexOf`, `startsWith`, `toLower`). Polymorphic names stay short and type-agnostic (`len`, `type`, `str`, `indexOf`, `has`, `get`, `concat` work across types where it makes sense). Read-only functions return new values; mutation stays explicit in `push`, `pop`, and `delete`.

| Group | Functions |
| --- | --- |
| Core | `range`, `len`, `str`, `int`, `float`, `type`, `print`, `puts`, `globals` |
| Lists | `push`, `pop`, `sort`, `reverse`, `slice`, `concat`, `indexOf`, `has`, `join`, `map`, `filter`, `reduce`, `any`, `all`, `sum`, `min`, `max` |
| Maps | `keys`, `values`, `has`, `get`, `delete`, `merge` |
| Strings | `split`, `trim`, `replace`, `startsWith`, `endsWith`, `toLower`, `toUpper`, `repeat`, `substring`, `indexOf`, `ord`, `chr` |
| Math | `abs`, `floor`, `ceil`, `round`, `sqrt`, `pow` |

Notes on the polymorphic names: `indexOf` finds a 1-based element index in lists and a byte position in strings; `has` reports map-key existence (even for `nil` values) or list membership; `get` reads a map key, list index, or string character with an optional default; `concat` joins two lists or two strings. `sort` and `reverse` return new lists (strings sort bytewise, numbers numerically, mixed lists deterministically by kind). `map`/`filter`/`reduce`/`any`/`all` take functions. Slicing and indexing are 1-based throughout.

```pis
xs = [5, 3, 1]
print(join(sort(xs), ","), sum(xs), indexOf(xs, 3))   # 1,3,5 9 2
doubled = map(xs, (v) => v * 2)
print(join(doubled, "-"))                             # 10-6-2
m = {"b": 2, "a": 1}
print(join(keys(m), ","), get(m, "a", 0), has(m, "z")) # b,a 1 false
print(toUpper("hi"), join(split("a,b,c", ","), "|"))   # HI a|b|c
print(abs(-2.5), round(2.5), pow(2, 10))               # 2.5 3 1024
```

The hot paths behind these functions are allocation-conscious: `type()` compiles to a direct intrinsic that returns shared static strings (no per-call allocation), string literals are memoized so evaluating one in a loop does not re-allocate, `sum`/`indexOf` read packed integer storage directly with width-aware loads, and `sort` uses a no-allocation quicksort over either the packed representation or element pointers.

## Benchmarks

`benchmarks/` has a dynamic integer-loop example. `benchmarks/performance/` compares scalar-loop, function-call, list, map, and string workloads in Piskra, C, and Python, plus a CPU-bound task workload in Piskra and C (parallel and serial). Run the suite after `make`:

```sh
python3 benchmarks/performance/run.py --runs 7
```

The runner compiles before timing, checks that all three programs print identical output, and reports median wall time across process runs (including startup and output, excluding compilation). These are focused microbenchmarks, not a general language ranking. The map's C comparison is a minimal one-entry struct lookup rather than a general-purpose hash map; the C function case deliberately keeps the helper call out-of-line. Results vary by machine.

On the x86-64 sandbox (Debian 12.2 C compiler, CPython 3.11.2), the latest medians are the median of five `--runs 7` suite invocations (the machine varies by several percent between sessions):

| Workload | Piskra | C `-O2` | CPython | Output |
| --- | ---: | ---: | ---: | ---: |
| 5M integer recurrence | 17.93 ms | 17.06 ms | 503.24 ms | `992237507` |
| 300K helper calls + arithmetic | 1.44 ms | 1.39 ms | 34.93 ms | `14399202` |
| Build/sum 60K integer list | 2.07 ms | 1.09 ms | 11.97 ms | `2878839` |
| 500K one-key map reads | 1.62 ms | 1.00 ms | 38.52 ms | `3500000` |
| 6K repeated string appends | 1.10 ms | 0.95 ms | 9.47 ms | `6000` |

The scalar recurrence and the function-call case run at parity with this C implementation, string appends stay within about 20%, integer lists run about 1.9x slower, and one-key map reads about 1.6x. Constant division and remainder are strength-reduced to a magic multiply (one hardware `mul`) or a shift instead of `idiv` in the patched QBE selector, and the compiler emits a sign-guarded unsigned division path so the hot nonnegative case skips the absolute value and sign fix-up entirely. Lists pick the narrowest integer storage that fits (1/2/4/8-byte elements with transparent widening, read back through width-aware sign-extending loads so packed lists keep their small working set during iteration), hand list arguments to functions copy-on-write, and `push`/`len`/`pop` become direct runtime calls when no binding can shadow them. The rest comes from unboxed integer-list loop fast paths with guards and deopt to the boxed path, loop-invariant guard hoisting, lock elision when no threads are spawned, inline caches for constant-key map reads, a direct-call fast path, and static-string environment keys looked up by pointer equality first. None of this narrows the language model: lists still hold mixed values (functions, strings, nested lists, nil), packed storage widens or promotes to boxed automatically on out-of-range or non-integer values, and shadowing a builtin re-routes calls through the rebound value. These results do not mean the language is generally “close to C”: dynamic dispatch, broader map/list usage, allocation-heavy code, and cases that cannot safely use the specialization paths can still be much slower.

### Mini-project speed and peak-memory comparisons

For more application-shaped measurements, `benchmarks/mini_projects/` contains
three paired Piskra/C programs: telemetry aggregation, prime sieving, and JSON
analytics. Run `python3 benchmarks/mini_projects/run.py --runs 7` after `make`.
The runner verifies matching outputs and reports median wall time plus fresh-
process peak RSS; it excludes compilation. C is compiled with `-O3`, and the JSON
comparison uses yyjson on both sides. This run showed Piskra at 28.4x / 1.88x
(time / RSS) for the specialized C telemetry table, 26.4x / 2.44x for the byte-
array C sieve, and 6.35x / 6.41x for JSON analytics. The latter gap includes
Piskra materializing JSON into native maps/lists. These are deliberately
representation-aware comparisons, not universal language ratios. Full
methodology and results are in
[`benchmarks/mini_projects/README.md`](benchmarks/mini_projects/README.md) and
[`results_2026-12-14.md`](benchmarks/mini_projects/results_2026-12-14.md).

## Architecture

```
.pis → lexer/parser → dynamic AST → dynamic QBE IL → native assembly + tagged-value runtime
```

QBE lowers the program to native machine code. Dynamic values and environments are represented by the runtime; eligible integer locals use a conservative native representation, falling back to tagged values whenever an optimization could be observable.
