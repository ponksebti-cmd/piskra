# Piskra

Piskra is a small **dynamically typed** language compiled to native code. It has one language model: values keep their runtime types, variables may be rebound to values of other types, and collections can hold mixed values. The compiler lowers programs through QBE and links a tagged-value C runtime; there is no interpreter or selectable static mode.

**Piskra is mostly vibecoded:** most of the code was generated with large language models (LLMs). It is an early 0.x release; review the limitations before deploying.

A dependency-free [website and getting-started docs](website/) live in `website/`. Run `npm run dev` from the repository root to preview them on port 3000; no dependencies need to be installed. To publish the frontend from this same repository, see the [GitHub Pages guide](docs/github-pages.md). The workflow publishes only `website/` and leaves the compiler source in the repository.

## Documentation

- [Documentation index](docs/README.md) — start here for all guides.
- [Fundamentals](docs/fundamentals.md) — values, operators, control flow, collections, errors, and your first program.
- [Functions and arrow syntax](docs/functions.md) — named and anonymous functions, `=>`, closures, callbacks, and defaults.
- [Strings](docs/strings.md) — interpolation, concatenation, searching, splitting/joining, trimming, replacement, and byte indexing.
- [Full language reference](docs/language.md) — modules, concurrency, annotations, native APIs, and implementation details.

## Quickstart

Requires a C compiler (`cc`/`clang`) and a C++17 toolchain (`g++` or `clang++`).

```sh
make release         # optimized compiler + QBE (first time only)
./piskra --version
./piskra run examples/hello.pis
```

The first build downloads and builds the pinned QBE backend, so it needs a network connection. The pinned QBE is patched locally by `tools/make_qbe.sh`: `tools/qbe-const-div.patch` strength-reduces amd64 constant division and remainder; `tools/qbe-windows.patch` adds the Windows x64 ABI and COFF output. Linux x86-64/ARM64 and macOS x86-64/Apple silicon are supported; Windows x64 is experimental and requires MinGW-w64 with winpthreads. Windows ARM64 is not supported.

`./piskra` finds QBE via `$QBE_BIN`, `.qbe-build/qbe/qbe`, the installed `libexec/piskra` directory, or `PATH`. `make install PREFIX=/usr/local` installs the compiler, runtime and patched QBE; `PISKRA_RUNTIME_DIR` can override the runtime location.

## Usage

```sh
./piskra run examples/grade.pis
./piskra compile examples/hello.pis -o hello
./piskra check examples/hello.pis  # parsing + semantic checks
./piskra --version
./piskra help
```

`compile` accepts `--ssa <file> --keep-ssa` to preserve QBE intermediate files. `check` parses and semantically checks the entry and imported modules without generating code. `--platform <windows|linux|macos>` selects platform declarations; `compile` also uses it as the native target, while `run` always executes host-native code. Windows cross-compilation from x86-64 requires explicit `CC` and, for C++ modules, `CXX` cross compilers.

## Language features

- Numbers, strings, booleans, `nil`, heterogeneous 1-based lists, dynamic-key maps, and first-class functions/closures.
- Bare assignment (no `let` or `var`): `value = 5; value = "five"`.
- Functions, arrow functions, optional default parameters, variadic arguments, and extension methods with by-reference receivers. Ordinary arguments share mutable values; extension receivers alias the original value.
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

Lists are 1-based; `items.insert(0, value)` inserts at the front. Maps iterate in insertion order. Assigning `nil` is allowed; calling a non-function produces a runtime error. `type(value)` reports the runtime type and `globals()` returns a live global map view.

Normal function arguments share mutable lists and maps; use `copy(value)` for a deep copy. Extension methods declared with a leading dot pass their receiver by reference. Simple integer-only locals that cannot escape through closures or reflection may use native integer slots internally; this optimization does not change dynamic value semantics.

Values and environments use reference counting and a cycle collector for unreachable cycles. `memoryStats()` triggers collection and reports counters.

### Anonymous functions, arrows, and strings

Functions are first-class values. Write a traditional anonymous function with `function(n) { ... }`, or use the compact `=>` syntax: expression bodies return implicitly; block bodies use `return`. String helpers are free functions, and string positions are 1-based and byte-oriented.

```pis
double = n => n * 2
print((function(n) { return n * 2 })(21))  -- 42
print(join(map([1, 2, 3], double), ", "))  -- 2, 4, 6
print("Hello, {toUpper(trim('  Ada  '))}!") -- Hello, ADA!
print(replace("a-a", "a", "b"))           -- b-b
```

