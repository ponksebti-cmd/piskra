# Piskra language reference

Piskra has one language model: dynamically typed runtime values. Comments start with `--`; `#` is also accepted.

## Values and variables

Values include numbers, strings, booleans, `nil`, lists, maps, and functions. Bindings are created by assignment and may be rebound to any value:

```pis
value = 5
value = "five"
```

There are no `let` or `var` declaration keywords. A `const` binding is
immutable: it cannot be reassigned or mutated (including through
containers, `push`, or a function that mutates its parameter), and the
compiler rejects violations at compile time. `const` applies to variables,
parameters, and destructuring patterns:

```pis
const limit = 100
const point = {x: 3, y: 4}
function area(const w, const h) { return w * h }
```

Const values are deep-frozen at runtime as a safety net, and the compiler
uses constness (including provably never-mutated literals) as an
optimization fact: integer bindings, map fields, list elements, and
lengths fold to compile-time constants, giving record-like access speed
without a separate struct type. Records are plain maps: `{x: 1, y: 2}`. Top-level statements execute in order and are wrapped in a generated entry point. You may instead define `def main() { ... }` or `function main() { ... }`; do not combine an explicit `main` with top-level executable statements.

Optional type annotations are checked when the annotated binding is
assigned: violations the compiler can prove (literal mismatches, wrong
argument or return types passed to known functions, writes into annotated
containers) are compile-time errors, and a runtime check remains as a
safety net for values whose type cannot be proven statically. Variables, parameters, and function return types may carry them. Function return types use the `: Type` spelling. A `local` prefix is also accepted for annotated bindings. Function-valued annotations can use `function(ParamType, ...): ReturnType`; `List<T>` and `Map<K, V>` are recognized container types, while annotations remain dynamic runtime checks:

```pis
count: Int = 0
names: List<String> = ["a", "b"]
table: Map<String, Int> = {"one": 1}
maybe: String? = nil          -- `Type?` accepts nil

function add(a: Int, b: Int): Int {
    return a + b
}
```

Annotations never change the language's dynamic typing or arithmetic: they validate values as they flow through annotated positions, raising a `Type` error when a value does not match. The compiler also uses proven `Int` annotations as optimization facts: integer parameters and locals can use unboxed machine-word slots and native arithmetic after their runtime boundary check. It can also replace reads from a private map with a literal integer when analysis proves the map has one literal-key write, no aliases, and no later mutation; otherwise it keeps the normal dynamic lookup. If control flow, reassignment, capture, or an operation makes the type uncertain, code generation falls back to ordinary dynamic values. Generic argument lists (`List<Int>`, `Map<String, Int>`) and the optional `Type?` form are accepted; unrecognised annotation names are compared against runtime type names.

## Control flow

All statement blocks use braces. Lua-style `then`/`do`/`end` blocks are not supported:

```pis
if score >= 90 {
    print("high")
} else if score >= 50 {
    print("pass")
} else {
    print("fail")
}

for item in items {
    print(item)
}

for i = 1, 5 {
    print(i)
}

while condition {
    print("waiting")
    break
}
```

`break` and `continue` control loops. Logical operators include `and`, `or`, `not` and `&&`, `||`, `!` spellings.

### Errors and exceptions

Runtime failures (division by zero, out-of-range indexes, type errors, bad calls, `throw(...)`, `error(...)`) raise an error value: a map with `type` and `message` fields. `ErrorType` names the built-in categories (`Math`, `Type`, `Index`, `Memory`, `IO`, `User`). `warn(...)` writes a warning line to stderr and does not raise.

`try { ... } catch name { ... } finally { ... }` catches errors; both `catch` and `finally` are optional, and the catch binding may be omitted (`catch { ... }`). `throw(message, type)` raises with an explicit type (default `User`), and rethrowing the caught value with `throw(e)` or `error(...)` inside a catch works as expected.

