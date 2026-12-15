# Piskra language and runtime overview

This document summarizes the language and the implementation in this repository. For syntax details and examples, see [`language.md`](language.md). For the latest recorded performance and memory test methodology, see [`../benchmarks/performance/memory_performance_report.md`](../benchmarks/performance/memory_performance_report.md).

## What Piskra is

Piskra is a brace-block scripting language that compiles to QBE IL and links against a C runtime. Its ordinary value model is dynamically typed: a variable can be rebound to values of different types, and most operators, indexing operations, and calls use runtime values and runtime checks.

The parser accepts both top-level script statements and named functions. Top-level statements are wrapped in a generated `main`. Blocks use `{}`. Comments begin with `--` or `#`.

## Platforms

Piskra targets the three mainstream desktop operating systems. On Linux it uses the SysV ABI (x86-64 or arm64); on macOS, the System V (x86-64) or arm64 Darwin ABIs; on Windows, the Microsoft x64 or arm64 Windows ABIs. The compiler driver and the runtime contain the corresponding `_WIN32`/`__APPLE__` branches (executable location, QBE target selection, shell quoting, recursive-mutex and aligned-slab setup, and the fiber context switch, which saves the extra callee-saved registers of the Microsoft ABI). Windows builds use MinGW-w64 (the runtime needs pthreads via winpthreads) and produce `.exe` binaries. Fibers on Windows require x86-64 or arm64.

```pis
x = 10
x = "now a string"

function greet(name) {
    print("hello", name)
}

greet("Piskra")
```

## Language features

- **Dynamic values:** numbers, booleans, strings, nil, lists, maps, functions, tasks, and references.
- **Functions and closures:** named and anonymous functions, parameters, return values, and captured environments.
- **Optional annotations:** variable, parameter, and return annotations, including `List<T>`, `Map<K, V>`, unions (`Int|String?`), and `function(...)` signatures. A semantic checker validates annotation syntax and rejects provable mismatches at compile time (annotated bindings, arguments and returns of known functions, writes into annotated containers); runtime checks remain for unprovable flows. The exact `Int` annotation is also used as an optimization fact when the compiler can prove the optimized path safe.
- **Lists and maps:** `[]` list literals, `{}` map literals, indexing, iteration, and built-in collection operations. Lists and maps are shared references; use `copy()` when a deep copy is required.
- **Control flow:** `if`/`else`, `while`, `for`, `break`, and `continue`.
- **Errors:** `try`/`catch`/`finally`, `throw`, and structured runtime errors.
- **Concurrency:** `async` functions on a cooperative event loop, `thread` functions on OS threads, task creation with `spawn` or `parallel`, and `await`.
- **Modules:** multi-file programs with `import`/`export` (named, namespace, and side-effect forms), load-once semantics with live bindings and circular-import support, native C/C++ modules linked into the same binary, shared-library modules (`.so`/`.dll`/`.dylib`) loaded at runtime through the same registration entry point, and a built-in `math` module (`math.sqrt`, `math.random(lo, hi)`, trig/log functions, constants; see the Modules section of `language.md`).
- **Standard library:** functions for printing, conversion, collections, strings, maps, sorting, and runtime inspection.

Type annotations do not convert Piskra into a statically typed language. They check values at runtime; unannotated code remains dynamically typed. Generic spellings such as `List<Int>` and `Map<String, Int>` are currently recognized primarily as container-kind annotations, not as full element-by-element static types.

## What “dynamic” means here

A runtime value is represented by a tagged `PValue` object. Operations such as general addition, a call through a variable, or indexing with an unknown key inspect runtime tags and select the appropriate behavior. Environments hold variable bindings and support dynamic lookup and reassignment. This allows code such as `x = 10; x = "text"` and lets a function-valued variable be reassigned and called.

The runtime preserves observable features such as shared-reference mutation, closures, dynamic calls, error propagation, and reflective access through `globals()`. When compilation cannot prove that a fast path preserves those behaviors, generated code retains the general runtime path.

## Runtime memory model

- Values and environments use reference counting for the common acyclic case.
- A resource stack provides scoped cleanup for temporaries and generated function frames.
- A cycle collector supplements reference counting for cyclic lists, maps, closures, and environments. `memoryStats()` triggers collection and reports live and collected-object counters.
- Lists, maps, and strings have shared-reference behavior. Optimizations that build a separate string buffer materialize a snapshot at observation points so an alias does not unexpectedly share the builder's mutable storage.
- The C runtime owns dynamic-value semantics; generated QBE code calls its helpers when a value cannot safely stay unboxed.