Run `./piskra run examples/language_tour.pis` or `./piskra run examples/strings.pis`. See [Functions and arrow syntax](docs/functions.md) and [Strings](docs/strings.md) for complete examples and edge cases.

## Standard library

Builtins are free functions — `sort(xs)`, not `xs.sort()` — and multi-word names are lowerCamelCase (`indexOf`, `startsWith`, `toLower`). Polymorphic names stay short and type-agnostic (`len`, `type`, `str`, `indexOf`, `has`, `get`, `concat` work across types where it makes sense). Read-only functions return new values; mutation stays explicit in `push`, `pop`, and `delete`.

| Group | Functions |
| --- | --- |
| Core | `range`, `len`, `str`, `int`, `float`, `type`, `print`, `puts`, `globals` |
| Lists | `push`, `pop`, `sort`, `reverse`, `slice`, `concat`, `indexOf`, `has`, `join`, `map`, `filter`, `reduce`, `any`, `all`, `sum`, `min`, `max` |
| Maps | `keys`, `values`, `has`, `get`, `delete`, `merge` |
| Strings | `split`, `trim`, `replace`, `startsWith`, `endsWith`, `toLower`, `toUpper`, `repeat`, `substring`, `indexOf`, `ord`, `chr` |
| Math | `abs`, `floor`, `ceil`, `round`, `sqrt`, `pow` |

Notes on the polymorphic names: `indexOf` finds a 1-based element index in lists and a 1-based byte position in strings (`nil` when missing); `has` reports map-key existence (even for `nil` values) or list membership; `get` reads a map key, list index, or string character with an optional default; `concat` joins two lists or two strings. `sort` and `reverse` return new lists (strings sort bytewise, numbers numerically, mixed lists deterministically by kind). `map`/`filter`/`reduce`/`any`/`all` take functions. List `slice` and string `substring` use inclusive 1-based endpoints; `slice` is for lists, not strings.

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

`benchmarks/` has a dynamic integer-loop example. `benchmarks/performance/` compares scalar-loop, function-call, list, map, and string workloads in Piskra, C, and Python, plus Go when installed; concurrency compares Piskra native tasks, C pthreads, Go goroutines and CPython processes against serial baselines. Run the benchmark runner after `make release`:

```sh
python3 benchmarks/performance/run.py --runs 7
```

The runner compiles before timing, checks that all available implementations print identical output, and reports median wall time across process runs (including startup and output, excluding compilation). `--no-go` skips Go; `--micro-only` skips concurrency; `--concurrency-only` runs only it. Python concurrency uses processes because CPython threads are limited by the GIL. These are focused microbenchmarks, not a general language ranking. The map's C comparison is a minimal one-entry struct lookup rather than a general-purpose hash map; the C function case deliberately keeps the helper call out-of-line. Go uses a native map and repeated immutable string concatenation; C’s string baseline uses a mutable buffer. Results vary by machine.

On the x86-64 sandbox (Debian 12.2 C compiler, CPython 3.11.2), the earlier Piskra/C/Python medians below are the median of five `--runs 7` benchmark invocations (the machine varies by several percent between sessions):

| Workload | Piskra | C `-O2` | CPython | Output |
| --- | ---: | ---: | ---: | ---: |
| 5M integer recurrence | 17.93 ms | 17.06 ms | 503.24 ms | `992237507` |
| 300K helper calls + arithmetic | 1.44 ms | 1.39 ms | 34.93 ms | `14399202` |
| Build/sum 60K integer list | 2.07 ms | 1.09 ms | 11.97 ms | `2878839` |
| 500K one-key map reads | 1.62 ms | 1.00 ms | 38.52 ms | `3500000` |
| 6K repeated string appends | 1.10 ms | 0.95 ms | 9.47 ms | `6000` |

A separate matched run with Go 1.26.6 (five sets of seven fresh processes) measured **Piskra / C / CPython / Go** medians of 17.685 / 17.388 / 677.235 / 20.051 ms (recurrence), 2.032 / 1.522 / 43.746 / 2.105 ms (calls), 2.234 / 1.359 / 15.645 / 2.716 ms (list), 1.732 / 1.179 / 47.676 / 5.713 ms (map), and 1.641 / 1.203 / 12.205 / 8.021 ms (strings). Reproduce with `python3 benchmarks/performance/run.py --runs 7 --invocations 5 --micro-only`; [raw samples and medians](benchmarks/performance/results_go.json) are included. The earlier figures above are preserved separately because they came from a different run.