```pis
try {
    risky()
} catch e {
    print("failed:", e.type, e.message)
} finally {
    print("always runs")
}
```

`finally` runs on every exit from the `try`/`catch` block: normal completion, an escaping error, or a `return`, `break`, or `continue` that leaves the block. An explicit `return`/`break`/`continue` inside `finally` overrides the pending one. Errors that no `try` catches end the program with a `piskra: Type: message` line on stderr and a non-zero exit status. Compiling a function that contains `try` disables unboxed-slot and fast-loop optimizations in that function so bindings remain visible to the handler arms.

## Functions and concurrency

```pis
function greet(name) {
    return "Hello, " .. name
}

double = x => x * 2
add = (x, y) => x + y
```

Functions are first-class, closures capture mutable lexical environments, and variadic functions accept `...`. Lists, maps, and strings are shared objects: function arguments and assignments share the same value, so a callee that pushes to a list mutates the caller's list. Use `copy(value)` (or `value.copy()`) for a deep copy. Extension methods declared with a leading dot, such as `function .addSymbol(self, symbol) { ... }`, receive their receiver by reference. Functions may be declared with `function` or the compatible `def name(...) { ... }` form. Type annotations do not create a static mode; they are checked at runtime as described above. Function expressions with statement bodies also require braces.

Concurrency is declared on functions. A plain `function` runs synchronously when called. An `async function` call returns a task handle immediately and schedules the body on a lightweight cooperative event loop: when the body awaits an unfinished task it suspends instead of blocking a thread, and other async work runs meanwhile. A `thread function` call runs the body on its own OS thread, in parallel with everything else. `await` waits for a task and returns its result (or re-raises its error). The `spawn` and `parallel` prefixes remain available on any call and behave like `thread` execution (on an `async` function they behave like a direct async call). Task arguments are shared values; output and shared runtime operations are synchronized, and unawaited tasks are joined during shutdown.

```pis
thread function calculate(n) {
    return n * 2
}
async function fetch(seed) {
    task = calculate(seed)
    return await task
}
print(await fetch(21))
```

## Platform-specific declarations

A top-level declaration can be tagged with one or more platform names (`windows`, `linux`, `macos`) to make it specific to those platforms:

```pis
windows function cwd() { ... }
linux macos function cwd() { ... }
function sep() { return "/" }    // untagged = default
```

The platform is chosen once, at compile time (the host OS by default; override with `--platform <name>` on `compile`, `run`, and `check`). Declarations for other platforms are dropped before semantic analysis and code generation, so they never reach the compiler backend or the linker — a Windows-only declaration does not need to type-check or link when building for Linux, and there is no runtime platform check. Tags work on any top-level declaration: functions (`function`, `async function`, `thread function`, extension methods, exported functions) and `const` bindings are grouped by name — a single tagged match for the target platform wins and drops the untagged default and other variants; with no tagged match, a lone untagged declaration is used as the default. Plain tagged assignments and destructures (`windows pathsep = "\\"`) are kept only when the target platform matches. Compiling with no matching declaration and no default is an error, as are two declarations matching the same target platform and unknown platform names. The valid names are `windows`, `linux`, and `macos`.

## Modules

A program can span several files. `export` marks a top-level declaration as visible to other files; everything else stays private to its file.

```pis
-- math.pis
export const PI = 3.25

export function hypot(a, b) {
    return pow(a * a + b * b, 0.5)
}
```

There are three import forms (top level only):

- `import { hypot, PI } from "math"` binds individual exports directly (`{ hypot as h }` renames).
- `import geo from "./geo.pis"` binds the module itself as a value of type `Module`; exports are reached with member or index access (`geo.area_of_circle(2)`). A module value is an ordinary value: it can be stored in a variable or list, passed to a function, and compared by identity.
- `import "setup"` loads the module for its side effects only.