## Optimization strategy

Piskra is AOT-compiled, so it does not wait for a JIT to observe runtime types. Its compiler uses static facts and conservative analyses to choose fast paths ahead of time:

1. **Unboxed integer locals and arithmetic:** proven integer values can live in native machine-word slots and use QBE arithmetic instead of allocating boxed numbers for every operation. Annotated `Int` parameters are checked at entry before being used this way.
2. **Integer function inlining:** small, pure integer-returning functions can be substituted at a call site when all arguments are proven integers and the name is not shadowed. Otherwise, normal function-call behavior is retained.
3. **Allocation-aware loops:** loop bodies that lower entirely to native integer operations can omit per-iteration resource marks. If a statement may allocate or call dynamic code, the loop keeps its cleanup mark. This reduces overhead without dropping cleanup for uncertain paths.
4. **String builders:** repeated `s = s .. "literal"` assignments can use a geometrically grown builder when alias analysis proves the binding does not escape in an unsafe way. Stable value-consuming builtins can observe snapshots; aliasing or uncertain use falls back to ordinary concatenation.
5. **Constant map fields:** a private map field can be treated as a native integer constant only when analysis proves a single top-level literal-key write, that reads occur after initialization, and the map does not escape or receive other writes. All other maps use normal dynamic lookup and mutation.
6. **Inline caches and built-in intrinsics:** constant-key map reads may use cached entries, and unshadowed builtins such as `len` or `push` can bypass generic name lookup and function dispatch.

These are guarded, localized optimizations—not a promise that every annotated or inferred value is statically compiled. Rebinding, aliasing, reflection, dynamic keys, unknown callees, or potentially allocating code can disable a shortcut.

### Deliberately not used

This implementation does not use NaN-boxing, universal string interning, ropes, or hidden classes. They require broader representation and mutation-policy changes. Piskra's collector, shared references, and dynamic map behavior make a drop-in conversion risky; each would need its own compatibility design and measurements. The current approach improves proven hot paths while retaining the existing runtime representation as the fallback.

## Recorded benchmark numbers

The current benchmark driver is `python3 benchmarks/performance/run.py --runs 7`. Values below are seven-run medians in milliseconds from the recorded run. The C programs use `-O2`; the concurrency comparison includes pthread and serial C variants. All printed workload outputs matched.

| Workload | Piskra | C `-O2` | CPython | Piskra / C | Output |
|---|---:|---:|---:|---:|---:|
| scalar | 19.458 | 19.310 | 862.954 | 1.01× | 992237507 |
| calls | 1.708 | 1.451 | 49.450 | 1.18× | 14399202 |
| list | 3.904 | 1.662 | 18.130 | 2.35× | 2878839 |
| map | 2.059 | 1.488 | 54.666 | 1.38× | 3500000 |
| string | 1.568 | 1.104 | 11.192 | 1.42× | 6000 |
| concurrency, parallel | 20.672 | 25.741 (C pthreads) | — | Piskra 20% faster | 95832042 |
| concurrency, serial | 26.496 | 27.294 (C serial) | — | Piskra 3% faster | 95832042 |

Separate isolated comparisons on the same workloads recorded:

- **String builder:** repeated fresh concatenation 3.876 ms; builder fast path 1.478 ms, about 2.6× faster.
- **Map constant-field specialization:** generic code generation 3.798 ms; proven static field 3.474 ms, about 8.5% faster.
- **Allocation-free inlined calls:** before loop-mark elision 2.938 ms; after 1.623 ms, about 1.8× faster.

These are microbenchmarks from the Arena sandbox, not universal performance guarantees. Results vary with machine load; compare repeated runs in the same environment before drawing conclusions.

## Tests

The regression suite currently passes **110/110**. Targeted ASan/UBSan runs were also performed for the memory stress case, map optimization fallbacks, string-builder success and alias fallback, and the allocation-free inlined-call loop. Leak detection was disabled for those sanitizer commands, so they test address/undefined behavior rather than process-exit leak totals.

## Current limitations

- Default parameter values, non-nil list constraints, and list-capacity hints are not currently implemented.
- Generic collection annotations enforce element/key/value types for provably annotated containers; flows through unannotated functions or aliases are checked only by the shallow runtime descriptor check.
- The collector and dynamic runtime still use boxed/tagged `PValue` objects; static optimization only bypasses that representation in carefully proven paths.