The scalar recurrence and the function-call case run at parity with this C implementation, string appends stay within about 20%, integer lists run about 1.9x slower, and one-key map reads about 1.6x. Constant division and remainder are strength-reduced to a magic multiply (one hardware `mul`) or a shift instead of `idiv` in the patched QBE selector, and the compiler emits a sign-guarded unsigned division path so the hot nonnegative case skips the absolute value and sign fix-up entirely. Lists pick the narrowest integer storage that fits (1/2/4/8-byte elements with transparent widening, read back through width-aware sign-extending loads so packed lists keep their small working set during iteration), pass list arguments by shared reference, and `push`/`len`/`pop` become direct runtime calls when no binding can shadow them. The rest comes from unboxed integer-list loop fast paths with guards and deopt to the boxed path, loop-invariant guard hoisting, lock elision when no threads are spawned, inline caches for constant-key map reads, a direct-call fast path, and static-string environment keys looked up by pointer equality first. None of this narrows the language model: lists still hold mixed values (functions, strings, nested lists, nil), packed storage widens or promotes to boxed automatically on out-of-range or non-integer values, and shadowing a builtin re-routes calls through the rebound value. These results do not mean the language is generally “close to C”: dynamic dispatch, broader map/list usage, allocation-heavy code, and cases that cannot safely use the specialization paths can still be much slower.

### Concurrency benchmark

Four independent CPU-bound jobs each perform 2,000,001 iterations; all implementations print `95832042`. The matched run below is the median of five sets of seven fresh processes on two visible CPUs. Compilation is excluded; process startup and Python worker creation are included. Piskra uses native tasks, C uses pthreads, Go uses goroutines, and CPython uses four processes (`fork` on Linux, `spawn` where unavailable). CPython threads are not used because the GIL would make them a misleading CPU-parallel baseline.

| Language | Serial | Parallel | Serial / parallel |
| --- | ---: | ---: | ---: |
| Piskra native tasks | 44.301 ms | 21.664 ms | 2.04× |
| C pthreads | 26.565 ms | 17.829 ms | 1.49× |
| Go goroutines | 31.570 ms | 18.414 ms | 1.71× |
| CPython processes | 591.055 ms | 341.960 ms | 1.73× |

Run `make benchmark-concurrency` or `python3 benchmarks/performance/run.py --concurrency-only --runs 7 --invocations 5`. Go is optional; Python is part of this benchmark. [Raw samples and medians](benchmarks/performance/results_concurrency.json) are included. These are wall-time results on a two-CPU sandbox, not a claim that four workers scale linearly or that Python processes are equivalent to native threads.

### Mini-project speed and peak-memory comparisons

For more application-shaped measurements, `benchmarks/mini_projects/` contains
three paired Piskra/C programs: telemetry aggregation, prime sieving, and JSON
analytics; Go is included when installed. Run `python3 benchmarks/mini_projects/run.py --runs 7` after `make` (`--no-go` skips Go).
The runner verifies matching outputs and reports median wall time plus fresh-
process peak RSS; it excludes compilation. C is compiled with `-O3`; the Piskra/C JSON
comparison uses yyjson on both sides, while Go uses `encoding/json` with typed rows. The earlier 11-run Piskra/C follow-up measured
Piskra at 3.09x / 1.51x (time / RSS) for the specialized C telemetry table,
2.15x / 1.47x for the byte-array C sieve, and 4.98x / 5.42x for JSON
analytics. Against a fresh five-run baseline on the same checkout, Piskra was
6.40x, 4.23x, and 1.37x faster respectively. The JSON gap includes Piskra
materializing JSON into native maps/lists. These are deliberately
representation-aware comparisons, not universal language ratios. A separate matched 11-run Piskra/C/Go run (Go 1.26.6) measured 24.710 / 6.330 / 10.431 ms (telemetry), 5.683 / 2.672 / 2.693 ms (sieve), and 29.120 / 5.504 / 13.808 ms (JSON); [raw matched results](benchmarks/mini_projects/results_go.json) are included. Python is not part of this harness. Full
methodology and earlier results are in
[`benchmarks/mini_projects/README.md`](benchmarks/mini_projects/README.md),
[`results_2026-12-16.md`](benchmarks/mini_projects/results_2026-12-16.md), and
the historical [`results_2026-12-14.md`](benchmarks/mini_projects/results_2026-12-14.md).

## Architecture

```
.pis → lexer/parser → dynamic AST → dynamic QBE IL → native assembly + tagged-value runtime
```

QBE lowers the program to native machine code. Dynamic values and environments are represented by the runtime; eligible integer locals use a conservative native representation, falling back to tagged values whenever an optimization could be observable.