A module can also pass another module's exports through unchanged with a re-export (`{ x as y }` renames). The re-exported name is the same live binding — updates in the origin module are visible through every module that re-exports it — but it is not a local binding in the re-exporting file. Re-exporting a name the origin does not export, or exporting the same name twice, is a compile-time error.

```pis
-- barrel.pis
export { hypot, PI } from "./math.pis"
```

Paths are resolved relative to the importing file; the `.pis` suffix may be omitted. A module's top-level code runs exactly once, the first time it is imported, no matter how many files import it — the same file reached through different paths (`.`, `..`, or a symlink) is still one module. Imports are live bindings: if the exporting module updates an exported variable, importers observe the new value. Imported bindings cannot be reassigned, and module values are immutable: assigning through a namespace (`geo.x = 1`) is a runtime type error, even for exported variables — only the defining module can update its exports. Circular imports are allowed: a module value is created before its top-level code runs, so a cycle observes a partially initialized module until loading completes. Reading an exported binding before the exporting module has initialized it (only possible during a circular import) is a runtime error rather than a silent `nil`.

The compiler builds the whole module graph before compiling: importing a missing file or a missing export is a compile-time error pointing at the import. Reading a non-exported name through a module value is a runtime error listing the available exports.

An import whose path ends in `.cpp`, `.cc`, or `.c` is a native module written in C or C++ against `runtime/piskra_dynamic.h` (the header is C++-safe). The compiler builds it with the C++ compiler and links it in; it must provide an entry point named `piskra_register_<module name>` (the file basename) with the runtime function signature, which receives the module's exports environment:

```cpp
#include "piskra_dynamic.h"

static double num(PValue *v) { return v->tag == V_INT ? (double)v->as.integer : v->as.real; }

static PValue *bi_sumsq(PEnv *e, long n, PValue **a) {
    (void)e; (void)n;
    return p_float(num(a[0]) * num(a[0]) + num(a[1]) * num(a[1]));
}

extern "C" PValue *piskra_register_fastvec(PEnv *env, long argc, PValue **argv) {
    (void)argc; (void)argv;
    p_env_define(env, "sumsq", p_function(bi_sumsq, env, "", 2, 0, 0));
    return p_nil();
}
```

Prebuilt `.o`/`.a` files can be imported the same way.

An import whose path ends in `.so` (Linux), `.dll` (Windows), or `.dylib` (macOS) is a *shared-library* module: instead of being linked into your program, it is loaded the first time it is imported (`dlopen` / `LoadLibrary`) and stays loaded for the life of the process. It uses the same `piskra_register_<module name>` entry point and exports environment as a linked native module, so the same source works both ways:

```sh
c++ -shared -fPIC -O2 -I runtime -o fastvec.so fastvec.cpp
```

```pis
import { vec_dot } from "./fastvec.so"
print(vec_dot(1, 2, 3, 4))
```

The extension may be omitted (`"./fastvec"` also finds the shared library). Because the library resolves the runtime API (`p_float`, `p_env_define`, ...) against your program, the compiler exports those symbols automatically whenever a shared module is present. On Windows, link your `.dll` against `libpiskra.a`, the import library the driver writes next to your compiled program. If the library cannot be loaded or does not provide the entry point, the error names the missing piece; a missing export is reported at runtime with the list of available exports (native and shared modules declare their exports in code, so the compiler cannot check them ahead of time).

### Built-in `math` module

The runtime ships a `math` module, so no file is needed:

```pis
import math from "math"

print(math.sqrt(25))      --> 5
print(math.random(1, 20)) --> an integer between 1 and 20
```

If a file named `math.pis` (or `math.cpp`, `math.so`, ...) sits next to your program, the file wins over the built-in. The module exports the constants `PI`, `E`, and `TAU`; the functions `sqrt`, `pow`, `abs`, `floor`, `ceil`, `round`, `sin`, `cos`, `tan`, `asin`, `acos`, `atan`, `atan2`, `exp`, `log`, `log10`, `min`, and `max` (the first group are the same functions also installed as globals); plus two random-number functions:

- `math.random()` returns a float in `[0, 1)`.
- `math.random(n)` returns an integer in `[1, n]`, and `math.random(lo, hi)` returns an integer in the inclusive range `[lo, hi]` — bounds must be whole numbers, with `n >= 1` and `lo <= hi`.
- `math.randomseed(seed)` reseeds the generator: the same seed always produces the same sequence, which is handy for reproducible tests. Left unseeded, the generator is seeded from the clock and process id.

## Lists and maps

- `[10, "Ali", nil]` creates a heterogeneous list. List indexes start at `1`; `insert(0, value)` inserts at the front.
- Python-style comprehensions support nested clauses, filters, and pair unpacking: `[n * n for n in range(10) if n % 2 == 0]`.
- Dictionary comprehensions use `{key_expr: value_expr for ...}`.
- `range(stop)`, `range(start, stop)`, and `range(start, stop, step)` produce lists; stop is exclusive and step can be negative.
- Maps accept string, numeric, and boolean keys (not `nil`), preserve insertion order, and support both `item["name"]` and `item.name` access. Lookups are hash-backed (insertion order is still the iteration order), and any hashable value — including lists and maps — can be a key, matched structurally.
- `for value in items` iterates list values; `for key, value in map` iterates map entries.
- Lists and maps expose mutation helpers including `insert`, `remove`, `removeAt`, and `pop`; `.count` returns size.
- Membership: `key in map` tests key presence, `item in list` tests structural membership, and `substring in string` tests containment.

## Metatables

Any map can carry a set of hooks — per-value behavior, bound the way C++ binds operators to a class: the map itself is passed as `self`, and a map with no hooks pays nothing (each operation checks for hooks once). Register a hook by calling the matching `onX` method with a plain function; the registrar returns the map, so registrations chain, and registering `nil` clears a hook. Hook names are reserved only while no entry with that name exists — a real `onIndex` key shadows the registrar. Hooks can only be defined on maps, and the handler must be a plain function (not `async`/`thread`).

| Registrar | Fires | Hook arguments | Result |
|---|---|---|---|
| `onIndex` | reading a missing key (`m.k`, `m["k"]`) | `(self, key)` | the value read |
| `onNewIndex` | before any store to the map | `(self, key, value)` | ignored; throwing aborts the store |
| `onAssign` | after every store | `(self, key, value)` | ignored |
| `onDelete` | before an existing key is removed (`delete(m, k)`, `m.remove(k)`) | `(self, key)` | ignored; throwing keeps the key |
| `onString` | `str(m)`, `print(m)`, and `..` conversion | `(self)` | the string to use |
| `onAdd`, `onSubtract`, `onMultiply`, `onDivide`, `onModulo` | the matching binary operator | `(self, other)` | the operation result |
| `onEqual` | `==`, `!=` | `(self, other)` | truthy means equal |
| `onCompare` | `<`, `<=`, `>`, `>=` | `(self, other)` | truthy means `self < other` |
| `onLength` | `len(m)`, `m.count` | `(self)` | the length (iteration still counts real entries unless `onIterate` is set) |
| `onIterate` | `for ... in m` and comprehensions | `(self)` | the iterable to loop over instead |
| `onContains` | `key in m` | `(self, key)` | truthy means present |
| `onCall` | `m(args...)` | `(self, args...)` | the call result |

For binary operations the left operand's hook wins; if it has none, the right operand's hook runs with itself as `self`. Hooks apply to operators only — structural equality inside the runtime (map keys, `remove(value)` matching) is unchanged. While an `onIndex`/`onNewIndex`/`onAssign`/`onDelete` hook is running, nested operations on the same map skip that hook (the read or write still happens), so a hook may adjust its own map without recursing. `.copy()` carries the hooks to the copy.

```pis
function makeVec(x, y) {
    v = {x: x, y: y}
    v.onString((self) => { return "(" .. str(self.x) .. ", " .. str(self.y) .. ")" })
    v.onAdd((self, o) => { return makeVec(self.x + o.x, self.y + o.y) })
    v.onLength((self) => { return 2 })
    return v
}
print(makeVec(1, 2) + makeVec(3, 4))   -- (4, 6)
```

## Low-level memory: `raw.memory`

The built-in `raw` module (imported with `import raw from "raw"`; a local
file named `raw` shadows it as usual) exposes safe, handle-based access to
raw memory blocks, implemented in C++ in the runtime. `alloc(bytes)` returns
an opaque integer handle to a zero-filled block; every operation validates
the handle and the byte range against the block before touching it, so
out-of-bounds accesses, use-after-free, and double-free raise ordinary
catchable errors instead of corrupting memory. Handles are never reused
within a process. Accesses use `memcpy`, so unaligned offsets are fine.

- `alloc(n)` / `free(h)` / `realloc(h, n)` / `size(h)` / `addr(h)` — block
  lifecycle; `addr` returns the raw address for interop with native code
  (the escape hatch: the runtime no longer checks accesses through it).
- `readU8 readI8 readU16 readI16 readU32 readI32 readU64 readI64 readF32
  readF64(h, offset)` and the matching `write*(h, offset, value)` — typed
  accessors. Integer writes range-check their type; `readU64` values wrap
  to the signed 64-bit bit pattern so they round-trip through `writeU64`.
- `copy(dst, dstOff, src, srcOff, len)` and `set(h, off, byte, len)` —
  bulk operations (`copy` is overlap-safe).
- `readStr(h, off)` reads a NUL-terminated string; `writeStr(h, off, s)`
  writes a string plus its terminating NUL.

## Strings, operators, and built-ins

Strings support interpolation (`"Hello, {name}!"`), concatenation via `..` or `+`, and `str(value)`. `len`, `int`, `float`, `type`, `globals`, `print`, and `puts` are ordinary runtime functions and can be rebound. `type(value)` returns a runtime type name; `globals()` is a live map view. `wait(seconds)` sleeps for the given number of seconds (default 1, fractions allowed), `input(prompt)` reads a line from stdin (the prompt is optional; at EOF it returns an empty string), `clear()` clears the terminal, and `exit(code)` terminates the process immediately with the given status (default 0). Calling a non-function is a runtime error.

Arithmetic and comparison operators include `+ - * / %`, `== != < <= > >=`, membership `in`, bitwise `& | ^ ~`, and shifts `<< >>`. Compound assignments (`+=`, `-=`, `*=`, `/=`, `%=`) are supported. Equality is structural for lists and maps: `[1, 2] == [1, 2]` and `{a: 1, b: 2} == {b: 2, a: 1}` are both `true` (map order does not matter, numeric `1` equals `1.0`), and cyclic structures compare coinductively.

## Compilation and optimization

`.pis → lexer/parser → dynamic AST → QBE IL → native assembly + tagged-value runtime`

Programs are compiled to native x86-64 or ARM64 code via QBE; there is no bytecode interpreter and no static-language compiler path. Proven integer-only locals and numeric loops can use native integer slots. For eligible side-effect-free integer worker functions, the compiler emits a guarded native specialization and dispatches to it only when the arguments are integers; all other calls use the ordinary dynamic implementation. This keeps the syntax and dynamic behavior unchanged while specializing predictable work. Dynamic values are reference-counted. Values a program creates are reclaimed as scopes and function calls unwind, and a cyclic garbage collector periodically frees unreachable cycles (for example a list that contains itself). The collector does not run while native tasks are active or shared runtime locks are held. Memory statistics are available through `memoryStats()` and extension code may call `p_memory_stats`.

`piskra check file.pis` performs a syntax check. Runtime name resolution and type behavior are dynamic.
